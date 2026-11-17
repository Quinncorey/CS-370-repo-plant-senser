# plant-senser: evaluation

Drafted 2026-11-09 in Quinn's session; Larry to review.
Updated 2026-11-16 (Quinn's session): Test duration row, replay as built.

Status: nothing in this file has been measured on the Raspberry Pi yet. The board isn't
working (Larry has it), so the 48 h soak and every on-board evaluation are still to run.
What exists today is off-Pi evidence from the lab machine (damascus), using synthesized
[SYNTH] or fake [FAKE] data and the real daemon binaries. It shows the software behaves
as designed; it does not show the hardware targets are met. Each result below says which
kind it is, the command that produced it, and the date.

Labels: [SYNTH] = sampler -S synthesized readings; [FAKE] = fake_analyzer or fake_child
stand-ins; [REPLAY] = recorded data replayed; no label = real sensors on the Pi.

## Results against the targets in DESIGN.md

| # | Measurement | Target | Status | Result so far |
|---|---|---|---|---|
| 1 | Sampling rate and jitter (24 h) | Mean 1.00 Hz ± 1%; p99 interval 1 s ± 50 ms | Not yet run | Needs the real T1 timerfd on the Pi |
| 2 | Data loss, normal (7 days) | 0 sequence gaps | Off-Pi evidence only | 1 h run 2026-11-10 [SYNTH], damascus: supervisor -W + store + sampler -S + plant-ui -n, 3608 s, 0 RESTART, EXIT clean. `build/bin/plog_count <log>`: 367 records (360 aggregates = one per 10 s, 7 events), **0 sequence jumps, 0 gap records, 0 corrupt segments**. The boot marker isn't SYNTH-flagged (store-written, not sensor data); the other 366 records are. Earlier 1 h run 2026-11-07: next_seq 367, gaps not counted. 7-day run on the Pi pending |
| 3 | Data loss on power cut (20 pulls) | ≤ 60 s lost per cut; 0 unrecoverable logs | Off-Pi evidence only | crashsim in make test, 2026-11-09 [SYNTH]: 200 SIGKILLs at a random 0-3 ms, 109,799 records, 0 violations (recovery always succeeds, seq never goes backwards). Process crashes only: page-cache loss needs real power pulls |
| 4 | Process recovery (kill -9 / SIGSTOP, 10x each) | Restart within 6 s; 0 records lost (sampler, store) | Off-Pi evidence only | test_supervisor [FAKE children]: kill -9 and SIGSTOP of a child each beat again within 6 s, at real timing. Not yet run 10x per real daemon |
| 5 | Watchdog recovery (SIGSTOP supervisor, 5x) | Reset within 15-17 s; logging within 90 s | Not yet run | Needs /dev/watchdog on the Pi; checklist A in to_do.txt |
| 6 | Sensor fault detection (5 unplugs each) | Fault logged within 20 s; other sensor keeps logging | Off-Pi evidence only | test_sampler (fake I2C): SENSOR_FAULT bme280 reason=nack and ADC_TIMEOUT are logged. Time-to-fault not measured; real unplugs pending |
| 7 | Event latency (20 presses) | p95 under 2 s, GPIO timestamp_ns → dashboard | Not yet run | Needs the analyzer and the button. plant-ui adds 0 ms measured push latency (UDS push → SSE, 2026-11-05 [FAKE]) |
| 8 | Storage growth (7 days) | ≤ 350 KB/day | Off-Pi evidence only | bench_plog -K 2026-11-08 [SYNTH]: 8640 records = 276,480 B = 276.5 KB/day, +0.00% vs the 276 KB/day estimate. Real 7-day plog size pending |
| 9 | Resource use (pidstat, 24 h) | Total CPU < 5%; total memory < 50 MB | Off-Pi evidence only | 1 h run 2026-11-10 [SYNTH], damascus (x86, 24 cores), no analyzer: pidstat -u -r every 10 s (359 samples): total **0.42 % of one core** average, 0.90 % worst 10 s window (plant-ui 0.35, store 0.04, sampler 0.02, supervisor 0.01). /proc RSS total ≈ 8.8 MB, +8 KB over the hour (store only); fds flat t=305..3605 s (sup 7, store 8, sampler 5, ui 6). Not representative of a Pi 5 core; the analyzer isn't included |
| 10 | Sensor accuracy | BME280 ± 1 °C at 3 temperatures; probe repeatable ± 3% of range | Not yet run | Needs the sensors |

Forecast accuracy (predicted vs actual time to threshold) is not a numbered target in
DESIGN.md. It waits on the analyzer and the recorded drying cycle; the method is still
to be decided (to_do.txt, Analyzer).

## Limitations: closing the loop on the constraints table

Each row is one constraint from DESIGN.md's "Constraints and substitutions" table: what
we narrowed the claim to, which evaluation tests it, and what is still unproven. "Pending"
means the evaluation has not run; it is filled in after the soak.

| Constraint | What DESIGN.md claimed | Tested by | Result | Still unproven |
|---|---|---|---|---|
| Soil probe (capacitive, not volumetric) | "Percent of this pot's calibrated range" only; no comparison between pots | #10 (repeatability, 5 dips each); #6 (probe fault) | Pending | The two-point dry/wet calibration hasn't been done, so no percent reading exists yet from the real probe. Drift with soil temperature isn't measured or corrected |
| Plant thresholds (hand-built, coarse) | Reminders are "within the species' recommended band", not optimal for plant health | Not testable by a measurement; the 10-row species_seed.sql is the evidence | Table exists (10 species; ~15 were planned) | Whether the bands suit a real plant. Only a long run with a real user (The Reach, optional) would show it |
| Test duration (days per drying cycle) | One accelerated real cycle (small pot, fan) plus replay up to 1000×, every replayed result labeled | Forecast accuracy, predicted vs actual | Replay built 2026-11-14 [REPLAY]: `plant-sampler -R <csv> -x 1..1000`. The speed is set by free ring slots, so the ceiling is about 640× (688× measured on damascus at `-x 1000`). No record is dropped, and `REPLAY_DONE` logs the speed reached. `tests/test_replay.c` (in `make test`) covers the CSV parser, the refused inputs, and a 200-row pipeline run at `-x 1000`. Pending: the analyzer and the recorded real cycle | A fan-dried small pot dries faster than a houseplant pot, so forecasts may not carry over to 5-10 day cycles. Only test data has been replayed so far, never a real recording. The time stamps replayed records carry (`mono_s`) are still an open question for Larry |
| Timekeeping (no RTC) | Records carry monotonic time + boot counter; wall time comes from CLOCK_SYNCED markers; records ordered by sequence number | #3 (power cuts reboot without network time); test_store_clock [SYNTH] | Off-Pi: test_store_clock passes | A boot with no network: we haven't shown how long records stay without wall time, or how the report presents them |
| Temperature accuracy (Pi heat) | BME280 on a 20 cm cable; offset measured against a reference thermometer | #10 (± 1 °C at 3 temperatures) | Pending | Until the offset is measured, every temperature we report is uncorrected and may read 1-3 °C high |
| Power (no UPS) | Up to 60 s of loss per outage, never a corrupt log (mechanism D) | #3 (20 random power pulls) | Off-Pi: crashsim covers process kills only | Real page-cache loss and microSD behavior on a power cut |
| Watering detection (button + jump) | A small top-up may not register; a forgotten press leaves only jump detection | #7 (button latency); analyzer tests on replayed curves | Pending: the analyzer isn't written | How small a watering the +10-point jump rule misses |
| Actuator (optional relay + pump) | Time-limited to 30 s, no feedback on volume; may be dropped | Failure table rows RELAY_TIMEOUT, WATERING_NO_EFFECT | Not built | Whether the relay is kept at all; if dropped, the evaluation says so and the claim is the reminder only |
| Pressure (not logged) | No room in the 32 B record; the watering model doesn't use it | #8 (storage growth assumes no pressure) | Off-Pi: 276.5 KB/day without pressure [SYNTH] | Nothing, as long as the model doesn't need it. If it ever does, the record format changes |
