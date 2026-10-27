/* plant-sampler.c: T1 reader, T2 10 s aggregator, T3 heartbeat
 *
 * PLAN (not implemented yet). Owner: Quinn (capture). Producer side of the shm ring.
 *
 * usage (planned): plant-sampler [-I i2c_dev] [-G gpiochip] [-c plants.db] [-S] [-v]
 *   -I  I2C bus (default /dev/i2c-1)
 *   -G  GPIO chip holding GPIO27 (Pi 5: gpiochip0 or gpiochip4 depending on the
 *       kernel; confirm with gpioinfo on the board)
 *   -c  plants.db for the soil calibration (raw_dry/raw_wet), opened read-only
 *   -S  synthesize readings instead of touching I2C/GPIO (every record PS_F_SYNTH),
 *       so the pipeline runs off-Pi and in tests
 *   -v  print each 1 Hz reading (bring-up only)
 *
 * In:  ADS1115 (0x48) and BME280 (0x76) through ioctl(I2C_RDWR) on the stock i2c-dev
 *      driver; the GPIO27 button through the GPIO v2 chardev (line events). No kernel
 *      module and no ADC interrupt: ALERT/RDY is not wired (ruling 1, 2026-10-24).
 * Out: 32 B plog_rec (plantmon_uapi.h) into the shm ring "/plantmon-ring" (ring.h):
 *      one pm_agg per 10 s window, plus one pm_event per accepted button press.
 *      crc/magic/seq stay zero; plant-store stamps them.
 *
 *  T1  reader: timerfd (CLOCK_MONOTONIC, 1 s absolute) + poll() on it and the GPIO line
 *      fd. Each tick: stamp CLOCK_MONOTONIC (eval #1), ADS1115 single-shot read (poll
 *      the OS bit to a deadline), and on every 5th tick a BME280 forced measurement,
 *      read on the next tick so T1 never blocks on the chip. Readings go into a
 *      mutex-protected window accumulator (sum/min/max/count, no allocation).
 *      Button: no kernel debounce, so timestamp_ns is the true first edge (eval #7).
 *      Edges within ~50 ms of an accepted press -> reason=bounce; more than ~10
 *      presses/day -> reason=rate. Accepted presses are handed to T2.
 *      Bus faults: retry once in the tick, then mark the reading missing. Both devices
 *      failing together = bus stuck: close + reopen the bus and re-probe, retried
 *      every 10 s. Userspace can't clock SCL while the stock driver owns the pins.
 *  T2  aggregator, the ring's ONLY producer (ring.h is single-producer): every 10 s
 *      it swaps out the window, computes means and the soil spread, runs the validity
 *      checks and ring_push()es one pm_agg. Woken early (condvar) to push a button
 *      pm_event at once. Ring full: ring_push drops and bumps overruns; T2 logs
 *      RING_FULL dropped=N (rate-limited).
 *        soil outside the calibrated dry..wet span (widened 5 %) or at a rail -> range
 *        min == max over 2 windows in a row                               -> flat
 *      Invalid soil is sent with PS_F_SOIL_INVALID, not dropped; a missing or
 *      out-of-range BME280 sets PS_F_BME_INVALID. Calibration comes from plants.db
 *      at startup and on SIGHUP (plantdb_load_profiles), never from a second source.
 *  T3  heartbeat: hb_init() in main before the threads start, hb_beat() every
 *      HB_PERIOD_S, but only while T1's progress counter moves, so a hung reader gets
 *      restarted. EPIPE -> clean shutdown, exit 0.
 *
 * Ring lifecycle: the sampler creates, reuses or replaces "/plantmon-ring" exactly as
 * ring.h describes; the supervisor unlinks it.
 *
 * Log lines: SENSOR_FAULT soil reason=range|flat value=...;
 *   SENSOR_FAULT bme280 reason=nack|id|range; ADC_TIMEOUT count=N / ADC_RECOVERED;
 *   I2C_BUS_STUCK / I2C_RECOVERY ok|failed; BUTTON_IGNORED reason=bounce|rate;
 *   RING_FULL dropped=N. Synth runs tag their lines [SYNTH].
 *
 * Shutdown (SIGTERM/SIGINT or heartbeat EPIPE): set stop, join threads, munmap the
 * ring, close the timerfd, GPIO line, I2C bus and hb fds. Every fd is O_CLOEXEC, so
 * none survives to the next restart.
 * Exit codes (same as plant-store): 0 clean, 1 startup failure, 2 runtime I/O failure.
 *
 * Done when: under the supervisor (or standalone with -S) the store logs one record
 * per 10 s and every button press, kill -9 gives RESTART plant-sampler with only the
 * open window lost, and make test / asan / memcheck are clean.
 */
