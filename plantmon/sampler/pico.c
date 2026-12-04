/* pico.c: Pico 2 W serial line protocol (see pico.h) */
#define _POSIX_C_SOURCE 200809L

#include "pico.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define DRAIN_CHUNK      256
#define DRAIN_MAX_READS  64   /* per call, so a flooding port can't starve T1's tick */

static int is_digit(char c)
{
	return c >= '0' && c <= '9';
}

/* Parses "<name>=<value>" at p. value is an integer in lo..hi, or "-" if dash_ok
 * (*present = 0). The field must end at ' ', '\r' or the end of the line.
 * Returns the position after the value, or NULL if anything is off. Only plain
 * digits with an optional leading '-' get through: strtoll alone would also take
 * "+5", " 5" and "0x5". */
static const char *field(const char *p, const char *name, long long lo, long long hi,
			 int dash_ok, long long *v, int *present)
{
	size_t nl = strlen(name);
	const char *q;
	char *end;

	if (strncmp(p, name, nl) != 0 || p[nl] != '=')
		return NULL;
	q = p + nl + 1;
	if (dash_ok && q[0] == '-' && !is_digit(q[1])) {
		*present = 0;
		end = (char *)q + 1;
	} else {
		if (!is_digit(q[0]) && !(lo < 0 && q[0] == '-' && is_digit(q[1])))
			return NULL;
		errno = 0;
		*v = strtoll(q, &end, 10);
		if (errno || *v < lo || *v > hi)
			return NULL;
		*present = 1;
	}
	if (*end != ' ' && *end != '\r' && *end != '\0')
		return NULL;
	return end;
}

int pico_parse(const char *line, struct pico_reading *out)
{
	long long seq, soil, t = 0, rh = 0;
	int have, have_t, have_rh;
	const char *p = line;
	struct pico_reading r;

	if (strncmp(p, "PM1 ", 4) != 0)
		return 0;  /* comment, banner or blank */
	p += 4;
	if (!(p = field(p, "seq", 0, UINT32_MAX, 0, &seq, &have)) || *p++ != ' ')
		return -1;
	if (!(p = field(p, "soil", 0, PICO_SOIL_MAX, 0, &soil, &have)) || *p++ != ' ')
		return -1;
	if (!(p = field(p, "t", PICO_TEMP_MIN, PICO_TEMP_MAX, 1, &t, &have_t)) || *p++ != ' ')
		return -1;
	if (!(p = field(p, "rh", 0, PICO_RH_MAX, 1, &rh, &have_rh)))
		return -1;
	if (*p == '\r')
		p++;
	if (*p != '\0')
		return -1;  /* trailing junk: the line isn't what the Pico sends */
	r.seq = (uint32_t)seq;
	r.soil = (int16_t)soil;
	r.have_bme = have_t && have_rh;  /* the window needs both (BMP280: no rh) */
	r.temp = r.have_bme ? (int16_t)t : 0;
	r.rh = r.have_bme ? (uint16_t)rh : 0;
	*out = r;
	return 1;
}

void pico_rx_reset(struct pico_rx *rx)
{
	memset(rx, 0, sizeof(*rx));
}

unsigned pico_feed(struct pico_rx *rx, const char *data, size_t n)
{
	unsigned found = 0;

	for (size_t i = 0; i < n; i++) {
		char c = data[i];
		struct pico_reading r;
		int rc;

		if (c != '\n') {
			if (rx->skipping)
				continue;
			if (rx->len == sizeof(rx->buf) - 1) {  /* no room left for the '\0' */
				rx->skipping = 1;
				rx->len = 0;
				rx->bad++;
				continue;
			}
			rx->buf[rx->len++] = c;
			continue;
		}
		if (rx->skipping) {  /* end of an over-long line: start fresh */
			rx->skipping = 0;
			continue;
		}
		rx->buf[rx->len] = '\0';
		rx->len = 0;
		rc = pico_parse(rx->buf, &r);
		if (rc > 0) {
			rx->last = r;
			rx->good++;
			found++;
		} else if (rc < 0) {
			rx->bad++;
		}
	}
	return found;
}

int pico_open(const char *path)
{
	struct termios tio;
	int fd = open(path, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (tcgetattr(fd, &tio) == 0) {
		/* Raw: bytes arrive as sent. Without this the tty layer may echo,
		 * turn '\r' into '\n' and hold bytes until a full line. */
		tio.c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
		tio.c_oflag &= ~(tcflag_t)OPOST;
		tio.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
		tio.c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
		tio.c_cflag |= CS8 | CREAD | CLOCAL;
		tio.c_cc[VMIN] = 1;
		tio.c_cc[VTIME] = 0;
		/* Drop what queued up while nobody was reading: those readings are old. */
		if (tcsetattr(fd, TCSANOW, &tio) < 0 || tcflush(fd, TCIFLUSH) < 0) {
			int err = errno;

			close(fd);
			return -err;
		}
	} else if (errno != ENOTTY) {  /* not a tty (a test pipe) is fine as-is */
		int err = errno;

		close(fd);
		return -err;
	}
	return fd;
}

int pico_drain(int fd, struct pico_rx *rx)
{
	char chunk[DRAIN_CHUNK];
	int found = 0;

	for (int i = 0; i < DRAIN_MAX_READS; i++) {
		ssize_t r = read(fd, chunk, sizeof(chunk));

		if (r > 0) {
			found += (int)pico_feed(rx, chunk, (size_t)r);
			continue;
		}
		if (r == 0)
			return -EPIPE;  /* hung up: Pico unplugged or rebooting */
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK)
			break;
		return -errno;
	}
	return found;
}
