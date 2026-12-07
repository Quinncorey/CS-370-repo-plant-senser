Architecture. A diagram in the spirit of Figure 1: processes, threads, kernel components, data flows, and rates on every arrow. 
![plantmon architecture: D (plant-store) and E (plant-supervisor)](plantmon-architecture.png)
The diagram was made by Claude, first from the M2 design specs and redrawn from the code on 2026-12-07 (Larry's session). Its editable source is plantmon-architecture.svg; the PNG is rendered from it with `rsvg-convert -w 2800 plantmon-architecture.svg -o plantmon-architecture.png`.
The redraw shows the system as built: the sensors on the Pico 2 W over USB serial (changelog row 13), the analyzer's single poll loop (row 14), the status LED on GPIO17 in place of the relay, the GPIO character device with no library, 276 KB/day, and a 64-slot ring. The Pi 5 watchdog driver name is still to be read from dmesg on the board, so the diagram doesn't name it.

• Mechanism mapping. For each chosen menu item: which component implements it, and a justification from the user’s requirements (“the vibration analysis is meaningless above 2 ms of sampling jitter, hence SCHED_FIFO”). 
Crash-consistent log, implemented by plant-store: records are appended with CRC32 and sequence numbers and fsynced once per minute to microSD. The analyzer needs an unbroken 24h moisture history to compute its watering trend, so a power cut may cost at most one minute of data and must never leave a corrupt log, hence checksummed appends with periodic fsync. Each 32 B record holds one 10 s aggregate of soil moisture, temperature and humidity (~276 KB/day). Barometric pressure is not logged: the record has no room for it and the watering model doesn't use it.
Supervision, implemented by plant-supervisor and the hardware watchdog: each process heartbeats at 1Hz and is restarted after 5s of silence, and the supervisor pets the hardware watchdog (/dev/watchdog; Pi 5 driver name to be confirmed from dmesg) with a 15s timeout. The monitor runs unattended, so no single hung process, including the supervisor, may silently stop logging, hence software restart backed by a hardware reset.
These are the only two menu items we claim. There is no custom kernel module: the sampler reads the button through the GPIO character device, and the sensors through a stock driver. In the build we run (since 2026-12-02) the probe and BME280 are wired to a Pico 2 W, which sends one text line a second over USB serial (stock cdc_acm driver, /dev/ttyACM0) and plant-sampler -U reads it; the sampler's original path, reading an ADS1115 and the BME280 through the stock i2c-dev driver (ioctl I2C_RDWR on /dev/i2c-1), is kept and tested but not wired. Neither path has a sensor interrupt (the ADS1115 ALERT/RDY pin is not wired; the Pico's lines are polled). Menu items A (char driver), B (threaded IRQ) and F (shared-memory ring) are not claimed; the ring below is plumbing, not a graded mechanism.
Data path: (Pico 2 W -> USB serial, 1 line/s ->) plant-sampler -> shared-memory ring (32 B 10 s aggregates, 0.1 Hz, 64 slots ≈ 10 min of buffer) -> plant-store -> message queue (8 B summary after each append) -> plant-analyzer -> Unix socket (push, 1/min + events) -> plant-ui (HTTP dashboard on :8080, LAN only, plus a status LED on GPIO17) and plantctl. The dashboard updates live over server-sent events and refuses non-LAN peers. For testing without the sensors, the sampler's input can be swapped: -S synthesizes a drying curve and -R replays a recording (a CSV of 10 s aggregates). Everything downstream is the same code, and every record and log line says which it is (SYNTH or REPLAY).
The LED shows the analyzer state, so it is never dark when things are fine: OK is a 50 ms blip every 10 s, NOT_READY a blip every 2 s, WATER_SOON 1 s on / 1 s off, WATER_NOW solid, OVERWATERED and ENV_WARNING a double blip every 3 s, and SENSOR_FAULT, a storage fault, or no message from the analyzer for 150 s a 5 Hz blink. When the data is synthesized or replayed, three quick blips every 30 s are added on top of the pattern, so the light is labeled too. The analyzer only sees records the store has already appended, so its live view matches what it rebuilds from the log after a restart.

