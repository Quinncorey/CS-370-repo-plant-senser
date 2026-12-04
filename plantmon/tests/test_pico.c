/* test_pico.c: the Pico serial protocol (sampler/pico.[ch])
 *
 * 1. pico_parse: good lines, the BME280-missing forms, comments, and every way a
 *    PM1 line can be wrong (each must be rejected whole).
 * 2. pico_feed: lines split across reads, "\r\n" endings, over-long lines.
 * 3. pico_open/pico_drain on a pseudo-terminal standing in for /dev/ttyACM0:
 *    raw mode, lines written by the "Pico" arrive, hang-up is reported, no fd leak.
 */
#define _XOPEN_SOURCE 700   /* posix_openpt, grantpt, unlockpt, ptsname */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "pico.h"

static void parse_good(void)
{
	struct pico_reading r;

	CHECK(pico_parse("PM1 seq=812 soil=3207 t=2241 rh=4105", &r) == 1);
	CHECK(r.seq == 812 && r.soil == 3207 && r.have_bme && r.temp == 2241 && r.rh == 4105);

	/* What the Pico SDK really sends: "\r\n", so the '\r' reaches the parser. */
	CHECK(pico_parse("PM1 seq=1 soil=0 t=-1250 rh=0\r", &r) == 1);
	CHECK(r.soil == 0 && r.temp == -1250 && r.rh == 0 && r.have_bme);

	/* Limits. */
	CHECK(pico_parse("PM1 seq=4294967295 soil=4095 t=8500 rh=10000", &r) == 1);
	CHECK(r.seq == UINT32_MAX && r.soil == PICO_SOIL_MAX);
	CHECK(pico_parse("PM1 seq=0 soil=1 t=-4000 rh=1", &r) == 1);

	/* BME280 lost: soil still counts, the window gets no BME reading. */
	CHECK(pico_parse("PM1 seq=813 soil=3205 t=- rh=-", &r) == 1);
	CHECK(r.soil == 3205 && !r.have_bme);
	/* BMP280 (no humidity): t alone isn't enough for the window. */
	CHECK(pico_parse("PM1 seq=814 soil=3205 t=2241 rh=-", &r) == 1);
	CHECK(!r.have_bme);
}

static void parse_skip_and_bad(void)
{
	static const char *const comments[] = {
		"", "\r", "=== Pico 2 W sensor test (auto-retry) ===",
		"# FOUND chip at 0x76 ID=0x60 (BME280 OK)",
		"T=40.05 C  P=841.47 hPa  RH=17.8 %  | Soil raw=3211 (2.588 V)",  /* old format */
		"PM1", "pm1 seq=1 soil=1 t=1 rh=1", "PM2 seq=1 soil=1 t=1 rh=1",
	};
	static const char *const bad[] = {
		"PM1 ",
		"PM1 seq=1 soil=1 t=1",                  /* rh missing */
		"PM1 seq=1 soil=1 t=1 rh=1 extra",       /* trailing junk */
		"PM1 seq=1 soil=1 t=1 rh=1 ",
		"PM1 seq=1  soil=1 t=1 rh=1",            /* two spaces */
		"PM1 soil=1 seq=1 t=1 rh=1",             /* wrong order */
		"PM1 seq=1 soil=4096 t=1 rh=1",          /* above 12 bits */
		"PM1 seq=1 soil=-1 t=1 rh=1",
		"PM1 seq=1 soil=- t=1 rh=1",             /* soil may not be missing */
		"PM1 seq=-1 soil=1 t=1 rh=1",
		"PM1 seq=4294967296 soil=1 t=1 rh=1",    /* above u32 */
		"PM1 seq=1 soil=1 t=8501 rh=1",
		"PM1 seq=1 soil=1 t=-4001 rh=1",
		"PM1 seq=1 soil=1 t=1 rh=10001",
		"PM1 seq=1 soil=1 t=1 rh=-5",
		"PM1 seq=1 soil=1 t=40.05 rh=1",         /* floats are not the format */
		"PM1 seq=1 soil=1 t=+5 rh=1",
		"PM1 seq=1 soil= t=1 rh=1",
		"PM1 seq=1 soil=0x10 t=1 rh=1",
		"PM1 seq=1 soil=1 t=-x rh=1",
		"PM1 seq=1 soil=1 t=1 rh=1\rx",
		"PM1 seq=99999999999999999999 soil=1 t=1 rh=1",  /* strtoll overflow */
	};
	struct pico_reading r = { .seq = 7 };

	for (size_t i = 0; i < sizeof(comments) / sizeof(comments[0]); i++) {
		int rc = pico_parse(comments[i], &r);

		if (rc != 0)
			fprintf(stderr, "comment %zu \"%s\": rc=%d\n", i, comments[i], rc);
		CHECK(rc == 0);
	}
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		int rc = pico_parse(bad[i], &r);

		if (rc != -1)
			fprintf(stderr, "bad %zu \"%s\": rc=%d\n", i, bad[i], rc);
		CHECK(rc == -1);
	}
	CHECK(r.seq == 7);  /* a rejected line never touches *out */
}

