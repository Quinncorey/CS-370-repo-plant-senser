/* test_synth.c: -S generator is deterministic, in range, never flat, waters once a cycle,
 * and its windows pass agg_close() like real ones */
#include "agg.h"
#include "check.h"
#include "synth.h"

#define DRY 20000
#define WET 10000   /* capacitive: lower when wet */

int main(void)
{
	static const struct plant_profile cal = { .calibrated = 1, .raw_dry = DRY, .raw_wet = WET };
	struct synth a, b;
	struct synth_tick ta, tb;
	struct agg_window w;
	struct pm_agg rec;
	int32_t mean;
	int same = 1, watered = 0, bme = 0, flat = 0;
	int16_t lo = INT16_MAX, hi = INT16_MIN, temp_max = INT16_MIN;
	int32_t first_sum = 0, last_sum = 0;

	/* Same seed, same sequence; another seed differs somewhere. */
	synth_init(&a, 42, 600, DRY, WET);
	synth_init(&b, 42, 600, DRY, WET);
	for (int i = 0; i < 1000; i++) {
		synth_next(&a, &ta);
		synth_next(&b, &tb);
		same &= ta.soil_raw == tb.soil_raw && ta.temp == tb.temp && ta.watered == tb.watered;
	}
	CHECK(same);
	synth_init(&a, 42, 600, DRY, WET);
	synth_init(&b, 43, 600, DRY, WET);
	same = 1;
	for (int i = 0; i < 100; i++) {
		synth_next(&a, &ta);
		synth_next(&b, &tb);
		same &= ta.soil_raw == tb.soil_raw;
	}
	CHECK(!same);

	/* Three 600-tick cycles (+ the 3 watering ticks): soil stays between 85 % and 20 %
	 * of span (+- noise), dries over each cycle, is watered exactly 3 times. */
	synth_init(&a, 7, 600, DRY, WET);
	for (int i = 0; i < 3 * 600 + 1; i++) {
		synth_next(&a, &ta);
		if (i == 0)
			CHECK(!ta.watered);  /* starts wet, no event */
		if (ta.watered) {
			watered++;
			CHECK(ta.soil_raw <= 11500 + SYNTH_NOISE);  /* back to 85 % */
		}
		lo = ta.soil_raw < lo ? ta.soil_raw : lo;
		hi = ta.soil_raw > hi ? ta.soil_raw : hi;
		if (i < 10)
			first_sum += ta.soil_raw;
		if (i >= 590 && i < 600)
			last_sum += ta.soil_raw;
		bme += ta.have_bme;
		if (ta.have_bme) {
			CHECK(ta.temp >= SYNTH_TEMP_MID - SYNTH_TEMP_AMP && ta.temp <= SYNTH_TEMP_MID + SYNTH_TEMP_AMP);
			CHECK(ta.rh >= SYNTH_RH_MID - SYNTH_RH_AMP && ta.rh <= SYNTH_RH_MID + SYNTH_RH_AMP);
		}
		if (i < 600 && ta.temp > temp_max)
			temp_max = ta.temp;
	}
	CHECK(watered == 3);
	CHECK(lo >= 11500 - SYNTH_NOISE && hi <= 18000 + SYNTH_NOISE);  /* 85 % .. 20 % of span */
	CHECK(last_sum > first_sum);   /* wet-low probe: raw rises as it dries */
	CHECK(temp_max == SYNTH_TEMP_MID + SYNTH_TEMP_AMP);  /* peak at mid-cycle */
	CHECK(bme == (3 * 600 + 1 + SYNTH_BME_EVERY - 1) / SYNTH_BME_EVERY);

	/* Never flat: 10 000 windows of 10 reads, none with all reads equal. */
	synth_init(&a, 1, 600, DRY, WET);
	for (int win = 0; win < 10000; win++) {
		int16_t mn = INT16_MAX, mx = INT16_MIN;

		for (int i = 0; i < 10; i++) {
			synth_next(&a, &ta);
			mn = ta.soil_raw < mn ? ta.soil_raw : mn;
			mx = ta.soil_raw > mx ? ta.soil_raw : mx;
		}
		flat += mn == mx;
	}
	CHECK(flat == 0);

	/* A synth window is a valid window: agg_close says OK, both sensors present. */
	synth_init(&a, 9, 600, DRY, WET);
	agg_reset(&w);
	for (int i = 0; i < 10; i++) {
		synth_next(&a, &ta);
		agg_add_soil(&w, ta.soil_raw);
		if (ta.have_bme)
			agg_add_bme(&w, ta.temp, ta.rh);
	}
	CHECK(agg_close(&w, &cal, 10, &rec, &mean) == AGG_SOIL_OK);
	CHECK(rec.flags == 0 && rec.n == 10 && rec.soil > 8000);  /* ~85 % at the start */

	/* cycle < 2 behaves as 2: watered every other tick. */
	synth_init(&a, 3, 0, DRY, WET);
	watered = 0;
	for (int i = 0; i < 10; i++) {
		synth_next(&a, &ta);
		watered += ta.watered;
	}
	CHECK(watered == 4);  /* ticks 2, 4, 6, 8 */

	CHECK_DONE("test_synth");
}
