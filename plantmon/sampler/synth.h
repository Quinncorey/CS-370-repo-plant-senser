/* synth.h: deterministic synthetic readings for -S (no hardware)
 *
 * One drying cycle lasts `cycle` 1 Hz ticks: soil starts at SYNTH_WET_PCT of the
 * pot's calibrated span and dries in a straight line to SYNTH_DRY_PCT; the next
 * tick it is "watered" back to SYNTH_WET_PCT and synth_next() reports watered = 1
 * (the sampler queues a button event for it). Each soil read gets +-SYNTH_NOISE raw
 * counts of seeded xorshift noise, so a healthy window is never flat. Temperature
 * follows a triangle wave of +-SYNTH_TEMP_AMP around SYNTH_TEMP_MID over the cycle,
 * RH the opposite one (integers only: no libm). A BME280 reading comes only on
 * every SYNTH_BME_EVERY-th tick, like the real chip's cadence. Soil values are raw
 * ADC counts inside raw_dry..raw_wet, so they meet the same agg_close() checks as
 * real reads. The caller labels everything PS_F_SYNTH.
 */
#ifndef PLANTMON_SYNTH_H
#define PLANTMON_SYNTH_H

#include <stdint.h>

#define SYNTH_WET_PCT    85
#define SYNTH_DRY_PCT    20
#define SYNTH_NOISE      3       /* raw counts, +- */
#define SYNTH_TEMP_MID   2200    /* 0.01 C */
#define SYNTH_TEMP_AMP   300
#define SYNTH_RH_MID     5000    /* 0.01 %RH */
#define SYNTH_RH_AMP     1000
#define SYNTH_BME_EVERY  5u

struct synth {
	uint64_t rng;              /* xorshift64 state, never 0 */
	uint32_t tick;             /* ticks into the current cycle */
	uint32_t total;            /* ticks since synth_init */
	uint32_t cycle;            /* ticks per drying cycle, >= 2 */
	int32_t  raw_dry, raw_wet; /* the pot's calibration */
};

struct synth_tick {
	int16_t  soil_raw;
	int      have_bme;         /* temp/rh valid on this tick */
	int16_t  temp;             /* 0.01 C */
	uint16_t rh;               /* 0.01 %RH */
	int      watered;          /* soil just jumped back to wet */
};

/* cycle < 2 is treated as 2; seed 0 is replaced by a fixed non-zero seed. */
void synth_init(struct synth *s, uint64_t seed, uint32_t cycle,
		int32_t raw_dry, int32_t raw_wet);
void synth_next(struct synth *s, struct synth_tick *out);

#endif /* PLANTMON_SYNTH_H */
