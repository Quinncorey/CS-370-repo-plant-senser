/* plant-supervisor.c: fork/exec the daemons, watch pids and heartbeats, restart after 5 s silence, pet watchdog every 10 s
 *
 * Owner: Quinn (supervision, claimed 2026-11-02; plan first drafted for Larry). Menu
 * mechanism E (multi-process with supervision), backed by the hardware watchdog.
 * Status: flags, child table and signals done; start/restart, watchdog and shutdown
 * follow (plan chunks B-E).
 *
 * usage: plant-supervisor [-W] [-w watchdog] [-r ring] -c 'name path [args...]' ...
 *   -c  one child per flag, in start order; split on spaces, no quoting. Production:
 *       plant-store, plant-sampler, plant-analyzer, plant-ui (each one's consumer
 *       must be ready before it starts; the analyzer and UI join once they exist).
 *       -S/replay flags are passed in the child's own args; the supervisor never
 *       touches sensor data, so it has nothing of its own to label.
 *   -W  no watchdog (off-Pi tests, asan runs)
 *   -w  watchdog device (default /dev/watchdog)
 *   -r  shm ring to unlink after a clean full shutdown (default RING_SHM_NAME)
 *
 * Starting one child: socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC); the child
 * clears CLOEXEC on its end only, gets PLANTMON_HB_FD=<n>, default signal mask and
 * handlers, stdin on /dev/null, then execv. The parent closes the child's end at once.
 * Every other supervisor fd is CLOEXEC (CLAUDE.md: no orphaned fds across restart).
 *
 * Main loop: one poll() over the heartbeat fds + a signalfd (SIGCHLD, SIGTERM, SIGINT);
 * the timeout is the nearest deadline, so silence is caught on time, not up to 1 s late.
 *   heartbeat   one struct hb_msg; HB_MAGIC and pid must match; CLOCK_MONOTONIC only.
 *   silent 5 s  SIGKILL at once (decided 2026-11-02): a hung or stopped child can't act
 *               on SIGTERM, and the store and ring survive kill -9 with 0 records lost.
 *               Keeps eval #4 (restart within 6 s). RESTART <name> reason=heartbeat
 *   exit        RESTART <name> reason=exit status=N | reason=signal sig=N
 *   first beat  none within 60 s of start counts as a heartbeat failure.
 *   backoff     0, 1, 2, 4, 8, 16, then 30 s; reset after 5 min healthy.
 *   give up     10 failures within 10 min -> GIVE_UP <name>, then one try every 10 min.
 *               The others keep running. No reboot for child failures.
 *
 * Watchdog: 15 s timeout (WDIOC_SETTIMEOUT), pet every 10 s from the main loop only, so
 * a hung supervisor resets the board (eval #5). Reset reason from WDIOC_GETBOOTSTATUS.
 *
 * Shutdown (SIGTERM/SIGINT): SIGTERM children in reverse start order, up to 5 s each,
 * then SIGKILL; reap all; unlink the ring; magic close 'V'; exit 0.
 * Exit codes: 0 clean, 1 startup failure (bad flags, signalfd, watchdog open).
 * A child that can't exec is a child failure (restart + backoff), not exit 1.
 */
#define _GNU_SOURCE  /* signalfd */

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/types.h>
#include <unistd.h>

#include "heartbeat.h"
#include "ring.h"

#define MAX_CHILDREN     8
#define MAX_ARGS         16        /* per child, path included */
#define SILENCE_MS       5000      /* heartbeat silence -> SIGKILL */
#define FIRST_BEAT_MS    60000     /* CLAUDE.md: first beat within 60 s */
#define HEALTHY_MS       300000    /* 5 min healthy resets the backoff */
#define FAIL_WINDOW_MS   600000    /* GIVE_UP: FAIL_LIMIT failures in 10 min */
#define FAIL_LIMIT       10
#define GIVE_UP_RETRY_MS 600000    /* after GIVE_UP: one try every 10 min */
#define STOP_WAIT_MS     5000      /* clean shutdown: SIGTERM grace per child */
#define WDT_TIMEOUT_S    15
#define WDT_PET_MS       10000
#define DEFAULT_WDT      "/dev/watchdog"

