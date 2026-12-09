# plant-senser

An always-on monitor for one plant pot. It reads soil moisture plus air
temperature and humidity, and tells the owner when the pot will need water,
and why, through a status LED, a home-network dashboard and `plantctl`.
Why it exists: PROBLEM.md. How it works: DESIGN.md. Results: EVALUATION.md.

## Status (2026-12-08): read this first
- Done and tested on the lab machine (synthesized and replayed data):
  plant-store (crash-safe log, mechanism D), plant-sampler (I2C, the Pico over USB
  serial `-U`, button, `-S` synthesized mode, `-R` replay of a recording),
  plant-analyzer (the forecast, since 2026-12-02), plant-supervisor (restarts plus
  hardware watchdog, mechanism E), plant-ui (dashboard plus LED) and plantctl.
  `make test` and `make asan` pass 30/30 (2026-12-04).
- **The sensors are wired to a Raspberry Pi Pico 2 W, not to the Pi's I2C bus**
  (decided 2026-12-02, "option B"). The Pico reads them once a second and sends one
  line over USB; `plant-sampler -U` reads it. Firmware and its README: `plantmon/pico/`.
- On the Pi 5 so far (Larry, 2026-12-02..04): it boots and runs our code, the
  sampler logged `gpiochip0, button=ok`, and `plant-sampler -U ... -v` printed real
  Pico readings (soil raw ~3200 in dry air, BME280 40 °C at 17.8 % RH: too warm, see
  step 4b).
- **48 h soak on the Pi: VERDICT PASS** (2026-12-06 11:17 to 2026-12-08 11:17; Larry).
  The installed `plantmon.service` with the current Pico firmware and the probe
  calibrated on the Pico's scale (step 4a), after a 1 h rehearsal: 17,280 of 17,280
  readings, 0 sequence gaps, 0 restarts, 0.13 % CPU and 8.7 MB in total. Raw logs and
  the numbers: `plantmon/eval/2026-12-06-soak48h/`, EVALUATION.md. Still to do: check
  the temperature against a thermometer (step 4b; the soak read a plausible 22-27 °C).
- Steps marked **[Pi: not yet run]** are what should work; they haven't been checked.
- Not built yet: `make install`, `make deploy`. Install with `sudo scripts/install.sh`
  (step 6).
- Soak recording: `make soakcheck` (1 h) and `make soak` (48 h) exist since
  2026-12-04 (step 8); run on the Pi 2026-12-06 (above).

Marks: **[lab]** = checked on the CS lab machine on the date shown.
**[Pi: not yet run]** = written from the design, never checked on the board.

## 0. From a blank Pi to a running monitor: the order  [Pi: not yet run end to end]
Put Raspberry Pi OS (64-bit) on the microSD with Raspberry Pi Imager, boot the Pi and
log in (screen and keyboard, or SSH). Then follow the steps below in this order, which
is not quite their numbering:

1. Wire the parts with the power off (step 1).
2. Prepare the Pi and get the code (step 2).
3. Build and test (step 3).
4. Build and flash the Pico firmware (`plantmon/pico/README.md`, steps 1 and 2).
5. Install, but don't start it yet (step 6, first command only).
6. Add your plant (step 4: only the `INSERT` lines; the install already made
   plants.db), calibrate the probe (4a) and check the temperature (4b).
7. Start it and turn on start-at-boot: `sudo systemctl enable --now plantmon`
   (step 6). From then on it starts by itself whenever the Pi boots.
8. Use it (step 7).

## 1. Parts and wiring  [Pi: sensors wired to the Pico 2026-12-02; button/LED not yet]
Wire with the power off. The sensors go to the Pico 2 W (`plantmon/pico/README.md`);
the button and LED stay on the Pi.