Analyzer as built (plant-analyzer, analyzer/; built 2026-12-02, Larry). This is the product's "intelligence", and all of it is our own code: no LLM, no cloud call, no pretrained model, no network.
- Input. The store's 8 B message-queue doorbell only says "the log grew". The analyzer then reads the new records from the log itself, from its own cursor (plog_iter), on the same path it uses to rebuild the last 24 h at start (MODEL_RELOADED records=…). A dropped doorbell therefore loses nothing, and a restart can't make the analyzer disagree with the log. Soil arrives as 0.01 % of the pot's calibrated range; the species profile comes from plants.db, read-only (the first active plant with a sensor channel).
- Structure. One thread and one poll() loop over a signalfd (SIGTERM/SIGINT exit cleanly, SIGHUP reloads plants.db), a 1 s timerfd, the doorbell queue, and the Unix socket listener with up to 4 subscribers. The heartbeat is sent only from that loop, so a stuck loop stops beating and the supervisor restarts it. Nothing is shared between threads, so there are no locks. This replaced the M2 plan of four threads and a mutex (changelog row 14).
- Window (analyzer/window.[ch], a pure data structure). It holds the last 24 h of aggregates (8,640) and decides where the current fit starts. The fit restarts on a button press ("I watered it"), a new boot, a sequence-number jump, time going backwards (a restarted replay), or a watering jump: valid soil at least 10 points above its lowest value of the last 5 min. Watering is detected per record, so the rebuild and the live path agree. GAP records are counted but don't restart the fit.
- Model (analyzer/model.[ch], a pure function: no I/O, no clock, no allocation, so tests feed it made-up curves). It fits soil against monotonic time by least squares over the last 12 h of the current fit, skipping invalid soil. A forecast needs at least 3 h of data since the fit started and at least 80 % of the aggregates expected over that span. The forecast is the time until the fitted line reaches the species minimum, from the fitted value at the newest point rather than the last raw reading, so one noisy reading doesn't move it. The state is the first match of: SENSOR_FAULT (storage fault, nothing new for 30 s on the analyzer's own clock, or the newest soil invalid; no watering call on a probe fault), WATER_NOW (at or below the species minimum), OVERWATERED (above the maximum), ENV_WARNING (temperature or humidity outside the species range), NOT_READY (not enough data), WATER_SOON (forecast under 24 h), OK (including not drying). The numbers (12 h, 3 h, 80 %, +10 points, 24 h) were ruled on 2026-10-24 and are compiled in until plantmon.conf exists.
- Timing. A model pass covers at most 4,320 points, so it runs every second and after every doorbell: a button press or a fault changes the state within about 1 s, not 1 min. Once a minute the analyzer logs one MODEL line (state, soil, rate_h, ttt_s, points, span_s, age_s), which the soak records for forecast accuracy, and sends a PERIODIC push. Every state change logs STATE from=… to=… reason=… and sends an EVENT push.
- Output. A 160 B pm_status (proto.h) to each subscriber: a SNAPSHOT on connect, PERIODIC once a minute, and an EVENT on a state change or a button press. The button EVENT exists for eval #7, since a press often leaves the state unchanged. Sends never block (MSG_DONTWAIT); a subscriber whose send fails is dropped and reconnects. Clients never write, so a readable client socket means it hung up.
- Labels and replay. The flags of every record used are combined into each push, and log lines carry [SYNTH] or [REPLAY] after the first such record. Drying rates use the records' own monotonic time, so a replay at 600× still gives true rates; data age and staleness use the analyzer's own clock, never the records' time.
- Failure handling. A plants.db that can't be loaded at start gives PROFILE_LOAD_FAILED using=default (broad houseplant limits); a failed SIGHUP reload keeps the profile in use (using=previous). An unreadable log is logged once per outage (LOG_UNREADABLE), a corrupt sealed segment is skipped and counted, and a malformed doorbell is counted (MQ_BAD). Exit codes: 0 clean, 1 startup failure, 2 runtime failure.
- Tests (all on SYNTH data, in make test). test_model: made-up curves with a known slope and threshold crossing; checks the rate, the forecast and the state. test_window: the 24 h window and each fit-restart rule. test_analyzer: the real binary, with the test playing the store; checks the rebuild, the same forecast after kill -9 and restart, SIGHUP reload (and a broken db keeping the previous profile), a 5th subscriber refused, the button EVENT and FIT_RESET, the heartbeat, starting with no log, and a clean SIGTERM exit that removes the socket file. test_analyzer was checked against deliberately broken analyzers; the first version passed without the button EVENT, and was fixed so it fails (PROMPTLOG 2026-12-02).
- Not done, and decided not to do yet. Temperature and humidity only raise ENV_WARNING; they don't scale the forecast (measure first, then decide whether a correction is worth it). There is no hysteresis at the species limits, so the state can flip while soil sits right at one. After a restart, the rebuilt history counts as fresh, so the old state shows for up to 30 s before STALE if the store is also down. Forecast accuracy on a real drying cycle is still to be measured (EVALUATION.md). The relay is out of scope (decided 2026-12-02).



