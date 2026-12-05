/* plog_dump.c: read-only plog -> CSV with wall time, for the 48 h soak
 *
 * usage: plog_dump [-f from_seq] [-j journal] [-t start_epoch] <log dir>
 *   -f  start at this seq (the soak's first record); a first record above it
 *       counts as a jump
 *   -j  a daemon log (journalctl output or stamped stderr) to read the
 *       "CLOCK_SYNCED offset=<s> boot=<n>" lines from. Wall time of a record =
 *       mono_s + the offset for its boot (plant-store.c, clock_check). A boot with no
 *       such line gets an empty wall column.
 *   -t  the soak's start (Unix seconds): adds two columns, elapsed_s and since_start
 *       ("26h 3m"), from the record's wall time. Empty when the wall time is.
 *
 * stdout: one CSV row per record:
 *   seq,boot,mono_s,wall,kind,soil_pct,spread_pct,temp_c,rh_pct,n,lost,flags[,elapsed_s,since_start]
 * kind: agg | gap | button | boot_clean | boot_dirty | event<k>. flags are words
 * joined by '|' (synth, replay, unsynced, soil_invalid, bme_invalid), so fake
 * data keeps its label in the CSV too (CLAUDE.md).
 * stderr: one summary line (rows, jumps, gap records, wall span).
 *
 * Walks the log with plog_iter and never writes it. Test/eval tool, like
 * plog_count. Exit: 0 clean, 3 jumps, gap records or bad records found,
 * 1 usage or read error.
 */
#define _POSIX_C_SOURCE 200809L

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "plog.h"

#define NBOOT 65536u  /* boot is a uint16_t */

static long long offset[NBOOT];
static unsigned char have_off[NBOOT];
static long long start_epoch;
static int have_start;

struct sum {
	uint64_t rows, aggs, events, gap_recs, gap_lost, jumps, jump_missing, bad;
	uint64_t first_seq, last_seq, no_wall;
	long long wall_min, wall_max;
	int have_wall;
};

/* Reads every CLOCK_SYNCED line; the first one for a boot wins. A later one
 * that differs (an NTP step) is reported, not used. */
static int read_journal(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[1024];
	long long off;
	unsigned boot;

	if (!f) {
		perror(path);
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		const char *p = strstr(line, "CLOCK_SYNCED offset=");

		if (!p || sscanf(p, "CLOCK_SYNCED offset=%lld boot=%u", &off, &boot) != 2 ||
		    boot >= NBOOT)
			continue;
		if (!have_off[boot]) {
			have_off[boot] = 1;
			offset[boot] = off;
		} else if (llabs(off - offset[boot]) > 1) {
			fprintf(stderr, "plog_dump: boot %u: offset %lld differs from the first (%lld); using the first\n",
				boot, off, offset[boot]);
		}
	}
	fclose(f);
	return 0;
}

static void flag_words(uint8_t f, char *out, size_t len)
{
	static const struct { uint8_t bit; const char *word; } w[] = {
		{ PS_F_SYNTH, "synth" }, { PS_F_REPLAY, "replay" },
		{ PS_F_TIME_UNSYNCED, "unsynced" }, { PS_F_SOIL_INVALID, "soil_invalid" },
		{ PS_F_BME_INVALID, "bme_invalid" },
	};
	size_t used = 0;

	out[0] = '\0';
	for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++)
		if (f & w[i].bit)
			used += (size_t)snprintf(out + used, len - used, "%s%s",
						 used ? "|" : "", w[i].word);
}

/* -t columns: ",<s>,<h>h <m>m", or ",," with no wall time; "" without -t. */
static void elapsed_cols(int have_t, long long t, char *out, size_t len)
{
	long long e = t - start_epoch, a = e < 0 ? -e : e;

	if (!have_start)
		out[0] = '\0';
	else if (!have_t)
		snprintf(out, len, ",,");
	else
		snprintf(out, len, ",%lld,%s%lldh %lldm", e, e < 0 ? "-" : "", a / 3600, a % 3600 / 60);
}

/* Local ISO 8601 time with UTC offset, or "" if this boot has no offset.
 * el gets the -t columns (elapsed_cols). */
static void wall_str(struct sum *s, unsigned boot, long long mono_s, char *out, size_t len,
		     char *el, size_t ellen)
{
	struct tm tm;
	time_t t;

	out[0] = '\0';
	elapsed_cols(0, 0, el, ellen);
	if (!have_off[boot]) {
		s->no_wall++;
		return;
	}
	t = (time_t)(mono_s + offset[boot]);
	if (!localtime_r(&t, &tm) || !strftime(out, len, "%Y-%m-%dT%H:%M:%S%z", &tm)) {
		out[0] = '\0';
		s->no_wall++;
		return;
	}
	elapsed_cols(1, (long long)t, el, ellen);
	if (!s->have_wall || t < s->wall_min)
		s->wall_min = t;
	if (!s->have_wall || t > s->wall_max)
		s->wall_max = t;
	s->have_wall = 1;
}

