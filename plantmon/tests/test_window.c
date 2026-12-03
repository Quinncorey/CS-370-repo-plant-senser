/* test_window.c: the analyzer's 24 h window and its fit-restart rules (made-up records) */
#include <string.h>

#include "check.h"
#include "window.h"

static struct window w;  /* 138 KB: not on the stack */
static uint64_t seq;

static struct plog_rec agg(uint16_t boot, uint32_t mono_s, uint16_t soil)
{
	struct plog_rec r;

	memset(&r, 0, sizeof(r));
	r.seq = seq++;
	r.agg.boot = boot;
	r.agg.mono_s = mono_s;
	r.agg.soil = soil;
	return r;
}

static struct plog_rec event(uint16_t boot, uint8_t kind)
{
	struct plog_rec r;

	memset(&r, 0, sizeof(r));
	r.seq = seq++;
	r.flags = PLOG_F_EVENT;
	r.ev.boot = boot;
	r.ev.kind = kind;
	return r;
}

static struct plog_rec gap(uint16_t boot, uint32_t lost)
{
	struct plog_rec r;

	memset(&r, 0, sizeof(r));
	r.seq = seq++;
	r.flags = PLOG_F_GAP;
	r.gap.boot = boot;
	r.gap.lost = lost;
	return r;
}

static void reset(void)
{
	win_init(&w);
	seq = 0;
}

static void test_plain_run(void)
{
	struct plog_rec r;

	reset();
	for (uint32_t i = 0; i < 100; i++) {
		r = agg(1, 10 * i, (uint16_t)(5000 - i));
		CHECK(win_add(&w, &r) == WIN_RS_NONE);
	}
	CHECK(win_len(&w) == 100);
	CHECK(win_fit_len(&w) == 100);
	CHECK(win_at(&w, 0)->soil == 5000);
	CHECK(win_at(&w, 99)->soil == 4901);
	CHECK(w.next_seq == 100);
	CHECK(w.resets == 0);
}

/* More than 24 h: only the newest WIN_CAP are held, oldest first. */
static void test_wraps(void)
{
	struct plog_rec r;

	reset();
	for (uint32_t i = 0; i < WIN_CAP + 500; i++) {
		r = agg(1, 10 * i, (uint16_t)(i % 10000));
		win_add(&w, &r);
	}
	CHECK(win_len(&w) == WIN_CAP);
	CHECK(win_fit_len(&w) == WIN_CAP);
	CHECK(win_at(&w, 0)->mono_s == 10 * 500);
	CHECK(win_at(&w, WIN_CAP - 1)->mono_s == 10 * (WIN_CAP + 499));
}

static void test_button(void)
{
	struct plog_rec r;

	reset();
	for (uint32_t i = 0; i < 10; i++) {
		r = agg(1, 10 * i, 3000);
		win_add(&w, &r);
	}
	r = event(1, PM_EV_BUTTON);
	CHECK(win_add(&w, &r) == WIN_RS_BUTTON);
	CHECK(win_fit_len(&w) == 0);       /* the event itself holds no aggregate */
	r = agg(1, 100, 6000);
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
	CHECK(win_fit_len(&w) == 1);
	CHECK(win_len(&w) == 11);          /* history before the press is still held */
	CHECK(w.events == 1);
}

static void test_boot(void)
{
	struct plog_rec r;

	reset();
	r = event(1, PM_EV_BOOT);
	CHECK(win_add(&w, &r) == WIN_RS_BOOT);
	for (uint32_t i = 0; i < 5; i++) {
		r = agg(1, 1000 + 10 * i, 3000);
		CHECK(win_add(&w, &r) == WIN_RS_NONE);
	}
	/* new boot number, mono_s back near 0, no BOOT event (e.g. it was lost) */
	r = agg(2, 30, 2900);
	CHECK(win_add(&w, &r) == WIN_RS_BOOT);
	CHECK(win_fit_len(&w) == 1);
}

