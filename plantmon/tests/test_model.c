/* test_model.c: the drying model on made-up curves (no sensors, no sockets)
 *
 * Each case builds a window from a curve whose true slope and threshold crossing
 * are known, runs model_run(), and checks the rate, forecast and state.
 */
#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "model.h"
#include "proto.h"

static struct window w;  /* 138 KB: not on the stack */
static uint64_t seq;
static const struct model_params K = MODEL_PARAMS_DEFAULT;
/* pothos from species_seed.sql: 30-70 %, 15-30 C, 30-70 % RH */
static const struct model_profile P = {
	.soil_min = 3000, .soil_max = 7000, .temp_min = 1500, .temp_max = 3000,
	.rh_min = 3000, .rh_max = 7000,
};

static void reset(void)
{
	win_init(&w);
	seq = 0;
}

static void add(uint32_t mono_s, double soil, uint8_t flags)
{
	struct plog_rec r;

	memset(&r, 0, sizeof(r));
	r.seq = seq++;
	r.agg.boot = 1;
	r.agg.mono_s = mono_s;
	r.agg.soil = (uint16_t)(soil + 0.5);
	r.agg.temp = 2200;
	r.agg.rh = 5000;
	r.agg.flags = flags;
	r.agg.n = 10;
	win_add(&w, &r);
}

/* hours of a straight line from start, rate in 0.01 % per hour, one point per 10 s */
static uint32_t line(double start, double rate_h, double hours)
{
	uint32_t t = 0;

	for (; t <= (uint32_t)(hours * 3600); t += 10)
		add(t, start + rate_h * t / 3600.0, 0);
	return t - 10;
}

static int near(double got, double want, double tol)
{
	return got >= want - tol && got <= want + tol;
}

/* 60 % drying at 0.5 %/h for 6 h -> 57 %; 27 points to 30 % = 54 h. */
static void test_clean_line(void)
{
	struct model_out o;

	reset();
	line(6000, -50, 6);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.ready);
	CHECK(o.drying_rate == -50);
	CHECK(near(o.time_to_threshold_s, 54 * 3600.0, 60));
	CHECK(o.state == PM_ST_OK);
	CHECK(o.soil == 5700);
	CHECK(o.sensors_ok == (PM_SENS_SOIL | PM_SENS_BME));
}

/* Same line plus +-80 deterministic noise: the fit still lands within 5 %. */
static void test_noisy_line(void)
{
	struct model_out o;
	uint32_t x = 12345;

	reset();
	for (uint32_t t = 0; t <= 6 * 3600; t += 10) {
		x = x * 1103515245u + 12345u;
		add(t, 6000 - 50.0 * t / 3600.0 + (double)((x >> 16) % 161) - 80, 0);
	}
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.ready);
	CHECK(near(o.drying_rate, -50, 2));
	CHECK(near(o.time_to_threshold_s, 54 * 3600.0, 54 * 3600.0 * 0.05));
}

/* 2 h of data is not enough: NOT_READY, no forecast. */
static void test_too_short(void)
{
	struct model_out o;

	reset();
	line(6000, -50, 2);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(!o.ready);
	CHECK(o.state == PM_ST_NOT_READY);
	CHECK(o.time_to_threshold_s == PM_TTT_NONE);
	CHECK(o.drying_rate == 0);
}

/* 4 h but only 70 % valid (probe faults): NOT_READY; 90 % valid: ready, unbiased. */
static void test_valid_fraction(void)
{
	struct model_out o;
	uint32_t i = 0;

	reset();
	for (uint32_t t = 0; t <= 4 * 3600; t += 10, i++)
		add(t, (i % 10 < 3) ? 100 : 6000 - 50.0 * t / 3600.0,
		    (i % 10 < 3) ? PS_F_SOIL_INVALID : 0);
	add(4 * 3600 + 10, 5800, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(!o.ready);
	CHECK(o.state == PM_ST_NOT_READY);

	reset();
	i = 0;
	for (uint32_t t = 0; t <= 4 * 3600; t += 10, i++)
		add(t, (i % 10 == 0) ? 100 : 6000 - 50.0 * t / 3600.0,
		    (i % 10 == 0) ? PS_F_SOIL_INVALID : 0);
	add(4 * 3600 + 10, 6000 - 50.0 * (4 * 3600 + 10) / 3600.0, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.ready);
	CHECK(o.drying_rate == -50);  /* the 100s were skipped, not fitted */
	CHECK(o.flags & PS_F_SOIL_INVALID);
}

/* Only the last 12 h count: 8 h at -200/h then 12 h at -50/h fits -50. */
static void test_window_12h(void)
{
	struct model_out o;
	uint32_t t;

	reset();
	for (t = 0; t <= 8 * 3600; t += 10)
		add(t, 9000 - 200.0 * t / 3600.0, 0);
	for (; t <= 20 * 3600; t += 10)
		add(t, 7400 - 50.0 * (t - 8 * 3600) / 3600.0, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.drying_rate == -50);
	CHECK(o.fit_span_s <= 12 * 3600);
}

/* Forecast under 24 h: WATER_SOON. 40 % at -100/h -> 10 h left. */
static void test_water_soon(void)
{
	struct model_out o;

	reset();
	line(4400, -100, 4);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_WATER_SOON && o.reason == PM_RS_TOO_DRY);
	CHECK(near(o.time_to_threshold_s, 10 * 3600.0, 60));
}