• Failure-mode table. For each component: how it can fail, how the failure is detected, what the system does about it, and what the log will show. The soak test (Section 3.4) will grade this table’s honesty. 

Component
How it fails
How it's detected
What the system does
What the log shows
Soil probe (Gikfun EK1940)
Disconnected, corroded, or pulled out of the soil
Reading stuck at a rail, outside the calibrated dry–wet range, or flat over a whole 10s window
Sampler marks moisture invalid; analyzer excludes it and makes no watering decision; dashboard says "Sensor problem: soil probe fault" and blanks the reading; plantctl prints "probe fault"
SENSOR_FAULT soil reason=range|flat value=…, then SENSOR_RECOVERED soil
Soil probe on the Pico's ADC (current build)
Unplugged from GP26
The pin floats: the reading may land inside the calibrated range and pass both checks (not yet tested; to be checked in the soak rehearsal)
If range or flat catches it, as above; if not, the readings are wrongly kept as valid. The soak's fault injection uses the Pico's USB cable unless the rehearsal shows the probe unplug is detected
SENSOR_FAULT soil reason=range|flat, or nothing
Pico 2 W and its USB link (current build)
USB cable out, Pico rebooted, or the tty renumbered
read() returns EOF or EIO, opening the tty fails, or no line for 3 s; the Pico's line counter skips or goes back
Sampler closes the tty and reopens it every 10 s; until a line arrives, soil and temperature/humidity are both marked missing. A renumbered tty (ttyACM1) is avoided by using the /dev/serial/by-id name in the unit
PICO_LOST reason=eof|err|open|silent, PICO_OPEN, PICO_RECOVERED; PICO_GAP lost=N, PICO_RESTART seq=… was=…, PICO_BAD_LINES total=N
Pico firmware
Hangs (loop stops)
The Pico's hardware watchdog is not fed for 5 s; the Pi sees no line for 3 s
The watchdog reboots the Pico; the USB port re-enumerates and the sampler reopens it. The Pico's first line after it is "# WATCHDOG reboot" (a comment line; the Pi skips it)
PICO_LOST, then PICO_RECOVERED
BME280 on the Pico (current build)
Stops answering, or holds the I2C bus
Every Pico I2C transfer times out after 20 ms; the Pico re-probes the chip each second
The Pico sends "t=- rh=-"; temperature/humidity are marked missing and soil logging continues
SENSOR_FAULT bme280 reason=pico_missing, then SENSOR_RECOVERED bme280
ADS1115 ADC (I2C build; not wired in the current build)
Stops responding, or a conversion never completes
I2C NACK/-EIO, or the single-shot conversion is not ready by the next 1 Hz tick
Sampler retries, then marks the soil sample missing; BME280 readings continue
ADC_TIMEOUT with count, then ADC_RECOVERED
BME280 on the Pi's I2C (I2C build)
Stops responding, wrong chip, or returns skipped-measurement values
NACK, chip ID ≠ 0x60, or raw value 0x80000 / physically impossible results
Temperature/humidity marked missing; soil logging continues
SENSOR_FAULT bme280 reason=nack|id|range, then SENSOR_RECOVERED bme280
I2C bus (I2C build)
SDA held low (bus stuck)
Both devices fail at once
Sampler closes and reopens /dev/i2c-1 and re-probes both chips, every 10 s while the bus stays stuck (userspace can't clock SCL itself while the stock driver owns the pins); until a chip answers, all I2C readings are marked missing
I2C_BUS_STUCK, I2C_RECOVERY ok|failed
Sampler-to-store ring
Ring full because the store is down or fell behind for more than ~10 min (64 slots)
Sampler's push fails; sampler counts dropped records
New records dropped and counted; the next record the store gets carries the gap count
RING_FULL dropped=N (first drop, then at most once a minute), RING_FULL cleared dropped=N, then a PLOG_F_GAP record in the log
Kernel (any hang)
Kernel lockup or oops that freezes the system
Supervisor can't run, so the watchdog isn't petted
the hardware watchdog hard-resets the board at 15s
Boot marker after reset; sequence gap in the log
plant-sampler
Crash or hang
Heartbeat missing for 5s
Supervisor restarts it; aggregates already in the ring are kept, and the 10 s window in progress at the crash is lost
RESTART plant-sampler reason=heartbeat
plant-sampler (timing)
Falls behind its 1 Hz schedule, or T2 falls behind T1
timerfd reports more than one expiration; T1→T2 queue full
Missed ticks counted; the oldest queued window or press dropped and counted, T1 never blocks
TICK_MISSED n=…, T2_BEHIND dropped=…
plant-store
Crash or hang
Heartbeat missing for 5s
Supervisor restarts it; on start it scans the log tail and truncates at the first bad CRC
RESTART plant-store, RECOVERY truncated N bytes at seq S
Power supply
Power cut
Not detectable at the moment it happens; seen on next boot
On boot, store truncates any torn record; at most ~1 min of data lost
Boot marker, SEQ_GAP from=… to=…
microSD / ext4
Card full, or write errors as the card wears out
write()/fsync() returns ENOSPC or EIO
ENOSPC: delete the oldest segments. EIO: hold records in memory, flag storage fault in UI (the dashboard says "Storage problem"); an fdatasync EIO exits 2 so the supervisor restarts the store and recovery re-checks the tail
LOG_ROTATE deleted=…; EIO goes to the system journal, since the log itself may be unwritable
plant-analyzer
Crash or hang
Heartbeat missing for 5s
Supervisor restarts it; it rebuilds state from the last 24 h of the log
RESTART plant-analyzer, MODEL_RELOADED records=…
plant-ui
Crash or hang
Heartbeat missing for 5s
Supervisor restarts it; data collection unaffected
RESTART plant-ui
plant-supervisor
Crash or hang
Stops petting the watchdog
Hardware watchdog resets the board at 15 s
Boot marker after reset; BOOT reset_reason=… bootstatus=0x… on the supervisor's next start
plants.db
Missing or corrupt at start or on SIGHUP
SQLite open/query error
Analyzer: keep the previous profiles, or defaults on first start. Sampler (needs the probe calibration): exit 1 at start, except -v bring-up with the ring disabled; on SIGHUP keep the previous calibration
PROFILE_LOAD_FAILED, using=previous|default; sampler: CALIBRATION_MISSING …, CALIBRATION_RELOAD_FAILED using=previous
Button
Stuck or bouncing, or GPIO line unavailable
Debounce, plus more than ~10 presses/day; line request fails at start; gaps in the kernel's event sequence number
Ignore extra presses; without the line, run without the button
BUTTON_IGNORED reason=bounce|rate; BUTTON_UNAVAILABLE; BUTTON_EVENTS_LOST n=…
Relay + pump (optional; out of scope, decided 2026-12-02, not built)
Stuck on or stuck off
No direct feedback; moisture doesn't rise after a watering command
Relay forced off after 30 s; analyzer flags "watering had no effect"
RELAY_TIMEOUT, WATERING_NO_EFFECT
System clock
Wrong time after a power cut (the Pi has no battery-backed clock)
Timestamp earlier than the last logged record, or NTP not yet synced
Order records by sequence number, not timestamp; mark times unsynced
CLOCK_UNSYNCED, then CLOCK_SYNCED offset=…



• Storage and data. What is stored, at what rate, in what format, with what retention, and what happens to it when the power dies mid-write.

Sensor data goes to an append-only log on the microSD card (ext4), written only by plant-store. The log is a series of segment files (seg-<firstseq>.plog, firstseq in 16 hex digits, rolled at 4 MB ≈ 15 days). Each holds fixed 32 B records in host byte order, one per 10 s aggregate: 0.1 Hz, so 8,640 records = 276,480 B/day. bench_plog -K measured exactly that on synthesized data, so segments add no overhead. A record is a 16 B header (CRC32 over bytes 4–31, magic number "PL", log flags, 64-bit sequence number) and a 16 B payload. The usual payload is an aggregate: monotonic seconds and a boot counter, mean soil moisture as a fraction of the pot's calibrated range, the soil spread (max − min) over the window, temperature, humidity, flags (SYNTH, REPLAY, TIME_UNSYNCED, soil invalid, BME280 invalid), and the number of 1 Hz reads in the window (soil reads; BME280 reads aren't counted). The raw probe count is not stored, only the percent of the calibrated range (cut off at 0 and 100 %), so a calibration has to be right before the data it applies to is recorded. Two log flags mark other payloads. GAP counts aggregates lost upstream, as on a ring overrun or a full storage-fault hold. EVENT is a button press with its GPIO line-event timestamp, or the BOOT marker the store appends on each new kernel boot. The sampler pushes the record into the ring with sequence number and CRC empty; the store stamps both, appends, and calls fdatasync once a minute. Wall time is not stored per record. It is recovered from the store's CLOCK_SYNCED offset=… boot=… output line for that boot.
Power cut mid-write: a record is durable once the fdatasync after it returns, so a cut loses at most the last minute (6 records). On the next start the store scans the last segment and truncates it at the first record whose CRC, magic number or sequence number is wrong. A torn write therefore never leaves a corrupt log, and the store logs "recovered <dir>: next_seq N, K segment(s), B torn bytes dropped". Sequence numbers handed out but never made durable are not reused: a seqmark file reserves them ahead of use. After an unclean reset the store skips past the mark and logs SEQ_GAP from=… to=…, so a reader can see exactly where data may be missing. Records are ordered by sequence number, not timestamp, because monotonic time restarts every boot and wall time is unknown until NTP syncs.
Retention: nothing is deleted on a schedule. At 276 KB/day a year is about 100 MB, so the card won't fill within the project. If it does, a write that fails with ENOSPC deletes the oldest sealed segment and retries (LOG_ROTATE deleted=1 …). plant-store also accepts -m max_bytes and -a max_days for a size or age limit, checked after each sync; the shipped systemd unit sets neither.
SQLite (plants.db) holds configuration only: species profiles and calibration. It is read at start and on SIGHUP and is never on the sensor-data path.


 • Constraints and substitutions. What the ideal build would use, what you’re actually using, and what the gap costs: sensors downgraded, data synthesized or replayed, claims narrowed (Section 5). A design document with nothing to report here has usually not met its hardware yet. 
