/* fake_child.c: a scripted child for test_supervisor (sends no sensor data)
 *
 * usage: fake_child beat | silent | stubborn | exit <status> <beats>
 *   beat      hb_init (beat 0), then one beat per second; SIGTERM -> exit 0
 *   silent    never beats: keeps PLANTMON_HB_FD open but never calls hb_init,
 *             so only the supervisor's 60 s first-beat rule can catch it
 *   stubborn  like beat, but ignores SIGTERM (clean shutdown must SIGKILL it)
 *   exit      sends <beats> beats one second apart (0: none), then exits <status>
 * Any mode exits 0 if the supervisor goes away (EPIPE on a beat).
 * Its own exit codes: 2 usage, 3 heartbeat or signal setup failed.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
	(void)sig;
	stop = 1;
}

/* Decimal int in [lo, hi], no trailing junk. */
static int parse_int(const char *s, long lo, long hi, int *out)
{
	char *end;
	long v;

	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s || *end || v < lo || v > hi)
		return -1;
	*out = (int)v;
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: fake_child beat | silent | stubborn | exit <status 0-255> <beats>\n");
	return 2;
}

/* Sends one beat (the first one through hb_init).
 * 0: sent or dropped (queue full). 1: supervisor gone. -1: error, logged. */
static int send_beat(int first)
{
	int r = first ? hb_init() : hb_beat();

	if (first && r == 0) {
		fprintf(stderr, "fake_child: %s not set\n", HB_ENV);
		return -1;
	}
	if (r >= 0)
		return 0;
	if (errno == EPIPE)
		return 1;
	fprintf(stderr, "fake_child: heartbeat: %s\n", strerror(errno));
	return -1;
}

int main(int argc, char **argv)
{
	const struct timespec one_s = { 1, 0 };
	struct sigaction sa;
	sigset_t term, old;
	int status = 0, beats = -1;          /* -1: beat until told to stop */
	int silent = 0, stubborn = 0, i, r;

	if (argc == 2 && strcmp(argv[1], "beat") == 0) {
		/* defaults */
	} else if (argc == 2 && strcmp(argv[1], "silent") == 0) {
		silent = 1;
	} else if (argc == 2 && strcmp(argv[1], "stubborn") == 0) {
		stubborn = 1;
	} else if (argc == 4 && strcmp(argv[1], "exit") == 0) {
		if (parse_int(argv[2], 0, 255, &status) != 0 ||
		    parse_int(argv[3], 0, INT_MAX, &beats) != 0)
			return usage();
	} else {
		return usage();
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = stubborn ? SIG_IGN : on_term;
	if (sigemptyset(&sa.sa_mask) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
		perror("fake_child: sigaction");
		return 3;
	}

	if (silent) {
		/* Block SIGTERM, then wait for it with sigsuspend: no lost-wakeup race. */
		if (sigemptyset(&term) != 0 || sigaddset(&term, SIGTERM) != 0 ||
		    sigprocmask(SIG_BLOCK, &term, &old) != 0) {
			perror("fake_child: sigprocmask");
			return 3;
		}
		while (!stop)
			(void)sigsuspend(&old);     /* always -1/EINTR by design */
		return 0;
	}

	for (i = 0; !stop && (beats < 0 || i < beats); i++) {
		if (i > 0)
			(void)nanosleep(&one_s, NULL);  /* EINTR = SIGTERM; checked next */
		if (stop)
			break;
		r = send_beat(i == 0);
		if (r != 0)
			return r > 0 ? 0 : 3;
	}
	if (hb_close() != 0) {
		perror("fake_child: close heartbeat");
		return 3;
	}
	return stop ? 0 : status;
}
