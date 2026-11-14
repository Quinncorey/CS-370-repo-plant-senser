/* replay.h: recorded 10 s aggregates for -R (no hardware), read from a CSV file
 *
 * One row per aggregate, comma-separated; '#' comments and blank lines skipped;
 * spaces around a field are ignored:
 *   # t_s,soil_pct,temp_c,rh_pct,watered
 *   0,72.50,22.10,48.00,0
 *   10,72.31,,,0            <- no BME280 reading in this window
 *   20,,22.15,47.80,0       <- soil invalid in this window (probe fault)
 *   30,85.00,22.15,47.80,1  <- watered: the sampler also emits a button event
 * t_s       seconds since the recording began; must increase (gaps allowed)
 * soil_pct  0..100, up to 2 decimals, % of the pot's range; empty = invalid
 * temp_c    -40..85, up to 2 decimals (the BME280's range)
 * rh_pct    0..100, up to 2 decimals; temp_c and rh_pct are both set or both
 *           empty (empty = no BME280 reading in the window)
 * watered   0 or 1
 * Values are parsed as integers in 0.01 units (no floating point, no libm), so
 * they land in pm_agg exactly as written. replay_open() checks the WHOLE file
 * before the first row is used, so a bad file fails at start (exit 1), not hours
 * into a run. No clock, no ring: the sampler paces and labels rows (PS_F_REPLAY).
 */
#ifndef PLANTMON_REPLAY_H
#define PLANTMON_REPLAY_H

#include <stdint.h>
#include <stdio.h>

#define REPLAY_LINE_MAX 128   /* longer lines are an error, never silently split */

struct replay_row {
	uint32_t t_s;
	int      have_soil;
	uint16_t soil;      /* 0.01 % of range */
	int      have_bme;
	int16_t  temp;      /* 0.01 C */
	uint16_t rh;        /* 0.01 %RH */
	int      watered;
};

struct replay {
	FILE     *f;
	unsigned  line;     /* number of the last line read (for messages) */
	uint32_t  rows;     /* rows in the file, counted by replay_open() */
	uint32_t  last_t;   /* t_s of the previous row */
	int       started;  /* a row has been read since the (re)wind */
};

/* 1 = row in *out, 0 = comment or blank, -1 = bad line (*why: static text). */
int replay_parse_line(const char *line, struct replay_row *out, const char **why);

/* Opens path, checks every line and that t_s increases, then rewinds. 0, or -1
 * with *why set and *bad_line = the line number (0: open/read error, errno kept). */
int replay_open(struct replay *r, const char *path, const char **why, unsigned *bad_line);

/* 1 = next row, 0 = end of file, -1 = read error or the file changed since
 * replay_open() checked it (*why). */
int replay_next(struct replay *r, struct replay_row *out, const char **why);

/* 0, or -1 if fclose failed (errno kept). Safe on a closed or failed replay. */
int replay_close(struct replay *r);

#endif /* PLANTMON_REPLAY_H */
