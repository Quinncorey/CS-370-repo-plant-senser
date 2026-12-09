/* d1.h: screen text from the Pi for the Pico's OLED (Pi -> Pico, over the same USB tty)
 *
 * plant-ui writes one line a second down /dev/ttyACM0; plant-pico reads it from USB
 * stdin and draws it on the SSD1306 (pico/ssd1306.h):
 *
 *   D1|<big>|<r1>|<r2>|<r3>|<r4>|<r5>\n
 *   D1|WATER SOON|Basil|Water in ~14 h|Soil 31% -1.8/h|22.4C 41%RH|12s ago [SYNTH]
 *
 *   big     <= D1_BIG_MAX chars, drawn double size on the top two pages
 *   r1..r5  <= D1_ROW_MAX chars each, one per page on pages 3..7
 * Exactly six fields; any may be empty. Printable ASCII 0x20..0x7E only, and no '|'
 * inside a field. A trailing '\r' is allowed. The whole line, '\n' included, is at
 * most D1_LINE_MAX bytes. A line that breaks any rule is dropped whole (counted bad)
 * and the screen keeps the last good frame. A line that doesn't start with "D1|" is
 * ignored, not counted: the Pi's tty may echo the Pico's own PM1 lines back before
 * the sampler sets raw mode.
 *
 * The Pi side formats the text (all wording, the SYNTH/REPLAY label); the Pico only
 * draws it. Pure code: no I/O, no clock, no SDK, so it is tested on the lab machines
 * (pico/test_d1.c, make test) even though the firmware is built only on the Pi.
 */
#ifndef PLANTMON_D1_H
#define PLANTMON_D1_H

#include <stddef.h>
#include <stdint.h>

#define D1_ROWS      6     /* big + r1..r5 */
#define D1_BIG_MAX   10    /* 10 x 12 px = 120 px wide at double size */
#define D1_ROW_MAX   21    /* 21 x 6 px = 126 px */
#define D1_LINE_MAX  128   /* bytes including '\n'; a full legal line is 124 */

struct d1_frame {
	char row[D1_ROWS][D1_ROW_MAX + 1];  /* row[0] is big; all NUL-terminated */
};

/* Line assembler, plus the newest good frame. Zero it with d1_rx_reset. */
struct d1_rx {
	char buf[D1_LINE_MAX];
	size_t len;
	int skipping;            /* inside a line that grew past D1_LINE_MAX */
	struct d1_frame frame;   /* newest good frame */
	uint32_t good;           /* good D1 lines since reset */
	uint32_t bad;            /* rejected D1 lines and over-long lines since reset */
};

/* One line without its '\n'. 1 = frame in *out, 0 = not a D1 line, -1 = bad D1 line
 * (*out untouched). */
int d1_parse(const char *line, struct d1_frame *out);

void d1_rx_reset(struct d1_rx *rx);

/* Feeds raw bytes in any chunking; each '\n' ends a line. Returns the number of
 * good frames found in these bytes (the newest is in rx->frame). */
unsigned d1_feed(struct d1_rx *rx, const char *data, size_t n);

#endif /* PLANTMON_D1_H */
