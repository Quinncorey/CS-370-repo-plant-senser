# plant-senser

An always-on monitor for one plant pot. It reads soil moisture plus air
temperature and humidity, and tells the owner when the pot will need water,
and why, through a status LED, a home-network dashboard and `plantctl`.
Why it exists: PROBLEM.md. How it works: DESIGN.md. Results: EVALUATION.md.

## Status (2026-11-19): read this first
- Done and tested on the lab machine (synthesized and replayed data):
  plant-store (crash-safe log, mechanism D), plant-sampler (I2C, button, `-S`
  synthesized mode, `-R` replay of a recording), plant-supervisor (restarts
  plus hardware watchdog, mechanism E), plant-ui (dashboard plus LED) and
  plantctl. `make test` and `make asan` pass 26/26.
- Full pipeline under the real supervisor, with `tests/fake_analyzer` standing
  in for the analyzer, ran 1 hour clean on the lab machine (2026-11-19,
  **FAKE + SYNTH data**): see 5c.
- **Not written yet: plant-analyzer** (the forecast). Until it exists, the
  dashboard and plantctl can only show data from `tests/fake_analyzer`, which
  labels everything FAKE.
- **Nothing has run on a Raspberry Pi yet.** Steps marked
  **[Pi: not yet run]** are what should work; they haven't been checked.
- Not built yet: `make install`, `make deploy`, `make soakcheck`. Install by
  hand (step 6).

Marks: **[lab]** = checked on the CS lab machine on the date shown.
**[Pi: not yet run]** = written from the design, never checked on the board.

## 1. Parts and wiring  [Pi: not yet run]
Wire with the power off.

| Part | Connects to |
|---|---|
| Raspberry Pi 5, microSD (ext4) | |
| Gikfun EK1940 capacitive soil probe | ADS1115 input AIN0 |
| ADS1115 ADC | I2C bus 1, address 0x48 (ALERT/RDY not connected) |
| BME280 (temp + humidity), on a ~20 cm cable away from the Pi's heat | I2C bus 1, address 0x76 |
| Push button "I watered it" | GPIO27 and GND |
| Status LED | GPIO17 (pin 11) -> ~330 ohm -> LED -> GND (pin 9) |
| Relay + pump (optional, may be dropped) | GPIO22 |

Seal the electronics against water and soil.

## 2. Prepare the Pi  [Pi: not yet run]
On Raspberry Pi OS (64-bit):

    sudo raspi-config nonint do_i2c 0      # enable I2C, then reboot
    sudo apt install build-essential clang valgrind sqlite3 libsqlite3-dev \
                     i2c-tools gpiod
    i2cdetect -y 1        # must show 48 and 76
    gpioinfo              # note which gpiochip has line 17 and 27 (0 or 4)

If the chip with lines 17 and 27 isn't `/dev/gpiochip0`, add `-G /dev/gpiochipN`
to plant-sampler and `-g /dev/gpiochipN` to plant-ui everywhere below.

## 3. Build and test  [lab: 2026-11-14]
From `plantmon/`:

    make             # all daemons into build/bin/
    make test        # 26 tests, includes crashsim (200 kills) and timing tests (a few minutes)
    make asan        # same tests under AddressSanitizer + UBSan (clang)
    make memcheck    # same under valgrind (about 4 minutes)

All three must pass before a change counts as done.

## 4. Create plants.db  [lab: 2026-11-10]
plants.db holds configuration only: species, which plant sits on the probe,
and the probe calibration. The sampler won't start without a calibration row.

    STATE=/var/lib/plantmon            # or any directory, for a trial run
    sudo mkdir -p $STATE/log
    sudo sqlite3 -bail $STATE/plants.db < data/schema.sql > /dev/null
    sudo sqlite3 -bail $STATE/plants.db < data/species_seed.sql
    sudo sqlite3 -bail $STATE/plants.db "
      INSERT INTO plant(name, species_id, channel)
        VALUES ('My pot', (SELECT id FROM species WHERE name='pothos'), 0);
      INSERT INTO calibration(channel, raw_dry, raw_wet) VALUES (0, 20000, 10000);"

Species in the seed table: basil, cactus, fern, jalapeno, monstera, peace lily,
pothos, rose, snake plant, succulent.

The 20000/10000 calibration is a placeholder. On the Pi, replace it with the
probe's real readings (two-point calibration) **[Pi: not yet run]**: run
`build/bin/plant-sampler -v` (prints each reading; runs even uncalibrated),
note the raw value with the probe in dry air and then in a glass of water, and
`UPDATE calibration SET raw_dry=..., raw_wet=... WHERE channel=0;`.

