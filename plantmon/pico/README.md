# plant-pico: Pico 2 W sensor front end

The BME280 and the soil probe are wired to a Raspberry Pi Pico 2 W, not to the
Pi 5's I2C bus. The Pico reads them once a second and prints one line on its USB
serial port. On the Pi, `plant-sampler -U /dev/ttyACM0` reads those lines in place
of I2C. Everything after the sampler (ring, store, analyzer, UI) is unchanged.

    BME280 --I2C0 (GP4 SDA, GP5 SCL)--+
                                      +-- Pico 2 W --USB--> /dev/ttyACM0 --> plant-sampler -U
    soil probe --ADC0 (GP26)----------+                     (button GPIO27 + LED GPIO17 stay on the Pi)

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

## Known issues
- **Temperature reads high.** The 2026-12-04 bring-up showed T=40 C at 17.8 % RH.
  The BME280 is most likely picking up heat from the Pi, the Pico or a lamp. Move
  it away from the boards and check it against a thermometer before the soak
  (top-level README step 4b).
- The sampler's rail check (`AGG_RAIL_HI` 32767) is for the ADS1115. A probe stuck
  at the Pico's 4095 is still caught by the calibrated dry..wet range check.
- Eval #1 (tick jitter) still measures the Pi's 1 Hz timer. A reading can be up to
  ~1 s older than the tick that uses it.
