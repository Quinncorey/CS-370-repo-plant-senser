/* status_text.h: pm_status -> words, shared by plantctl and plant-ui (no I/O)
 *
 * pm_status_check() is the one gate for anything read off PM_UDS_PATH: size, magic,
 * version, kind, state and reason must all be known, or the message is rejected.
 * pm_status_line() writes one human line. Faults are words, never numbers, and the
 * [SYNTH]/[REPLAY] label is always last: a line that doesn't fit is an error, not
 * cut short, so the label can't be lost.
 */
#ifndef PLANTMON_STATUS_TEXT_H
#define PLANTMON_STATUS_TEXT_H

#include <stddef.h>

#include "proto.h"

#define PM_LINE_MAX 512   /* fits two full 63-char names plus every field */

/* "WATER_SOON" etc., or NULL for an unknown state. */
const char *pm_state_name(unsigned state);

/* "too dry" etc., "" for PM_RS_NONE, NULL for an unknown reason. */
const char *pm_reason_text(unsigned reason);

/* NULL: buf holds a usable pm_status. Else a short reason ("wrong magic"). */
const char *pm_status_check(const void *buf, size_t len);

/* One line into out (cap bytes, NUL included). Length, or -1 if it doesn't fit.
 * st must have passed pm_status_check. */
int pm_status_line(const struct pm_status *st, char *out, size_t cap);

#endif /* PLANTMON_STATUS_TEXT_H */