## 5. Try it without a Pi (synthesized data)  [lab: 2026-11-10]
Runs the real daemons under the real supervisor on any Linux machine.
`plant-sampler -S` makes up a drying curve instead of reading sensors, and
every line it logs ends in `[SYNTH]`. `-W` tells the supervisor not to use the
hardware watchdog. The private ring/queue names keep a trial away from a real
install. Run from a short directory: socket paths must be under 108 bytes.

    B=/path/to/plantmon/build/bin; W=/path/to/plantmon/ui/web
    mkdir -p trial/log && cd trial      # with plants.db from step 4 in here
    $B/fake_analyzer fa.sock water_soon &      # stands in for the analyzer: FAKE data
    $B/plant-supervisor -W -r /trial-ring \
      -c "plant-store $B/plant-store -d log -q /trial-q -r /trial-ring" \
      -c "plant-sampler $B/plant-sampler -S -c plants.db -r /trial-ring" \
      -c "plant-ui $B/plant-ui -n -s fa.sock -l 127.0.0.1 -p 8080 -w $W"

Then open http://127.0.0.1:8080/ (from another computer: `ssh -L 8080:127.0.0.1:8080`
to the machine). `-n` makes plant-ui only pretend to drive the LED. Stop with
Ctrl-C or `kill -TERM` on the supervisor: it stops the children in reverse order
and prints `EXIT clean`. Afterwards, `rm /dev/mqueue/trial-q` (nothing removes
the queue; the supervisor removes the ring).

plantctl talks to the analyzer the same way the dashboard does. The fake serves
one client at a time, so give it its own: `$B/fake_analyzer fb.sock water_soon &`
then `$B/plantctl -s fb.sock`. Other fake states: ok, not_ready, water_now,
overwatered, env, probe, storage (add `+synth` for the SYNTH label).

## 5b. Try it with recorded data (replay)  [lab: 2026-11-14]
`plant-sampler -R` plays back a recording instead of reading sensors: one CSV
row per 10 s aggregate, `t_s,soil_pct,temp_c,rh_pct,watered` (full format in
`plantmon/sampler/replay.h`). It needs no plants.db, since the rows are already
percent of the pot's range. A bad file is refused at start with the line number.
Every record is flagged REPLAY and every line it logs ends in `[REPLAY]`.

This makes a made-up day of drying (watered at noon) and replays it, from the
same `trial` directory and with the same `B` and `W` as step 5:

    awk 'BEGIN { print "# t_s,soil_pct,temp_c,rh_pct,watered"
                 for (i = 0; i < 8640; i++)       # one day, 10 s apart, watered at noon
                     printf "%d,%.2f,21.50,45.00,%d\n", i * 10,
                            i < 4320 ? 80 - i * 0.005 : 85 - (i - 4320) * 0.005, i == 4320 }' > rec.csv
    $B/fake_analyzer fa.sock water_soon &
    $B/plant-supervisor -W -r /trial-ring \
      -c "plant-store $B/plant-store -d log -q /trial-q -r /trial-ring" \
      -c "plant-sampler $B/plant-sampler -R rec.csv -x 1000 -r /trial-ring" \
      -c "plant-ui $B/plant-ui -n -s fa.sock -l 127.0.0.1 -p 8080 -w $W"

`-x` is the speed, 1 to 1000. The real ceiling is about 640x: the store drains
the ring once a second, and the replay waits for room rather than drop records.
This day took 131 s on the lab machine:
`REPLAY_DONE rows=8640 span_s=86390 wall_ms=130640 speed=661x (asked 1000x) [REPLAY]`.
The speed reached varies by run (661-688x seen on the lab machine).
After REPLAY_DONE the sampler stays up and idle, so the supervisor doesn't restart
it and play the file again. Stop and clean up as in step 5.

