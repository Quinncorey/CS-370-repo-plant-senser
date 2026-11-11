/* plog_count.c: read-only log census for evaluation #2 (sequence gaps)
 *
 * usage: plog_count <log dir>
 * Walks the log with plog_iter (never writes) and prints one summary line plus
 * one line per sequence jump. Test/eval tool only; not installed.
 * Exit: 0 clean, 3 gaps or corruption found, 1 usage or read error.
 */
#include <inttypes.h>
#include <stdio.h>

#include "plog.h"

struct census {
	uint64_t recs, aggs, events, gap_recs, gap_lost;
	uint64_t synth, replay, jumps, jump_missing, bad_seg;
	uint64_t first_seq, last_seq;
};

static void count_one(struct census *c, const struct plog_rec *r)
{
	uint8_t f;

	if (c->recs > 0 && r->seq != c->last_seq + 1) {
		c->jumps++;
		c->jump_missing += r->seq > c->last_seq ? r->seq - c->last_seq - 1 : 0;
		printf("JUMP from=%" PRIu64 " to=%" PRIu64 "\n", c->last_seq, r->seq);
	}
	if (c->recs == 0)
		c->first_seq = r->seq;
	c->last_seq = r->seq;
	c->recs++;

	if (r->flags & PLOG_F_GAP) {
		c->gap_recs++;
		c->gap_lost += r->gap.lost;
		f = r->gap.flags;
	} else if (r->flags & PLOG_F_EVENT) {
		c->events++;
		f = r->ev.flags;
	} else {
		c->aggs++;
		f = r->agg.flags;
	}
	if (f & PS_F_SYNTH)
		c->synth++;
	if (f & PS_F_REPLAY)
		c->replay++;
}

int main(int argc, char **argv)
{
	struct census c = { 0 };
	struct plog_fsck fsck = { 0 };
	struct plog_iter *it = NULL;
	struct plog_rec r;
	int rc = 1, n;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <log dir>\n", argv[0]);
		return 1;
	}
	/* plog logs the reason itself on failure (warn_errno), so no perror here. */
	it = plog_iter_open(argv[1], 0);
	if (!it) {
		fprintf(stderr, "plog_count: can't open log %s\n", argv[1]);
		goto out;
	}
	while ((n = plog_iter_next(it, &r)) != 0) {
		if (n < 0) {          /* bad record in a sealed segment; iterator moved on */
			c.bad_seg++;
			continue;
		}
		count_one(&c, &r);
	}
	if (plog_fsck(argv[1], &fsck) != 0) {
		fprintf(stderr, "plog_count: fsck of %s failed\n", argv[1]);
		goto out;
	}
	printf("records=%" PRIu64 " aggs=%" PRIu64 " events=%" PRIu64
	       " gap_recs=%" PRIu64 " gap_lost=%" PRIu64
	       " first_seq=%" PRIu64 " last_seq=%" PRIu64
	       " jumps=%" PRIu64 " jump_missing=%" PRIu64
	       " synth=%" PRIu64 " replay=%" PRIu64
	       " fsck_records=%" PRIu64 " corrupt_segments=%zu iter_bad=%" PRIu64 "\n",
	       c.recs, c.aggs, c.events, c.gap_recs, c.gap_lost,
	       c.first_seq, c.last_seq, c.jumps, c.jump_missing,
	       c.synth, c.replay, fsck.records, fsck.corrupt_segments, c.bad_seg);
	rc = (c.jumps || c.gap_recs || c.bad_seg || fsck.corrupt_segments) ? 3 : 0;
out:
	if (it)
		plog_iter_close(it);
	return rc;
}
