/* oled.c: D1 lines to the Pico's tty (see oled.h) */
#define _POSIX_C_SOURCE 200809L  /* O_CLOEXEC */

#include "oled.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

void oled_out_init(struct oled_out *o)
{
	o->fd = -1;
	o->dropped = 0;
}

int oled_out_open(struct oled_out *o, const char *path)
{
	int fd = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	o->fd = fd;
	return 0;
}

int oled_out_send(struct oled_out *o, const char *line, size_t len)
{
	ssize_t n;

	if (o->fd < 0)
		return -EBADF;
	do {
		n = write(o->fd, line, len);
	} while (n < 0 && errno == EINTR);
	if (n == (ssize_t)len)
		return 0;
	if (n >= 0 || errno == EAGAIN) {  /* cut short, or nothing fit */
		o->dropped++;
		return 1;
	}
	n = -errno;
	close(o->fd);  /* the port is gone; a close error adds nothing here */
	o->fd = -1;
	return (int)n;
}

int oled_out_close(struct oled_out *o)
{
	int rc = 0;

	if (o->fd >= 0 && close(o->fd) != 0)
		rc = -errno;
	o->fd = -1;
	return rc;
}