Until plant-analyzer exists, the dashboard still shows the fake analyzer's FAKE
state, not the replayed numbers. The store also logs `MQ_FULL ... [REPLAY]` lines
(the analyzer isn't reading), because nothing reads its queue. Both go away with the real analyzer.

## 5c. Full-pipeline check (FAKE analyzer)  [lab: 2026-11-19]
The step 5 setup, run for an hour and watched: proves the daemons survive
together, not that the forecast works (plant-analyzer isn't written).
All data is FAKE (analyzer) and SYNTH (sampler).

    $B/fake_analyzer fa.sock water_soon+synth sleep:120000 ok+synth sleep:120000 ... &
    (start the supervisor exactly as in step 5)
    curl -sN http://127.0.0.1:8080/events > sse.log &      # one live dashboard client

The fake must push at least every 150 s, or plant-ui reports the analyzer
silent. Once a minute, note each daemon's fd count (`ls /proc/<pid>/fd | wc -l`)
and VmRSS, and fetch /status.json. Use the supervisor's pid from `$!`, since
`pgrep -x` can't match a 16-character name. After stopping, count the log with
`$B/plog_count log`.

Result, 1 h on the lab machine (HEAD a0fa0f3):
- supervisor `EXIT clean`, exit 0, 0 RESTART
- 360 aggregates in 3600 s (360 expected), 0 gaps, 0 corrupt segments
- fds flat from t=300 to 3600 (supervisor 7, store 8, sampler 5, ui 8),
  RSS growth at most 8 KB
- /status.json 60/60, 31 pushes over SSE, never ANALYZER_SILENT
- every data line [SYNTH] or [FAKE]; 59 MQ_FULL lines (expected: nothing
  reads the queue yet)
The one unlabeled record is the store's BOOT event: the store really started.

## 6. Install on the Pi by hand  [Pi: not yet run]
`make install` doesn't exist yet. From `plantmon/`, after steps 3 and 4:

    sudo install -m 0755 build/bin/plant-supervisor build/bin/plant-store \
        build/bin/plant-sampler build/bin/plant-ui build/bin/plantctl /usr/local/bin/
    sudo install -d /usr/local/share/plantmon/web
    sudo install -m 0644 ui/web/* /usr/local/share/plantmon/web/
    sudo install -m 0644 systemd/plantmon.service /etc/systemd/system/
    sudo install -m 0644 systemd/plantmon.tmpfiles.conf /etc/tmpfiles.d/plantmon.conf
    sudo systemd-tmpfiles --create /etc/tmpfiles.d/plantmon.conf
    systemctl show -p RuntimeWatchdogUSec   # must be 0: systemd must not hold /dev/watchdog
    sudo systemctl daemon-reload
    sudo systemctl enable --now plantmon
    journalctl -u plantmon -f

The service runs as root (the watchdog is root-only), starts only the
supervisor, and doesn't wait for the network: the device must work with the
cable unplugged. plant-analyzer is commented out of the unit until it exists.
A stop (`systemctl stop plantmon`) is clean and must not reset the board.

## 7. Use it  [Pi: not yet run]
- Dashboard: http://<pi address>:8080/ from a device on the same home
  network. Other addresses are refused and logged `HTTP_REJECT`.
- `plantctl`: one line of status in the terminal on the Pi.
- LED: a 50 ms blip every 10 s = fine (dark never means fine); 1 s on / 1 s
  off = water soon; solid = water now; double blip every 3 s = check the
  dashboard; fast 5 Hz blink = a sensor or storage fault, or the analyzer has
  gone quiet; three quick blips every 30 s on top = synthesized or replayed data.
- Button: press once after watering.

## Repository map
| Path | What it is | Claimed by |
|---|---|---|
| plantmon/store/ | plant-store, the crash-safe log (mechanism D); plants.db access | Quinn |
| plantmon/sampler/ | plant-sampler: I2C, button, 10 s aggregates, `-S` synthesized, `-R` replay | Quinn |
| plantmon/supervisor/, plantmon/systemd/ | plant-supervisor + watchdog (mechanism E), the unit | Quinn |
| plantmon/ui/ | plant-ui (dashboard, LED), plantctl, web page | Quinn |
| plantmon/analyzer/ | plant-analyzer: the forecast (plan only, not written) | unclaimed |
| plantmon/include/ | shared formats: plantmon_uapi.h, ring.h, proto.h; heartbeat, crc32 | mixed |
| plantmon/data/ | schema.sql, species_seed.sql | Quinn |
| plantmon/tests/ | unit, fault and timing tests, fakes | |
| DESIGN.md, EVALUATION.md, PROMPTLOG.md, PROBLEM.md, REFLECTION-quinn.md, REFLECTION-larry.md | project documents | both |

## Network boundary
The product makes no network calls except serving its own dashboard: no
cloud, no AI service, no pretrained model. Claude Code helped write the code
(PROMPTLOG.md, transcripts/); nothing in `plantmon/` calls it.
