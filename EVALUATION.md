# plant-senser: evaluation

Drafted 2026-11-09 in Quinn's session; Larry to review.
Updated 2026-11-16 (Quinn's session): Test duration row, replay as built.
Updated 2026-12-02 (Quinn's session): fault-injection excerpts (#3, #4, #6).
Updated 2026-12-02 (Quinn's session): #1 jitter, idle vs loaded, off-Pi.
Updated 2026-12-04 (Larry's session): sensors on the Pico 2 W; soak checks; what the
soak records per sensor; #6, #7, #10 and limitations brought up to date.

Status: nothing in this file has been measured on the Raspberry Pi yet. Both sensors
work on the Pico 2 W since 2026-12-02 (Larry), and the Pi has read them through
`plant-sampler -U` in a bring-up run (2026-12-04: soil raw ~3200 in dry air, BME280
40 °C at 17.8 % RH, too warm). The calibration, the temperature check, the 48 h soak
and every on-board evaluation are still to run. What exists today is off-Pi evidence from the lab machine (damascus), using synthesized
[SYNTH] or fake [FAKE] data and the real daemon binaries. It shows the software behaves
as designed. It does not show the hardware targets are met. Each result below says which
kind it is, the command that produced it, and the date.

Labels: [SYNTH] = sampler -S synthesized readings; [FAKE] = fake_analyzer or fake_child
stand-ins; [REPLAY] = recorded data replayed; no label = real sensors on the Pi.

## Results against the targets in DESIGN.md

| # | Measurement | Target | Status | Result so far |
|---|---|---|---|---|
| 1 | Sampling rate and jitter (24 h) | Mean 1.00 Hz ± 1%; p99 interval 1 s ± 50 ms | Off-Pi evidence only | Run 2026-12-02 [SYNTH], damascus, store + sampler -S, 600 s idle then 600 s with all 24 cores busy (see Sampling jitter): **1.00000 Hz** both phases; interval p99 **1000 ms idle, 1001 ms loaded** (max deviation 0 / 11 ms), 0 of 599 intervals outside ± 50 ms, 0 ticks skipped. 10 min per phase, x86; the 24 h run on the Pi pending. With the Pico this measures the Pi's tick; the Pico reads on its own 1 s clock, so a reading can be up to ~1 s older than its tick |
| 2 | Data loss, normal (7 days) | 0 sequence gaps | Off-Pi evidence only | 1 h run 2026-11-10 [SYNTH], damascus: supervisor -W + store + sampler -S + plant-ui -n, 3608 s, 0 RESTART, EXIT clean. `build/bin/plog_count <log>`: 367 records (360 aggregates = one per 10 s, 7 events), **0 sequence jumps, 0 gap records, 0 corrupt segments**. The boot marker isn't SYNTH-flagged (store-written, not sensor data); the other 366 records are. Earlier 1 h run 2026-11-07: next_seq 367, gaps not counted. 7-day run on the Pi pending |
| 3 | Data loss on power cut (20 pulls) | ≤ 60 s lost per cut; 0 unrecoverable logs | Off-Pi evidence only | crashsim in make test, 2026-11-09 [SYNTH]: 200 SIGKILLs at a random 0-3 ms, 109,799 records, 0 violations (recovery always succeeds, seq never goes backwards); again 2026-12-02: 107,066 records, 0 violations (see Fault injection). Process crashes only: page-cache loss needs real power pulls |
| 4 | Process recovery (kill -9 / SIGSTOP, 10x each) | Restart within 6 s; 0 records lost (sampler, store) | Off-Pi evidence only | test_supervisor [FAKE children]: kill -9 and SIGSTOP of a child each beat again within 6 s, at real timing. Hand run 2026-12-02 [SYNTH + FAKE], real daemons, once each (see Fault injection): kill -9 → respawn in 4-8 ms; SIGSTOP → respawn in 5.02 s; 0 sequence jumps, 0 gap records. Not yet run 10x per daemon, or on the Pi |
| 5 | Watchdog recovery (SIGSTOP supervisor, 5x) | Reset within 15-17 s; logging within 90 s | Not yet run | Needs /dev/watchdog on the Pi; checklist A in to_do.txt |
| 6 | Sensor fault detection (5 unplugs each) | Fault logged within 20 s; other sensor keeps logging | Off-Pi evidence only | test_sampler (fake I2C): SENSOR_FAULT bme280 reason=nack and ADC_TIMEOUT are logged. Hand run 2026-12-02 [fake bus] (see Fault injection): BME280 fault at 4 ms, ADC at 1.0 s, I2C_BUS_STUCK at 5 s after start (I2C path). Pico path: test_pico covers the line parser, test_sampler `t=- rh=-` → SENSOR_FAULT bme280 reason=pico_missing [fake tty]. Real unplugs mid-run, and the other sensor logging on, pending. On the Pico an unplugged probe leaves the ADC pin floating and may not be flagged at all: tried first in the 1 h soak rehearsal |
| 7 | Event latency (20 presses) | p95 under 2 s, GPIO timestamp_ns → dashboard | Not yet run | Needs the button wired on the Pi. The analyzer pushes an EVENT on every press since 2026-12-02 (test_analyzer). plant-ui adds 0 ms measured push latency (UDS push → SSE, 2026-11-05 [FAKE]) |
| 8 | Storage growth (7 days) | ≤ 350 KB/day | Off-Pi evidence only | bench_plog -K 2026-11-08 [SYNTH]: 8640 records = 276,480 B = 276.5 KB/day, +0.00% vs the 276 KB/day estimate. Real 7-day plog size pending |
| 9 | Resource use (pidstat, 24 h) | Total CPU < 5%; total memory < 50 MB | Off-Pi evidence only | 1 h run 2026-11-10 [SYNTH], damascus (x86, 24 cores), no analyzer: pidstat -u -r every 10 s (359 samples): total **0.42 % of one core** average, 0.90 % worst 10 s window (plant-ui 0.35, store 0.04, sampler 0.02, supervisor 0.01). /proc RSS total ≈ 8.8 MB, +8 KB over the hour (store only); fds flat t=305..3605 s (sup 7, store 8, sampler 5, ui 6). Not representative of a Pi 5 core; the analyzer isn't included |
| 10 | Sensor accuracy | BME280 ± 1 °C at 3 temperatures; probe repeatable ± 3% of range | Not yet run | Bring-up 2026-12-04 read 40 °C at 17.8 % RH: the BME280 is being warmed by something near it. Method: README steps 4a (probe, 60 s dry and wet averages from the Pico's raw lines) and 4b (thermometer beside the BME280, after moving it away from the boards) |

Forecast accuracy (predicted vs actual time to threshold) is not a numbered target in
DESIGN.md. The analyzer exists (2026-12-02) and logs one MODEL line a minute (soil,
rate, time to threshold), which the soak records in `journal.log`. It still needs a
real drying cycle; the scoring method is still to be decided (to_do.txt, Analyzer).
Fallback: replay error (a 26 h made-up curve replayed 2026-12-02 gave forecasts within
1 % of the truth [REPLAY]).

## Sampling jitter, idle vs loaded (off-Pi) [SYNTH]

Run on damascus (x86, 24 cores), 2026-12-02, `plantmon/eval/2026-12-02-jitter/run1.sh`.
plant-store and `plant-sampler -S -v` run together, ring on and the store draining it,
for 600 s idle, then 600 s with one `yes > /dev/null` per core (24 hogs; load average
24.85 at the end). Each 1 Hz tick comes from the sampler's T1 timerfd (CLOCK_MONOTONIC,
absolute, 1 s period, the same code path as on the Pi). The sampler takes its own
CLOCK_MONOTONIC timestamp as soon as it wakes and prints `t=<s.ms> tick=N`. Readings are
synthesized, so this measures the timing only. `stats1.py` computes the intervals from
the printed timestamps:

| Phase | Ticks | Rate | Interval min / p50 / p99 / max | \|dev\| p99 / max | Outside ± 50 ms | Skipped |
|---|---|---|---|---|---|---|
| Idle | 600 | 1.00000 Hz (+0.000%) | 1000 / 1000 / 1000 / 1000 ms | 0 / 0 ms | 0 | 0 |
| Loaded (24 hogs) | 600 | 1.00000 Hz (+0.000%) | 989 / 1000 / 1001 / 1011 ms | 2 / 11 ms | 0 | 0 |

    ticks-loaded.txt: ticks=600 span_s=599.000 rate_hz=1.00000 (+0.000%) interval_ms
    min=989 p50=1000 p99=1001 max=1011 |dev| p99=2 max=11 outside_50ms=0
    tick_numbers_skipped=0

Both phases meet the target (mean 1.00 Hz ± 1 %, p99 within 1 s ± 50 ms). Under load
a late wakeup is followed by a short interval (1011 ms, then 989 ms). The timer is
absolute, so a late tick doesn't push the next one back, and the mean rate stays exact.
Both daemons exited 0, and the store logged only the expected MQ_FULL lines (no analyzer
reads the queue).

Limits: timestamps are printed to the millisecond, so idle jitter under 1 ms reads as
0. Each phase ran 10 min, not 24 h. The load is CPU only (no I/O, memory, or
interrupt pressure). An x86 lab machine with 24 cores is not a Pi 5 with 4. Synthesized
readings skip the I2C transfers, which add bus time to each real tick. The 24 h run with
real sensors, idle and with `stress-ng` on all 4 cores, is still to do on the Pi.

## Fault injection: log excerpts (off-Pi)

Hand runs on damascus, 2026-12-02, of the real binaries. Timestamps are wall clock (ms),
added as each stderr line was read; `###` lines are the injector. Full raw logs and the
run script: `plantmon/eval/2026-12-02-fault/`.

### #4 Process recovery [SYNTH + FAKE]
plant-supervisor -W with plant-store, plant-sampler -S and plant-ui -n (fake analyzer).
Each child killed once with SIGKILL, then the sampler and the store each stopped with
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

| Fault | Injected → new child spawned | Target |
|---|---|---|
| kill -9 plant-store | 8 ms | ≤ 6 s |
| kill -9 plant-sampler | 6 ms | ≤ 6 s |
| kill -9 plant-ui | 4 ms | ≤ 6 s |
| SIGSTOP plant-sampler | 5.015 s (5 s of silence, SIGKILL, then a 1 s backoff) | ≤ 6 s |
| SIGSTOP plant-store | 5.019 s | ≤ 6 s |

`plog_count` afterwards (`eval4-plog_count.txt`): 12 records, **0 sequence jumps, 0 gap
records, 0 corrupt segments**. Each store restart picked up at the next sequence number.
A killed or stopped sampler loses the readings of its unfinished 10 s window, which were
never a record. A stopped store loses nothing, because the ring holds the sampler's
records until the new store drains them. One run of each fault, not the 10x the target
asks for, and on x86, not the Pi.

Seen: after its restart, plant-ui showed NOT_READY (BLIP_2S) for 35 s until the fake
analyzer's next push, while its first start got a SNAPSHOT right away. That comes from
the fake serving one client between sleeps. It hasn't been checked against the real analyzer.

### #6 Sensor fault detection [fake bus]
plant-sampler on `-I /dev/null`: the bus opens, but every I2C transfer fails. No readings
are produced, so there is no data to label (`eval6-fakebus.log`).

    16:02:50.873 ### start
    16:02:50.877 plant-sampler: SENSOR_FAULT bme280 reason=nack err=Inappropriate ioctl for device
    16:02:51.878 plant-sampler: ADC_TIMEOUT count=1 err=Inappropriate ioctl for device
    16:02:55.877 plant-sampler: I2C_BUS_STUCK
    16:03:00.877 plant-sampler: I2C_RECOVERY failed

BME280 fault logged 4 ms after start, the soil ADC on the first tick (1.0 s), and the bus
declared stuck at 5 s and retried every 10 s, against a 20 s target. Not shown: a real
unplug mid-run, and "the other sensor keeps logging" (both fail here).

### #3 Power cut (process-crash stand-in) [SYNTH]
`crashsim 200` (`eval3-crashsim.log`):

    crashsim (SYNTH): 200 kills, 107066 records, 0 torn tails truncated, 0 violations

test_store_fault (in make test) covers the storage fault paths. An injected ENOSPC
rotates the oldest segment out (LOG_ROTATE, nothing lost). EIO holds records and drains
them in order. A full hold writes one SYNTH GAP record. An fdatasync EIO logs
STORAGE_FAULT and exits 2. Real power pulls on the microSD are still to run on the Pi.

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
the verdict reads FAIL as designed.

## Limitations: closing the loop on the constraints table

Each row is one constraint from DESIGN.md's "Constraints and substitutions" table: what
we narrowed the claim to, which evaluation tests it, and what is still unproven. "Pending"
means the evaluation has not run; it is filled in after the soak.

| Constraint | What DESIGN.md claimed | Tested by | Result | Still unproven |
|---|---|---|---|---|
| Soil probe (capacitive, not volumetric) | "Percent of this pot's calibrated range" only; no comparison between pots | #10 (repeatability, 5 dips each); #6 (probe fault) | Pending | The two-point dry/wet calibration hasn't been done on the Pico's 0-4095 scale, so no percent reading exists yet from the real probe (dry air reads ~3200). The log keeps only the calibrated percent, not the raw count, so a wrong calibration can't be corrected afterwards. Drift with soil temperature isn't measured or corrected |
| Plant thresholds (hand-built, coarse) | Reminders are "within the species' recommended band", not optimal for plant health | Not testable by a measurement; the 10-row species_seed.sql is the evidence | Table exists (10 species; ~15 were planned) | Whether the bands suit a real plant. Only a long run with a real user (The Reach, optional) would show it |
| Test duration (days per drying cycle) | One accelerated real cycle (small pot, fan) plus replay up to 1000×, every replayed result labeled | Forecast accuracy, predicted vs actual | Replay built 2026-11-14 [REPLAY]: `plant-sampler -R <csv> -x 1..1000`. The speed is set by free ring slots, so the ceiling is about 640× (688× measured on damascus at `-x 1000`). No record is dropped, and `REPLAY_DONE` logs the speed reached. `tests/test_replay.c` (in `make test`) covers the CSV parser, the refused inputs, and a 200-row pipeline run at `-x 1000`. The analyzer is built (2026-12-02); a 26 h made-up curve replayed at ~650× gave forecasts within 1 % of the truth [REPLAY]. Pending: the recorded real cycle | A fan-dried small pot dries faster than a houseplant pot, so forecasts may not carry over to 5-10 day cycles. Only test data has been replayed so far, never a real recording. Replayed records keep their recording time (`mono_s`); the analyzer only compares `mono_s` between records (Larry, 2026-12-02) |
| Timekeeping (no RTC) | Records carry monotonic time + boot counter; wall time comes from CLOCK_SYNCED markers; records ordered by sequence number | #3 (power cuts reboot without network time); test_store_clock [SYNTH] | Off-Pi: test_store_clock passes | A boot with no network: we haven't shown how long records stay without wall time, or how the report presents them |
| Temperature accuracy (heat from the boards) | BME280 on a 20 cm cable; offset measured against a reference thermometer | #10 (± 1 °C at 3 temperatures) | Pending. Bring-up 2026-12-04 read 40 °C at 17.8 % RH, well above the room | Until it is moved and checked against a thermometer (README 4b), every temperature we report is uncorrected; the soak's -10..60 °C check would not catch 40 °C |
| Power (no UPS) | Up to 60 s of loss per outage, never a corrupt log (mechanism D) | #3 (20 random power pulls) | Off-Pi: crashsim covers process kills only | Real page-cache loss and microSD behavior on a power cut |
| Watering detection (button + jump) | A small top-up may not register; a forgotten press leaves only jump detection | #7 (button latency); analyzer tests on replayed curves | Analyzer built 2026-12-02: test_model checks the fit restarts after a watering, test_analyzer the button's EVENT push and FIT_RESET [SYNTH]. #7 and the +10-point jump on real data pending | How small a watering the +10-point jump rule misses |
| Sensor interface (Pico 2 W over USB serial) | Readings arrive one line a second; a lost link is logged and retried every 10 s; the Pico reboots itself if it hangs | Soak (PICO_* lines, windows with < 10 reads); #6 (USB unplug) | Off-Pi: test_pico [fake tty]. Watchdog and I2C timeouts in the firmware since 2026-12-04, not yet flashed or tested | Whether two separate 1 s clocks keep windows with < 10 reads under 1 %; whether a floating ADC pin is flagged when the probe is unplugged |
| Actuator (optional relay + pump) | Time-limited to 30 s, no feedback on volume; may be dropped | Failure table rows RELAY_TIMEOUT, WATERING_NO_EFFECT | Not built | Whether the relay is kept at all; if dropped, the evaluation says so and the claim is the reminder only |
| Pressure (not logged) | No room in the 32 B record; the watering model doesn't use it | #8 (storage growth assumes no pressure) | Off-Pi: 276.5 KB/day without pressure [SYNTH] | Nothing, as long as the model doesn't need it. If it ever does, the record format changes |
