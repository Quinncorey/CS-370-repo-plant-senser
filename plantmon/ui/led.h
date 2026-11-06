/* led.h: the ruled LED patterns (proto.h STATES, 2026-10-24) as pure functions,
 * plus the GPIO17 output they drive
 *
 * led_pick() maps what plant-ui knows to one pattern, and led_level() says whether
 * the LED is on at t_ms for it. No I/O and no clock, so test_led_pattern can drive
 * them with made-up times. Faults win over the state: silence, SENSOR_FAULT or a
 * storage fault always blink fast, so a calm LED never hides one. Before the first
 * push the LED shows NOT_READY: dark would look like a dead device.
 *   SOLID     WATER_NOW                                 on
 *   FAST      SENSOR_FAULT, storage fault, silent       100 ms on / 100 ms off
 *   SLOW      WATER_SOON                                1 s on / 1 s off
 *   DOUBLE    OVERWATERED, ENV_WARNING                  50 on, 150 off, 50 on; every 3 s
 *   BLIP_2S   NOT_READY, and before the first push      50 ms every 2 s
 *   BLIP_10S  OK                                        50 ms every 10 s
 * Labeled (SYNTH/REPLAY, and not silent): the first 450 ms of every 30 s become
 * three 50 ms blips 100 ms apart, replacing the pattern so it shows even when SOLID.
 *
 * led_out_*: the output. One GPIO v2 output line, requested low (off). A dry run
 * (-n) touches no GPIO and only tracks the level, so plant-ui can log the changes.
 * If the line can't be had, plant-ui runs on without it (LED_UNAVAILABLE): a
 * restart wouldn't fix the hardware, and the dashboard still works.
 */
#ifndef PLANTMON_LED_H
#define PLANTMON_LED_H

#include <stdint.h>

#include "proto.h"

#define LED_GPIO_LINE 17u

enum led_pattern { LED_SOLID, LED_FAST, LED_SLOW, LED_DOUBLE, LED_BLIP_2S, LED_BLIP_10S };

/* have: a good push has arrived since start. silent: ANALYZER_SILENT in effect.
 * st is only read when have is set. */
enum led_pattern led_pick(int have, int silent, const struct pm_status *st);

/* 1: the SYNTH/REPLAY overlay applies. Same arguments as led_pick. */
int led_labeled(int have, int silent, const struct pm_status *st);

/* 1: LED on at t_ms (any monotonic ms; only differences and phase matter). */
int led_level(enum led_pattern p, int labeled, uint64_t t_ms);

/* "FAST" etc., for log lines. */
const char *led_pattern_name(enum led_pattern p);

struct led_out {
	int fd;       /* line fd, or -1 (dry run, or unavailable) */
	int dry_run;
	int level;    /* last level set: 0 off, 1 on */
};

/* Requests chip:line as an output, initially off. dry_run: no GPIO at all.
 * 0, or -errno (o->fd stays -1: the LED is unavailable, set is then a no-op). */
int led_out_open(struct led_out *o, const char *chip, unsigned line, int dry_run);

/* 0, or -errno (o->level unchanged, so the caller retries on its next step). */
int led_out_set(struct led_out *o, int on);

/* Turns the LED off and releases the line. 0, or -errno of the first failure. */
int led_out_close(struct led_out *o);

#endif /* PLANTMON_LED_H */
