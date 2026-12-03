/* window.h: the analyzer's last 24 h of aggregates, fed one log record at a time
 *
 * Pure data structure: no I/O, no allocation, no clock. The startup rebuild and
 * the live doorbell path both feed records through win_add(), so they agree.
 *
 * Fit restarts (the model only fits points added since the last restart):
 *   BUTTON     PM_EV_BUTTON ("I watered it"); the sampler writes it before that
 *              window's aggregate, so the restart covers the next aggregate on
 *   BOOT       PM_EV_BOOT, or any record from a different boot (mono_s restarts)
 *   SEQ_JUMP   a seq that isn't last + 1 (power-cut SEQ_GAP, lost records)
 *   TIME_BACK  an aggregate older than the previous one in the same boot
 *              (e.g. a replay restarted)
 *   WATERING   valid soil >= WIN_JUMP above the lowest valid soil of the current
 *              fit in the last WIN_JUMP_LOOKBACK_S (ruled 2026-10-24: watering adds
 *              20-40 points but soaks in over minutes, so one window would miss
 *              a slow soak). While the soak keeps rising it can fire again, which
 *              moves the fit start to the top of the curve.
 * PLOG_F_GAP records (aggregates lost in the ring) are counted but don't restart
 * the fit: time stays continuous, only some points are missing.
 * Watering is detected here, per record, so the rebuild and the live path agree.
 */
#ifndef PLANTMON_WINDOW_H
#define PLANTMON_WINDOW_H

#include <stddef.h>
#include <stdint.h>

#include "plantmon_uapi.h"

#define WIN_CAP  8640u   /* 24 h at one aggregate per 10 s */
#define WIN_JUMP 1000u   /* 10 percentage points, in 0.01 % of range */
#define WIN_JUMP_LOOKBACK_S 300u

enum win_reset {
	WIN_RS_NONE = 0,
	WIN_RS_BUTTON,
	WIN_RS_BOOT,
	WIN_RS_SEQ_JUMP,
	WIN_RS_TIME_BACK,
	WIN_RS_WATERING,
};

struct window {
	struct pm_agg a[WIN_CAP];  /* ring: aggregate number k sits at a[k % WIN_CAP] */
	uint64_t total;            /* aggregates ever added */
	uint64_t fit_from;         /* aggregate number where the current fit starts */
	uint64_t next_seq;         /* cursor: the seq to read next (valid once have_seq) */
	int have_seq, have_boot;
	uint16_t boot;
	uint8_t newest_flags;      /* PS_F_* of the newest record of any kind */
	/* counters, for MODEL_RELOADED and tests */
	uint64_t recs, aggs, events, gap_recs, gap_lost, resets;
};

void win_init(struct window *w);
/* Feeds one record (in seq order). Returns why the fit restarted, or WIN_RS_NONE. */
enum win_reset win_add(struct window *w, const struct plog_rec *r);
/* Aggregates held, at most WIN_CAP. */
size_t win_len(const struct window *w);
/* i-th held aggregate, 0 = oldest held. i < win_len(). */
const struct pm_agg *win_at(const struct window *w, size_t i);
/* Held aggregates that belong to the current fit (the newest ones). */
size_t win_fit_len(const struct window *w);
const char *win_reset_name(enum win_reset r);

#endif /* PLANTMON_WINDOW_H */
