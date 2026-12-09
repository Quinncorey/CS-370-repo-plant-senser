# plant-pico: Pico 2 W sensor front end

The BME280 and the soil probe are wired to a Raspberry Pi Pico 2 W, not to the
Pi 5's I2C bus. The Pico reads them once a second and prints one line on its USB
serial port. On the Pi, `plant-sampler -U /dev/ttyACM0` reads those lines in place
of I2C. Everything after the sampler (ring, store, analyzer, UI) is unchanged.

    BME280 --I2C0 (GP4 SDA, GP5 SCL)--+
                                      +-- Pico 2 W --USB--> /dev/ttyACM0 --> plant-sampler -U
    soil probe --ADC0 (GP26)----------+                     (button GPIO27 + LED GPIO17 stay on the Pi)
    OLED <--I2C1 (GP6 SDA, GP7 SCL)---+ <--USB, D1 lines--- plant-ui -o /dev/ttyACM0 (section 5)

Line format (the contract is `sampler/pico.h`), integers only:

    PM1 seq=812 soil=3207 t=2241 rh=4105     soil: 12-bit raw, t: 0.01 C, rh: 0.01 %
    PM1 seq=813 soil=3205 t=- rh=-           BME280 missing; soil still counts
    # FOUND chip at 0x76 ID=0x60 (BME280 OK) comments start with '#'; skipped

WiFi is never started: CMakeLists.txt doesn't link `pico_cyw43_arch`.

## 1. Build and flash (on the Pi 5, which has the Pico SDK)
`pico_sdk_import.cmake` (an unmodified copy from the SDK, committed here) finds
the SDK through `PICO_SDK_PATH`; without it cmake stops with "SDK location was
not specified". If your shell already has it, `echo $PICO_SDK_PATH` shows where.
Otherwise point it at the folder holding `pico_sdk_init.cmake` (often
`~/pico/pico-sdk`):

    export PICO_SDK_PATH=~/pico/pico-sdk   # where the SDK is on your Pi; add to ~/.bashrc
    cd plantmon/pico
    mkdir -p build && cd build
    cmake .. && make -j4                 # makes plant-pico.uf2

Hold BOOTSEL on the Pico while plugging in USB (it mounts as RP2350), then:

    cp plant-pico.uf2 /media/$USER/RP2350/ && sync

## 2. Check the lines reach the Pi
    ls -l /dev/ttyACM*
    stty -F /dev/ttyACM0 raw -echo
    timeout 10 cat /dev/ttyACM0          # one PM1 line a second

Nothing for 10 s: the Pico waits for the port to be opened, then prints. Close
minicom/Thonny first: only one program can hold the port.

## 3. Calibrate the probe on the Pico's scale
The Pico's soil value is 0..4095 (higher = drier). A calibration on the old ADS1115
scale (e.g. 20000/10000) flags every window `SENSOR_FAULT soil reason=range`; the
README step 4 placeholder (3300/1500) is on the Pico's scale but not measured.
The full procedure, with 60 s averages read straight from the tty, is the top-level
README step 4a. The short version:

    build/bin/plant-sampler -U /dev/ttyACM0 -c $STATE/plants.db -v
    #   t=... tick=12 soil_raw=3207 soil_v=2.584 seq=12 temp_c=40.13 rh=17.70
    # probe in dry air: note soil_raw (Larry's 2026-12-04 run: ~3200)
    # probe in a glass of water up to the line: note soil_raw again
    sudo sqlite3 $STATE/plants.db \
      "UPDATE calibration SET raw_dry=<dry>, raw_wet=<wet> WHERE channel=0;"

`-v` runs without a calibration too (bring-up mode), so it works before this step.

## 4. Run it
Same as the README's system steps, with `-U /dev/ttyACM0` on the sampler, e.g.
under the supervisor:

    -c "plant-sampler $B/plant-sampler -U /dev/ttyACM0 -c plants.db -r $RING"

Log lines to expect: `PICO_OPEN`; on trouble `PICO_LOST reason=silent|eof|err|open`
then `PICO_RECOVERED` (the tty is reopened every 10 s, so unplug + replug recovers);
`PICO_GAP lost=N`; `PICO_RESTART` (Pico rebooted); `PICO_BAD_LINES total=N`;
`SENSOR_FAULT bme280 reason=pico_missing`.

The Pico reboots itself through its hardware watchdog (5 s) if its loop ever stops,
and every I2C transfer times out after 20 ms, so a stuck BME280 gives `t=- rh=-`
lines instead of a frozen Pico. After a watchdog reboot the Pi logs `PICO_LOST`
then `PICO_RECOVERED` (the USB port re-enumerates), and the Pico's first line is
`# WATCHDOG reboot`.

## 5. The OLED (optional)
An ELEGOO 0.96" 128x64 SSD1306 on the Pico's second I2C bus, so a bad display wire
can't disturb the BME280 on I2C0. Without it plugged in the firmware runs as before
(it prints `# OLED not found` once and re-probes every 10 s).

| OLED pin | Pico 2 W pin | Breadboard (Pico in c-h, rows 1-20, USB at row 1) |
|---|---|---|
| GND | pin 8 (GND) | a8 |
| VCC | pin 36 (3V3 OUT), never VBUS | i5 |
| SCL | pin 10 (GP7, I2C1 SCL) | a10 |
| SDA | pin 9 (GP6, I2C1 SDA) | a9 |

Check the wiring before flashing plant-pico: Larry's standalone `~/pico/oled_test`
(2026-12-09) scans I2C1 (`found 0x3C`), lights every pixel for 2 s and shows lines
sent with `echo TEXT > /dev/ttyACM0`. ELEGOO lists the address as 0x78: the same
address in 8-bit form.

What the screen shows:
- **Normal:** the frame plant-ui sends once a second (format: `d1.h`), e.g.

      WATER SOON           <- double size
      Basil
      Water in ~14 h
      Soil 31% -1.8/h
      22.4C 41%RH
      12s ago [SYNTH]

- **No D1 line for 3 min, or none since boot:** `NO PI DATA` with the Pico's own raw
  soil count and temperature/humidity, and `Waiting for the Pi` or `Pi silent N min`.
  So a forecast on the screen is never more than 3 min old.
- **Before the Pi opens the tty:** `STARTING`, `Waiting for the Pi`.

Log lines (comments, skipped by the sampler): `# OLED OK at 0x3C`, `# OLED LOST`
(re-probed every 10 s), `# OLED not found ...`, `# D1 bad lines total=N` (at most
once a minute). Burn-in: contrast is low and the picture moves 0..3 px sideways,
one step a minute.

## Known issues
- **Temperature reads high.** The 2026-12-04 bring-up showed T=40 C at 17.8 % RH.
  The BME280 is most likely picking up heat from the Pi, the Pico or a lamp. Move
  it away from the boards and check it against a thermometer before the soak
  (top-level README step 4b).
- The sampler's rail check (`AGG_RAIL_HI` 32767) is for the ADS1115. A probe stuck
  at the Pico's 4095 is still caught by the calibrated dry..wet range check.
- Eval #1 (tick jitter) still measures the Pi's 1 Hz timer. A reading can be up to
  ~1 s older than the tick that uses it.
