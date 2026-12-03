/* window.c: see window.h */
#include <string.h>

#include "window.h"

void win_init(struct window *w)
{
	memset(w, 0, sizeof(*w));
}

static uint16_t rec_boot(const struct plog_rec *r)
{
	if (r->flags & PLOG_F_GAP)
		return r->gap.boot;
	if (r->flags & PLOG_F_EVENT)
		return r->ev.boot;
	return r->agg.boot;
}

static uint8_t rec_flags(const struct plog_rec *r)
{
	if (r->flags & PLOG_F_GAP)
		return r->gap.flags;
	if (r->flags & PLOG_F_EVENT)
		return r->ev.flags;
	return r->agg.flags;
}

/* Valid soil this far above the fit's 5 min minimum: someone watered. */
static int watered(const struct window *w, const struct pm_agg *a)
{
	uint64_t k = w->total;
	uint32_t lowest = UINT32_MAX;

	if (a->flags & PS_F_SOIL_INVALID)
		return 0;
	while (k > w->fit_from && w->total - k < WIN_CAP) {
		const struct pm_agg *p = &w->a[--k % WIN_CAP];

		if (a->mono_s - p->mono_s > WIN_JUMP_LOOKBACK_S)
			break;
		if (!(p->flags & PS_F_SOIL_INVALID) && p->soil < lowest)
			lowest = p->soil;
	}
	return lowest != UINT32_MAX && (uint32_t)a->soil >= lowest + WIN_JUMP;
}

enum win_reset win_add(struct window *w, const struct plog_rec *r)
{
	enum win_reset why = WIN_RS_NONE;
	uint16_t boot = rec_boot(r);

	/* Most specific cause first; one record restarts the fit at most once. */
	if (w->have_seq && r->seq != w->next_seq)
		why = WIN_RS_SEQ_JUMP;
	else if ((r->flags & PLOG_F_EVENT) && r->ev.kind == PM_EV_BOOT)
		why = WIN_RS_BOOT;
	else if (w->have_boot && boot != w->boot)
		why = WIN_RS_BOOT;
	else if ((r->flags & PLOG_F_EVENT) && r->ev.kind == PM_EV_BUTTON)
		why = WIN_RS_BUTTON;
	else if (!(r->flags & (PLOG_F_GAP | PLOG_F_EVENT)) && w->total > w->fit_from &&
		 r->agg.mono_s < w->a[(w->total - 1) % WIN_CAP].mono_s)
		why = WIN_RS_TIME_BACK;
	else if (!(r->flags & (PLOG_F_GAP | PLOG_F_EVENT)) && watered(w, &r->agg))
		why = WIN_RS_WATERING;

	w->next_seq = r->seq + 1;
	w->have_seq = 1;
	w->boot = boot;
	w->have_boot = 1;
	w->newest_flags = rec_flags(r);
	w->recs++;

	if (why != WIN_RS_NONE) {
		w->fit_from = w->total;
		w->resets++;
	}
	if (r->flags & PLOG_F_GAP) {
		w->gap_recs++;
		w->gap_lost += r->gap.lost;
	} else if (r->flags & PLOG_F_EVENT) {
		w->events++;
	} else {
		w->a[w->total % WIN_CAP] = r->agg;
		w->total++;
		w->aggs++;
	}
	return why;
}

size_t win_len(const struct window *w)
{
	return w->total < WIN_CAP ? (size_t)w->total : WIN_CAP;
}

const struct pm_agg *win_at(const struct window *w, size_t i)
{
	return &w->a[(w->total - win_len(w) + i) % WIN_CAP];
}

size_t win_fit_len(const struct window *w)
{
	uint64_t n = w->total - w->fit_from;

	return n < win_len(w) ? (size_t)n : win_len(w);
}

const char *win_reset_name(enum win_reset r)
{
	switch (r) {
	case WIN_RS_NONE:      return "none";
	case WIN_RS_BUTTON:    return "button";
	case WIN_RS_BOOT:      return "boot";
	case WIN_RS_SEQ_JUMP:  return "seq_jump";
	case WIN_RS_TIME_BACK: return "time_back";
	case WIN_RS_WATERING:  return "watering";
	}
	return "?";
}
