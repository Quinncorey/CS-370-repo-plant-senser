/* agg.c: see agg.h */
#include <string.h>

#include "agg.h"

/* a / b rounded half away from zero; b > 0. */
static int64_t div_round(int64_t a, int64_t b)
{
	return a >= 0 ? (a + b / 2) / b : -((-a + b / 2) / b);
}

void agg_reset(struct agg_window *w)
{
	memset(w, 0, sizeof(*w));
}

void agg_add_soil(struct agg_window *w, int16_t raw)
{
	if (w->soil_n == UINT8_MAX)
		return;  /* can't happen at 10 reads a window; keeps n honest if it ever did */
	if (w->soil_n == 0 || raw < w->soil_min)
		w->soil_min = raw;
	if (w->soil_n == 0 || raw > w->soil_max)
		w->soil_max = raw;
	w->soil_sum += raw;
	w->soil_n++;
}

void agg_add_bme(struct agg_window *w, int16_t temp, uint16_t rh)
{
	if (w->bme_n == UINT8_MAX)
		return;
	w->temp_sum += temp;
	w->rh_sum += rh;
	w->bme_n++;
}

enum agg_soil agg_close(const struct agg_window *w, const struct plant_profile *cal,
			uint32_t mono_s, struct pm_agg *out, int32_t *mean_raw)
{
	int32_t lo = cal->raw_dry < cal->raw_wet ? cal->raw_dry : cal->raw_wet;
	int32_t hi = cal->raw_dry < cal->raw_wet ? cal->raw_wet : cal->raw_dry;
	int32_t span = hi - lo;                   /* > 0: schema forbids raw_dry == raw_wet */
	int32_t margin = span * AGG_RANGE_MARGIN_PCT / 100;
	enum agg_soil v = AGG_SOIL_OK;
	int64_t spread;

	memset(out, 0, sizeof(*out));
	out->mono_s = mono_s;
	out->n = w->soil_n;
	*mean_raw = 0;

	if (w->soil_n == 0) {
		v = AGG_SOIL_MISSING;
	} else {
		*mean_raw = (int32_t)div_round(w->soil_sum, w->soil_n);
		out->soil = (uint16_t)(plantdb_moisture_pct(cal, *mean_raw) * 100.0 + 0.5);
		spread = div_round((int64_t)(w->soil_max - w->soil_min) * 10000, span);
		out->soil_spread = (uint16_t)(spread > 10000 ? 10000 : spread);
		if (w->soil_min <= AGG_RAIL_LO || w->soil_max >= AGG_RAIL_HI ||
		    *mean_raw < lo - margin || *mean_raw > hi + margin)
			v = AGG_SOIL_RANGE;
		else if (w->soil_n >= 2 && w->soil_min == w->soil_max)
			v = AGG_SOIL_FLAT;
	}
	if (v != AGG_SOIL_OK)
		out->flags |= PS_F_SOIL_INVALID;

	if (w->bme_n == 0) {
		out->flags |= PS_F_BME_INVALID;
	} else {
		out->temp = (int16_t)div_round(w->temp_sum, w->bme_n);
		out->rh = (uint16_t)div_round(w->rh_sum, w->bme_n);
	}
	return v;
}
