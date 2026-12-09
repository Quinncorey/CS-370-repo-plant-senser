/* ssd1306.h: minimal driver for the ELEGOO 0.96" 128x64 SSD1306 OLED on the Pico 2 W
 *
 * Wiring (checked on the board 2026-12-09 with ~/pico/oled_test, scan found 0x3C):
 *   OLED GND -> pin 8, VCC -> pin 36 (3V3 OUT), SCL -> pin 10 (GP7), SDA -> pin 9 (GP6)
 * on I2C1, a bus of its own: the BME280 stays alone on I2C0 (GP4/GP5), so a bad
 * display wire can't make the BME280 look faulty.
 *
 * Text only: a 1024 B framebuffer, a 5x7 font (ASCII 0x20..0x7E, others drawn as '?')
 * at 1x (6x8 px cells, 21 per row) or 2x (12x16 px, two pages). Drawing only touches
 * the framebuffer; ssd1306_flush sends it all in one transfer (~23 ms at 400 kHz).
 * Every transfer has a timeout, so a missing or stuck display returns false instead
 * of stopping the caller's loop (and its watchdog).
 */
#ifndef PLANTMON_SSD1306_H
#define PLANTMON_SSD1306_H

#include <stdbool.h>
#include <stdint.h>

#include "hardware/i2c.h"

#define SSD1306_W      128
#define SSD1306_PAGES  8

/* Sends the init sequence and turns the display on. false: no ACK (not there). */
bool ssd1306_init(i2c_inst_t *i2c, uint8_t addr);

/* Blanks the framebuffer (not the screen, until the next flush). */
void ssd1306_clear(void);

/* Draws s at pixel column x on page (0..7), scale 1 or 2 (2 uses page and page+1).
 * Anything past column 127 is cut off. */
void ssd1306_text(int page, int x, const char *s, int scale);

/* Sends the framebuffer. false: the display stopped answering. */
bool ssd1306_flush(void);

#endif /* PLANTMON_SSD1306_H */
