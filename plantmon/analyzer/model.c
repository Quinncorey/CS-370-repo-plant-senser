/* model.c: see model.h */
#include <math.h>
#include <string.h>

#include "model.h"
#include "proto.h"

struct fit {
	uint32_t n, span_s;
	double slope;     /* 0.01 % of range per second */
	double at_newest; /* fitted soil at the newest valid point */
	uint8_t flags;
};

/* Least squares over the current fit's valid points within k->window_s of the newest. */
static void fit_line(const struct window *w, const struct model_params *k, struct fit *f)
{
	size_t len = win_len(w), fit = win_fit_len(w);
	uint32_t newest_t, t0 = 0, t_last = 0;
	double st = 0, ss = 0, stt = 0, sts = 0;

	memset(f, 0, sizeof(*f));
	if (fit == 0)
		return;
	newest_t = win_at(w, len - 1)->mono_s;
	for (size_t i = len - fit; i < len; i++) {
		const struct pm_agg *a = win_at(w, i);
		double t, s;

		if (newest_t - a->mono_s > k->window_s)  /* window.h: mono_s never goes back within a fit */
			continue;
		f->flags |= a->flags;
		if (a->flags & PS_F_SOIL_INVALID)
			continue;
		if (f->n == 0)
			t0 = a->mono_s;
		t_last = a->mono_s;
		t = (double)(a->mono_s - t0);  /* relative time keeps the sums well-conditioned */
		s = (double)a->soil;
		st += t;
		ss += s;
		stt += t * t;
		sts += t * s;
		f->n++;
	}
	if (f->n < 2)
		return;
	f->span_s = t_last - t0;
	{
		double n = (double)f->n, den = n * stt - st * st;

		if (den <= 0)
			return;
		f->slope = (n * sts - st * ss) / den;
		f->at_newest = (ss - f->slope * st) / n + f->slope * (double)f->span_s;
	}
}

static int fit_ready(const struct fit *f, const struct model_params *k)
{
	uint64_t expected;

	if (f->n < 2 || f->span_s < k->min_span_s)
		return 0;
	expected = (uint64_t)f->span_s / k->agg_period_s + 1;
	return (uint64_t)f->n * 100 >= expected * k->min_valid_pct;
}

static void set(struct model_out *o, uint8_t state, uint8_t reason)
{
	o->state = state;
	o->reason = reason;
}

void model_run(const struct window *w, const struct model_profile *p,
	       const struct model_params *k, uint32_t data_age_s, uint8_t store_status,
	       struct model_out *o)
{
	const struct pm_agg *newest;
	struct fit f;
	int soil_ok, bme_ok;

	memset(o, 0, sizeof(*o));
	o->time_to_threshold_s = PM_TTT_NONE;
	if (store_status & PM_STORE_F_IO_FAULT)
		o->faults |= PM_FAULT_STORAGE;
	if (win_len(w) == 0) {
		set(o, PM_ST_NOT_READY, PM_RS_NONE);
		return;
	}
	newest = win_at(w, win_len(w) - 1);
	soil_ok = !(newest->flags & PS_F_SOIL_INVALID);
	bme_ok = !(newest->flags & PS_F_BME_INVALID);
	o->soil = newest->soil;
	o->temp = newest->temp;
	o->rh = newest->rh;
	o->sensors_ok = (soil_ok ? PM_SENS_SOIL : 0) | (bme_ok ? PM_SENS_BME : 0);

	fit_line(w, k, &f);
	o->flags = f.flags | newest->flags;
	o->fit_points = f.n;
	o->fit_span_s = f.span_s;
	o->ready = fit_ready(&f, k);
	if (o->ready) {
		double rate_h = f.slope * 3600.0;

		o->drying_rate = (int32_t)lround(rate_h);
		if (f.at_newest <= (double)p->soil_min) {
			o->time_to_threshold_s = 0;
		} else if (f.slope < 0) {
			double secs = (f.at_newest - (double)p->soil_min) / -f.slope;

			o->time_to_threshold_s = secs >= (double)(PM_TTT_NONE - 1)
				? PM_TTT_NONE - 1 : (uint32_t)lround(secs);
		}
	}

	if (o->faults & PM_FAULT_STORAGE)
		set(o, PM_ST_SENSOR_FAULT, PM_RS_STORAGE);
	else if (data_age_s > k->stale_s)
		set(o, PM_ST_SENSOR_FAULT, PM_RS_STALE);
	else if (!soil_ok)
		set(o, PM_ST_SENSOR_FAULT, PM_RS_PROBE);
	else if (newest->soil <= p->soil_min)
		set(o, PM_ST_WATER_NOW, PM_RS_TOO_DRY);
	else if (newest->soil > p->soil_max)
		set(o, PM_ST_OVERWATERED, PM_RS_TOO_WET);
	else if (bme_ok && (newest->temp < p->temp_min || newest->temp > p->temp_max))
		set(o, PM_ST_ENV_WARNING, PM_RS_TEMP);
	else if (bme_ok && (newest->rh < p->rh_min || newest->rh > p->rh_max))
		set(o, PM_ST_ENV_WARNING, PM_RS_HUMIDITY);
	else if (!o->ready)
		set(o, PM_ST_NOT_READY, PM_RS_NONE);
	else if (o->time_to_threshold_s < k->soon_s)
		set(o, PM_ST_WATER_SOON, PM_RS_TOO_DRY);
	else
		set(o, PM_ST_OK, PM_RS_NONE);
}

const char *model_state_name(uint8_t state)
{
	switch (state) {
	case PM_ST_NOT_READY:    return "NOT_READY";
	case PM_ST_OK:           return "OK";
	case PM_ST_WATER_SOON:   return "WATER_SOON";
	case PM_ST_WATER_NOW:    return "WATER_NOW";
	case PM_ST_OVERWATERED:  return "OVERWATERED";
	case PM_ST_ENV_WARNING:  return "ENV_WARNING";
	case PM_ST_SENSOR_FAULT: return "SENSOR_FAULT";
	}
	return "?";
}

const char *model_reason_name(uint8_t reason)
{
	switch (reason) {
	case PM_RS_NONE:     return "none";
	case PM_RS_TOO_DRY:  return "too_dry";
	case PM_RS_TOO_WET:  return "too_wet";
	case PM_RS_TEMP:     return "temp";
	case PM_RS_HUMIDITY: return "humidity";
	case PM_RS_PROBE:    return "probe";
	case PM_RS_BME:      return "bme";
	case PM_RS_STORAGE:  return "storage";
	case PM_RS_STALE:    return "stale";
	}
	return "?";
}