The biggest gap is the soil sensor: a low-cost capacitive probe reports relative moisture, not true water content, so every claim about moisture is narrowed to trends within one calibrated pot.
Area
Ideal build
What we use
What the gap costs
Soil moisture
Calibrated volumetric water content sensor (research-grade, over $150)
Capacitive probe (under $10) through the Pico 2 W's 12-bit ADC (an ADS1115 in the M2 design)
Readings are relative to a per-pot two-point calibration and shift with soil type and temperature. Claim narrowed: we report "percent of this pot's range", never volumetric water content, and we don't compare pots with different soil. The Pico's ADC has 12 bits (0..4095) instead of the ADS1115's 16; the Pico averages 16 reads per line to cut its noise.
Plant thresholds
A curated horticultural database with measured thresholds per species
A hand-built table of 10 common houseplants from extension-service care guides
Thresholds are coarse bands ("dry", "moderate", "moist"), not measured values. Claim narrowed: reminders are "within the species' recommended band", not optimal for plant health.
Test duration
Weeks of real drying cycles per species
A soak test of limited length, plus replayed data
A real pot takes 5 to 10 days to dry. We will run one accelerated real cycle (small pot, fan) and replay the recording through the sampler to test the analyzer. Replay is built (plant-sampler -R, 2026-11-14): it reads a CSV of 10 s aggregates and accepts -x up to 1000×, but the real ceiling is about 640× (688× measured on the lab machine), because the store drains the 64-slot ring once a second and the replay waits for room rather than drop records. A week-long recording therefore replays in about 16 minutes, not 10. Replayed runs are labeled as replayed in every result.
Timekeeping
Real-time clock module
No RTC; NTP when the network is up
Wall time is unknown until NTP syncs after a boot. Records carry monotonic time plus a boot counter, and a boot with no network leaves those records without wall time until sync.
Temperature accuracy
Sensor away from any heat source
BME280 on a short cable near the Pi and the Pico
The boards' heat can make it read high. The 2026-12-04 bring-up read 40 °C at 17.8 % RH, far above the room. We mount the sensor on a 20 cm cable away from the boards and measure any remaining offset against a reference thermometer (README step 4b).
Power
Small UPS to ride through outages
Wall adapter only
Outages happen. Mechanism D handles them; we accept up to 60 s of loss per outage.
Watering detection
Flow sensor on the watering can or pump
"I watered it" button plus automatic detection of a moisture jump
A small top-up may not register as a jump, and a forgotten button press leaves only the automatic detection.
Actuator
Metered pump with a flow sensor
Optional relay and a small pump, time-limited to 30 s
No feedback on how much water was delivered. May be dropped if time runs short; the core claim is the reminder, not auto-watering.
Sensor interface
Sensors on the Pi's own I2C bus, read on the Pi's clock
A Pico 2 W reads them and sends one line a second over USB serial (decided 2026-12-02: on the Pi 5, i2cdetect showed nothing, while both sensors worked on the Pico)
A second device and a USB link that can fail (failure table rows). The Pico's 1 s and the Pi's 1 s are separate clocks, so a window now and then has 9 reads instead of 10, and a reading can be up to ~1 s older than the tick that uses it; eval #1 measures the Pi's tick, not the Pico's read. The raw soil count reaches the Pi but isn't stored.
Pressure
—
BME280 pressure channel
Pressure has little effect on watering and the 32 B record has no room for it, so we don't log it.



