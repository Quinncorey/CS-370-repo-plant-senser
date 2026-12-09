/* test_oled_text.c: pm_status -> D1 line for the Pico's OLED (ui/oled_text.c)
 *
 * usage: test_oled_text
 * Every frame is fed back through the Pico's own parser (pico/d1.c), so a line
 * the Pico would drop fails here. Checks: every state x label x silent x age
 * parses and keeps its SYNTH/REPLAY label; WAITING before the first push; NO DATA
 * when silent; faults override the state (as on the LED); each row's wording;
 * long, '|'-holding, non-ASCII and unterminated names; extreme field values;
 * a buffer too small.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdint.h>
#include <string.h>

#include "check.h"
#include "d1.h"
#include "oled_text.h"
#include "plantmon_uapi.h"

static struct pm_status mk(uint8_t state, uint8_t reason)
{
	struct pm_status st;

	memset(&st, 0, sizeof(st));
	st.magic = PM_STATUS_MAGIC;
	st.version = PM_STATUS_VERSION;
	st.kind = PM_PUSH_PERIODIC;
	st.state = state;
	st.reason = reason;
	st.sensors_ok = PM_SENS_SOIL | PM_SENS_BME;
	st.soil = 3100;          /* 31 % */
	st.temp = 2241;          /* 22.4 C */
	st.rh = 4105;            /* 41 % */
	st.drying_rate = -180;   /* -1.8 %/h */
	st.time_to_threshold_s = 14 * 3600;
	strcpy(st.plant_name, "Basil");
	strcpy(st.species, "Ocimum basilicum");
	return st;
}

/* Builds the frame and parses it back as the Pico would. 0, or -1 (counted). */
static int frame(int have, int silent, const struct pm_status *st, uint32_t age,
                 struct d1_frame *f)
{
	char line[D1_LINE_MAX + 16];
	int n = pm_oled_frame(have, silent, st, age, line, sizeof(line));

	REQUIRE(n > 0 && (size_t)n == strlen(line));
	REQUIRE(n <= D1_LINE_MAX);
	REQUIRE(line[n - 1] == '\n');
	line[n - 1] = '\0';
	REQUIRE(d1_parse(line, f) == 1);
	return 0;
}

static int sweep(void)
{
	static const uint8_t flags[] = { 0, PS_F_SYNTH, PS_F_REPLAY, PS_F_SYNTH | PS_F_REPLAY };
	static const uint32_t ages[] = { 0, 59, 60, 3599, 3600, 359999, 360000, UINT32_MAX };
	struct d1_frame f;

	for (uint8_t s = PM_ST_NOT_READY; s <= PM_ST_SENSOR_FAULT; s++)
		for (size_t i = 0; i < sizeof(flags); i++)
			for (int silent = 0; silent <= 1; silent++)
				for (size_t a = 0; a < sizeof(ages) / sizeof(ages[0]); a++) {
					struct pm_status st = mk(s, s == PM_ST_SENSOR_FAULT ? PM_RS_PROBE : PM_RS_NONE);

					st.flags = flags[i];
					REQUIRE(frame(1, silent, &st, ages[a], &f) == 0);
					if (flags[i] & PS_F_SYNTH)
						CHECK(strstr(f.row[5], "[SYNTH]") != NULL);
					if (flags[i] & PS_F_REPLAY)
						CHECK(strstr(f.row[5], "[REPLAY]") != NULL);
					if (!flags[i])
						CHECK(strchr(f.row[5], '[') == NULL);
				}
	return 0;
}

static int states(void)
{
	static const struct { uint8_t state; const char *big; } want[] = {
		{ PM_ST_NOT_READY, "NOT READY" }, { PM_ST_OK, "OK" },
		{ PM_ST_WATER_SOON, "WATER SOON" }, { PM_ST_WATER_NOW, "WATER NOW" },
		{ PM_ST_OVERWATERED, "TOO WET" }, { PM_ST_ENV_WARNING, "CHECK AIR" },
		{ PM_ST_SENSOR_FAULT, "FAULT" },
	};
	struct pm_status st = mk(PM_ST_OK, PM_RS_NONE);
	struct d1_frame f;
	char line[D1_LINE_MAX];

	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		st = mk(want[i].state, PM_RS_NONE);
		REQUIRE(frame(1, 0, &st, 12, &f) == 0);
		CHECK(strcmp(f.row[0], want[i].big) == 0);
	}

	/* Before the first push: st not read (garbage state is fine). */
	st.state = 200;
	REQUIRE(frame(0, 0, &st, 0, &f) == 0);
	CHECK(strcmp(f.row[0], "WAITING") == 0);
	CHECK(strcmp(f.row[2], "Waiting for analyzer") == 0);
	CHECK(f.row[1][0] == '\0' && f.row[5][0] == '\0');

	/* Unknown state with have set: refused, nothing sent. */
	CHECK(pm_oled_frame(1, 0, &st, 0, line, sizeof(line)) == -1);

	/* Silent: NO DATA, stale values not shown, label kept. */
	st = mk(PM_ST_WATER_SOON, PM_RS_NONE);
	st.flags = PS_F_REPLAY;
	REQUIRE(frame(1, 1, &st, 300, &f) == 0);
	CHECK(strcmp(f.row[0], "NO DATA") == 0);
	CHECK(strcmp(f.row[1], "Basil") == 0);
	CHECK(strcmp(f.row[2], "Analyzer silent") == 0);
	CHECK(f.row[3][0] == '\0' && f.row[4][0] == '\0');
	CHECK(strcmp(f.row[5], "5 min ago [REPLAY]") == 0);
	return 0;
}