| Part | Connects to |
|---|---|
| Raspberry Pi 5, microSD (ext4) | |
| Raspberry Pi Pico 2 W, firmware `plantmon/pico/plant-pico.c` | a USB port on the Pi (shows up as /dev/ttyACM0) |
| Gikfun EK1940 capacitive soil probe | Pico ADC0 (GP26) |
| BME280 (temp + humidity), on a ~20 cm cable away from the boards' heat | Pico I2C0: SDA GP4, SCL GP5, address 0x76 |
| Push button "I watered it" | Pi GPIO27 and GND |
| Status LED | Pi GPIO17 (pin 11) -> ~330 ohm -> LED -> GND (pin 9) |
| Relay + pump | not built: out of scope (decided 2026-12-02); GPIO22 left free |

The ADS1115 is not used in this build. The sampler's I2C path (`-I`, without `-U`)
still works for a probe and BME280 wired straight to the Pi's bus.
Seal the electronics against water and soil.

## 2. Prepare the Pi  [Pi: not yet run]
On Raspberry Pi OS (64-bit):

    sudo apt install git build-essential clang valgrind sqlite3 libsqlite3-dev \
                     i2c-tools gpiod
    git clone https://github.com/Quinncorey/CS-370-repo-plant-senser.git
    cd CS-370-repo-plant-senser/plantmon     # every command below runs from here
    gpioinfo              # note which gpiochip has line 17 and 27 (0 or 4)
    ls -l /dev/serial/by-id/   # the Pico's stable device name (use it in place of ttyACM0)

Clone into a path without spaces: the supervisor splits its `-c` commands on spaces.
`sudo raspi-config nonint do_i2c 0` (enable I2C) is only needed for the old I2C
wiring (`-I`, sensors on the Pi's bus); this build doesn't use it.

The Pico firmware needs the Pico SDK, once per Pi **[Pi: not yet run]** (Larry's Pi
already has it; `echo $PICO_SDK_PATH` shows where):

    sudo apt install cmake gcc-arm-none-eabi libnewlib-arm-none-eabi libusb-1.0-0-dev pkg-config
    git clone https://github.com/raspberrypi/pico-sdk.git ~/pico/pico-sdk
    git -C ~/pico/pico-sdk submodule update --init
    echo 'export PICO_SDK_PATH=~/pico/pico-sdk' >> ~/.bashrc && . ~/.bashrc

Then build and flash it: `plantmon/pico/README.md` steps 1 and 2.

`i2cdetect -y 1` shows nothing on this build: the sensors are on the Pico, not on
the Pi's bus. Larry's Pi 5 has lines 17 and 27 on gpiochip0 (54 lines).

If the chip with lines 17 and 27 isn't `/dev/gpiochip0`, add `-G /dev/gpiochipN`
to plant-sampler and `-g /dev/gpiochipN` to plant-ui everywhere below.

## 3. Build and test  [lab: 2026-12-07, test + asan 30/30]
From `plantmon/`:

    make             # all daemons into build/bin/
    make test        # 30 tests, includes crashsim (200 kills) and timing tests (a few minutes)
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
      INSERT INTO calibration(channel, raw_dry, raw_wet) VALUES (0, 3300, 1500);"

Species in the seed table: basil, cactus, fern, jalapeno, monstera, peace lily,
pothos, rose, snake plant, succulent.

The 3300/1500 calibration is a placeholder. The sensors are on the Pico 2 W, so
raw soil is the **Pico's 12-bit count (0..4095)**, not the ADS1115's: a calibration
on the old ADS1115 scale (e.g. 20000/10000) marks every reading invalid and fails
the soak. On the Pi, replace it with the probe's real readings (two-point
calibration) **[Pi: not yet run]**: stop plantmon if it is running (one reader per
tty), then run `build/bin/plant-sampler -U /dev/serial/by-id/<the Pico> -v` (prints
`soil_raw=` each second; runs even uncalibrated), note the raw value with the probe
in dry air and then in a glass of water, and
`UPDATE calibration SET raw_dry=..., raw_wet=... WHERE channel=0;`.
Capacitive probes read higher when dry, so raw_dry > raw_wet.
On the Pi, `scripts/install.sh` creates plants.db with the species only: add the
plant row above, then the calibration as in 4a.