static void dump_one(struct sum *s, const struct plog_rec *r)
{
	char wall[40], fl[80], el[48];

	if (s->rows == 0)
		s->first_seq = r->seq;
	else if (r->seq != s->last_seq + 1) {
		s->jumps++;
		s->jump_missing += r->seq > s->last_seq ? r->seq - s->last_seq - 1 : 0;
		fprintf(stderr, "plog_dump: JUMP from=%" PRIu64 " to=%" PRIu64 "\n", s->last_seq, r->seq);
	}
	s->last_seq = r->seq;
	s->rows++;

	if (r->flags & PLOG_F_GAP) {
		s->gap_recs++;
		s->gap_lost += r->gap.lost;
		wall_str(s, r->gap.boot, r->gap.mono_s, wall, sizeof(wall), el, sizeof(el));
		flag_words(r->gap.flags, fl, sizeof(fl));
		printf("%" PRIu64 ",%u,%" PRIu32 ",%s,gap,,,,,,%" PRIu32 ",%s%s\n",
		       r->seq, r->gap.boot, r->gap.mono_s, wall, r->gap.lost, fl, el);
	} else if (r->flags & PLOG_F_EVENT) {
		const struct pm_event *e = &r->ev;
		char kind[16];

		s->events++;
		if (e->kind == PM_EV_BUTTON)
			snprintf(kind, sizeof(kind), "button");
		else if (e->kind == PM_EV_BOOT)
			snprintf(kind, sizeof(kind), "%s",
				 (e->detail & PM_BOOT_CLEAN) ? "boot_clean" : "boot_dirty");
		else
			snprintf(kind, sizeof(kind), "event%u", e->kind);
		wall_str(s, e->boot, (long long)(e->ts_ns / 1000000000u), wall, sizeof(wall), el, sizeof(el));
		flag_words(e->flags, fl, sizeof(fl));
		printf("%" PRIu64 ",%u,%" PRIu64 ".%03u,%s,%s,,,,,,,%s%s\n",
		       r->seq, e->boot, e->ts_ns / 1000000000u,
		       (unsigned)(e->ts_ns % 1000000000u / 1000000u), wall, kind, fl, el);
	} else {
		const struct pm_agg *a = &r->agg;

		s->aggs++;
		wall_str(s, a->boot, a->mono_s, wall, sizeof(wall), el, sizeof(el));
		flag_words(a->flags, fl, sizeof(fl));
		printf("%" PRIu64 ",%u,%" PRIu32 ",%s,agg,%u.%02u,%u.%02u,%.2f,%u.%02u,%u,,%s%s\n",
		       r->seq, a->boot, a->mono_s, wall,
		       a->soil / 100u, a->soil % 100u, a->soil_spread / 100u, a->soil_spread % 100u,
		       a->temp / 100.0, a->rh / 100u, a->rh % 100u, a->n, fl, el);
	}
}

int main(int argc, char **argv)
{
	struct sum s = { 0 };
	struct plog_iter *it = NULL;
	struct plog_rec r;
	uint64_t from = 0;
	const char *journal = NULL;
	char *end;
	int opt, n, rc = 1;

	while ((opt = getopt(argc, argv, "f:j:t:")) != -1) {
		switch (opt) {
		case 'f':
			from = strtoull(optarg, &end, 10);
			if (*optarg == '\0' || *end != '\0')
				goto usage;
			break;
		case 'j':
			journal = optarg;
			break;
		case 't':
			start_epoch = strtoll(optarg, &end, 10);
			if (*optarg == '\0' || *end != '\0')
				goto usage;
			have_start = 1;
			break;
		default:
			goto usage;
		}
	}
	if (optind != argc - 1)
		goto usage;
	if (journal && read_journal(journal) != 0)
		return 1;

	it = plog_iter_open(argv[optind], from);
	if (!it) {
		fprintf(stderr, "plog_dump: can't open log %s\n", argv[optind]);
		return 1;
	}
	printf("seq,boot,mono_s,wall,kind,soil_pct,spread_pct,temp_c,rh_pct,n,lost,flags%s\n",
	       have_start ? ",elapsed_s,since_start" : "");
	while ((n = plog_iter_next(it, &r)) != 0) {
		if (n < 0) {  /* bad record in a sealed segment; the iterator moved on */
			s.bad++;
			continue;
		}
		if (s.rows == 0 && from > 0 && r.seq != from) {
			s.jumps++;
			s.jump_missing += r.seq > from ? r.seq - from : 0;
			fprintf(stderr, "plog_dump: JUMP from=-f %" PRIu64 " to=%" PRIu64 "\n", from, r.seq);
		}
		dump_one(&s, &r);
	}
	plog_iter_close(it);
	if (fflush(stdout) != 0) {
		perror("plog_dump: stdout");
		return 1;
	}
	fprintf(stderr, "plog_dump: rows=%" PRIu64 " aggs=%" PRIu64 " events=%" PRIu64
		" gap_recs=%" PRIu64 " gap_lost=%" PRIu64
		" first_seq=%" PRIu64 " last_seq=%" PRIu64
		" jumps=%" PRIu64 " jump_missing=%" PRIu64 " iter_bad=%" PRIu64
		" no_wall=%" PRIu64 " wall_span_s=%lld\n",
		s.rows, s.aggs, s.events, s.gap_recs, s.gap_lost, s.first_seq, s.last_seq,
		s.jumps, s.jump_missing, s.bad, s.no_wall,
		s.have_wall ? s.wall_max - s.wall_min : 0LL);
	rc = (s.jumps || s.gap_recs || s.bad) ? 3 : 0;
	return rc;

usage:
	fprintf(stderr, "usage: %s [-f from_seq] [-j journal] [-t start_epoch] <log dir>\n", argv[0]);
	return 1;
}
