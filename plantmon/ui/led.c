/* led.c: LED pattern logic and GPIO output (see led.h) */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/gpio.h>

#include "led.h"
#include "plantmon_uapi.h"

#define BLIP_MS       50u
#define LABEL_EVERY   30000u
#define LABEL_LEN     450u   /* three blips: 0-50, 150-200, 300-350, then 100 ms dark */
#define LABEL_STEP    150u

enum led_pattern led_pick(int have, int silent, const struct pm_status *st)
{
	if (silent)
		return LED_FAST;
	if (!have)
		return LED_BLIP_2S;
	if (st->state == PM_ST_SENSOR_FAULT || (st->faults & PM_FAULT_STORAGE))
		return LED_FAST;
	switch (st->state) {
	case PM_ST_WATER_NOW:
		return LED_SOLID;
	case PM_ST_WATER_SOON:
		return LED_SLOW;
	case PM_ST_OVERWATERED:
	case PM_ST_ENV_WARNING:
		return LED_DOUBLE;
	case PM_ST_OK:
		return LED_BLIP_10S;
	default:
		return LED_BLIP_2S;   /* NOT_READY (pm_status_check rejects unknown states) */
	}
}

int led_labeled(int have, int silent, const struct pm_status *st)
{
	return have && !silent && (st->flags & (PS_F_SYNTH | PS_F_REPLAY)) != 0;
}

static int base_level(enum led_pattern p, uint64_t t)
{
	uint64_t c;

	switch (p) {
	case LED_SOLID:
		return 1;
	case LED_FAST:
		return t % 200 < 100;
	case LED_SLOW:
		return t % 2000 < 1000;
	case LED_DOUBLE:
		c = t % 3000;
		return c < BLIP_MS || (c >= 200 && c < 200 + BLIP_MS);
	case LED_BLIP_2S:
		return t % 2000 < BLIP_MS;
	case LED_BLIP_10S:
		return t % 10000 < BLIP_MS;
	}
	return 0;
}

int led_level(enum led_pattern p, int labeled, uint64_t t_ms)
{
	uint64_t c = t_ms % LABEL_EVERY;

	if (labeled && c < LABEL_LEN)
		return c % LABEL_STEP < BLIP_MS;
	return base_level(p, t_ms);
}

const char *led_pattern_name(enum led_pattern p)
{
	static const char *const names[] = {
		[LED_SOLID] = "SOLID", [LED_FAST] = "FAST", [LED_SLOW] = "SLOW",
		[LED_DOUBLE] = "DOUBLE", [LED_BLIP_2S] = "BLIP_2S", [LED_BLIP_10S] = "BLIP_10S",
	};

	return (unsigned)p < sizeof(names) / sizeof(names[0]) ? names[p] : "?";
}

int led_out_open(struct led_out *o, const char *chip, unsigned line, int dry_run)
{
	static const char consumer[] = "plant-ui";
	struct gpio_v2_line_request req;
	int cfd, rc;

	_Static_assert(sizeof(consumer) <= GPIO_MAX_NAME_SIZE, "consumer name too long");
	o->fd = -1;
	o->dry_run = dry_run;
	o->level = 0;
	if (dry_run)
		return 0;
	cfd = open(chip, O_RDWR | O_CLOEXEC);
	if (cfd < 0)
		return -errno;
	memset(&req, 0, sizeof(req));  /* the kernel rejects non-zero padding */
	req.offsets[0] = line;
	req.num_lines = 1;
	memcpy(req.consumer, consumer, sizeof(consumer));
	req.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
	req.config.num_attrs = 1;
	req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
	req.config.attrs[0].attr.values = 0;  /* start off */
	req.config.attrs[0].mask = 1;
	rc = ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &req) < 0 ? -errno : 0;
	/* The line fd (O_CLOEXEC, set by the kernel) outlives the chip fd. A failed
	 * close of the chip fd loses nothing, so it doesn't fail the request. */
	close(cfd);
	if (rc == 0)
		o->fd = req.fd;
	return rc;
}

int led_out_set(struct led_out *o, int on)
{
	struct gpio_v2_line_values v = { .bits = on ? 1 : 0, .mask = 1 };

	if (o->fd >= 0 && ioctl(o->fd, GPIO_V2_LINE_SET_VALUES_IOCTL, &v) < 0)
		return -errno;
	o->level = on ? 1 : 0;
	return 0;
}

int led_out_close(struct led_out *o)
{
	int rc = 0;

	if (o->fd < 0)
		return 0;
	if (o->level && led_out_set(o, 0) < 0)
		rc = -errno;
	if (close(o->fd) < 0 && rc == 0)
		rc = -errno;
	o->fd = -1;
	return rc;
}