static int faults(void)
{
	struct pm_status st;
	struct d1_frame f;

	/* A storage fault wins over a calm state, as on the LED. */
	st = mk(PM_ST_OK, PM_RS_NONE);
	st.faults = PM_FAULT_STORAGE;
	REQUIRE(frame(1, 0, &st, 5, &f) == 0);
	CHECK(strcmp(f.row[0], "FAULT") == 0);
	CHECK(strcmp(f.row[2], "Storage fault") == 0);

	st = mk(PM_ST_SENSOR_FAULT, PM_RS_PROBE);
	st.sensors_ok = PM_SENS_BME;
	REQUIRE(frame(1, 0, &st, 5, &f) == 0);
	CHECK(strcmp(f.row[2], "Soil probe fault") == 0);
	CHECK(strcmp(f.row[3], "Soil -- probe fault") == 0);
	CHECK(strcmp(f.row[4], "22.4C 41%RH") == 0);

	st = mk(PM_ST_SENSOR_FAULT, PM_RS_BME);
	st.sensors_ok = PM_SENS_SOIL;
	REQUIRE(frame(1, 0, &st, 5, &f) == 0);
	CHECK(strcmp(f.row[2], "BME280 fault") == 0);
	CHECK(strcmp(f.row[4], "Air -- BME280 fault") == 0);

	st = mk(PM_ST_SENSOR_FAULT, PM_RS_STALE);
	REQUIRE(frame(1, 0, &st, 5, &f) == 0);
	CHECK(strcmp(f.row[2], "No new data") == 0);
	st = mk(PM_ST_SENSOR_FAULT, PM_RS_STORAGE);
	REQUIRE(frame(1, 0, &st, 5, &f) == 0);
	CHECK(strcmp(f.row[2], "Storage fault") == 0);
	return 0;
}