• Evaluation plan. The measurements you will take (Section 9), each with its method and its target. Numbers you commit to now are twice as credible when you hit them later. And instructive either way. 


#
Measurement
Method
Target
1
Sampling rate and jitter
Timestamp each 1 Hz read in plant-sampler with CLOCK_MONOTONIC; compute the interval between consecutive reads over 24 h
Mean 1.00 Hz ± 1%; 99th-percentile interval within 1 s ± 50 ms
2
Data loss in normal operation
Count sequence-number gaps in the log over 7 days of continuous running
0 gaps
3
Data loss on power cut
Pull power 20 times at random moments; on reboot, count lost and corrupt records
≤ 60 s of data lost per cut; 0 unrecoverable logs
4
Process recovery time
kill -9 and SIGSTOP each process 10 times; read restart times from supervisor log; check for sequence gaps
Restart within 6 s; 0 records lost when the sampler or store is killed
5
Watchdog recovery
SIGSTOP the supervisor 5 times; time from stop to board reset, and from reset to first new record
Reset within 15–17 s; logging resumed within 90 s
6
Sensor fault detection
Unplug the soil probe, then the BME280, 5 times each; time from unplug to SENSOR_FAULT entry
Fault logged within 20 s; the other sensor keeps logging
7
Event latency
Press the button 20 times; compare the kernel timestamp on the GPIO line event (timestamp_ns) with the time the dashboard shows the event
95th percentile under 2 s
8
Storage growth
Measure log size every 24 h for 7 days
≤ 350 KB/day (estimate 276 KB/day of records plus markers)
9
Resource use
Sample CPU and memory with pidstat every 10 s over 24 h
Total CPU under 5%; total memory under 50 MB
10
Sensor accuracy
Compare BME280 temperature against a reference thermometer at 3 room temperatures; dip the soil probe in dry soil and water 5 times each
Temperature within ±1 °C of reference; soil reading repeatable within ±3% of its range



