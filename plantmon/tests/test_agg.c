/* test_agg.c: 10 s window math, units, and soil validity verdicts */
#include <string.h>

#include "agg.h"
#include "check.h"

/* Capacitive probe: reads lower when wet. Span 10000, 5 % margin = 500. */
static const struct plant_profile wet_low = { .calibrated = 1, .raw_dry = 20000, .raw_wet = 10000 };
static const struct plant_profile wet_high = { .calibrated = 1, .raw_dry = 10000, .raw_wet = 20000 };

static void fill(struct agg_window *w, const int16_t *raw, int n)
{
	agg_reset(w);
	for (int i = 0; i < n; i++)
		agg_add_soil(w, raw[i]);
}

/* 10 reads alternating base-d / base+d: mean exactly base, spread 2d. */
static void around(int16_t *raw, int base, int d)
{
	for (int i = 0; i < 10; i++)
		raw[i] = (int16_t)(i % 2 ? base + d : base - d);
}

int main(void)
{
	int16_t raw[10];
	struct agg_window w;
	struct pm_agg a;
	int32_t mean;

	/* Normal window: halfway between dry and wet = 50.00 %, spread 10 raw = 0.10 %. */
	around(raw, 15000, 5);
	fill(&w, raw, 10);
	agg_add_bme(&w, 2500, 5000);
	agg_add_bme(&w, 2510, 5010);
	CHECK(agg_close(&w, &wet_low, 1234, &a, &mean) == AGG_SOIL_OK);
	CHECK(mean == 15000 && a.soil == 5000 && a.soil_spread == 10 && a.n == 10);
	CHECK(a.temp == 2505 && a.rh == 5005);
	CHECK(a.mono_s == 1234 && a.flags == 0 && a.boot == 0);

	/* Same reads, probe that reads higher when wet: also 50 %. */
	CHECK(agg_close(&w, &wet_high, 1234, &a, &mean) == AGG_SOIL_OK && a.soil == 5000);

	/* 12500 raw: 75 % wet for the wet-low probe, 25 % for the wet-high one. */
	around(raw, 12500, 1);
	fill(&w, raw, 10);
	agg_close(&w, &wet_low, 1, &a, &mean);
	CHECK(a.soil == 7500);
	agg_close(&w, &wet_high, 1, &a, &mean);
	CHECK(a.soil == 2500);

	/* No BME280 reading: only the BME flag; soil still fine. */
	around(raw, 15000, 5);
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_OK);
	CHECK(a.flags == PS_F_BME_INVALID && a.temp == 0 && a.rh == 0);

	/* No soil read at all: missing, soil invalid, n 0. */
	agg_reset(&w);
	agg_add_bme(&w, 2000, 4000);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_MISSING);
	CHECK(a.flags == PS_F_SOIL_INVALID && a.n == 0 && a.soil == 0 && mean == 0);
	CHECK(a.temp == 2000 && a.rh == 4000);

	/* Flat: 10 identical reads. One read alone is not "flat". */
	around(raw, 15000, 0);
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_FLAT);
	CHECK(a.flags & PS_F_SOIL_INVALID);
	fill(&w, raw, 1);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_OK);

	/* Range: inside the 5 % margin is fine (clamped to 0 %), beyond it is not. */
	around(raw, 20400, 1);
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_OK && a.soil == 0);
	around(raw, 20600, 1);
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_RANGE && mean == 20600);

	/* Range beats flat: stuck at full scale. One rail read in a good window: range. */
	around(raw, 32767, 0);
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_RANGE);
	around(raw, 15000, 5);
	raw[3] = 0;
	fill(&w, raw, 10);
	CHECK(agg_close(&w, &wet_low, 1, &a, &mean) == AGG_SOIL_RANGE);

	/* Negative means round half away from zero: (-105 + -110) / 2 = -107.5 -> -108. */
	agg_reset(&w);
	agg_add_bme(&w, -105, 100);
	agg_add_bme(&w, -110, 101);
	agg_close(&w, &wet_low, 1, &a, &mean);
	CHECK(a.temp == -108 && a.rh == 101);  /* 100.5 -> 101 */

	CHECK_DONE("test_agg");
}
