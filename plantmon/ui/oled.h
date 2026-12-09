/* oled.h: plant-ui's output to the OLED on the Pico: D1 lines written to its tty
 *
 * The Pico's USB serial port (/dev/ttyACM0) carries PM1 readings up to the sampler
 * and D1 screen lines (ui/oled_text.h, pico/d1.h) down from here. The sampler owns
 * the port's settings (raw mode, sampler/pico.c): this side opens it write-only and
 * never touches termios, so the two can't undo each other. If the sampler hasn't set
 * raw mode yet, the tty may add '\r' before '\n' and echo PM1 lines back to the Pico;
 * the Pico's parser drops both ('\r' is allowed, non-D1 lines are ignored).
 *
 * Nothing here blocks: the fd is O_NONBLOCK, so a Pico that stops reading costs a
 * dropped frame (the next second sends a fresh one), not a stuck LED thread. A
 * write cut short leaves a fragment; the next line joins it and the Pico drops that
 * one joined line, the one after is whole again.
 */
#ifndef PLANTMON_OLED_H
#define PLANTMON_OLED_H

#include <stddef.h>
#include <stdint.h>

struct oled_out {
	int fd;             /* -1: closed (never opened, or lost) */
	uint64_t dropped;   /* frames not sent whole because the tty was full */
};

/* fd = -1, counters zero. */
void oled_out_init(struct oled_out *o);

/* Opens path write-only, non-blocking, no controlling tty, close-on-exec.
 * 0, or -errno (o->fd stays -1). */
int oled_out_open(struct oled_out *o, const char *path);

/* One write of line. 0: sent whole. 1: dropped or cut short (tty full; counted).
 * -errno: the port is gone (unplugged, EIO): o->fd is closed and set to -1. */
int oled_out_send(struct oled_out *o, const char *line, size_t len);

/* Closes the fd if open. 0, or -errno from close. */
int oled_out_close(struct oled_out *o);

#endif /* PLANTMON_OLED_H */
