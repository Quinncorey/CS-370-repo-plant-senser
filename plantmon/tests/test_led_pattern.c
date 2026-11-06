/* test_led_pattern.c: the ruled LED patterns (led.c), with made-up times
 *
 * usage: test_led_pattern
 * Checks led_pick for every state and fault, led_labeled, and for each pattern the
 * on-time and the number of rising edges over one period, sampled every 1 ms; then
 * the SYNTH/REPLAY overlay on SOLID and on BLIP_10S. Also the dry-run output and an
 * open of a chip that doesn't exist (off-Pi: the LED_UNAVAILABLE path).
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <string.h>

#include "check.h"
#include "led.h"
#include "plantmon_uapi.h"

#define T0 60000u   /* a multiple of every period (200, 2000, 3000, 10000, 30000) */

static struct pm_status with(uint8_t state, uint8_t faults, uint8_t flags)
{
	struct pm_status st;

	memset(&st, 0, sizeof(st));
	st.state = state;
	st.faults = faults;
	st.flags = flags;
	return st;
}

/* Over [T0, T0 + len): ms the LED is on, and how many times it turns on. */
static void measure(enum led_pattern p, int labeled, unsigned len, unsigned *on, unsigned *rises)
{
	int prev = led_level(p, labeled, T0 - 1);

	*on = *rises = 0;
	for (unsigned t = T0; t < T0 + len; t++) {
		int l = led_level(p, labeled, t);

		*on += (unsigned)l;
		*rises += (unsigned)(l && !prev);
		prev = l;
	}
}

static int test_pick(void)
{
	struct pm_status st;

	st = with(PM_ST_OK, 0, 0);
	CHECK(led_pick(0, 0, &st) == LED_BLIP_2S);           /* no push yet: not dark */
	CHECK(led_pick(1, 1, &st) == LED_FAST);              /* silence wins over OK */
	CHECK(led_pick(1, 0, &st) == LED_BLIP_10S);
	st = with(PM_ST_NOT_READY, 0, 0);    CHECK(led_pick(1, 0, &st) == LED_BLIP_2S);
	st = with(PM_ST_WATER_SOON, 0, 0);   CHECK(led_pick(1, 0, &st) == LED_SLOW);
	st = with(PM_ST_WATER_NOW, 0, 0);    CHECK(led_pick(1, 0, &st) == LED_SOLID);
	st = with(PM_ST_OVERWATERED, 0, 0);  CHECK(led_pick(1, 0, &st) == LED_DOUBLE);
	st = with(PM_ST_ENV_WARNING, 0, 0);  CHECK(led_pick(1, 0, &st) == LED_DOUBLE);
	st = with(PM_ST_SENSOR_FAULT, 0, 0); CHECK(led_pick(1, 0, &st) == LED_FAST);
	/* a storage fault wins over a calm state */
	st = with(PM_ST_OK, PM_FAULT_STORAGE, 0);       CHECK(led_pick(1, 0, &st) == LED_FAST);
	st = with(PM_ST_WATER_NOW, PM_FAULT_STORAGE, 0); CHECK(led_pick(1, 0, &st) == LED_FAST);

	st = with(PM_ST_OK, 0, PS_F_SYNTH);
	CHECK(led_labeled(1, 0, &st) == 1);
	CHECK(led_labeled(1, 1, &st) == 0);                  /* silent: showing a fault, not data */
	CHECK(led_labeled(0, 0, &st) == 0);                  /* no push: nothing to label */
	st = with(PM_ST_OK, 0, PS_F_REPLAY);
	CHECK(led_labeled(1, 0, &st) == 1);
	st = with(PM_ST_OK, 0, PS_F_TIME_UNSYNCED);
	CHECK(led_labeled(1, 0, &st) == 0);                  /* only SYNTH/REPLAY label */
	CHECK(strcmp(led_pattern_name(LED_FAST), "FAST") == 0);
	CHECK(strcmp(led_pattern_name((enum led_pattern)99), "?") == 0);
	return 0;
}

static int test_timing(void)
{
	static const struct {
		enum led_pattern p;
		unsigned period, on, rises;
	} want[] = {
		{ LED_SOLID,    3000, 3000,  0 },
		{ LED_FAST,     2000, 1000, 10 },   /* 5 Hz */
		{ LED_SLOW,     2000, 1000,  1 },
		{ LED_DOUBLE,   3000,  100,  2 },
		{ LED_BLIP_2S,  2000,   50,  1 },
		{ LED_BLIP_10S, 10000,  50,  1 },
	};
	unsigned on, rises;

	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		measure(want[i].p, 0, want[i].period, &on, &rises);
		if (on != want[i].on || rises != want[i].rises)
			fprintf(stderr, "%s: on %u ms (want %u), rises %u (want %u)\n",
			        led_pattern_name(want[i].p), on, want[i].on, rises, want[i].rises);
		CHECK(on == want[i].on && rises == want[i].rises);
	}
	/* the double blip's shape: 50 on, 150 off, 50 on */
	CHECK(led_level(LED_DOUBLE, 0, T0 + 49) == 1 && led_level(LED_DOUBLE, 0, T0 + 50) == 0);
	CHECK(led_level(LED_DOUBLE, 0, T0 + 199) == 0 && led_level(LED_DOUBLE, 0, T0 + 200) == 1);
	CHECK(led_level(LED_DOUBLE, 0, T0 + 250) == 0);

	/* overlay on SOLID: 3 blips replace the first 450 ms, so it shows even when lit */
	measure(LED_SOLID, 1, 30000, &on, &rises);
	CHECK(on == 30000 - 450 + 150);
	CHECK(rises == 3);   /* blips 2 and 3, then the return to solid at 450 ms */
	CHECK(led_level(LED_SOLID, 1, T0 + 50) == 0 && led_level(LED_SOLID, 1, T0 + 449) == 0);
	CHECK(led_level(LED_SOLID, 1, T0 + 450) == 1);
	/* overlay on BLIP_10S: 3 label blips + the 10 s and 20 s blips */
	measure(LED_BLIP_10S, 1, 30000, &on, &rises);
	CHECK(on == 150 + 100 && rises == 5);
	/* unlabeled: no overlay */
	measure(LED_SOLID, 0, 30000, &on, &rises);
	CHECK(on == 30000 && rises == 0);
	return 0;
}

static int test_out(void)
{
	struct led_out o;

	/* dry run: no GPIO, level tracked */
	CHECK(led_out_open(&o, "/dev/nonexistent-gpiochip", LED_GPIO_LINE, 1) == 0);
	CHECK(o.fd == -1 && o.level == 0);
	CHECK(led_out_set(&o, 1) == 0 && o.level == 1);
	CHECK(led_out_set(&o, 0) == 0 && o.level == 0);
	CHECK(led_out_close(&o) == 0);

	/* no such chip (off-Pi): an error, and the LED becomes a harmless no-op */
	CHECK(led_out_open(&o, "/dev/nonexistent-gpiochip", LED_GPIO_LINE, 0) == -ENOENT);
	CHECK(o.fd == -1);
	CHECK(led_out_set(&o, 1) == 0);
	CHECK(led_out_close(&o) == 0);
	return 0;
}

int main(void)
{
	test_pick();
	test_timing();
	test_out();
	CHECK_DONE("test_led_pattern");
}