/* Not drying (flat) with enough data: OK, no forecast, not NOT_READY. */
static void test_flat(void)
{
	struct model_out o;

	reset();
	line(5000, 0, 4);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.ready);
	CHECK(o.state == PM_ST_OK);
	CHECK(o.time_to_threshold_s == PM_TTT_NONE);
}

static void test_thresholds(void)
{
	struct model_out o;

	reset();
	line(3400, -50, 4);              /* ends at 32 % ... */
	add(4 * 3600 + 10, 2950, 0);     /* ... then below 30 % */
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_WATER_NOW && o.reason == PM_RS_TOO_DRY);

	reset();
	add(0, 7500, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_OVERWATERED && o.reason == PM_RS_TOO_WET);
}

static void test_env(void)
{
	struct model_out o;
	struct plog_rec r;

	reset();
	line(6000, -50, 4);
	memset(&r, 0, sizeof(r));
	r.seq = seq++;
	r.agg.boot = 1;
	r.agg.mono_s = 4 * 3600 + 10;
	r.agg.soil = 5800;
	r.agg.temp = 3400;               /* 34 C, pothos max 30 */
	r.agg.rh = 5000;
	win_add(&w, &r);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_ENV_WARNING && o.reason == PM_RS_TEMP);

	/* the same heat with the BME280 marked invalid: no ENV call on bad data */
	r.seq = seq++;
	r.agg.mono_s += 10;
	r.agg.flags = PS_F_BME_INVALID;
	win_add(&w, &r);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_OK);
	CHECK(o.sensors_ok == PM_SENS_SOIL);
}

/* Faults win over everything, and a probe fault makes no watering call. */
static void test_faults(void)
{
	struct model_out o;

	reset();
	line(3400, -50, 4);
	add(4 * 3600 + 10, 100, PS_F_SOIL_INVALID);  /* reads "dry", but invalid */
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.state == PM_ST_SENSOR_FAULT && o.reason == PM_RS_PROBE);
	CHECK(!(o.sensors_ok & PM_SENS_SOIL));

	model_run(&w, &P, &K, 31, 0, &o);
	CHECK(o.state == PM_ST_SENSOR_FAULT && o.reason == PM_RS_STALE);
	model_run(&w, &P, &K, 30, 0, &o);
	CHECK(o.reason != PM_RS_STALE);

	model_run(&w, &P, &K, 0, PM_STORE_F_IO_FAULT, &o);
	CHECK(o.state == PM_ST_SENSOR_FAULT && o.reason == PM_RS_STORAGE);
	CHECK(o.faults & PM_FAULT_STORAGE);
}

/* No data at all: NOT_READY, not a fault. */
static void test_empty(void)
{
	struct model_out o;

	reset();
	model_run(&w, &P, &K, 1000, 0, &o);
	CHECK(o.state == PM_ST_NOT_READY);
	CHECK(o.time_to_threshold_s == PM_TTT_NONE);
}

/* Watering restarts the fit: the wet part alone is fitted, NOT_READY until 3 h. */
static void test_after_watering(void)
{
	struct model_out o;
	uint32_t t, t1;

	reset();
	for (t = 0; t <= 10 * 3600; t += 10)
		add(t, 5000 - 100.0 * t / 3600.0, 0);
	for (uint32_t i = 1; i <= 6; i++)               /* soak to ~70 % over a minute */
		add(t + 10 * i, 4000 + 500.0 * i, 0);
	t1 = t + 60;
	for (t = t1 + 10; t <= t1 + 3600; t += 10)      /* 1 h of drying after */
		add(t, 6900 - 50.0 * (t - t1) / 3600.0, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(w.resets >= 1);
	CHECK(o.state == PM_ST_NOT_READY);

	for (; t <= t1 + 4 * 3600; t += 10)
		add(t, 6900 - 50.0 * (t - t1) / 3600.0, 0);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK(o.ready);
	CHECK(near(o.drying_rate, -50, 3));             /* not dragged by the old -100 */
}

/* SYNTH and REPLAY flags reach the output. */
static void test_flags(void)
{
	struct model_out o;

	reset();
	add(0, 5000, PS_F_SYNTH | PS_F_REPLAY);
	model_run(&w, &P, &K, 0, 0, &o);
	CHECK((o.flags & (PS_F_SYNTH | PS_F_REPLAY)) == (PS_F_SYNTH | PS_F_REPLAY));
	CHECK(strcmp(model_state_name(PM_ST_WATER_SOON), "WATER_SOON") == 0);
	CHECK(strcmp(model_reason_name(PM_RS_STALE), "stale") == 0);
}

int main(void)
{
	test_clean_line();
	test_noisy_line();
	test_too_short();
	test_valid_fraction();
	test_window_12h();
	test_water_soon();
	test_flat();
	test_thresholds();
	test_env();
	test_faults();
	test_empty();
	test_after_watering();
	test_flags();
	CHECK_DONE("test_model");
}