• Ownership map. Which partner owns which subsystems (Section 10.1). Ownership means first authorship and answerability at the defense, not exclusivity. 

We assign ownership by claim, not up front. Nobody owns a subsystem until they start it. To take one, a partner commits the claim (the subsystem added under their name in CLAUDE.md, commit message "M<n>: claim <subsystem>") and then starts work. The claimer is the default expert at the defense, and both partners must still be able to explain every subsystem. Changes to the shared contracts (plantmon_uapi.h, ring.h, proto.h, schema.sql) need the other partner's review whoever holds the claim.
Subsystems: sampler, store (mechanism D), ring, data schema and species profiles, analyzer, supervisor and watchdog (mechanism E), interface (dashboard, LED, plantctl), and shared plumbing (heartbeat helper, config, mqueue sysctl, build and install). CLAUDE.md lists the current claims.







• AI-use plan. What you’ll use Claude Code for, what you won’t, and how you’ll keep the Section 3.3 boundary visible in your repository (e.g., the product source tree contains no network client but the LAN interface). 

Claude Code is used to build the project, never inside it. (Rewritten 2026-11-09; the M2 version was two lines.)

What we use it for:
- Planning: each multi-file or algorithmic change starts as a plan in plain language (what, why, what to decide, done when), and nothing is written until the session owner approves it.
- Code: written in small reviewed chunks (about 50-200 lines at a time), each explained before it goes in, in C17 with -Wall -Wextra -Werror. A change counts as done only when make, make test and make asan pass, with the output shown.
- Tests and review: writing unit and pipeline tests, fake devices (fake I2C, fake_child, fake_analyzer), and hostile reviews of our own plans and code.
- Paperwork: keeping to_do.txt, this document and PROMPTLOG.md consistent with the code, and finding where the M2 design contradicted itself.

