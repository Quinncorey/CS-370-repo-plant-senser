/* plant-ui.c: T1 LED driver, T2 UDS status client, T3 heartbeat
 *
 * PLAN (not implemented yet; see the UI plan):
 *  T1  play the blink pattern for the latest state via /dev/gpiochip* (linux/gpio.h);
 *      -n dry-run backend logs on/off changes instead, so tests run off-Pi.
 *      LED on GPIO17 (ruled 2026-10-24):
 *        OK                        50 ms blip every 10 s (dark LED must not mean "fine")
 *        NOT_READY                 50 ms blip every 2 s
 *        WATER_SOON                1 s on / 1 s off
 *        WATER_NOW                 solid on
 *        OVERWATERED, ENV_WARNING  double blip every 3 s
 *        SENSOR_FAULT, storage fault, analyzer silent > 150 s   5 Hz fast blink
 *        SYNTH/REPLAY data         + three quick blips every 30 s on top of the pattern
 *  T2  subscribe to the analyzer's UDS push stream (proto.h); cache the latest state.
 *  T3  hb_init/hb_beat/hb_close (heartbeat.h); EPIPE -> clean exit 0.
 *  On exit: LED off, release the GPIO line, close all fds.
 *  STRETCH: T4 I2C OLED (state, hours to water, readings, SYNTH marker).
 *  The pin lives in plantmon.conf; the patterns above are fixed.
 */