static int rows(void)
{
	static const struct { uint32_t ttt; const char *want; } fc[] = {
		{ PM_TTT_NONE, "No forecast yet" }, { 0, "Water now" }, { 1800, "Water in <1 h" },
		{ 3600, "Water in ~1 h" }, { 14 * 3600, "Water in ~14 h" },
		{ 48 * 3600 - 1, "Water in ~48 h" }, { 48 * 3600, "Water in ~2 d" },
		{ 5 * 86400 + 3600, "Water in ~5 d" }, { PM_TTT_NONE - 1, "Water in ~49710 d" },
	};
	static const struct { uint32_t age; const char *want; } ag[] = {
		{ 0, "0s ago" }, { 59, "59s ago" }, { 60, "1 min ago" }, { 3599, "59 min ago" },
		{ 3600, "1 h ago" }, { 359999, "99 h ago" }, { 360000, "99+ h ago" },
	};
	struct pm_status st;
	struct d1_frame f;

	for (size_t i = 0; i < sizeof(fc) / sizeof(fc[0]); i++) {
		st = mk(PM_ST_OK, PM_RS_NONE);
		st.time_to_threshold_s = fc[i].ttt;
		REQUIRE(frame(1, 0, &st, 0, &f) == 0);
		CHECK(strcmp(f.row[2], fc[i].want) == 0);
	}
	for (size_t i = 0; i < sizeof(ag) / sizeof(ag[0]); i++) {
		st = mk(PM_ST_OK, PM_RS_NONE);
		REQUIRE(frame(1, 0, &st, ag[i].age, &f) == 0);
		CHECK(strcmp(f.row[5], ag[i].want) == 0);
	}

	st = mk(PM_ST_WATER_SOON, PM_RS_TOO_DRY);
	REQUIRE(frame(1, 0, &st, 12, &f) == 0);
	CHECK(strcmp(f.row[1], "Basil") == 0);
	CHECK(strcmp(f.row[2], "Water in ~14 h") == 0);
	CHECK(strcmp(f.row[3], "Soil 31% -1.8/h") == 0);
	CHECK(strcmp(f.row[4], "22.4C 41%RH") == 0);
	CHECK(strcmp(f.row[5], "12s ago") == 0);

	st.drying_rate = 0;
	st.temp = -512;
	REQUIRE(frame(1, 0, &st, 12, &f) == 0);
	CHECK(strcmp(f.row[3], "Soil 31%") == 0);
	CHECK(strcmp(f.row[4], "-5.1C 41%RH") == 0);
	st.drying_rate = 250;
	REQUIRE(frame(1, 0, &st, 12, &f) == 0);
	CHECK(strcmp(f.row[3], "Soil 31% +2.5/h") == 0);

	st = mk(PM_ST_ENV_WARNING, PM_RS_TEMP);
	REQUIRE(frame(1, 0, &st, 12, &f) == 0);
	CHECK(strcmp(f.row[4], "22.4C 41%RH temp!") == 0);
	st.reason = PM_RS_HUMIDITY;
	REQUIRE(frame(1, 0, &st, 12, &f) == 0);
	CHECK(strcmp(f.row[4], "22.4C 41%RH RH!") == 0);

	/* Both labels don't fit beside the age: the age goes, the labels stay. */
	st = mk(PM_ST_OK, PM_RS_NONE);
	st.flags = PS_F_SYNTH | PS_F_REPLAY;
	REQUIRE(frame(1, 0, &st, 3599, &f) == 0);
	CHECK(strcmp(f.row[5], "[SYNTH][REPLAY]") == 0);
	st.flags = PS_F_SYNTH;
	REQUIRE(frame(1, 0, &st, 3599, &f) == 0);
	CHECK(strcmp(f.row[5], "59 min ago [SYNTH]") == 0);
	return 0;
}

static int names(void)
{
	struct pm_status st = mk(PM_ST_OK, PM_RS_NONE);
	struct d1_frame f;

	memset(st.plant_name, 'N', sizeof(st.plant_name));  /* 64 bytes, no NUL */
	REQUIRE(frame(1, 0, &st, 0, &f) == 0);
	CHECK(strlen(f.row[1]) == D1_ROW_MAX);

	strcpy(st.plant_name, "a|b\x01" "c\xc3\xa9");
	REQUIRE(frame(1, 0, &st, 0, &f) == 0);
	CHECK(strcmp(f.row[1], "a?b?c??") == 0);

	st.plant_name[0] = '\0';  /* no name: the species */
	REQUIRE(frame(1, 0, &st, 0, &f) == 0);
	CHECK(strcmp(f.row[1], "Ocimum basilicum") == 0);
	return 0;
}

static int extremes(void)
{
	struct pm_status st = mk(PM_ST_ENV_WARNING, PM_RS_TEMP);
	struct d1_frame f;
	char line[D1_LINE_MAX + 16];
	int n;

	st.soil = UINT16_MAX;
	st.temp = INT16_MIN;
	st.rh = UINT16_MAX;
	st.drying_rate = INT32_MIN;
	st.time_to_threshold_s = PM_TTT_NONE - 1;
	st.flags = PS_F_SYNTH | PS_F_REPLAY;
	memset(st.plant_name, '~', sizeof(st.plant_name));
	REQUIRE(frame(1, 0, &st, UINT32_MAX, &f) == 0);
	CHECK(strcmp(f.row[3], "Soil 655% -1000.0/h") == 0);
	CHECK(strcmp(f.row[4], "-327.7C 655%RH temp!") == 0);
	st.drying_rate = INT32_MAX;
	REQUIRE(frame(1, 0, &st, UINT32_MAX, &f) == 0);
	CHECK(strcmp(f.row[3], "Soil 655% +1000.0/h") == 0);

	/* Too small a buffer: -1, never a cut line. */
	n = pm_oled_frame(1, 0, &st, 0, line, sizeof(line));
	REQUIRE(n > 0);
	CHECK(pm_oled_frame(1, 0, &st, 0, line, (size_t)n) == -1);
	CHECK(pm_oled_frame(1, 0, &st, 0, line, 0) == -1);
	CHECK(pm_oled_frame(1, 0, &st, 0, line, (size_t)n + 1) == n);
	return 0;
}

int main(void)
{
	sweep();
	states();
	faults();
	rows();
	names();
	extremes();
	CHECK_DONE("test_oled_text");
}