### 4a. Calibrate the probe on the Pico's scale  [Pi: run before the 2026-12-06 soak]
Stop plantmon first: only one program can hold the Pico's port. Read the Pico's raw
lines straight from the tty and average 60 s at each end. Hold the probe by its top
edge and keep hands still (a capacitive probe also senses fingers).

    sudo systemctl stop plantmon
    PICO=/dev/ttyACM0                      # or the /dev/serial/by-id/... name
    stty -F $PICO raw -echo
    timeout 10 cat $PICO                   # PM1 seq=.. soil=3207 t=2241 rh=4105
    # probe in dry air:
    timeout 60 cat $PICO | tee dry.txt | grep -o 'soil=[0-9]*' | awk -F= '{s+=$2;n++} END{printf "dry mean=%d n=%d\n", s/n, n}'
    # probe in a glass of water up to the line, never past it:
    timeout 60 cat $PICO | tee wet.txt | grep -o 'soil=[0-9]*' | awk -F= '{s+=$2;n++} END{printf "wet mean=%d n=%d\n", s/n, n}'
    sudo sqlite3 /var/lib/plantmon/plants.db "INSERT OR REPLACE INTO calibration(channel, raw_dry, raw_wet)
      VALUES (0, <dry mean>, <wet mean>);"
    sudo systemctl start plantmon          # then: plantctl; no SENSOR_FAULT soil in the journal

