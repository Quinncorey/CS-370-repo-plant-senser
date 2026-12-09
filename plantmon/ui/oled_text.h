/* oled_text.h: pm_status -> one D1 line for the OLED on the Pico (no I/O)
 *
 * The line format and its limits are pico/d1.h (the Pico parses and draws it):
 *   D1|<big>|<name>|<forecast>|<soil>|<air>|<age + label>\n
 *   D1|WATER SOON|Basil|Water in ~14 h|Soil 31% -1.8/h|22.4C 41%RH|12s ago [SYNTH]
 *
 * Same priority as the LED (led.c): before the first push WAITING; analyzer silent
 * NO DATA; SENSOR_FAULT or a storage fault FAULT, whatever the state says; otherwise
 * the state in words (NOT READY, OK, WATER SOON, WATER NOW, TOO WET, CHECK AIR).
 * The SYNTH/REPLAY label is on the last row of every frame built from a labeled
 * push, and is never cut: if the age doesn't fit beside it, the age goes.
 * Names are cut to 21 characters; bytes the Pico can't draw, and '|', become '?'.
 */
#ifndef PLANTMON_OLED_TEXT_H
#define PLANTMON_OLED_TEXT_H

#include <stddef.h>
#include <stdint.h>

#include "proto.h"

/* have: a good push has arrived since start. silent: ANALYZER_SILENT in effect.
 * st is read only when have is set (it must have passed pm_status_check).
 * age_s: seconds since the newest aggregate (st->data_age_s plus the time since the
 * push arrived). Writes one line, '\n' included, into out. Returns its length, or -1
 * if it doesn't fit in cap or st holds an unknown state. */
int pm_oled_frame(int have, int silent, const struct pm_status *st, uint32_t age_s,
                  char *out, size_t cap);

#endif /* PLANTMON_OLED_TEXT_H */
