/* test_heartbeat.c: heartbeat helper tests (the test holds the supervisor's end) */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"

#define FLOOD 10000  /* far more beats than a unix socket queue holds */

/* SEQPACKET pair; exports sv[1] as HB_ENV, sv[0] plays the supervisor. */
static int make_pair(int sv[2])
{
	char buf[16];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		return -1;
	snprintf(buf, sizeof(buf), "%d", sv[1]);
	return setenv(HB_ENV, buf, 1);
}

/* Non-blocking read of one beat. 1: got a whole hb_msg, 0: nothing queued. */
static int recv_beat(int fd, struct hb_msg *m)
{
	return recv(fd, m, sizeof(*m), MSG_DONTWAIT) == (ssize_t)sizeof(*m);
}

/* Sets HB_ENV to val; hb_init must fail with want_errno and stay disabled. */
static int expect_init_fails(const char *val, int want_errno)
{
	REQUIRE(setenv(HB_ENV, val, 1) == 0);
	errno = 0;
	CHECK(hb_init() == -1);
	CHECK(errno == want_errno);
	CHECK(hb_beat() == 0);  /* still disabled */
	return 0;
}

static int test_disabled(void)
{
	REQUIRE(unsetenv(HB_ENV) == 0);
	CHECK(hb_init() == 0);
	CHECK(hb_beat() == 0);
	CHECK(hb_close() == 0);
	return 0;
}

static int test_beats(void)
{
	struct hb_msg m;
	int sv[2];

	REQUIRE(make_pair(sv) == 0);
	REQUIRE(hb_init() == 1);
	CHECK(getenv(HB_ENV) == NULL);           /* not inherited by our children */
	CHECK(fcntl(sv[1], F_GETFD) & FD_CLOEXEC);
	CHECK(hb_beat() == 0);
	CHECK(hb_beat() == 0);
	for (uint64_t want = 0; want < 3; want++) {
		CHECK(recv_beat(sv[0], &m) == 1);
		CHECK(m.magic == HB_MAGIC);
		CHECK(m.pid == (uint32_t)getpid());
		CHECK(m.seq == want);
	}
	CHECK(recv_beat(sv[0], &m) == 0);       /* exactly three */
	CHECK(hb_close() == 0);
	CHECK(hb_close() == 0);                 /* idempotent */
	CHECK(fcntl(sv[1], F_GETFD) < 0 && errno == EBADF);  /* helper closed it */
	CHECK(close(sv[0]) == 0);
	return 0;
}

static int test_bad_env(void)
{
	static const char *junk[] = { "", "abc", "-1", "+3", "12x", "99999999999" };
	char buf[16];
	int p[2], dg[2];

	for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
		expect_init_fails(junk[i], EINVAL);

	REQUIRE(pipe(p) == 0);
	snprintf(buf, sizeof(buf), "%d", p[0]);
	expect_init_fails(buf, ENOTSOCK);       /* open, but a pipe */
	CHECK(close(p[0]) == 0 && close(p[1]) == 0);
	expect_init_fails(buf, EBADF);          /* same number, now closed */

	REQUIRE(socketpair(AF_UNIX, SOCK_DGRAM, 0, dg) == 0);
	snprintf(buf, sizeof(buf), "%d", dg[1]);
	expect_init_fails(buf, EPROTOTYPE);     /* socket, wrong type */
	CHECK(close(dg[0]) == 0 && close(dg[1]) == 0);
	return 0;
}

static int test_peer_closed(void)
{
	int sv[2];

	/* Supervisor gone before we start: beat 0 fails, helper closes its fd. */
	REQUIRE(make_pair(sv) == 0);
	REQUIRE(close(sv[0]) == 0);
	errno = 0;
	CHECK(hb_init() == -1);
	CHECK(errno == EPIPE);
	CHECK(fcntl(sv[1], F_GETFD) < 0 && errno == EBADF);

	/* Supervisor dies while we run: EPIPE, and no SIGPIPE (we're still here). */
	REQUIRE(make_pair(sv) == 0);
	REQUIRE(hb_init() == 1);
	REQUIRE(close(sv[0]) == 0);
	errno = 0;
	CHECK(hb_beat() == -1);
	CHECK(errno == EPIPE);
	CHECK(hb_close() == 0);
	return 0;
}

static int test_full_queue(void)
{
	struct hb_msg m;
	uint64_t got = 0, last = 0;
	int sv[2];

	REQUIRE(make_pair(sv) == 0);
	REQUIRE(hb_init() == 1);                /* seq 0 */
	for (int i = 0; i < FLOOD; i++)         /* seq 1..FLOOD; never blocks */
		if (hb_beat() != 0) {
			CHECK(!"hb_beat failed on a full queue");
			break;
		}
	while (recv_beat(sv[0], &m) == 1) {     /* queued beats are in order */
		CHECK(m.seq == got);
		last = m.seq;
		got++;
	}
	CHECK(got > 0 && got < FLOOD + 1);      /* some were dropped */
	CHECK(hb_beat() == 0);
	CHECK(recv_beat(sv[0], &m) == 1);
	CHECK(m.seq == FLOOD + 1);              /* counter kept going */
	CHECK(m.seq > last + 1);                /* the drop shows as a gap */
	CHECK(hb_close() == 0);
	CHECK(close(sv[0]) == 0);
	return 0;
}

int main(void)
{
	test_disabled();
	test_beats();
	test_bad_env();
	test_peer_closed();
	test_full_queue();
	CHECK_DONE("test_heartbeat");
}
