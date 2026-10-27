/* test_button.c: debounce/rate filter, event decoding through a pipe, open errors */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <linux/gpio.h>

#include "button.h"
#include "check.h"

#define MS 1000000ull
#define S  1000000000ull

static enum button_verdict edge(struct button_filter *f, uint64_t ts, int falling, uint32_t seq)
{
	struct button_edge e = { ts, seq, falling };

	return button_filter_edge(f, &e);
}

/* Kernel-format events through a pipe; a partial event is -EIO. */
static int test_read(void)
{
	struct gpio_v2_line_event ev[2];
	struct button_edge out[BUTTON_READ_MAX];
	int p[2];

	REQUIRE(pipe(p) == 0);
	memset(ev, 0, sizeof(ev));
	ev[0].timestamp_ns = 123 * MS;
	ev[0].id = GPIO_V2_LINE_EVENT_FALLING_EDGE;
	ev[0].line_seqno = 1;
	ev[1].timestamp_ns = 130 * MS;
	ev[1].id = GPIO_V2_LINE_EVENT_RISING_EDGE;
	ev[1].line_seqno = 2;
	CHECK(write(p[1], ev, sizeof(ev)) == (ssize_t)sizeof(ev));
	CHECK(button_read(p[0], out, BUTTON_READ_MAX) == 2);
	CHECK(out[0].ts_ns == 123 * MS && out[0].falling == 1 && out[0].line_seqno == 1);
	CHECK(out[1].ts_ns == 130 * MS && out[1].falling == 0 && out[1].line_seqno == 2);
	CHECK(write(p[1], ev, sizeof(ev[0]) / 2) == (ssize_t)(sizeof(ev[0]) / 2));
	CHECK(button_read(p[0], out, BUTTON_READ_MAX) == -EIO);
	CHECK(button_read(p[0], out, 0) == -EINVAL);
	close(p[0]);
	close(p[1]);
	return 0;
}

int main(void)
{
	struct button_filter f;

	/* One press held 500 ms: first edge accepted, press and release bounce ignored. */
	memset(&f, 0, sizeof(f));
	CHECK(edge(&f, 10 * S, 1, 1) == BUTTON_PRESS);
	CHECK(edge(&f, 10 * S + 2 * MS, 0, 2) == BUTTON_NONE);
	CHECK(edge(&f, 10 * S + 4 * MS, 1, 3) == BUTTON_BOUNCE);
	CHECK(edge(&f, 10 * S + 500 * MS, 0, 4) == BUTTON_NONE);      /* release */
	CHECK(edge(&f, 10 * S + 505 * MS, 1, 5) == BUTTON_BOUNCE);    /* release bounce */
	CHECK(edge(&f, 20 * S, 1, 6) == BUTTON_PRESS);                /* next real press */
	CHECK(f.n == 2 && f.lost == 0);

	/* Lost events: seqno jumps 6 -> 9. */
	CHECK(edge(&f, 30 * S, 0, 9) == BUTTON_NONE);
	CHECK(f.lost == 2);

	/* Rate: 10 presses a minute apart pass, the 11th that day doesn't,
	 * and one 24 h after the first is accepted again. */
	memset(&f, 0, sizeof(f));
	for (unsigned i = 0; i < BUTTON_MAX_PER_DAY; i++)
		CHECK(edge(&f, S + i * 60 * S, 1, i + 1) == BUTTON_PRESS);
	CHECK(edge(&f, S + BUTTON_MAX_PER_DAY * 60 * S, 1, 11) == BUTTON_RATE);
	CHECK(edge(&f, S + BUTTON_DAY_NS, 1, 12) == BUTTON_PRESS);

	test_read();

	/* Open errors come back as -errno (no gpiochip on the lab machine). */
	CHECK(button_open("/nonexistent/gpiochip9", BUTTON_GPIO_LINE) == -ENOENT);
	CHECK(button_open("/dev/null", BUTTON_GPIO_LINE) == -ENOTTY);

	CHECK_DONE("test_button");
}