Check before saving: n is about 60 each, dry > wet, and they are several hundred
counts apart (a tiny gap means the probe isn't on GP26). Keep dry.txt and wet.txt:
they are evidence for eval #10.

The log stores soil only as a percent of this dry..wet range (cut off at 0 and
100 %), never the raw count, so a wrong calibration can't be undone afterwards.
Calibrate before the soak, not during it.

### 4b. Check the temperature  [Pi: not yet run]
The 2026-12-04 bring-up read 40 °C at 17.8 % RH: the BME280 was being warmed by
something near it (warmed air also reads drier). The soak's range check (-10..60 °C)
would still pass, so this has to be fixed by hand. With plantmon stopped:

1. Put a room thermometer right next to the BME280.
2. Move the BME280 on its cable at least 10-20 cm from the Pi 5 (and its fan's
   exhaust), the Pico, the power supply, lamps and sun; beside or below the boards,
   not above them; in open air, not in a closed box.
3. Wait 15 minutes, then compare:

        timeout 30 cat $PICO | grep -oE 't=-?[0-9]+' | awk -F= '{s+=$2;n++} END{printf "BME280 mean %.2f C\n", s/n/100}'

Target: within ±1 °C of the thermometer (eval #10). There is no offset setting
today; if a steady offset remains after moving it, measure it at 2-3 room
temperatures before adding one (in the Pico firmware), and note that a fixed
temperature offset also leaves the humidity wrong.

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

This example uses the fake analyzer, so the dashboard shows its FAKE state, not
the replayed numbers, and the store logs `MQ_FULL ... [REPLAY]` lines because
nothing reads its queue. To forecast from the replay, run `plant-analyzer` in the
fake's place (`plant-analyzer [-d logdir] [-q mqname] [-s socket] [-c plants.db]`)
**[not yet run from this README]**.

## 5c. Full-pipeline check (FAKE analyzer)  [lab: 2026-11-19]
The step 5 setup, run for an hour and watched: proves the daemons survive
together, not that the forecast works (run before plant-analyzer existed; the
2026-12-04 rerun with the real analyzer is EVALUATION.md #2).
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
- every data line [SYNTH] or [FAKE]; 59 MQ_FULL lines (expected: the fake
  analyzer doesn't read the queue)
The one unlabeled record is the store's BOOT event: the store really started.

## 6. Install on the Pi  [Pi: 2026-12-06, scripts/install.sh from git db913fa]
`make install` doesn't exist yet. From `plantmon/`, after step 3. On a first install,
run only `install.sh` first, then add your plant and calibrate (steps 4 and 4a) before
`enable --now`: the sampler won't start without a calibration row, and the supervisor
would keep restarting it.

    sudo scripts/install.sh                 # rerun after every rebuild
    sudo systemctl enable --now plantmon    # or restart, if it was already running
    journalctl -u plantmon -f

`install.sh` copies all six programs (plant-supervisor, plant-store,
plant-sampler, plant-analyzer, plant-ui, plantctl) to `/usr/local/bin`, the web page to
`/usr/local/share/plantmon/web`, `plantmon.service` and its tmpfiles entry, creates
plants.db if it is missing (never overwrites it), installs the soak recorder, and
records the installed git commit in `/usr/local/share/plantmon/build-info` (the soak's
`meta.txt` quotes it). It never starts or enables plantmon. It warns if systemd holds
`/dev/watchdog` (RuntimeWatchdogUSec must be 0), if the unit has no sampler `-U`
(it wouldn't read the Pico) or doesn't start plant-analyzer. A hand-edited
`/etc/systemd/system/plantmon.service` that differs from the repo's is kept as
`plantmon.service.bak`: put the change into `systemd/plantmon.service` instead.

The service runs as root (the watchdog is root-only), starts only the
supervisor, and doesn't wait for the network: the device must work with the
cable unplugged. A stop (`systemctl stop plantmon`) is clean and must not reset the board.

## 7. Use it  [Pi: not yet run]
- Dashboard: http://<pi address>:8080/ from a device on the same home
  network (`hostname -I` on the Pi shows its address). Other addresses are refused
  and logged `HTTP_REJECT`. The page updates live and shows the plant and species,
  the state and why (e.g. water soon), the forecast (time until it needs water),
  the latest soil %, drying rate, temperature and humidity, any sensor or storage
  fault, and how old the data is.
- `plantctl`: one line of status in the terminal on the Pi.
- LED: a 50 ms blip every 10 s = fine (dark never means fine); 1 s on / 1 s
  off = water soon; solid = water now; double blip every 3 s = check the
  dashboard; fast 5 Hz blink = a sensor or storage fault, or the analyzer has
  gone quiet; three quick blips every 30 s on top = synthesized or replayed data.
- Button: press once after watering.
- Switch the plant on the probe [lab: 2026-12-09, test_plantctl + test_plantdb]:

      sudo plantctl plants                  # every plant (* = on the probe) and the species names
      sudo plantctl use Basil               # an existing plant, by name
      sudo plantctl use "Kitchen fern" fern # a new plant (species required), or a new species

  The new plant takes over the probe's channel (and its calibration); the old one
  stays in the list without a channel. plantctl then reloads the analyzer and prints
  the new status. Press the button after moving the probe, so the forecast doesn't
  fit across two pots. `-n` changes plants.db only. The same by hand:

      sudo sqlite3 /var/lib/plantmon/plants.db "UPDATE plant SET name='Kitchen fern',
        species_id=(SELECT id FROM species WHERE name='fern') WHERE channel=0;"
      sudo pkill -HUP -x plant-analyzer     # reloads plants.db; journal: PROFILE_RELOADED

  The SQL is checked against data/schema.sql [lab: 2026-12-07]; the reload on SIGHUP
  is covered by test_analyzer. A new probe needs a new calibration (4a).
- Logs: `journalctl -u plantmon -f` (every daemon's lines, with their fault words).

## 8. 48 h soak  [lab dry run: 2026-12-04, SYNTH; Pi: 2026-12-06..08, PASS]
`soak/soak.sh` (installed as `plantmon-soak`) watches the installed `plantmon.service`
and writes everything to one run directory, `/var/lib/plantmon/soak-<date>-<time>/`.
It never starts or stops the daemons. It runs as its own unit,
`plantmon-soak.service`: systemd restarts it if it dies, and after a reboot it resumes
the same run. A shutdown only pauses the run; only `stop` or the end of the 48 h
finishes it. Every hour it copies the run and the live plog to a backup place.
`start` runs a preflight checklist first and refuses to start on NO-GO; while
recording it raises alerts; at the end the verdict also checks the data itself.

**Before the soak** (steps 1-7 done: current firmware flashed on the Pico, plants.db
has your plant and its Pico-scale calibration (4a), the temperature checked (4b);
`plantmon.service` already runs the sampler with `-U` and the analyzer):

    sudo apt install sysstat rsync                 # pidstat; rsync for backups
    sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target
    cd plantmon && make && make test               # must be green
    sudo scripts/install.sh                        # daemons, units, plantmon-soak, plog_count, plog_dump
    sudo plantmon-soak preflight -b /mnt/soakusb   # every check below; must end "GO"

Backup stick (FAT or ext4), mounted at the same place after every boot:

    lsblk -f                                       # find it, e.g. sda1, and its UUID
    sudo mkdir -p /mnt/soakusb
    echo 'UUID=<uuid> /mnt/soakusb auto defaults,nofail 0 0' | sudo tee -a /etc/fstab
    sudo systemctl daemon-reload && sudo mount /mnt/soakusb && df -h /mnt/soakusb

The preflight checks: root, tools, `plantmon-soak.service`, a persistent journal,
plantmon up for 5 min with no fault lines in the last 10 min, the sampler's `-U`
device present, the analyzer running, a record in the last 30 s and the newest
reading valid and real (not SYNTH), clock synced, sleep masked, the backup on
another disk with room and in `/etc/fstab`, free space, under-voltage, throttling,
CPU temperature. Each FAIL or WARN line prints its fix. `start -f` starts anyway.

**Rehearsal, then the soak:**

    sudo plantmon-soak start -d 1h -b /mnt/soakusb # 1 h rehearsal, same path as the real run
    sudo plantmon-soak status                      # after the hour: must say "VERDICT PASS"
    sudo plantmon-soak start -b /mnt/soakusb       # the 48 h run; returns right away
    sudo plantmon-soak status                      # any time: elapsed, last health row, last backup
    sudo plantmon-soak note "probe moved"          # optional: timestamp anything done by hand
    sudo plantmon-soak stop                        # only to end early

**Alerts while it runs**, checked every minute: no new record for 60 s,
`plantmon` not active, a failed backup (including a stick that isn't mounted), less
than 500 MB free, CPU at 80 °C or more, throttling, new daemon fault lines
(RESTART, SENSOR_FAULT, PICO_LOST, PICO_RESTART, STORAGE_FAULT, GIVE_UP, ...: the full
list is DAEMON_FATAL and DAEMON_FAULTS in soak/soak.sh), new kernel storage errors,
under-voltage, disconnects of the Pico's USB port (found at start; any USB disconnect
if it can't be found) or overheating. Each one goes to `faults.log`
(`### ALERT ...`, then `### ALERT-CLEARED ...`), to syslog, and to every logged-in
terminal (`wall`). `plantmon-soak status` lists the active ones.

**After** (the run ends by itself at the time `start` printed):

    sudo plantmon-soak status                      # "finished" + the verdict
    ls -l /var/lib/plantmon/soak-*.tar.gz /mnt/soakusb/
    scp pi@<pi address>:/var/lib/plantmon/soak-*.tar.gz .   # from the laptop: third copy

`make soakcheck` / `make soak` run the same thing from the build tree
(`make soak SOAK_ARGS="-b /mnt/soakusb"`). After changing `soak/soak.sh`, rerun
`scripts/install.sh`: the unit runs the installed copy.

Every line the recorder writes ends in the time since the soak started, e.g.
`... plant-store: CLOCK_SYNCED offset=... boot=3 (26h 3m)`; `health.csv` and
`readings.csv` carry it as two last columns, `elapsed_s` and `since_start`. (For
readings it comes from the record's own wall time; empty if the clock never synced.)

What lands in the run directory, and which evaluation it serves:

| File | Written | Contents | For |
|---|---|---|---|
| `journal.log` | live | every daemon line with wall time (journalctl `short-iso-precise`) | faults, restarts, CLOCK_SYNCED |
| `journal-full.log` | at the end | the unit's journal for the whole window, across reboots | same, gap-free after a power pull |
| `pidstat.log` | every 10 s | CPU % and RSS of each `plant-*` process | #9 |
| `health.csv` | every 60 s | plog bytes, free disk, CPU temp, throttling, load, restarts | #8, Pi heat |
| `faults.log` | by hand / alerts | `note` lines, ALERT lines, recorder pauses/resumes | #3, #5, #6 timing |
| `alerts.active` | every 60 s | the alerts that are on right now | `status` |
| `preflight.txt` | at the start | the GO/NO-GO checklist as it was | proof of setup |
| `kernel.log` | live | kernel messages: under-voltage, SD errors, USB (Pico) disconnects, heat | hardware health |
| `kernel-full.log` | at the end | the same for the whole window, across reboots | same |
| `backup.log` | every hour | OK/FAIL per backup | the backup itself |
| `plog/` | at the end | copy of the raw CRC-checked log | the raw data |
| `readings.csv` | at the end | `plog_dump`: one row per record since the soak began, with wall time = `mono_s` + the boot's CLOCK_SYNCED offset; SYNTH/REPLAY flags kept | #2, the 48 h proof, forecast accuracy |
| `plog_count.txt`, `plog_dump.txt`, `verdict.txt` | at the end | gap census and the PASS/FAIL/WARN checks | #2 |

The verdict FAILs on: a seq jump or gap, a RESTART line, < 99 % of the expected
readings, more than 1 % of readings with an invalid soil probe, an invalid BME280,
fewer than 10 reads in the window, or temperature/humidity out of range
(-10..60 °C, 0..100 %), any SYNTH/REPLAY reading, GIVE_UP / STORE_FAULT / STORAGE_FAULT /
STORAGE_HOLD_FULL / LOG_CORRUPT_SEGMENT, or a kernel storage/memory error. It WARNs (no FAIL) on a value
unchanged for 2 h (stuck sensor?), sensor fault lines, under-voltage, Pico USB
disconnects and overheating: expected after a deliberate unplug, but read them.
Disconnects of other USB devices (a keyboard receiver, in the 2026-12-06 soak) are a
NOTE only.

At the end the directory is packed into `<run dir>.tar.gz` and copied to the backup
place: the raw logs to submit. The verdict fails on any RESTART line: a `kill -9`, a
SIGSTOP or a power pull during a soak reads FAIL by design, so run those as their own
evals (#3-#5), not in the soak. A sensor unplug doesn't restart anything; while a
sensor is out its readings are invalid, and those may be at most 1 % of the run (about
28 min in 48 h).

## Repository map
| Path | What it is | Claimed by |
|---|---|---|
| plantmon/store/ | plant-store, the crash-safe log (mechanism D); plants.db access | Quinn |
| plantmon/sampler/ | plant-sampler: I2C or the Pico (`-U`), button, 10 s aggregates, `-S` synthesized, `-R` replay | Quinn |
| plantmon/pico/ | plant-pico: Pico 2 W firmware (sensors -> one USB serial line a second), build/flash README | Larry |
| plantmon/supervisor/, plantmon/systemd/ | plant-supervisor + watchdog (mechanism E), the unit | Quinn |
| plantmon/ui/ | plant-ui (dashboard, LED), plantctl, web page | Quinn |
| plantmon/analyzer/ | plant-analyzer: the forecast (drying model, states, status push) | Larry |
| plantmon/soak/ | soak recorder (soak.sh, plantmon-soak.service), plog_dump | Larry |
| plantmon/config/, Makefile, scripts/ | plumbing: build, install | Larry |
| plantmon/include/ | shared formats: plantmon_uapi.h, ring.h, proto.h; heartbeat, crc32 | mixed |
| plantmon/data/ | schema.sql, species_seed.sql | Quinn |
| plantmon/tests/, plantmon/eval/ | unit, fault and timing tests, fakes; evaluation runs | Quinn |
| DESIGN.md, EVALUATION.md, PROMPTLOG.md, PROBLEM.md, REFLECTION-quinn.md, REFLECTION-larry.md | project documents | both |

## Network boundary
The product makes no network calls except serving its own dashboard: no
cloud, no AI service, no pretrained model. Claude Code helped write the code
(PROMPTLOG.md, transcripts/); nothing in `plantmon/` calls it.