static void test_seq_jump(void)
{
	struct plog_rec r;

	reset();
	for (uint32_t i = 0; i < 5; i++) {
		r = agg(1, 10 * i, 3000);
		win_add(&w, &r);
	}
	seq += 64;  /* power-cut SEQ_GAP */
	r = agg(1, 60, 3000);
	CHECK(win_add(&w, &r) == WIN_RS_SEQ_JUMP);
	CHECK(w.next_seq == r.seq + 1);
	CHECK(win_fit_len(&w) == 1);
}

static void test_time_back(void)
{
	struct plog_rec r;

	reset();
	for (uint32_t i = 0; i < 5; i++) {
		r = agg(1, 5000 + 10 * i, 3000);
		win_add(&w, &r);
	}
	r = agg(1, 100, 3000);  /* same boot, earlier time: a replay restarted */
	CHECK(win_add(&w, &r) == WIN_RS_TIME_BACK);
	r = agg(1, 110, 3000);
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
	CHECK(win_fit_len(&w) == 2);
}

/* Ring overrun loses points but not time: no restart, just counted. */
static void test_gap_record(void)
{
	struct plog_rec r;

	reset();
	r = agg(1, 0, 3000);
	win_add(&w, &r);
	r = gap(1, 7);
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
	r = agg(1, 80, 2990);
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
	CHECK(w.gap_recs == 1 && w.gap_lost == 7);
	CHECK(win_fit_len(&w) == 2);
}

static void test_flags(void)
{
	struct plog_rec r;

	reset();
	r = agg(1, 0, 3000);
	r.agg.flags = PS_F_SYNTH;
	win_add(&w, &r);
	CHECK(w.newest_flags == PS_F_SYNTH);
	r = agg(1, 10, 3000);
	r.agg.flags = PS_F_REPLAY | PS_F_SOIL_INVALID;
	win_add(&w, &r);
	CHECK(w.newest_flags == (PS_F_REPLAY | PS_F_SOIL_INVALID));
	CHECK(strcmp(win_reset_name(WIN_RS_SEQ_JUMP), "seq_jump") == 0);
}

static void test_watering(void)
{
	struct plog_rec r;
	int fired = 0;

	/* Drying with +-50 noise: never 10 points above the 5 min minimum. */
	reset();
	for (uint32_t i = 0; i < 360; i++) {
		r = agg(1, 10 * i, (uint16_t)(4000 - i + (i % 2 ? 50 : -50)));
		CHECK(win_add(&w, &r) == WIN_RS_NONE);
	}
	/* A slow soak: +250 per window from 3640, crosses +1000 within 5 min. */
	for (uint32_t i = 0; i < 6; i++) {
		r = agg(1, 3600 + 10 * i, (uint16_t)(3640 + 250 * i));
		if (win_add(&w, &r) == WIN_RS_WATERING)
			fired++;
	}
	CHECK(fired >= 1);
	CHECK(w.fit_from > 0);

	/* A rise of 10 points spread over an hour is not watering. */
	reset();
	for (uint32_t i = 0; i < 360; i++) {
		r = agg(1, 10 * i, (uint16_t)(3000 + 3 * i));
		CHECK(win_add(&w, &r) == WIN_RS_NONE);
	}

	/* A spike on an invalid reading is not watering. */
	reset();
	r = agg(1, 0, 3000);
	win_add(&w, &r);
	r = agg(1, 10, 9000);
	r.agg.flags = PS_F_SOIL_INVALID;
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
	r = agg(1, 20, 3000);
	CHECK(win_add(&w, &r) == WIN_RS_NONE);
}

int main(void)
{
	test_plain_run();
	test_wraps();
	test_button();
	test_boot();
	test_seq_jump();
	test_time_back();
	test_gap_record();
	test_flags();
	test_watering();
	CHECK_DONE("test_window");
}
