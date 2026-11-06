/* status_text.c: pm_status -> words (see status_text.h) */
#define _POSIX_C_SOURCE 200809L  /* strnlen */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "plantmon_uapi.h"
#include "status_text.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static const char *const state_names[] = {
	[PM_ST_NOT_READY]    = "NOT_READY",
	[PM_ST_OK]           = "OK",
	[PM_ST_WATER_SOON]   = "WATER_SOON",
	[PM_ST_WATER_NOW]    = "WATER_NOW",
	[PM_ST_OVERWATERED]  = "OVERWATERED",
	[PM_ST_ENV_WARNING]  = "ENV_WARNING",
	[PM_ST_SENSOR_FAULT] = "SENSOR_FAULT",
};

static const char *const reason_texts[] = {
	[PM_RS_NONE]     = "",
	[PM_RS_TOO_DRY]  = "too dry",
	[PM_RS_TOO_WET]  = "too wet",
	[PM_RS_TEMP]     = "temperature out of range",
	[PM_RS_HUMIDITY] = "humidity out of range",
	[PM_RS_PROBE]    = "probe fault",
	[PM_RS_BME]      = "BME280 fault",
	[PM_RS_STORAGE]  = "storage fault",
	[PM_RS_STALE]    = "no new data",
};

const char *pm_state_name(unsigned state)
{
	return state < COUNT(state_names) ? state_names[state] : NULL;
}

const char *pm_reason_text(unsigned reason)
{
	return reason < COUNT(reason_texts) ? reason_texts[reason] : NULL;
}

const char *pm_status_check(const void *buf, size_t len)
{
	struct pm_status st;

	if (len != sizeof(st))
		return "wrong size";
	memcpy(&st, buf, sizeof(st));
	if (st.magic != PM_STATUS_MAGIC)
		return "wrong magic";
	if (st.version != PM_STATUS_VERSION)
		return "wrong version";
	if (st.kind < PM_PUSH_SNAPSHOT || st.kind > PM_PUSH_EVENT)
		return "unknown kind";
	if (!pm_state_name(st.state))
		return "unknown state";
	if (!pm_reason_text(st.reason))
		return "unknown reason";
	return NULL;
}

struct line {
	char *p;
	size_t cap, n;
	int over;   /* something didn't fit: the whole line is refused */
};

static void add(struct line *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(struct line *l, const char *fmt, ...)
{
	va_list ap;
	int r;

	if (l->over)
		return;
	va_start(ap, fmt);
	r = vsnprintf(l->p + l->n, l->cap - l->n, fmt, ap);
	va_end(ap);
	if (r < 0 || (size_t)r >= l->cap - l->n)
		l->over = 1;
	else
		l->n += (size_t)r;
}

int pm_status_line(const struct pm_status *st, char *out, size_t cap)
{
	struct line l = { .p = out, .cap = cap, .over = cap == 0 };
	const char *reason = pm_reason_text(st->reason);
	uint32_t ttt = st->time_to_threshold_s;

	add(&l, "%.*s (%.*s): ",
	    (int)strnlen(st->plant_name, PM_NAME_LEN), st->plant_name,
	    (int)strnlen(st->species, PM_NAME_LEN), st->species);
	if (st->sensors_ok & PM_SENS_SOIL) {
		add(&l, "soil %.1f%%", st->soil / 100.0);
		if (st->drying_rate != 0)
			add(&l, ", %s %.1f%%/h", st->drying_rate < 0 ? "drying" : "wetting",
			    (st->drying_rate < 0 ? -st->drying_rate : st->drying_rate) / 100.0);
	} else {
		add(&l, "soil -- (probe fault)");
	}
	if (st->sensors_ok & PM_SENS_BME)
		add(&l, ", %.1f C, %.0f%% RH", st->temp / 100.0, st->rh / 100.0);
	else
		add(&l, ", temp/RH -- (BME280 fault)");
	if (ttt == PM_TTT_NONE)
		add(&l, ", no forecast");
	else if (ttt == 0)
		add(&l, ", at threshold now");
	else if (ttt < 3600)
		add(&l, ", <1 h to threshold");
	else
		add(&l, ", ~%.0f h to threshold", ttt / 3600.0);
	add(&l, ", %s", pm_state_name(st->state));
	if (*reason)
		add(&l, " (%s)", reason);
	if ((st->faults & PM_FAULT_STORAGE) && st->reason != PM_RS_STORAGE)
		add(&l, ", STORAGE FAULT");
	if (st->data_age_s >= 60)
		add(&l, ", data %u min old", (unsigned)(st->data_age_s / 60));
	if (st->flags & PS_F_SYNTH)
		add(&l, " [SYNTH]");
	if (st->flags & PS_F_REPLAY)
		add(&l, " [REPLAY]");
	return l.over ? -1 : (int)l.n;
}