static void feed(void)
{
	static const char stream[] =
		"\r\n=== Pico 2 W ===\r\n# FOUND chip at 0x76\r\n"
		"PM1 seq=1 soil=3211 t=4009 rh=1780\r\n"
		"PM1 seq=2 soil=9999 t=4009 rh=1780\r\n"      /* bad: counted, not used */
		"PM1 seq=3 soil=3207 t=4013 rh=1770\r\n";
	struct pico_rx rx;
	char longline[PICO_LINE_MAX * 3];
	unsigned n = 0;

	/* One byte at a time: the worst chunking a tty can give. */
	pico_rx_reset(&rx);
	for (size_t i = 0; i < sizeof(stream) - 1; i++)
		n += pico_feed(&rx, &stream[i], 1);
	CHECK(n == 2 && rx.good == 2 && rx.bad == 1);
	CHECK(rx.last.seq == 3 && rx.last.soil == 3207 && rx.last.temp == 4013);

	/* All at once gives the same. */
	pico_rx_reset(&rx);
	CHECK(pico_feed(&rx, stream, sizeof(stream) - 1) == 2 && rx.bad == 1);

	/* A partial line waits for its '\n'. */
	pico_rx_reset(&rx);
	CHECK(pico_feed(&rx, "PM1 seq=4 soil=12", 17) == 0);
	CHECK(pico_feed(&rx, "34 t=- rh=-\r\n", 13) == 1);
	CHECK(rx.last.seq == 4 && rx.last.soil == 1234 && !rx.last.have_bme);

	/* An over-long line is dropped whole (once counted), and the next line is fine,
	 * even if the long one began like a good PM1 line. */
	memset(longline, '9', sizeof(longline));
	memcpy(longline, "PM1 seq=", 8);
	longline[sizeof(longline) - 1] = '\n';
	pico_rx_reset(&rx);
	CHECK(pico_feed(&rx, longline, sizeof(longline)) == 0);
	CHECK(rx.bad == 1 && rx.good == 0 && rx.len == 0);
	CHECK(pico_feed(&rx, "PM1 seq=5 soil=1 t=1 rh=1\n", 26) == 1 && rx.last.seq == 5);
	/* Exactly PICO_LINE_MAX - 1 characters still fits. */
	pico_rx_reset(&rx);
	memset(longline, ' ', PICO_LINE_MAX - 1);
	memcpy(longline, "# comment", 9);
	longline[PICO_LINE_MAX - 1] = '\n';
	CHECK(pico_feed(&rx, longline, PICO_LINE_MAX) == 0 && rx.bad == 0);
}

/* A pseudo-terminal pair: the master plays the Pico, pico_open gets the slave. */
static int pty_pair(int *master, char *slave, size_t slave_sz)
{
	const char *name;

	*master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	REQUIRE(*master >= 0);
	REQUIRE(grantpt(*master) == 0 && unlockpt(*master) == 0);
	REQUIRE((name = ptsname(*master)) != NULL && strlen(name) < slave_sz);
	strcpy(slave, name);
	return 0;
}

static int write_all(int fd, const char *s)
{
	size_t n = strlen(s);

	return write(fd, s, n) == (ssize_t)n ? 0 : -1;
}

/* Waits up to 2 s for input on fd, then drains it. */
static int wait_drain(int fd, struct pico_rx *rx)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	if (poll(&p, 1, 2000) < 0)
		return -errno;
	return pico_drain(fd, rx);
}

static int tty(void)
{
	char slave[64];
	struct pico_rx rx;
	int master, fd, rc;

	REQUIRE(pty_pair(&master, slave, sizeof(slave)) == 0);

	/* Bytes written before we open are old readings: pico_open flushes them. */
	REQUIRE(write_all(master, "PM1 seq=1 soil=100 t=1 rh=1\r\n") == 0);
	fd = pico_open(slave);
	REQUIRE(fd >= 0);
	CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
	CHECK(fcntl(fd, F_GETFL) & O_NONBLOCK);
	/* A new pty echoes by default, so that first line may have come back to the
	 * master before pico_open turned echo off. Clear it so the check below
	 * only sees what happens in raw mode. */
	{
		struct pollfd p = { .fd = master, .events = POLLIN };
		char junk[256];

		while (poll(&p, 1, 50) > 0 && read(master, junk, sizeof(junk)) > 0)
			;
	}
	pico_rx_reset(&rx);
	CHECK(pico_drain(fd, &rx) == 0 && rx.good == 0);  /* nothing waiting: 0, not EAGAIN */

	/* Raw mode: the '\r' arrives (no ICRNL), nothing is echoed back to the Pico. */
	REQUIRE(write_all(master, "# banner\r\nPM1 seq=2 soil=3211 t=4009 rh=1780\r\n") == 0);
	rc = wait_drain(fd, &rx);
	CHECK(rc == 1 && rx.last.seq == 2 && rx.last.soil == 3211 && rx.bad == 0);
	{
		struct pollfd p = { .fd = master, .events = POLLIN };

		CHECK(poll(&p, 1, 100) == 0);  /* no echo */
	}

	/* Unplug: the master closes. Linux gives EIO on the slave; 0 (EOF) is
	 * also possible on other ttys. Either way pico_drain says so. */
	close(master);
	rc = wait_drain(fd, &rx);
	CHECK(rc == -EIO || rc == -EPIPE);
	CHECK(close(fd) == 0);

	CHECK(pico_open("/nonexistent/ttyACM9") == -ENOENT);
	return 0;
}

int main(void)
{
	parse_good();
	parse_skip_and_bad();
	feed();
	CHECK(tty() == 0);
	CHECK_DONE("test_pico");
}