What we don't use it for:
- Nothing in the product calls an LLM, a cloud service or a pretrained model. The watering forecast in plantmon/analyzer/ (least-squares slope, time-to-threshold, the state machine) is our own code with numbers we chose.
- No commits, branches or pull requests by the agent: the session owner reviews the green output and the message and commits by hand.
- No hardware fixes from a verbal description: a hardware bug needs real evidence (dmesg, timing capture, i2cdetect) pasted in first.
- No editing of the other partner's claimed subsystem unless told to, and then the commit message says so. Changes to the shared contracts (plantmon_uapi.h, ring.h, proto.h, schema.sql) need the other partner's review.

How the boundary stays visible in the repository:
- CLAUDE.md, checked in at the top of the repo, holds these rules, and each session starts by naming whose session it is.
- The product makes no outbound network connection. Its only outbound connect() calls are to Unix sockets (plant-ui and plantctl to the analyzer), and its only internet socket is plant-ui's dashboard listener on :8080, which refuses any peer that isn't loopback, private or link-local (ui/http.c, tested with 36 addresses in tests/test_http.c). The dashboard page only talks back to the device that served it (one EventSource on /events). Anyone can check this with grep -rnE 'connect *\(|getaddrinfo|curl' plantmon --include=*.c. The binaries link only pthread, rt and sqlite3.
- The device works with the network cable unplugged. Time sync (NTP) is done by the operating system, not by our code; without it, records keep monotonic time and are marked unsynced.
- Synthesized or replayed data is labeled (SYNTH/REPLAY flags in every record, [SYNTH] or [REPLAY] at the end of every log line about that data, three extra LED blips), so no result produced with help from test tooling can pass for real sensor data.
- PROMPTLOG.md records episodes of working with Claude (revised plans, rejected diffs, partner reviews), and the raw session transcripts are copied into transcripts/ at every milestone.



• Changelog: what M2 got wrong. The M2 design (this file at a7a0784, plus the M2 design doc) contradicted itself in places and assumed a kernel module we later cut. Rulings 1-6 were made by both partners on 2026-10-24; the full reasoning is in to_do.txt under "Where the M2 doc contradicts itself".

