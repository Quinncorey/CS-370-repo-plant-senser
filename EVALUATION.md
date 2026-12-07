# plant-senser: evaluation

Drafted 2026-11-09 in Quinn's session; Larry to review. Scripts and raw output for every
result: plantmon/eval/<date>-<topic>/.
Updated 2026-11-16 (Quinn's session): Test duration row, replay as built.
Updated 2026-12-02 (Quinn's session): fault-injection excerpts (#3, #4, #6); #1 jitter, idle vs loaded.
Updated 2026-12-04 (Quinn's session): 1 h pipeline with the real analyzer (#2, #7, #9);
mechanism comparisons D and E; polling vs interrupt; I2C_BUS_STUCK naming.
Updated 2026-12-04 (Larry's session): sensors on the Pico 2 W; soak checks; what the
soak records per sensor; #6, #7, #10 and limitations brought up to date.
Updated 2026-12-07: the two 2026-12-04 versions merged into this one. Later the same day
(Quinn's session): every number checked against the raw output; the replay-accuracy,
soak FAIL-run and UI-latency claims reworded to what the evidence shows.

Status: nothing in this file has been measured on the Raspberry Pi yet. Both sensors
work on the Pico 2 W since 2026-12-02 (Larry), and the Pi has read them through
`plant-sampler -U` in a bring-up run (2026-12-04: soil raw ~3200 in dry air, BME280
40 °C at 17.8 % RH, too warm). The calibration, the temperature check, the 48 h soak
and every on-board evaluation are still to run. What exists today is off-Pi evidence
from the lab machines (damascus, x86, 24 cores; beijing for the soak dry run), using
the real daemon binaries and made-up data. It shows the software behaves as designed.
It does not show the hardware targets are met. Each result below says which kind it is,
the command or directory that produced it, and the date.

Labels: [SYNTH] = sampler -S synthesized readings; [FAKE] = fake_analyzer or fake_child
stand-ins; [REPLAY] = recorded data replayed; no label = real sensors on the Pi.

## Results against the targets in DESIGN.md

| # | Measurement | Target | Status | Result so far |
|---|---|---|---|---|
| 1 | Sampling rate and jitter (24 h) | Mean 1.00 Hz ± 1%; p99 interval 1 s ± 50 ms | Off-Pi only | 2026-12-02 [SYNTH], damascus, 10 min idle + 10 min all 24 cores busy: **1.00000 Hz** both phases, p99 **1000 / 1001 ms**, 0 of 599 intervals outside ± 50 ms, 0 ticks skipped (see Sampling jitter). 24 h on the Pi pending. With the Pico this measures the Pi's tick; the Pico reads on its own 1 s clock, so a reading can be up to ~1 s older than its tick |
| 2 | Data loss, normal (7 days) | 0 sequence gaps | Off-Pi only | 1 h full pipeline **with the real analyzer**, 2026-12-04 [SYNTH]: 368 records (361 aggregates + 7 events), **0 sequence jumps, 0 gap records, 0 corrupt segments**, 0 restarts, clean exit (eval/2026-12-04-pipeline1h). Same result without the analyzer, 2026-11-10 (367 records). The boot marker isn't SYNTH-flagged (store-written, not sensor data). 7 days on the Pi pending |
| 3 | Data loss on power cut (20 pulls) | ≤ 60 s lost per cut; 0 unrecoverable logs | Off-Pi only | crashsim [SYNTH]: 200 SIGKILLs at a random 0-3 ms, 109,799 records (2026-11-09) and 107,066 records (2026-12-02), **0 violations** (recovery always succeeds, seq never goes backwards; see Fault injection). Process crashes only: page-cache loss needs real power pulls |
| 4 | Process recovery (kill -9 / SIGSTOP, 10x each) | Restart within 6 s; 0 records lost (sampler, store) | Off-Pi only | test_supervisor [FAKE] at real timing; real daemons once each 2026-12-02 [SYNTH + FAKE]: kill -9 → respawn in **4-8 ms**, SIGSTOP → **5.02 s**, 0 sequence jumps, 0 gap records (see Fault injection). 10x per daemon, and on the Pi, pending |
| 5 | Watchdog recovery (SIGSTOP supervisor, 5x) | Reset within 15-17 s; logging within 90 s | Not yet run | Needs /dev/watchdog on the Pi (to_do.txt checklist A) |
| 6 | Sensor fault detection (5 unplugs each) | Fault logged within 20 s; other sensor keeps logging | Off-Pi only | I2C path, fake bus 2026-12-02: BME280 fault at 4 ms, ADC at 1.0 s, I2C_BUS_STUCK at 5 s (see Fault injection). Pico path: test_pico covers the line parser; test_sampler `t=- rh=-` → SENSOR_FAULT bme280 reason=pico_missing [fake tty]. Real unplugs mid-run, and the other sensor logging on, pending. On the Pico an unplugged probe leaves the ADC pin floating and may not be flagged at all: tried first in the 1 h soak rehearsal |
| 7 | Event latency (20 presses) | p95 under 2 s, GPIO timestamp_ns → dashboard | Off-Pi only | 1 h run as #2: 6 synthetic presses, press → EVENT at a dashboard client: **median 590 ms, max 981 ms**. The 0.2-1.0 s spread is the store draining the ring once a second. Weak: 6 presses not 20, and timed from the sampler, not the kernel's GPIO timestamp. The analyzer pushes an EVENT on every press since 2026-12-02 (test_analyzer); plant-ui added under 1 ms (0 ms at ms resolution) from UDS push to SSE, 2026-11-05 [FAKE]; that run's raw output is not in the repo. 20 real presses need the button wired on the Pi |
| 8 | Storage growth (7 days) | ≤ 350 KB/day | Off-Pi only | bench_plog -K 2026-11-08 [SYNTH]: 8640 records = 276,480 B = **276.5 KB/day**, exactly the estimate. Real 7-day plog size pending |
| 9 | Resource use (pidstat, 24 h) | Total CPU < 5%; total memory < 50 MB | Off-Pi only | 1 h run as #2, all five processes: **0.35 % of one core** (worst 10 s: 0.7 %), **12.0 MB** RSS, flat fds and memory. An x86 core isn't a Pi 5 core; 24 h on the Pi pending |
| 10 | Sensor accuracy | BME280 ± 1 °C at 3 temperatures; probe repeatable ± 3% of range | Not yet run | Bring-up 2026-12-04 read 40 °C at 17.8 % RH: the BME280 is being warmed by something near it. Method: README steps 4a (probe, 60 s dry and wet averages from the Pico's raw lines) and 4b (thermometer beside the BME280, after moving it away from the boards) |

Forecast accuracy (predicted vs actual time to threshold) is our domain-specific metric
but not a numbered target in DESIGN.md. The analyzer exists (2026-12-02) and logs one
MODEL line a minute (soil, rate, time to threshold), which the soak records in
`journal.log`. It still needs a real drying cycle; the scoring method is Larry's to
decide (to_do.txt, Analyzer). Fallback: replay error. So far only two spot checks
[REPLAY], 2026-12-02 (Larry's session): at the end of a 26 h made-up curve replayed
through the real analyzer, `plantctl` showed ~46 h to threshold where the curve's true
value was 45.7 h (pothos), and ~26 h vs 25.7 h after switching to fern (1.2 % off).
`plantctl` rounds to whole hours, and the run's files are not in the repo. A scored
replay (MODEL lines vs the known curve over the whole run) is still to do.

## Sampling jitter, idle vs loaded (off-Pi) [SYNTH]

2026-12-02, damascus, `plantmon/eval/2026-12-02-jitter/run1.sh`: plant-store +
`plant-sampler -S -v` for 600 s idle, then 600 s with one `yes > /dev/null` per core
(24 hogs; load average 24.85 at the end). Each tick is the sampler's real T1 timerfd
(absolute CLOCK_MONOTONIC, 1 s period, the Pi's code path), timestamped as it wakes;
readings are synthesized, so this measures timing only. `stats1.py` computes the
intervals from the printed timestamps.

| Phase | Ticks | Rate | Interval min / p50 / p99 / max | \|dev\| p99 / max | Outside ± 50 ms | Skipped |
|---|---|---|---|---|---|---|
| Idle | 600 | 1.00000 Hz | 1000 / 1000 / 1000 / 1000 ms | 0 / 0 ms | 0 | 0 |
| Loaded (24 hogs) | 600 | 1.00000 Hz | 989 / 1000 / 1001 / 1011 ms | 2 / 11 ms | 0 | 0 |

Both meet the target. Under load a late tick (1011 ms) is followed by a short one
(989 ms): the timer is absolute, so lateness doesn't accumulate. Both daemons exited 0;
the store logged only the expected MQ_FULL lines (no analyzer read the queue).

Limits: millisecond timestamps (idle jitter under 1 ms reads as 0), 10 min not 24 h,
CPU load only (no I/O, memory or interrupt pressure), x86 with 24 cores not a Pi 5
with 4, and no real sensor read in a synthesized tick. Still to do on the Pi: 24 h with
real sensors, idle and with `stress-ng` on all 4 cores.

## Fault injection (off-Pi)

Hand runs of the real binaries on damascus, 2026-12-02; timestamps are wall clock (ms),
added as each stderr line was read; `###` lines are the injector. Excerpts only (some
lines left out, err= tails cut); the raw logs and scripts are in
`plantmon/eval/2026-12-02-fault/`.

### #4 Process recovery [SYNTH + FAKE]
plant-supervisor -W with plant-store, plant-sampler -S and plant-ui -n (fake analyzer);
each child killed once with SIGKILL, the sampler and store each stopped once with
SIGSTOP, then a clean SIGTERM to the supervisor (`eval4-run.sh`, `eval4-recovery.log`).

    16:00:45.202 ### kill -9 plant-store pid=1573673
    16:00:45.205 plant-supervisor: EXIT plant-store pid=1573673 signal=9
    16:00:45.208 plant-supervisor: RESTART plant-store reason=signal sig=9 in_s=0
    16:00:45.210 plant-supervisor: SPAWN plant-store pid=1574120
    16:00:45.216 plant-store: recovered log: next_seq 3, 1 segment(s), 0 torn bytes dropped
    16:00:45.220 plant-store: BOOT boot=1 restart next_seq=3
    ...
    16:01:45.268 ### kill -STOP plant-sampler pid=1574445
    16:01:49.281 plant-supervisor: SILENT plant-sampler pid=1574445 ms=5001
    16:01:49.284 plant-supervisor: EXIT plant-sampler pid=1574445 signal=9
    16:01:49.287 plant-supervisor: RESTART plant-sampler reason=heartbeat in_s=1
    16:01:50.283 plant-supervisor: SPAWN plant-sampler pid=1575199
    ...
    16:02:26.349 plant-supervisor: EXIT clean

| Fault | Injected → new child | Target |
|---|---|---|
| kill -9 store / sampler / ui | 8 / 6 / 4 ms | ≤ 6 s |
| SIGSTOP sampler / store | 5.015 / 5.019 s (5 s silence, SIGKILL, 1 s backoff) | ≤ 6 s |

`plog_count` afterwards (`eval4-plog_count.txt`): 12 records, **0 sequence jumps, 0 gap
records, 0 corrupt segments**. Each store restart resumed at the next sequence number.
A killed or stopped sampler loses the readings of its unfinished 10 s window, which were
never a record; a stopped store loses nothing, because the ring holds the records until
the new store drains them. One run per fault, not 10, and on x86, not the Pi.

Seen: a restarted plant-ui showed NOT_READY (BLIP_2S) for 35 s until the fake analyzer's
next push, while its first start got a SNAPSHOT right away. That comes from the fake
serving one client between sleeps; not yet checked against the real analyzer.

### #6 Sensor fault detection [fake bus]
plant-sampler on `-I /dev/null`: the bus opens, every I2C transfer fails, no readings,
so there is no data to label (`eval6-fakebus.log`).

    16:02:50.873 ### start
    16:02:50.877 plant-sampler: SENSOR_FAULT bme280 reason=nack
    16:02:51.878 plant-sampler: ADC_TIMEOUT count=1
    16:02:55.877 plant-sampler: I2C_BUS_STUCK
    16:03:00.877 plant-sampler: I2C_RECOVERY failed

BME280 fault 4 ms after start, the soil ADC on the first tick (1.0 s), the bus declared
stuck at 5 s and retried every 10 s: all within the 20 s target. Not shown: a real
unplug mid-run, and the other sensor logging on (both fail here). I2C_BUS_STUCK is a
misleading name: it fires when no chip answers, not when SDA is held low (found from
Larry's Pi 5 output, PROMPTLOG 2026-12-02). This is the I2C path; the Pico path is
covered by test_pico and test_sampler (#6 above).

### #3 Power cut (process-crash stand-in) [SYNTH]
`crashsim 200` (`eval3-crashsim.log`): 200 kills, 107,066 records, 0 torn tails,
**0 violations**. test_store_fault (in make test) covers the storage faults: ENOSPC
rotates the oldest segment out (LOG_ROTATE, nothing lost), EIO holds records and drains
them in order, a full hold writes one SYNTH GAP record, an fdatasync EIO logs
STORAGE_FAULT and exits 2. Real power pulls on the microSD are still to run on the Pi.

## Mechanism comparisons (off-Pi) [SYNTH]

Each mechanism against the obvious simpler choice, 2026-12-04, on damascus's local NVMe
(ext4). A Pi's microSD will be slower: read the ratios, not the times. Scripts and raw
output: plantmon/eval/2026-12-04-mechD/ and -mechE/.

### D: plog vs SQLite vs syncing every write

`run.sh 600`: the same 32 B records at 24/s for 600 s per setup, one batch a second.
bench_plog vs bench_sqlite; times are of the durable step (fsync, or INSERT/COMMIT).

| Setup | Durable steps | p50 / p99 / max | Worst-case loss on power cut |
|---|---|---|---|
| plog, fsync every record | 14,400 | 0.49 / 6.3 / 13.7 ms | 1 record |
| plog, fsync every 1 s | 600 | 6.1 / 6.6 / 7.3 ms | 1 s |
| plog, fsync every 60 s (**plant-store**) | 10 | 6.3 / 6.4 / 6.4 ms | 60 s |
| SQLite rollback journal, commit per row (its safe default) | 14,400 | 1.2 / 7.4 / 15.0 ms | 1 record |
| SQLite WAL, commit per row | 14,400 | 0.26 / 6.0 / 12.3 ms | 1 record |
| SQLite WAL, commit per 60 s | 10 | 6.4 / 6.8 / 6.8 ms | 60 s |

One day at the real rate: plog **276.5 KB**, SQLite WAL **245.8 KB** (11 % smaller:
SQLite packs small integers, plog spends 16 B a record on CRC32, magic, flags and seq).

- The sync interval matters, the engine barely does: at 60 s, plog and SQLite WAL cost
  the same ~6.4 ms per sync, 1,440x fewer syncs than per record. The ≤ 60 s loss bound
  sets the interval.
- Speed and size don't favor plog. Its case is evidence: a seq and CRC32 on every record,
  so a torn tail is cut at start and every lost record shows up as a SEQ_GAP (#2, #3).
  SQLite would recover too, but wouldn't say what was lost. plog's write path is one
  write() with no library, and its crash behavior fits in a test we run.
- The per-record p50s (0.49 / 0.26 ms) are likely the NVMe cache absorbing small
  flushes; expect no such shortcut on microSD.
- Not measured: bytes written per sync (flash wear). A WAL commit writes whole 4 KB
  pages, a plog sync ~192 B. bench_plog -D counts sectors, on an idle Pi only.

### E: plant-supervisor + hardware watchdog vs systemd Restart= alone

`run.sh`: a stand-in child as a systemd user service with plantmon.service's settings
(Restart=on-failure, RestartSec=2s), systemd 252, against our #4 numbers.

| Fault, 5x each | systemd Restart= alone | plant-supervisor |
|---|---|---|
| kill -9 | new process in **2.03-2.08 s** (= RestartSec) | respawn in 4-8 ms (first restart has no backoff) |
| SIGSTOP (hung) | **never**: after 60 s, still "active", process state T, NRestarts unchanged, all 5 times | heartbeat silent 5 s → SIGKILL → respawn in 5.02 s |
| supervisor itself hangs | n/a | hardware watchdog resets the board in 15 s (#5, Pi pending) |

A hung daemon is what mechanism E is for: alive but not working looks healthy to
Restart=. systemd could catch it with WatchdogSec= and sd_notify; we use our own
heartbeat because it needs no libsystemd, its timing is testable off-systemd (-T),
shutdown runs in reverse start order, and a child that keeps failing is given up on
alone (GIVE_UP) instead of the start-rate limit stopping the whole service. systemd
still runs the supervisor, so a supervisor crash is restarted too.

### Polling vs interrupt (argued: no hardware)

ADS1115 (ALERT/RDY not wired): a reading is write config, sleep one conversion (7.8 ms
at 128 SPS), poll status at 1 ms, read result: 3 I2C transactions a second, 4 if the
chip runs slow. ALERT/RDY would save about one, well under 1 ms of bus time, for a wire,
a GPIO line and a second event source. Polling wins at 1 Hz. Under option B (Pico over
USB) this path isn't used on the board.

Button: GPIO edge events give a kernel timestamp and no wakeups while idle. Polling at
10 ms would mean 100 wakeups a second, timestamps rounded to 10 ms (#7 starts from that
timestamp), and the same debounce. Edge events win.

## 48 h soak: how it is recorded (not yet run)

Added 2026-12-04 (Larry's session). The soak runs the installed `plantmon.service` on
the Pi with real sensors; `soak/soak.sh` only records (README step 8 lists every file).
Where each number in this file will come from:

- **#2 data loss:** `plog_dump.txt` (`jumps=`, `gap_recs=`) for the soak window, from
  the first seq the store wrote after the start, and `plog_count.txt` for the whole log.
- **#8 storage growth:** `health.csv` `plog_bytes`, last row minus first, per day.
- **#9 CPU and RSS:** `pidstat.log`, one row per `plant-*` process every 10 s, the
  whole 48 h (restarted daemons are included by name, not pid).
- **48 h proof:** `readings.csv` covers `wall_span_s` ≥ 172,800 (in `plog_dump.txt`);
  wall time comes from the store's `CLOCK_SYNCED offset=` line for each boot.
- **Injected fault:** `faults.log` (`soak.sh note`) against the daemon's own line in
  `journal.log` (e.g. SENSOR_FAULT), both wall-clock stamped.
- **Forecast accuracy:** the analyzer's MODEL lines in `journal.log`.

What the soak records for each sensor (checked against the code 2026-12-04):

| Source | Recorded (plog → `readings.csv`, or `journal.log`) | Not recorded |
|---|---|---|
| Soil probe (Pico ADC0) | 10 s mean as % of the calibrated range, spread, read count `n`, invalid flag | The raw 0-4095 count (only in a `SENSOR_FAULT soil ... value=` line when a fault starts); values past dry or wet are cut off at 0 / 100 % |
| BME280 | 10 s mean temperature and humidity, invalid flag | Pressure (by design, DESIGN.md changelog row 5); the number of BME280 reads per window |
| Pico link | `PICO_LOST/RECOVERED/GAP/RESTART/BAD_LINES` lines | The Pico's own line numbers |
| Button, boots, lost records | EVENT and GAP records | — |
| Pi | `pidstat.log`, `health.csv` (disk, CPU temperature, throttling, load), `kernel.log` | — |

The verdict FAILs on GIVE_UP, STORE_FAULT, STORAGE_FAULT, STORAGE_HOLD_FULL or
LOG_CORRUPT_SEGMENT, and WARNs on the sensor and daemon fault words (since
2026-12-04 these include the Pico's PICO_GAP / PICO_RESTART / PICO_BAD_LINES, the
store's SEQ_GAP and the UI's ANALYZER_SILENT; full list: DAEMON_FAULTS in
`soak/soak.sh`). Each also raises a live alert.

Dry run 2026-12-04, lab machine (beijing), [SYNTH], supervisor -W + store + sampler -S,
following the stamped stderr file (`-L`) since there's no systemd unit off-Pi:
150 s run: 15 aggregates, 0 jumps, 0 RESTART, verdict PASS. Second run with a
`kill -9` of the sampler after a `note`: the RESTART line is 19 ms after the note and
the verdict reads FAIL as designed. (Both runs from Larry's session; the PASS run's
output is in transcripts/larry/M5/, the FAIL run's raw output is not in the repo yet.)

## Limitations: closing the loop on the constraints table

One row per constraint in DESIGN.md's "Constraints and substitutions": the narrowed
claim, what tests it, and what is still unproven. "Pending" = not run yet; filled in
after the soak.

| Constraint | Claim | Tested by | Result | Still unproven |
|---|---|---|---|---|
| Soil probe (capacitive, not volumetric) | "Percent of this pot's calibrated range"; no comparing pots | #10 (repeatability, 5 dips each); #6 (probe fault) | Pending | The probe now reads through the Pico's 12-bit ADC (option B), not the ADS1115, and the two-point dry/wet calibration hasn't been done on that 0-4095 scale, so no percent reading exists yet from the real probe (dry air reads ~3200). The log keeps only the calibrated percent, not the raw count, so a wrong calibration can't be corrected afterwards. Soil-temperature drift isn't measured or corrected |
| Plant thresholds (hand-built, coarse) | "Within the species' recommended band", not optimal for plant health | Not testable by a measurement; species_seed.sql is the evidence | Table exists (10 species; ~15 planned) | Whether the bands suit a real plant. Only a long run with a real user (The Reach, optional) would show it |
| Test duration (days per drying cycle) | One accelerated real cycle (small pot, fan) plus replay up to 1000×, every replayed result labeled | Forecast accuracy, predicted vs actual | Replay built 2026-11-14 [REPLAY]: `plant-sampler -R <csv> -x 1..1000`; the speed is set by free ring slots, so the ceiling is about 640× (688× measured on damascus at `-x 1000`); no record is dropped and `REPLAY_DONE` logs the speed reached. test_replay in make test. A 26 h made-up curve replayed at ~650× through the real analyzer: two end-of-run spot checks, ~46 h vs a true 45.7 h and ~26 h vs 25.7 h (`plantctl` rounds to hours) [REPLAY]; not yet scored over the whole run. Pending: the recorded real cycle | No real recording replayed yet; a fan-dried small pot may not predict a 5-10 day pot. Replayed records keep their recording time (`mono_s`); the analyzer only compares `mono_s` between records (Larry, 2026-12-02) |
| Timekeeping (no RTC) | Monotonic time + boot counter; wall time from CLOCK_SYNCED markers; records ordered by sequence number | #3 (power cuts reboot without network time); test_store_clock [SYNTH] | Off-Pi: test_store_clock passes | A boot with no network: how long records stay without wall time, and how the report presents them |
| Temperature accuracy (heat from the boards) | BME280 on a 20 cm cable; offset measured against a reference thermometer | #10 (± 1 °C at 3 temperatures) | Pending. Bring-up 2026-12-04 read 40 °C at 17.8 % RH, well above the room | Until it is moved and checked against a thermometer (README 4b), every temperature we report is uncorrected; the soak's -10..60 °C check would not catch 40 °C |
| Power (no UPS) | ≤ 60 s lost per outage, never a corrupt log (mechanism D) | #3 (20 random power pulls) | Off-Pi: crashsim, process kills only | Real page-cache loss and microSD behavior on a power cut |
| Watering detection (button + jump) | Button + a +10-point jump; a small top-up may not register; a forgotten press leaves only jump detection | #7 (button latency); analyzer tests on replayed curves | Analyzer built 2026-12-02: restarts the fit on a jump (test_model) or a press (test_window; test_analyzer checks the EVENT push and FIT_RESET) [SYNTH]. #7 and the jump on real data pending | How small a watering the +10-point jump rule misses, on real soil |
| Sensor interface (Pico 2 W over USB serial) | Readings arrive one line a second; a lost link is logged and retried every 10 s; the Pico reboots itself if it hangs | Soak (PICO_* lines, windows with < 10 reads); #6 (USB unplug) | Off-Pi: test_pico [fake tty]. Watchdog and I2C timeouts in the firmware since 2026-12-04, not yet flashed or tested | Whether two separate 1 s clocks keep windows with < 10 reads under 1 %; whether a floating ADC pin is flagged when the probe is unplugged |
| Actuator (optional relay + pump) | Optional, 30 s limit, no feedback on volume | n/a | Out of scope (decided 2026-12-02); not built | Nothing: the claim is the reminder only |
| Pressure (not logged) | No room in the 32 B record; the watering model doesn't use it | #8 (storage growth assumes no pressure) | Off-Pi: 276.5 KB/day without it [SYNTH] | Nothing, unless the model ever needs it; then the record format changes |
