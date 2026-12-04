/* pico.h: readings from the Pico 2 W over USB serial (plant-sampler -U)
 *
 * The sensors are wired to a Pico 2 W (BME280 on its I2C0, soil probe on its ADC0),
 * not to the Pi. The Pico (plantmon/pico/plant-pico.c) prints one line per second
 * on its USB serial port, which the Pi sees as /dev/ttyACM0:
 *
 *   PM1 seq=<u32> soil=<0..4095> t=<0.01 C> rh=<0.01 %RH>
 *   PM1 seq=812 soil=3207 t=2241 rh=4105
 *   PM1 seq=813 soil=3205 t=- rh=-          BME280 missing; soil still good
 *
 * Integers only, so the Pi parses no floats. soil is the Pico's 12-bit ADC count
 * (calibrate dry/wet on this scale, not the ADS1115's). Any line that does not start
 * with "PM1 " is a comment (the Pico's startup banner, "# FOUND chip ...") and is
 * skipped. A PM1 line that breaks the format or a range is counted in rx->bad and
 * dropped whole: one bad field never lets the other fields through.
 * The Pico SDK ends lines in "\r\n"; the '\r' is stripped.
 *
 * Split in two so the parsing is tested without a serial port:
 *   pico_parse / pico_feed  pure: no I/O, no clock, no allocation
 *   pico_open / pico_drain  the tty: raw mode, non-blocking, O_CLOEXEC
 */
#ifndef PLANTMON_PICO_H
#define PLANTMON_PICO_H

#include <stddef.h>
#include <stdint.h>

#define PICO_SOIL_MAX  4095    /* 12-bit ADC */
#define PICO_TEMP_MIN  (-4000) /* BME280 operating range, 0.01 C */
#define PICO_TEMP_MAX  8500
#define PICO_RH_MAX    10000   /* 0.01 %RH */
#define PICO_LINE_MAX  128     /* longer lines are dropped whole (counted bad) */

struct pico_reading {
	uint32_t seq;      /* Pico's line counter; back to 0 when the Pico reboots */
	int16_t  soil;     /* raw 12-bit count */
	int      have_bme; /* temp and rh both present */
	int16_t  temp;     /* 0.01 C */
	uint16_t rh;       /* 0.01 %RH */
};

/* Line assembler state, plus the newest good reading. Zero it with pico_rx_reset. */
struct pico_rx {
	char     buf[PICO_LINE_MAX];
	size_t   len;
	int      skipping;   /* inside a line that grew past PICO_LINE_MAX */
	struct pico_reading last;
	uint64_t good;       /* good PM1 lines since reset (the reader's "new line?" test) */
	uint64_t bad;        /* rejected PM1 lines and over-long lines since reset */
};

/* One line, without its '\n' (a trailing '\r' is allowed).
 * 1 = reading in *out, 0 = not a PM1 line (comment or blank), -1 = bad PM1 line. */
int pico_parse(const char *line, struct pico_reading *out);

void pico_rx_reset(struct pico_rx *rx);

/* Feeds raw bytes in any chunking; complete lines are parsed as they finish.
 * Returns the number of good readings found in these bytes. */
unsigned pico_feed(struct pico_rx *rx, const char *data, size_t n);

/* Opens the tty read-only, non-blocking, O_NOCTTY|O_CLOEXEC, and sets raw mode
 * (no echo, no line editing, no CR/NL translation). fd, or -errno. */
int pico_open(const char *path);

/* Reads everything available now and feeds it. Returns the number of good readings
 * (>= 0, also when nothing was waiting), -EPIPE when the device hung up (read
 * returned 0: Pico unplugged or reset), or another -errno (EIO after an unplug). */
int pico_drain(int fd, struct pico_rx *rx);

#endif /* PLANTMON_PICO_H */
