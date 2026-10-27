/* button.c: see button.h */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/gpio.h>

#include "button.h"

int button_open(const char *chip, unsigned line)
{
	static const char consumer[] = "plant-sampler";
	struct gpio_v2_line_request req;
	int cfd, rc;

	_Static_assert(sizeof(consumer) <= GPIO_MAX_NAME_SIZE, "consumer name too long");
	cfd = open(chip, O_RDWR | O_CLOEXEC);
	if (cfd < 0)
		return -errno;
	memset(&req, 0, sizeof(req));  /* the kernel rejects non-zero padding */
	req.offsets[0] = line;
	req.num_lines = 1;
	memcpy(req.consumer, consumer, sizeof(consumer));
	req.config.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP |
			   GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING;
	rc = ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &req) < 0 ? -errno : req.fd;
	/* The line fd (O_CLOEXEC, set by the kernel) outlives the chip fd. A failed
	 * close of the chip fd loses nothing, so it doesn't fail the request. */
	close(cfd);
	return rc;
}

int button_read(int fd, struct button_edge *out, size_t max)
{
	struct gpio_v2_line_event ev[BUTTON_READ_MAX];
	ssize_t r;
	size_t n;

	if (max == 0 || max > BUTTON_READ_MAX)
		return -EINVAL;
	r = read(fd, ev, max * sizeof(ev[0]));
	if (r < 0)
		return -errno;
	if (r == 0 || (size_t)r % sizeof(ev[0]) != 0)
		return -EIO;
	n = (size_t)r / sizeof(ev[0]);
	for (size_t i = 0; i < n; i++) {
		out[i].ts_ns = ev[i].timestamp_ns;
		out[i].line_seqno = ev[i].line_seqno;
		out[i].falling = ev[i].id == GPIO_V2_LINE_EVENT_FALLING_EDGE;
	}
	return (int)n;
}

enum button_verdict button_filter_edge(struct button_filter *f, const struct button_edge *e)
{
	int quiet = !f->seen || e->ts_ns - f->last_edge_ns >= BUTTON_QUIET_NS;

	if (f->seen && e->line_seqno > f->last_seqno + 1)
		f->lost += e->line_seqno - f->last_seqno - 1;
	f->seen = 1;
	f->last_edge_ns = e->ts_ns;
	f->last_seqno = e->line_seqno;

	if (!e->falling)
		return BUTTON_NONE;
	if (!quiet)
		return BUTTON_BOUNCE;
	if (f->n == BUTTON_MAX_PER_DAY && e->ts_ns - f->recent[f->next] < BUTTON_DAY_NS)
		return BUTTON_RATE;
	f->recent[f->next] = e->ts_ns;
	f->next = (f->next + 1) % BUTTON_MAX_PER_DAY;
	if (f->n < BUTTON_MAX_PER_DAY)
		f->n++;
	return BUTTON_PRESS;
}
