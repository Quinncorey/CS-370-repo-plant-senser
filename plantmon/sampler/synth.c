/* synth.c: see synth.h */
#include "synth.h"

static uint64_t xorshift64(uint64_t *x)
{
	*x ^= *x << 13;
	*x ^= *x >> 7;
	*x ^= *x << 17;
	return *x;
}

/* -1000..+1000 over one cycle: -1000 at the start, +1000 at mid-cycle, back down. */
static int32_t triangle(uint32_t p, uint32_t cycle)
{
	uint32_t half = cycle / 2;

	if (p < half)
		return -1000 + (int32_t)((int64_t)2000 * p / half);
	return 1000 - (int32_t)((int64_t)2000 * (p - half) / (cycle - half));
}

void synth_init(struct synth *s, uint64_t seed, uint32_t cycle,
		int32_t raw_dry, int32_t raw_wet)
{
	s->rng = seed ? seed : 0x9E3779B97F4A7C15ull;
	s->tick = 0;
	s->total = 0;
	s->cycle = cycle < 2 ? 2 : cycle;
	s->raw_dry = raw_dry;
	s->raw_wet = raw_wet;
}

void synth_next(struct synth *s, struct synth_tick *out)
{
	int64_t pct100, raw;
	int32_t tri;

	out->watered = 0;
	if (s->tick == s->cycle) {  /* end of the dry-down: water it */
		s->tick = 0;
		out->watered = 1;
	}
	/* 0.01 % of span: WET at tick 0 down to DRY at tick cycle-1 */
	pct100 = SYNTH_WET_PCT * 100 -
		 (int64_t)(SYNTH_WET_PCT - SYNTH_DRY_PCT) * 100 * s->tick / (s->cycle - 1);
	raw = s->raw_dry + ((int64_t)s->raw_wet - s->raw_dry) * pct100 / 10000;
	raw += (int64_t)(xorshift64(&s->rng) % (2 * SYNTH_NOISE + 1)) - SYNTH_NOISE;
	out->soil_raw = (int16_t)(raw < INT16_MIN ? INT16_MIN : raw > INT16_MAX ? INT16_MAX : raw);

	out->have_bme = s->total % SYNTH_BME_EVERY == 0;
	tri = triangle(s->total % s->cycle, s->cycle);
	out->temp = (int16_t)(SYNTH_TEMP_MID + SYNTH_TEMP_AMP * tri / 1000);
	out->rh = (uint16_t)(SYNTH_RH_MID - SYNTH_RH_AMP * tri / 1000);

	s->tick++;
	s->total++;
}