struct child {
	char *buf;                  /* strdup of the -c spec; name/argv point into it */
	const char *name;
	char *argv[MAX_ARGS + 1];   /* argv[0] = path, NULL-terminated */
	pid_t pid;                  /* 0: not running */
	int hb;                     /* our end of the heartbeat pair, -1: none */
	int64_t started_ms;         /* CLOCK_MONOTONIC, ms */
	int64_t last_beat_ms;       /* -1: no beat since this start */
	int64_t next_start_ms;      /* backoff: earliest restart */
	unsigned backoff_i;         /* index into backoff_s */
	int64_t fail_ms[FAIL_LIMIT];/* times of the last FAIL_LIMIT failures, ring */
	unsigned fail_n;            /* failures recorded, total */
	int gave_up;
};

struct sup {
	struct child c[MAX_CHILDREN];
	size_t n;
	const char *wdt_path;       /* NULL with -W */
	const char *ring_name;
	int sfd;                    /* signalfd */
	int wdt;                    /* watchdog fd, -1: none */
};

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	fputs("plant-supervisor: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* "name path [args...]" -> c. 0, or -1 with a message logged. */
static int parse_spec(struct child *c, const char *spec)
{
	char *save, *tok;
	size_t argc = 0;

	c->buf = strdup(spec);
	if (!c->buf) {
		logmsg("-c '%s': %s", spec, strerror(errno));
		return -1;
	}
	c->name = strtok_r(c->buf, " ", &save);
	while ((tok = strtok_r(NULL, " ", &save)) != NULL) {
		if (argc == MAX_ARGS) {
			logmsg("-c '%s': more than %d args", spec, MAX_ARGS);
			return -1;
		}
		c->argv[argc++] = tok;
	}
	if (!c->name || argc == 0 || !strchr(c->argv[0], '/')) {
		logmsg("-c '%s': want 'name path [args...]' with a path containing '/'", spec);
		return -1;
	}
	c->argv[argc] = NULL;
	c->hb = -1;
	c->last_beat_ms = -1;
	return 0;
}

int main(int argc, char **argv)
{
	struct sup s = { .wdt_path = DEFAULT_WDT, .ring_name = RING_SHM_NAME,
			 .sfd = -1, .wdt = -1 };
	sigset_t set;
	size_t i, j;
	int opt, ret = 1;

	while ((opt = getopt(argc, argv, "c:Ww:r:")) != -1) {
		switch (opt) {
		case 'c':
			if (s.n == MAX_CHILDREN) {
				logmsg("more than %d children", MAX_CHILDREN);
				goto out;
			}
			if (parse_spec(&s.c[s.n++], optarg) != 0)
				goto out;
			break;
		case 'W': s.wdt_path = NULL; break;
		case 'w': s.wdt_path = optarg; break;
		case 'r': s.ring_name = optarg; break;
		default:
			goto usage;
		}
	}
	if (optind != argc || s.n == 0)
		goto usage;
	for (i = 0; i < s.n; i++)
		for (j = 0; j < i; j++)
			if (strcmp(s.c[i].name, s.c[j].name) == 0) {
				logmsg("child name '%s' used twice", s.c[i].name);
				goto out;
			}

	/* Blocked here, read only through the signalfd; children get the default mask back. */
	sigemptyset(&set);
	sigaddset(&set, SIGCHLD);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
		logmsg("sigprocmask: %s", strerror(errno));
		goto out;
	}
	s.sfd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	if (s.sfd < 0) {
		logmsg("signalfd: %s", strerror(errno));
		goto out;
	}
	logmsg("START children=%zu watchdog=%s", s.n, s.wdt_path ? s.wdt_path : "off");

	/* TODO(chunk B-E): watchdog open, start children, main loop, shutdown. */
	ret = 0;
	goto out;

usage:
	fprintf(stderr, "usage: %s [-W] [-w watchdog] [-r ring] -c 'name path [args...]' ...\n",
		argv[0]);
out:
	if (s.sfd >= 0 && close(s.sfd) != 0)
		logmsg("close signalfd: %s", strerror(errno));
	for (i = 0; i < s.n; i++)
		free(s.c[i].buf);
	return ret;
}
