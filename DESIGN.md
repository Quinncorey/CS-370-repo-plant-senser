Architecture. A diagram in the spirit of Figure 1: processes, threads, kernel components, data flows, and rates on every arrow. 
![plantmon architecture: D (plant-store) and E (plant-supervisor)](plantmon-architecture.png)
The diagram was made by Claude after we gave it the design specs.

• Mechanism mapping. For each chosen menu item: which component implements it, and a justification from the user’s requirements (“the vibration analysis is meaningless above 2 ms of sampling jitter, hence SCHED_FIFO”). 
Crash-consistent log, implemented by plant-store: records are appended with CRC32 and sequence numbers and fsynced once per minute to microSD. The analyzer needs an unbroken 24h moisture history to compute its watering trend, so a power cut may cost at most one minute of data and must never leave a corrupt log, hence checksummed appends with periodic fsync. Each record holds soil moisture, temperature and humidity, and optionally barometric pressure from the BME280. Adding pressure enlarges the record and the daily log size (~350 KB/day without it), but it doesn't change the mechanism or the one-minute loss bound.
Supervision, implemented by plant-supervisor and the hardware watchdog: each process heartbeats at 1Hz and is restarted after 5s of silence, and the supervisor pets bcm2835_wdt with a 15s timeout. The monitor runs unattended, so no single hung process, including the supervisor, may silently stop logging, hence software restart backed by a hardware reset.



• Failure-mode table. For each component: how it can fail, how the failure is detected, what the system does about it, and what the log will show. The soak test (Section 3.4) will grade this table’s honesty. 

Component
How it fails
How it's detected
What the system does
What the log shows
Soil probe (Gikfun EK1940)
Disconnected, corroded, or pulled out of the soil
Reading stuck at a rail, outside the calibrated dry–wet range, or flat over a whole 10s window
Sampler marks moisture invalid; analyzer excludes it and makes no watering decision; UI shows "probe fault"
SENSOR_FAULT soil reason=range|flat value=…
ADS1115 ADC
Stops responding or stops raising ALERT/RDY
I2C NACK/-EIO, or the 1Hz hrtimer fires with no ready IRQ
Driver retries, then marks the soil sample missing; BME280 readings continue
ADC_TIMEOUT with count, then ADC_RECOVERED
BME280
Stops responding, wrong chip, or returns skipped-measurement values
NACK, chip ID ≠ 0x60, or raw value 0x80000 / physically impossible results
Temperature/humidity marked missing; soil logging continues
SENSOR_FAULT bme280 reason=nack|id|range
I2C bus
SDA held low (bus stuck)
Both devices fail at once
Driver attempts bus recovery; if it persists, all I2C readings marked missing
I2C_BUS_STUCK, I2C_RECOVERY ok|failed
plantsense.ko
kfifo overflow because the reader fell behind
Driver counts dropped records; sequence gap seen by sampler
Oldest records dropped; sampler reports the gap
KFIFO_OVERFLOW dropped=N
Kernel (any hang)
Kernel lockup or driver oops that freezes the system
Supervisor can't run, so the watchdog isn't petted
bcm2835_wdt hard-resets the board at 15s
Boot marker after reset; sequence gap in the log
plant-sampler
Crash or hang
Heartbeat missing for 5s
Supervisor restarts it; the kfifo buffers ~3 min of records, so nothing is lost
RESTART plant-sampler reason=heartbeat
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
ENOSPC: delete the oldest segments. EIO: hold records in memory, flag storage fault in UI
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
Boot marker after reset; ideally a reset-reason field
plants.db
Missing or corrupt at start or on SIGHUP
SQLite open/query error
Keep the previously loaded profiles, or defaults on first start
PROFILE_LOAD_FAILED, using=previous|default
Button
Stuck or bouncing
Debounce, plus more than ~10 presses/day
Ignore extra presses
BUTTON_IGNORED reason=bounce|rate
Relay + pump (optional)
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

The data is stored on the board in the small card and is checked every 30s in SQLite as to how it is stored, and likely we try to make it atomic so it is all or nothing, so it does nothing if power is lost mid-operation. 


 • Constraints and substitutions. What the ideal build would use, what you’re actually using, and what the gap costs: sensors downgraded, data synthesized or replayed, claims narrowed (Section 5). A design document with nothing to report here has usually not met its hardware yet. 
The biggest gap is the soil sensor: a low-cost capacitive probe reports relative moisture, not true water content, so every claim about moisture is narrowed to trends within one calibrated pot.
Area
Ideal build
What we use
What the gap costs
Soil moisture
Calibrated volumetric water content sensor (research-grade, over $150)
Capacitive probe (under $10) through an ADS1115 ADC
Readings are relative to a per-pot two-point calibration and shift with soil type and temperature. Claim narrowed: we report "percent of this pot's range", never volumetric water content, and we don't compare pots with different soil.
Plant thresholds
A curated horticultural database with measured thresholds per species
A hand-built table of about 15 common houseplants from extension-service care guides
Thresholds are coarse bands ("dry", "moderate", "moist"), not measured values. Claim narrowed: reminders are "within the species' recommended band", not optimal for plant health.
Test duration
Weeks of real drying cycles per species
A soak test of limited length, plus replayed data
A real pot takes 5 to 10 days to dry. We will run one accelerated real cycle (small pot, fan) and replay recorded logs through the sampler at up to 1000× speed to test the analyzer. Replayed runs are labeled as replayed in every result.
Timekeeping
Real-time clock module
No RTC; NTP when the network is up
Wall time is unknown until NTP syncs after a boot. Records carry monotonic time plus a boot counter, and a boot with no network leaves those records without wall time until sync.
Temperature accuracy
Sensor away from any heat source
BME280 on a short cable near the Pi
The Pi's heat can read 1 to 3 °C high. We mount the sensor on a 20 cm cable and measure the offset against a reference thermometer.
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
Pressure
—
BME280 pressure channel
Pressure has little effect on watering. We log and evaluate it as a measurement, but the watering model does not use it.



• Evaluation plan. The measurements you will take (Section 9), each with its method and its target. Numbers you commit to now are twice as credible when you hit them later. And instructive either way. 


#
Measurement
Method
Target
1
Sampling rate and jitter
Timestamp each record in plantsense.ko; compute the interval between consecutive records over 24 h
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
Press the button 20 times; compare the kernel IRQ timestamp with the time the dashboard shows the event
95th percentile under 2 s
8
Storage growth
Measure log size every 24 h for 7 days
≤ 350 KB/day (recalculate if pressure is logged)
9
Resource use
Sample CPU and memory with pidstat every 10 s over 24 h
Total CPU under 5%; total memory under 50 MB
10
Sensor accuracy
Compare BME280 temperature against a reference thermometer at 3 room temperatures; dip the soil probe in dry soil and water 5 times each
Temperature within ±1 °C of reference; soil reading repeatable within ±3% of its range



• Ownership map. Which partner owns which subsystems (Section 10.1). Ownership means first authorship and answerability at the defense, not exclusivity. 

Quinn
Unclaimed
Larry
database
Interface 
Kernel drivers
Kernel user
Sampler daemon,
Storage demon
Sampler-to-store shared-memory ring 
Data schema and species profiles
Analysis engine
Shared plumbing: heartbeat helper, config, mqueue sysctl, build and install 







• AI-use plan. What you’ll use Claude Code for, what you won’t, and how you’ll keep the Section 3.3 boundary visible in your repository (e.g., the product source tree contains no network client but the LAN interface). 

Use Claude to write the code not in the code, otherwise open session. 
Use it to help with process work and interaction of instructions and parameters in plan language 