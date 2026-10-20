/* heartbeat.c: 1 Hz heartbeat helper used by all 4 daemons (see heartbeat.h) */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "heartbeat.h"

static int hb_fd = -1;   /* -1: disabled */
static uint64_t hb_seq;  /* seq of the next beat */

/* Non-negative decimal int, no sign, no trailing junk. */
static int parse_fd(const char *s, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s || *end || *s == '-' || *s == '+' || v > INT_MAX) {
		errno = EINVAL;
		return -1;
	}
	*out = (int)v;
	return 0;
}

int hb_init(void)
{
	const char *env = getenv(HB_ENV);
	int fd, flags, type;
	socklen_t len = sizeof(type);

	if (!env)
		return 0;
	if (parse_fd(env, &fd) != 0)
		return -1;                          /* EINVAL */
	flags = fcntl(fd, F_GETFD);
	if (flags < 0)
		return -1;                          /* EBADF: fd not open */
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0)
		return -1;                          /* ENOTSOCK: e.g. a pipe */
	if (type != SOCK_SEQPACKET) {
		errno = EPROTOTYPE;
		return -1;
	}
	if (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) != 0)
		return -1;
	if (unsetenv(HB_ENV) != 0)
		return -1;
	hb_fd = fd;
	hb_seq = 0;
	if (hb_beat() != 0) {
		int saved = errno;

		(void)hb_close();
		errno = saved;
		return -1;
	}
	return 1;
}

int hb_beat(void)
{
	struct hb_msg m = { HB_MAGIC, (uint32_t)getpid(), hb_seq };
	ssize_t n;

	if (hb_fd < 0)
		return 0;
	hb_seq++;  /* counts attempts, so a dropped beat shows up as a seq gap */
	n = send(hb_fd, &m, sizeof(m), MSG_DONTWAIT | MSG_NOSIGNAL);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;                   /* supervisor behind; next beat follows */
		if (errno == ECONNRESET)            /* peer closed with beats unread */
			errno = EPIPE;
		return -1;                         /* EPIPE: supervisor gone */
	}
	if ((size_t)n != sizeof(m)) {               /* SEQPACKET is all-or-nothing */
		errno = EMSGSIZE;
		return -1;
	}
	return 0;
}

int hb_close(void)
{
	int fd = hb_fd;

	if (fd < 0)
		return 0;
	hb_fd = -1;  /* forgotten even if close() fails: retrying close is unsafe */
	return close(fd);
}
