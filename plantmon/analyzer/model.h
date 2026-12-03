/* model.h: drying-rate fit, time-to-threshold forecast and plant state (pure function)
 *
 * No I/O, no clock, no allocation: everything comes in through model_run()'s
 * arguments, so tests can feed made-up curves. All the "intelligence" is here and
 * it is ours (CLAUDE.md graded boundary: no LLM, no pretrained model, no network).
 *
 * Units follow the record (pm_agg): soil 0.01 % of range, temp 0.01 C, rh 0.01 % RH.
 *
 * 1. Fit: least squares of soil vs mono_s over the aggregates of the current fit
 *    (window.h: since the last restart) that are within the last window_s of the
 *    newest one, skipping PS_F_SOIL_INVALID. slope -> drying_rate (per hour).
 * 2. Ready: the valid points span >= min_span_s AND number >= min_valid_pct % of
 *    the aggregates expected over that span (one per agg_period_s).
 * 3. Forecast (ready, drying): seconds until the fitted line reaches the species
 *    minimum, from the fitted value at the newest point (smoother than the last
 *    raw reading). Already at/below the minimum: 0. Not drying: none.
 * 4. State, first match wins:
 *      no aggregate yet                    NOT_READY
 *      store IO fault                      SENSOR_FAULT / STORAGE
 *      no new aggregate for > stale_s      SENSOR_FAULT / STALE
 *      newest soil invalid                 SENSOR_FAULT / PROBE (no watering call)
 *      newest soil <= species min          WATER_NOW / TOO_DRY
 *      newest soil >  species max          OVERWATERED / TOO_WET
 *      BME valid, temp or rh out of range  ENV_WARNING / TEMP | HUMIDITY
 *      not ready                           NOT_READY
 *      forecast < soon_s                   WATER_SOON / TOO_DRY
 *      otherwise (incl. not drying)        OK
 */
#ifndef PLANTMON_MODEL_H
#define PLANTMON_MODEL_H

#include <stdint.h>

#include "window.h"

/* Ruled 2026-10-24 (plan header); compiled in until plantmon.conf exists. */
struct model_params {
	uint32_t window_s;        /* slope window W */
	uint32_t min_span_s;      /* minimum data since watering for a forecast */
	uint32_t min_valid_pct;   /* of the expected aggregates over that span */
	uint32_t agg_period_s;    /* one aggregate per this many seconds */
	uint32_t soon_s;          /* WATER_SOON below this forecast */
	uint32_t stale_s;         /* SENSOR_FAULT/STALE after this long with nothing new */
};
#define MODEL_PARAMS_DEFAULT { \
	.window_s = 12 * 3600, .min_span_s = 3 * 3600, .min_valid_pct = 80, \
	.agg_period_s = 10, .soon_s = 24 * 3600, .stale_s = 30 }

/* Species limits in record units (plantdb doubles x 100). */
struct model_profile {
	uint16_t soil_min, soil_max;
	int16_t  temp_min, temp_max;
	uint16_t rh_min, rh_max;
};

struct model_out {
	uint8_t  state, reason;     /* enum pm_state, enum pm_reason */
	uint8_t  sensors_ok;        /* PM_SENS_* from the newest aggregate */
	uint8_t  faults;            /* PM_FAULT_* */
	uint8_t  flags;             /* PS_F_* OR'd over the newest + the fitted aggregates */
	uint16_t soil, rh;          /* newest aggregate */
	int16_t  temp;
	int      ready;             /* enough data for a forecast */
	int32_t  drying_rate;       /* 0.01 % of range per hour; 0 when not ready */
	uint32_t time_to_threshold_s; /* PM_TTT_NONE: no forecast */
	uint32_t fit_points;        /* valid points in the fit */
	uint32_t fit_span_s;
};

/*
 * data_age_s: seconds since the newest aggregate arrived, on the caller's clock
 * (never compared with mono_s, so replayed recording time is fine).
 * store_status: PM_STORE_F_* from the newest doorbell.
 */
void model_run(const struct window *w, const struct model_profile *p,
	       const struct model_params *k, uint32_t data_age_s, uint8_t store_status,
	       struct model_out *out);

const char *model_state_name(uint8_t state);
const char *model_reason_name(uint8_t reason);

#endif /* PLANTMON_MODEL_H */
