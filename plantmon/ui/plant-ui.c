/* plant-ui.c: T1 LED driver, T2 UDS status client, T3 heartbeat
 *
 * PLAN (not implemented yet; see the UI plan):
 *  T1  play the blink pattern for the latest state via /dev/gpiochip* (linux/gpio.h);
 *      -n dry-run backend logs on/off changes instead, so tests run off-Pi.
 *        OK          short blip every 10 s (dark LED must not mean "fine")
 *        WATER_SOON  1 s on / 1 s off
 *        WATER_NOW   solid on
 *        FAULT       5 Hz fast blink (also used when the analyzer is silent > 30 s)
 *  T2  poll the analyzer every ~5 s over the UDS socket in proto.h; cache the state.
 *  T3  hb_init/hb_beat/hb_close (heartbeat.h); EPIPE -> clean exit 0.
 *  On exit: LED off, release the GPIO line, close all fds.
 *  STRETCH: T4 I2C OLED (state, hours to water, readings, SYNTH marker).
 *  TODO decide: GPIO pin (plantmon.conf), fault timeout, how the light marks SYNTH data.
 */
