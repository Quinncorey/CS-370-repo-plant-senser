/* agg.h: one 10 s window of 1 Hz readings -> one pm_agg (pure: no I/O, no clock)
 *
 * T1 adds each successful soil read and each BME280 reading; at the window's end
 * agg_close() fills a pm_agg and says whether its soil part is usable, checked in
 * this order:
 *   AGG_SOIL_MISSING  no soil read succeeded (T1 already logged ADC_TIMEOUT)
 *   AGG_SOIL_RANGE    a read at an ADC rail, or the mean outside the calibrated
 *                     dry..wet span widened by AGG_RANGE_MARGIN_PCT on each side
 *   AGG_SOIL_FLAT     >= 2 reads, all identical (probe stuck or disconnected)
 * (range before flat: a probe stuck at a rail is flat too, and range says more.)
 * Any of these sets PS_F_SOIL_INVALID; the record is still sent so the analyzer
 * can say "probe fault". A window with no BME280 reading sets PS_F_BME_INVALID.
 * boot and PS_F_TIME_UNSYNCED are left for the store to stamp.
 */
#ifndef PLANTMON_AGG_H
#define PLANTMON_AGG_H

#include <stdint.h>

#include "plantdb.h"         /* struct plant_profile, plantdb_moisture_pct */
#include "plantmon_uapi.h"

#define AGG_RAIL_LO           0      /* raw <= this: input at or below ground */
#define AGG_RAIL_HI           32767  /* raw >= this: ADC full scale */
#define AGG_RANGE_MARGIN_PCT  5

enum agg_soil { AGG_SOIL_OK, AGG_SOIL_MISSING, AGG_SOIL_RANGE, AGG_SOIL_FLAT };

struct agg_window {
	int64_t  soil_sum;
	int16_t  soil_min, soil_max;
	uint8_t  soil_n;
	int32_t  temp_sum;   /* 0.01 C */
	uint32_t rh_sum;     /* 0.01 %RH */
	uint8_t  bme_n;
};

void agg_reset(struct agg_window *w);
void agg_add_soil(struct agg_window *w, int16_t raw);
void agg_add_bme(struct agg_window *w, int16_t temp, uint16_t rh);

/* Closes w into *out (mono_s = window end) using cal->raw_dry/raw_wet. Returns the
 * soil verdict; *mean_raw gets the rounded mean raw value (0 if missing) for the log. */
enum agg_soil agg_close(const struct agg_window *w, const struct plant_profile *cal,
			uint32_t mono_s, struct pm_agg *out, int32_t *mean_raw);

#endif /* PLANTMON_AGG_H */
