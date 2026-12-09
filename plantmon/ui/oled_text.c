/* oled_text.c: pm_status -> one D1 line (see oled_text.h; format: pico/d1.h) */
#define _POSIX_C_SOURCE 200809L  /* strnlen */

#include <stdio.h>
#include <string.h>

#include "d1.h"
#include "oled_text.h"
#include "plantmon_uapi.h"

/* Rows are built to fit D1_ROW_MAX and checked before sending (pm_oled_frame); the
 * buffers have room to spare so snprintf can be seen never to cut one. */
typedef char row_t[48];

/* The state in at most D1_BIG_MAX characters, or NULL for an unknown state. */
static const char *big_word(const struct pm_status *st)
{
	if (st->state == PM_ST_SENSOR_FAULT || (st->faults & PM_FAULT_STORAGE))
		return "FAULT";
	switch (st->state) {
	case PM_ST_NOT_READY:   return "NOT READY";
	case PM_ST_OK:          return "OK";
	case PM_ST_WATER_SOON:  return "WATER SOON";
	case PM_ST_WATER_NOW:   return "WATER NOW";
	case PM_ST_OVERWATERED: return "TOO WET";
	case PM_ST_ENV_WARNING: return "CHECK AIR";
	default:                return NULL;
	}
}

/* Why it's FAULT, in at most D1_ROW_MAX characters. */
static const char *fault_text(const struct pm_status *st)
{
	if (st->state == PM_ST_SENSOR_FAULT) {
		switch (st->reason) {
		case PM_RS_PROBE:   return "Soil probe fault";
		case PM_RS_BME:     return "BME280 fault";
		case PM_RS_STORAGE: return "Storage fault";
		case PM_RS_STALE:   return "No new data";
		default:            break;
		}
	}
	if (st->faults & PM_FAULT_STORAGE)
		return "Storage fault";
	return "Sensor fault";
}

/* The name (or the species if it has none), cut to fit; undrawable bytes and '|'
 * become '?'. The fields may lack a NUL, so at most PM_NAME_LEN bytes are read. */
static void put_name(row_t o, const struct pm_status *st)
{
	const char *s = st->plant_name[0] ? st->plant_name : st->species;
	size_t n = strnlen(s, PM_NAME_LEN);

	if (n > D1_ROW_MAX)
		n = D1_ROW_MAX;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];

		o[i] = (c < 0x20 || c > 0x7E || c == '|') ? '?' : (char)c;
	}
	o[n] = '\0';
}

static void put_forecast(row_t o, uint32_t ttt)
{
	if (ttt == PM_TTT_NONE)
		snprintf(o, sizeof(row_t), "No forecast yet");
	else if (ttt == 0)
		snprintf(o, sizeof(row_t), "Water now");
	else if (ttt < 3600)
		snprintf(o, sizeof(row_t), "Water in <1 h");
	else if (ttt < 48u * 3600)
		snprintf(o, sizeof(row_t), "Water in ~%lu h", (unsigned long)((ttt + 1800) / 3600));
	else
		snprintf(o, sizeof(row_t), "Water in ~%lu d", (unsigned long)((ttt / 2 + 21600) / 43200));
}

/* x in hundredths -> "[-]I.T" (tenths, rounded half away from zero) appended to o. */
static void put_tenths(char *o, size_t cap, long long x)
{
	long long a = x < 0 ? -x : x, t = (a + 5) / 10;

	snprintf(o, cap, "%s%lld.%lld", x < 0 && t > 0 ? "-" : "", t / 10, t % 10);
}

static void put_soil(row_t o, const struct pm_status *st)
{
	char rate[12];
	long long r = st->drying_rate;

	if (!(st->sensors_ok & PM_SENS_SOIL)) {
		snprintf(o, sizeof(row_t), "Soil -- probe fault");
		return;
	}
	if (r > 99999)
		r = 99999;
	if (r < -99999)
		r = -99999;
	if (r == 0) {
		snprintf(o, sizeof(row_t), "Soil %u%%", (unsigned)((st->soil + 50u) / 100u));
		return;
	}
	put_tenths(rate, sizeof(rate), r);
	snprintf(o, sizeof(row_t), "Soil %u%% %s%s/h", (unsigned)((st->soil + 50u) / 100u),
	         r > 0 ? "+" : "", rate);
}

static void put_air(row_t o, const struct pm_status *st)
{
	char t[12];
	const char *flag = "";

	if (!(st->sensors_ok & PM_SENS_BME)) {
		snprintf(o, sizeof(row_t), "Air -- BME280 fault");
		return;
	}
	if (st->state == PM_ST_ENV_WARNING)
		flag = st->reason == PM_RS_TEMP ? " temp!" : st->reason == PM_RS_HUMIDITY ? " RH!" : "";
	put_tenths(t, sizeof(t), st->temp);
	snprintf(o, sizeof(row_t), "%sC %u%%RH%s", t, (unsigned)((st->rh + 50u) / 100u), flag);
}

/* "12s ago [SYNTH]"; the label always, the age only if both fit. */
static void put_age(row_t o, uint32_t age_s, uint8_t flags)
{
	char age[12];
	const char *label = (flags & PS_F_SYNTH) && (flags & PS_F_REPLAY) ? "[SYNTH][REPLAY]"
	                  : (flags & PS_F_SYNTH) ? "[SYNTH]"
	                  : (flags & PS_F_REPLAY) ? "[REPLAY]" : "";

	if (age_s < 60)
		snprintf(age, sizeof(age), "%lus ago", (unsigned long)age_s);
	else if (age_s < 3600)
		snprintf(age, sizeof(age), "%lu min ago", (unsigned long)(age_s / 60));
	else if (age_s < 100u * 3600)
		snprintf(age, sizeof(age), "%lu h ago", (unsigned long)(age_s / 3600));
	else
		snprintf(age, sizeof(age), "99+ h ago");
	if (!*label)
		snprintf(o, sizeof(row_t), "%s", age);
	else if (strlen(age) + 1 + strlen(label) <= D1_ROW_MAX)
		snprintf(o, sizeof(row_t), "%s %s", age, label);
	else
		snprintf(o, sizeof(row_t), "%s", label);
}

int pm_oled_frame(int have, int silent, const struct pm_status *st, uint32_t age_s,
                  char *out, size_t cap)
{
	row_t r[D1_ROWS - 1];
	const char *big;
	int n;

	memset(r, 0, sizeof(r));
	if (!have) {
		big = "WAITING";
		snprintf(r[1], sizeof(r[1]), "Waiting for analyzer");
	} else {
		big = silent ? "NO DATA" : big_word(st);
		if (!big)
			return -1;
		put_name(r[0], st);
		if (silent) {
			snprintf(r[1], sizeof(r[1]), "Analyzer silent");
		} else {
			if (!strcmp(big, "FAULT"))
				snprintf(r[1], sizeof(r[1]), "%s", fault_text(st));
			else
				put_forecast(r[1], st->time_to_threshold_s);
			put_soil(r[2], st);
			put_air(r[3], st);
		}
		put_age(r[4], age_s, st->flags);
	}
	/* Every row was built to fit; checked anyway so a mistake can't reach the Pico. */
	if (strlen(big) > D1_BIG_MAX)
		return -1;
	for (int i = 0; i < D1_ROWS - 1; i++)
		if (strlen(r[i]) > D1_ROW_MAX || strchr(r[i], '|'))
			return -1;
	n = snprintf(out, cap, "D1|%s|%s|%s|%s|%s|%s\n", big, r[0], r[1], r[2], r[3], r[4]);
	return n < 0 || (size_t)n >= cap ? -1 : n;
}
