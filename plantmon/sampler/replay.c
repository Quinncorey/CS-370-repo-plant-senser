/* replay.c: see replay.h */
#include "replay.h"

#include <errno.h>
#include <string.h>

#define NFIELDS 5

static int digit(char c) { return c >= '0' && c <= '9'; }

/* "[-]D{1,6}[.D[D]]" in [s, end) -> 0.01 units in *out, within lo..hi. 0 or -1. */
static int fixed2(const char *s, const char *end, int32_t lo, int32_t hi, int32_t *out)
{
	int64_t v = 0;
	int neg = 0, n = 0;

	if (s < end && *s == '-') {
		neg = 1;
		s++;
	}
	while (s < end && digit(*s) && n < 6) {
		v = v * 10 + (*s++ - '0');
		n++;
	}
	if (n == 0)
		return -1;
	v *= 100;
	if (s < end && *s == '.') {
		s++;
		if (!(s < end && digit(*s)))
			return -1;                      /* "72." */
		v += (*s++ - '0') * 10;
		if (s < end && digit(*s))
			v += *s++ - '0';
	}
	if (s != end)
		return -1;                              /* junk, a 3rd decimal, or > 6 digits */
	if (neg)
		v = -v;
	if (v < lo || v > hi)
		return -1;
	*out = (int32_t)v;
	return 0;
}

/* Unsigned decimal in [s, end) -> *out, at most UINT32_MAX. 0 or -1. */
static int u32(const char *s, const char *end, uint32_t *out)
{
	uint64_t v = 0;

	if (s == end || end - s > 10)
		return -1;
	for (; s < end; s++) {
		if (!digit(*s))
			return -1;
		v = v * 10 + (uint64_t)(*s - '0');
	}
	if (v > UINT32_MAX)
		return -1;
	*out = (uint32_t)v;
	return 0;
}

int replay_parse_line(const char *line, struct replay_row *out, const char **why)
{
	const char *f[NFIELDS], *e[NFIELDS], *p = line, *end = line + strlen(line);
	int32_t v;
	int n = 0;

	while (end > line && (end[-1] == '\n' || end[-1] == '\r'))
		end--;
	while (p < end && *p == ' ')
		p++;
	if (p == end || *p == '#')
		return 0;
	for (p = line;; ) {
		const char *comma = memchr(p, ',', (size_t)(end - p));
		const char *stop = comma ? comma : end;

		if (n == NFIELDS) {
			*why = "more than 5 fields";
			return -1;
		}
		while (p < stop && *p == ' ')
			p++;
		while (stop > p && stop[-1] == ' ')
			stop--;
		f[n] = p;
		e[n++] = stop;
		if (!comma)
			break;
		p = comma + 1;
	}
	if (n != NFIELDS) {
		*why = "want 5 fields: t_s,soil_pct,temp_c,rh_pct,watered";
		return -1;
	}
	memset(out, 0, sizeof(*out));
	if (u32(f[0], e[0], &out->t_s) != 0) {
		*why = "t_s: want a whole number of seconds";
		return -1;
	}
	if (f[1] != e[1]) {
		if (fixed2(f[1], e[1], 0, 10000, &v) != 0) {
			*why = "soil_pct: want 0..100, up to 2 decimals, or empty";
			return -1;
		}
		out->have_soil = 1;
		out->soil = (uint16_t)v;
	}
	if ((f[2] == e[2]) != (f[3] == e[3])) {
		*why = "temp_c and rh_pct: set both or leave both empty";
		return -1;
	}
	if (f[2] != e[2]) {
		if (fixed2(f[2], e[2], -4000, 8500, &v) != 0) {
			*why = "temp_c: want -40..85, up to 2 decimals";
			return -1;
		}
		out->temp = (int16_t)v;
		if (fixed2(f[3], e[3], 0, 10000, &v) != 0) {
			*why = "rh_pct: want 0..100, up to 2 decimals";
			return -1;
		}
		out->rh = (uint16_t)v;
		out->have_bme = 1;
	}
	if (e[4] - f[4] != 1 || (f[4][0] != '0' && f[4][0] != '1')) {
		*why = "watered: want 0 or 1";
		return -1;
	}
	out->watered = f[4][0] == '1';
	return 1;
}

/* 1 = row, 0 = EOF, -1 = bad line, -2 = read error (errno kept). */
static int read_row(struct replay *r, struct replay_row *out, const char **why)
{
	char buf[REPLAY_LINE_MAX + 2];  /* the line, its '\n', the NUL */
	int rc;

	for (;;) {
		if (!fgets(buf, sizeof(buf), r->f)) {
			if (ferror(r->f)) {
				*why = "read error";
				return -2;
			}
			return 0;
		}
		r->line++;
		if (strlen(buf) == sizeof(buf) - 1 && buf[sizeof(buf) - 2] != '\n') {
			*why = "line longer than 128 characters";
			return -1;
		}
		if ((rc = replay_parse_line(buf, out, why)) == 0)
			continue;
		if (rc < 0)
			return -1;
		if (r->started && out->t_s <= r->last_t) {
			*why = "t_s must be greater than the previous row's";
			return -1;
		}
		r->started = 1;
		r->last_t = out->t_s;
		return 1;
	}
}

int replay_open(struct replay *r, const char *path, const char **why, unsigned *bad_line)
{
	struct replay_row row;
	int rc, saved;

	memset(r, 0, sizeof(*r));
	*bad_line = 0;
	if (!(r->f = fopen(path, "r"))) {
		*why = "can't open";
		return -1;
	}
	while ((rc = read_row(r, &row, why)) == 1)
		r->rows++;
	if (rc == -1) {
		*bad_line = r->line;
		goto fail;
	}
	if (rc == -2)
		goto fail;
	if (r->rows == 0) {
		*why = "no rows";
		goto fail;
	}
	if (fseek(r->f, 0, SEEK_SET) != 0) {
		*why = "can't rewind";
		goto fail;
	}
	r->line = 0;
	r->started = 0;
	return 0;
fail:
	saved = errno;
	fclose(r->f);
	r->f = NULL;
	errno = saved;
	return -1;
}

int replay_next(struct replay *r, struct replay_row *out, const char **why)
{
	int rc = read_row(r, out, why);

	if (rc == -1)
		*why = "file changed since it was checked at start";
	return rc < 0 ? -1 : rc;
}

int replay_close(struct replay *r)
{
	int rc = 0;

	if (r->f && fclose(r->f) != 0)
		rc = -1;
	r->f = NULL;
	return rc;
}