| # | What M2 said | What we built | Why | When / where |
|---|---|---|---|---|
| 1 | A custom kernel module (plantsense.ko) reads the sensors on an hrtimer, takes the ADS1115 ALERT/RDY interrupt, and buffers records in a kfifo; menu items A, B, F | No kernel module. The sampler reads I2C itself (ioctl I2C_RDWR on /dev/i2c-1) and the button through the GPIO character device. ALERT/RDY is not wired. Only D and E are claimed | Too complex for the time left: a custom module on a Pi 5 we hadn't brought up yet was more risk than we could finish and test before M4 | Ruling 1 and 2, 2026-10-24; kernel/ and the udev rule removed in one agreed commit |
| 2 | Eval #1 timestamps in plantsense.ko; eval #7 uses the kernel IRQ timestamp | Eval #1: sampler T1 with CLOCK_MONOTONIC. Eval #7: the GPIO line event's timestamp_ns, stored in the log as an EVENT record | Follows from 1 | Ruling 1; Evaluation plan above |
| 3 | The text and the diagram gave different data paths | The diagram wins: sampler → shm ring → store → mq → analyzer. The analyzer only sees records already appended, so its live view matches its rebuild from the log | One path to test and explain; restarts can't make the analyzer disagree with the log | Ruling 3 |
| 4 | Ring of 8 slots (≈ 80 s), and a 1024 × 16 B per-second sample ring in ring.h | 64 slots of 32 B 10 s aggregates (≈ 10 min of buffer); the slot is the log record itself, the store only stamps seq + CRC | 80 s is shorter than a store restart with backoff; one record format end to end | Ruling 3; ring.h RING_MAGIC "PMR2" |
| 5 | Per-sample records, pressure optional, ~350 KB/day | One 32 B record per 10 s aggregate (mean soil, spread, temp, RH, flags, read count). Pressure not logged. 276 KB/day, measured exactly with bench_plog -K [SYNTH] | The watering model needs trends, not 1 Hz points; the 16 B payload has no room for pressure | Record ruling 2026-10-24; Storage section |
| 6 | Data "checked every 30 s in SQLite", made atomic | Append-only plog segments: CRC32 + sequence number per record, fdatasync once a minute, truncate at the first bad record on start, seqmark so lost sequence numbers show as SEQ_GAP. SQLite (plants.db) holds configuration only | The M2 text did not describe a crash-consistent log; this is mechanism D as built | Ruling 6; 210b08e |
| 7 | A sampler restart loses nothing because the kfifo holds ~3 min | Finished aggregates in the ring are kept; the 10 s window in progress at the crash is lost | No kfifo after 1; the failure table must be honest | Failure table, plant-sampler row |
| 8 | Board drivers i2c-bcm2835 and bcm2835_wdt | Raspberry Pi 5 (I2C and GPIO through RP1). Driver names not yet confirmed | Board decided 2026-10-24; we won't quote names we haven't seen in dmesg | Mechanism mapping, Diagram notes; to be filled in from the board |
| 9 | Interface: dashboard and CLI | Dashboard on :8080 (LAN only, live over server-sent events), plantctl, and a status LED on GPIO17 with a ruled pattern table that is never dark when things are fine | The LED works with the network unplugged and without looking at a screen | Ruling 4; LED ruling 2026-10-24 |
| 10 | Failure table: the UI shows "probe fault" or "flags storage fault"; the "driver" recovers a stuck bus | The dashboard says each fault in words and blanks the numbers it makes unusable ("Sensor problem: soil probe fault", "Storage problem"); an fdatasync EIO exits 2 so the supervisor restarts the store; the sampler reopens the bus every 10 s | Match the table to the code that exists | Failure table rows; ddccb74, 2026-11-09 |
| 11 | Fixed ownership split between Quinn and Larry | Claim-on-start: nobody owns a subsystem until they commit a claim; both must explain everything | We didn't know each other's experience or availability well enough to split the work up front, so each partner takes a subsystem when they start working on it | Ruling 5; Ownership map above, CLAUDE.md |
| 12 | Recorded logs replay "at up to 1000× speed" | plant-sampler -R replays a CSV of 10 s aggregates; -x accepts 1-1000, but the speed is paced by free ring slots, so the real ceiling is about 640× (688× measured). It never drops a record, and REPLAY_DONE logs the speed reached | The store drains the ring once a second and the ring has 64 slots; dropping records to go faster would make the replay a different recording | Constraints table, Test duration row; sampler/replay.[ch], tests/test_replay.c, 2026-11-14 |
| 13 | Soil probe through an ADS1115 and the BME280 on the Pi's I2C bus (/dev/i2c-1, 0x48 and 0x76) | Both sensors on a Pico 2 W (probe on ADC0, BME280 on I2C0), one line a second over USB serial, read by plant-sampler -U. The I2C path stays in the sampler, tested, but isn't wired. The Pico has a 5 s hardware watchdog and 20 ms I2C timeouts so a hang can't stop the data for good | On the Pi 5, i2cdetect -y 1 showed nothing, while both sensors worked on the Pico (Larry, 2026-12-02); this was the faster path to real readings before the soak ("option B") | sampler/pico.[ch], tests/test_pico.c, pico/plant-pico.c, 2026-12-04; failure table rows "Pico 2 W", "Pico firmware", "BME280 on the Pico" |
| 14 | plant-analyzer with three threads (T1 ingest via mq_receive, T2 model + state machine once a minute, T3 UDS server + relay), sharing state under a mutex; the M2 diagram had it read records over "mq + mmap" | One thread, one poll() loop (signalfd, 1 s timerfd, doorbell queue, UDS listener + 4 subscribers). The doorbell only says the log grew; the analyzer reads the records from the log from its own cursor. The model pass runs every second and after each doorbell; MODEL line and PERIODIC push once a minute, EVENT on a state change or a button press. No relay | No locks and nothing shared between threads; the heartbeat comes from the one loop, so any hang stops it. Reading the log itself makes the startup rebuild and the live path one code path. A pass is cheap (≤ 4,320 points), so running it every second lets a press or a fault show within ~1 s | Larry, 2026-12-02 (PROMPTLOG "building plant-analyzer, and the plan that changed"); analyzer/plant-analyzer.c, model.[ch], window.[ch]; Analyzer as built, above |
