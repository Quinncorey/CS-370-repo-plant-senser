/* plant-supervisor.c: fork/exec the daemons, watch pids and heartbeats, restart after 5 s silence, pet watchdog every 10 s
 *
 * Owner: Quinn (supervision, claimed 2026-11-02; plan first drafted for Larry). Menu
 * mechanism E (multi-process with supervision), backed by the hardware watchdog.
 * Status: mechanism E complete; tests follow (plan chunk F).
 *
 * usage: plant-supervisor [-W] [-w watchdog] [-r ring] [-T div] -c 'name path [args...]' ...
 *   -c  one child per flag, in start order; split on spaces, no quoting. Production:
 *       plant-store, plant-sampler, plant-analyzer, plant-ui (each one's consumer
 *       must be ready before it starts; the analyzer and UI join once they exist).
 *       -S/replay flags are passed in the child's own args; the supervisor never
 *       touches sensor data, so it has nothing of its own to label.
 *   -W  no watchdog (off-Pi tests, asan runs)
 *   -T  TEST ONLY, needs -W: divide backoff, give-up, healthy-reset and first-beat
 *       times by N (first beat never below 1 s). Silence (5 s), shutdown grace and
 *       the watchdog are never scaled. Logged as TEST_TIMING divisor=N.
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
 * SIGCONT follows each SIGTERM, so a stopped child (e.g. a SIGSTOPped store) still
 * flushes. The watchdog is petted throughout: 4 x 5 s is past its 15 s timeout.
 * Exit codes: 0 clean, 1 startup failure (bad flags, signalfd, watchdog open).
 * On exit 1 the watchdog is left armed (closed without 'V'), so the hardware
 * backstop still applies; only a rejected WDIOC_SETTIMEOUT disarms first.
 * A child that can't exec is a child failure (restart + backoff), not exit 1.
 */
#define _GNU_SOURCE  /* signalfd */

#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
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

static const unsigned backoff_s[] = { 0, 1, 2, 4, 8, 16, 30 };
#define N_BACKOFF (sizeof(backoff_s) / sizeof(backoff_s[0]))
#define MAX_TIME_DIV     10000

static int64_t time_div = 1;  /* -T; 1 in production */

/* A policy time in ms, divided by -T. Silence, shutdown grace and the watchdog
 * never go through this: evals #4 and #5 measure those at real time. */
static int64_t policy_ms(int64_t ms)
{
	return ms / time_div;
}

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
	int killed;                 /* we sent SIGKILL for silence; the reap logs reason=heartbeat */
};

struct sup {
	struct child c[MAX_CHILDREN];
	size_t n;
	const char *wdt_path;       /* NULL with -W */
	const char *ring_name;
	int sfd;                    /* signalfd */
	int wdt;                    /* watchdog fd, -1: none */
	int64_t next_pet_ms;
};

/*
 * One whole line per write(): a write of <= PIPE_BUF (4096) bytes to a pipe is
 * atomic, so lines from daemons sharing one stderr never split into each other.
 * A message too long for the buffer is cut and ends in "...[CUT]"; the '\n'
 * always fits. (The supervisor has no SYNTH/REPLAY label: it handles no data.)
 */
#define LOG_LINE_MAX 512
_Static_assert(LOG_LINE_MAX <= 4096, "a log line must fit in PIPE_BUF");

static void log_write(const char *p, size_t len)
{
	while (len > 0) {
		ssize_t w = write(STDERR_FILENO, p, len);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;  /* stderr itself failed: nowhere left to report it */
		}
		p += w;
		len -= (size_t)w;
	}
}

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logmsg(const char *fmt, ...)
{
	static const char prefix[] = "plant-supervisor: ", cut[] = "...[CUT]";
	char line[LOG_LINE_MAX];
	size_t room = sizeof(line) - 1;  /* text ends before the '\n' */
	size_t len = sizeof(prefix) - 1;
	int saved = errno, n;
	va_list ap;

	memcpy(line, prefix, len);
	va_start(ap, fmt);
	n = vsnprintf(line + len, room - len, fmt, ap);
	va_end(ap);
	if (n < 0) {
		memcpy(line + len, "LOG_FORMAT_ERROR", 16);
		n = 16;
	}
	if ((size_t)n >= room - len) {  /* didn't fit: keep what did, mark the cut */
		len = room - 1;
		memcpy(line + len - (sizeof(cut) - 1), cut, sizeof(cut) - 1);
	} else {
		len += (size_t)n;
	}
	line[len++] = '\n';
	log_write(line, len);
	errno = saved;  /* callers may still be looking at errno */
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

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);  /* never wall time: no RTC, NTP may step */
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Child side of fork: never returns. hb_end is the child's end of the pair. */
static void exec_child(const struct child *c, int hb_end, const sigset_t *blocked)
{
	char fdstr[16];
	int fd, sig;

	/* If our own stdio was closed, the pair may sit on 0-2; move it before dup2. */
	if (hb_end <= STDERR_FILENO && (hb_end = fcntl(hb_end, F_DUPFD, STDERR_FILENO + 1)) < 0)
		goto fail;
	/* stdin from /dev/null: the daemons read nothing. stdout/stderr stay (journal). */
	fd = open("/dev/null", O_RDONLY);
	if (fd < 0 || dup2(fd, STDIN_FILENO) < 0)
		goto fail;
	if (fd != STDIN_FILENO)
		close(fd);
	if (fcntl(hb_end, F_SETFD, 0) != 0)  /* clear CLOEXEC on this end only */
		goto fail;
	snprintf(fdstr, sizeof(fdstr), "%d", hb_end);
	if (setenv(HB_ENV, fdstr, 1) != 0)
		goto fail;
	/* Ignored signals survive exec (systemd ignores SIGPIPE for services), so put
	 * every disposition back. EINVAL for SIGKILL/SIGSTOP/glibc's RT signals is expected. */
	for (sig = 1; sig < NSIG; sig++)
		(void)signal(sig, SIG_DFL);
	if (sigprocmask(SIG_UNBLOCK, blocked, NULL) != 0)
		goto fail;
	execv(c->argv[0], c->argv);
fail:
	fprintf(stderr, "plant-supervisor: %s: exec %s: %s\n", c->name, c->argv[0], strerror(errno));
	_exit(127);
}

/* Forks c with a fresh heartbeat pair. 0: forked (a failed exec comes back as exit
 * 127 through the reap). -1: socketpair/fork failed, logged. */
static int start_child(struct child *c, const sigset_t *blocked)
{
	int sv[2];
	pid_t pid;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		logmsg("%s: socketpair: %s", c->name, strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		logmsg("%s: fork: %s", c->name, strerror(errno));
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	if (pid == 0)
		exec_child(c, sv[1], blocked);
	if (close(sv[1]) != 0)  /* only the child holds that end now */
		logmsg("%s: close child end: %s", c->name, strerror(errno));
	c->pid = pid;
	c->hb = sv[0];
	c->started_ms = now_ms();
	c->last_beat_ms = -1;
	logmsg("SPAWN %s pid=%d", c->name, (int)pid);
	return 0;
}

static void child_gone(struct child *c, int status)
{
	if (WIFEXITED(status))
		logmsg("EXIT %s pid=%d status=%d", c->name, (int)c->pid, WEXITSTATUS(status));
	else
		logmsg("EXIT %s pid=%d signal=%d", c->name, (int)c->pid, WTERMSIG(status));
	if (c->hb >= 0 && close(c->hb) != 0)
		logmsg("%s: close heartbeat: %s", c->name, strerror(errno));
	c->hb = -1;
	c->pid = 0;
}

/* Drains c's heartbeat fd. A good beat moves last_beat_ms. EOF or a socket error
 * closes our end; the exit itself arrives through the reap, or the silence deadline. */
static void read_beats(struct child *c, int64_t now)
{
	ssize_t n;

	for (;;) {
		struct hb_msg m = { 0 };  /* zeroed: a short message mustn't log garbage */

		n = recv(c->hb, &m, sizeof(m), MSG_DONTWAIT | MSG_TRUNC);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return;
		if (n <= 0) {
			if (n < 0 && errno != ECONNRESET)
				logmsg("%s: recv heartbeat: %s", c->name, strerror(errno));
			if (close(c->hb) != 0)
				logmsg("%s: close heartbeat: %s", c->name, strerror(errno));
			c->hb = -1;
			return;
		}
		if (n != (ssize_t)sizeof(m) || m.magic != HB_MAGIC || m.pid != (uint32_t)c->pid) {
			logmsg("BAD_BEAT %s len=%zd magic=0x%08x pid=%u", c->name, n, m.magic, m.pid);
			continue;
		}
		if (c->last_beat_ms < 0)
			logmsg("BEAT0 %s pid=%d after_ms=%lld", c->name, (int)c->pid,
			       (long long)(now - c->started_ms));
		c->last_beat_ms = now;
	}
}

/* c died (exit, signal, our SIGKILL) or couldn't be forked: count the failure, pick
 * the delay, log RESTART. ran_ms = how long this start lasted. */
static void schedule_restart(struct child *c, int64_t now, int64_t ran_ms, const char *why)
{
	unsigned delay_s;

	/* 5 min up implies healthy: a silent child is killed at 60 s or 5 s.
	 * Forget the failure history too, so GIVE_UP needs 10 fresh failures. */
	if (ran_ms >= policy_ms(HEALTHY_MS)) {
		c->backoff_i = 0;
		c->gave_up = 0;
		c->fail_n = 0;
	}
	delay_s = backoff_s[c->backoff_i];
	if (c->backoff_i + 1 < N_BACKOFF)
		c->backoff_i++;
	c->fail_ms[c->fail_n % FAIL_LIMIT] = now;
	c->fail_n++;
	/* After the store, slot fail_n % FAIL_LIMIT holds the 10th-newest failure. */
	if (c->fail_n >= FAIL_LIMIT &&
	    now - c->fail_ms[c->fail_n % FAIL_LIMIT] <= policy_ms(FAIL_WINDOW_MS)) {
		if (!c->gave_up)
			logmsg("GIVE_UP %s failures=%d window_s=%d retry_s=%d", c->name,
			       FAIL_LIMIT, FAIL_WINDOW_MS / 1000, GIVE_UP_RETRY_MS / 1000);
		c->gave_up = 1;
	}
	if (c->gave_up)
		delay_s = GIVE_UP_RETRY_MS / 1000;
	c->next_start_ms = now + policy_ms((int64_t)delay_s * 1000);
	logmsg("RESTART %s %s in_s=%u", c->name, why, delay_s);
}

/* One SIGCHLD can stand for several exits, so loop until none are left. */
static void reap_children(struct sup *s, int stopping)
{
	pid_t pid;
	size_t i;
	int status;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		for (i = 0; i < s->n && s->c[i].pid != pid; i++)
			;
		if (i == s->n) {
			logmsg("reaped unknown pid=%d", (int)pid);
		} else if (stopping) {
			child_gone(&s->c[i], status);  /* shutting down: logged, not restarted */
		} else {
			struct child *c = &s->c[i];
			int64_t now = now_ms();
			char why[48];

			if (c->killed)
				snprintf(why, sizeof(why), "reason=heartbeat");
			else if (WIFEXITED(status))
				snprintf(why, sizeof(why), "reason=exit status=%d", WEXITSTATUS(status));
			else
				snprintf(why, sizeof(why), "reason=signal sig=%d", WTERMSIG(status));
			child_gone(c, status);  /* still logs EXIT, closes the fd */
			c->killed = 0;
			schedule_restart(c, now, now - c->started_ms, why);
		}
	}
	if (pid < 0 && errno != ECHILD)
		logmsg("waitpid: %s", strerror(errno));
}

/* Drains the signalfd, then reaps once, so a SIGCHLD in the same batch as a TERM
 * isn't restarted. 0, or -1 on a read error (logged). Sets *stop on TERM/INT. */
static int read_signals(struct sup *s, int *stop)
{
	struct signalfd_siginfo si;
	ssize_t n;
	int chld = 0, ret = 0;

	for (;;) {
		n = read(s->sfd, &si, sizeof(si));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			break;
		if (n != (ssize_t)sizeof(si)) {
			logmsg("read signalfd: %s", n < 0 ? strerror(errno) : "short read");
			ret = -1;
			break;
		}
		if (si.ssi_signo == SIGCHLD) {
			chld = 1;
		} else if (!*stop) {  /* a second TERM during shutdown changes nothing */
			logmsg("STOP signal=%u", si.ssi_signo);
			*stop = 1;
		}
	}
	if (chld)
		reap_children(s, *stop);
	return ret;
}

/* When c next needs attention (ms), or -1 if it's waiting for its reap. */
static int64_t child_due(const struct child *c)
{
	int64_t first = policy_ms(FIRST_BEAT_MS);

	if (c->pid == 0)
		return c->next_start_ms;
	if (c->killed)
		return -1;
	if (first < 1000)
		first = 1000;  /* -T: a slow asan/valgrind start must still get to beat 0 */
	return c->last_beat_ms >= 0 ? c->last_beat_ms + SILENCE_MS
				    : c->started_ms + first;
}

/* Acts on every due child (SIGKILL the silent, start the backed-off), then returns
 * the nearest deadline, or -1 if there is none. */
static int64_t tick(struct sup *s, int64_t now, const sigset_t *blocked)
{
	int64_t due, next = -1;
	size_t i;

	for (i = 0; i < s->n; i++) {
		struct child *c = &s->c[i];

		due = child_due(c);
		if (due < 0 || now < due)
			continue;
		if (c->pid == 0) {
			if (start_child(c, blocked) != 0)
				schedule_restart(c, now, 0, "reason=spawn_failed");
			continue;
		}
		logmsg("SILENT %s pid=%d ms=%lld", c->name, (int)c->pid,
		       (long long)(now - (c->last_beat_ms >= 0 ? c->last_beat_ms : c->started_ms)));
		if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)  /* ESRCH: already dying */
			logmsg("kill %s: %s", c->name, strerror(errno));
		c->killed = 1;
	}
	for (i = 0; i < s->n; i++) {  /* second pass: actions above moved the deadlines */
		due = child_due(&s->c[i]);
		if (due >= 0 && (next < 0 || due < next))
			next = due;
	}
	return next;
}

/* Magic close: 'V' then close, so a clean stop doesn't reset the board. */
static void wdt_disarm(struct sup *s)
{
	if (s->wdt < 0)
		return;
	if (write(s->wdt, "V", 1) != 1)
		logmsg("WATCHDOG magic close failed: %s (board will reset)", strerror(errno));
	else
		logmsg("WATCHDOG disarmed");
	if (close(s->wdt) != 0)
		logmsg("close watchdog: %s", strerror(errno));
	s->wdt = -1;
}

/* Opens and arms the watchdog. 0, or -1 (logged, disarmed again): exit 1. */
static int wdt_open(struct sup *s, int64_t now)
{
	int t = WDT_TIMEOUT_S, flags;

	s->wdt = open(s->wdt_path, O_WRONLY | O_CLOEXEC);
	if (s->wdt < 0) {
		logmsg("open %s: %s", s->wdt_path, strerror(errno));
		return -1;
	}
	if (ioctl(s->wdt, WDIOC_SETTIMEOUT, &t) != 0) {
		logmsg("WDIOC_SETTIMEOUT %d: %s", WDT_TIMEOUT_S, strerror(errno));
		wdt_disarm(s);
		return -1;
	}
	/* The driver writes back what it really set (it may round). */
	if (t * 1000 <= WDT_PET_MS) {
		logmsg("WATCHDOG timeout_s=%d is not longer than pet_s=%d", t, WDT_PET_MS / 1000);
		wdt_disarm(s);
		return -1;
	}
	logmsg("WATCHDOG %s timeout_s=%d pet_s=%d", s->wdt_path, t, WDT_PET_MS / 1000);
	if (ioctl(s->wdt, WDIOC_GETBOOTSTATUS, &flags) != 0)
		logmsg("BOOT reset_reason=unknown (%s)", strerror(errno));
	else
		logmsg("BOOT reset_reason=%s bootstatus=0x%x",
		       (flags & WDIOF_CARDRESET) ? "watchdog" : "none", flags);
	s->next_pet_ms = now;  /* first pet on the first loop pass */
	return 0;
}

static void wdt_pet(struct sup *s, int64_t now)
{
	if (write(s->wdt, "p", 1) == 1) {
		s->next_pet_ms = now + WDT_PET_MS;
		return;
	}
	logmsg("WATCHDOG pet failed: %s", strerror(errno));
	s->next_pet_ms = now + 1000;  /* retry soon, without spinning */
}

/* Pets if due. Returns the nearer of due and the next pet (-1: none). */
static int64_t wdt_tick(struct sup *s, int64_t now, int64_t due)
{
	if (s->wdt < 0)
		return due;
	if (now >= s->next_pet_ms)
		wdt_pet(s, now);
	return due < 0 || s->next_pet_ms < due ? s->next_pet_ms : due;
}

/* Waits up to ms (-1: forever) for c to be reaped, petting the watchdog meanwhile:
 * a 4-child shutdown can take 4 x 5 s, past the 15 s timeout. 0: gone, -1: not. */
static int wait_child(struct sup *s, struct child *c, int64_t ms)
{
	int64_t now = now_ms(), end = ms < 0 ? -1 : now + ms, due;
	int stop = 1;

	while (c->pid > 0) {
		struct pollfd pfd = { .fd = s->sfd, .events = POLLIN };

		now = now_ms();
		if (end >= 0 && now >= end)
			return -1;
		due = wdt_tick(s, now, end);
		if (poll(&pfd, 1, due < 0 ? -1 : due <= now ? 0 : (int)(due - now)) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			return -1;
		}
		if (pfd.revents && read_signals(s, &stop) != 0)
			return -1;
	}
	return 0;
}

/* Clean stop: SIGTERM in reverse start order (the store last, so it can flush), up to
 * STOP_WAIT_MS each, then SIGKILL. Nothing reaped here is restarted. */
static void shutdown_children(struct sup *s)
{
	size_t i = s->n;

	while (i-- > 0) {
		struct child *c = &s->c[i];

		if (c->pid == 0)
			continue;
		if (kill(c->pid, SIGTERM) != 0 && errno != ESRCH)
			logmsg("kill %s: %s", c->name, strerror(errno));
		/* A stopped child keeps TERM pending; continue it so it can flush and exit. */
		if (kill(c->pid, SIGCONT) != 0 && errno != ESRCH)
			logmsg("kill %s SIGCONT: %s", c->name, strerror(errno));
		if (wait_child(s, c, STOP_WAIT_MS) == 0)
			continue;
		logmsg("STOP_TIMEOUT %s pid=%d ms=%d, SIGKILL", c->name, (int)c->pid, STOP_WAIT_MS);
		if (kill(c->pid, SIGKILL) != 0 && errno != ESRCH)
			logmsg("kill %s: %s", c->name, strerror(errno));
		if (wait_child(s, c, -1) != 0)
			logmsg("%s pid=%d not reaped", c->name, (int)c->pid);
	}
}

int main(int argc, char **argv)
{
	struct sup s = { .wdt_path = DEFAULT_WDT, .ring_name = RING_SHM_NAME,
			 .sfd = -1, .wdt = -1 };
	sigset_t set;
	size_t i, j;
	int opt, ret = 1, stop = 0;

	while ((opt = getopt(argc, argv, "c:Ww:r:T:")) != -1) {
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
		case 'T': {
			char *end;
			long v;

			errno = 0;
			v = strtol(optarg, &end, 10);
			if (errno || end == optarg || *end || v < 1 || v > MAX_TIME_DIV) {
				logmsg("-T '%s': want 1..%d", optarg, MAX_TIME_DIV);
				goto out;
			}
			time_div = v;
			break;
		}
		default:
			goto usage;
		}
	}
	if (optind != argc || s.n == 0)
		goto usage;
	if (time_div > 1 && s.wdt_path) {
		logmsg("-T is for tests only and needs -W");
		goto out;
	}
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
	/* A dead stderr reader mustn't kill us; children get SIG_DFL back in exec_child. */
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		logmsg("signal SIGPIPE: %s", strerror(errno));
		goto out;
	}
	logmsg("START children=%zu watchdog=%s", s.n, s.wdt_path ? s.wdt_path : "off");
	if (time_div > 1)
		logmsg("TEST_TIMING divisor=%lld", (long long)time_div);
	if (s.wdt_path && wdt_open(&s, now_ms()) != 0)
		goto out;  /* before any child: nothing to stop */

	for (i = 0; i < s.n; i++)
		if (start_child(&s.c[i], &set) != 0)
			goto shutdown;  /* startup failure: exit 1, after stopping the ones started */

	while (!stop) {
		struct pollfd pfd[MAX_CHILDREN + 1];
		struct child *who[MAX_CHILDREN + 1];
		int64_t now = now_ms(), due = wdt_tick(&s, now, tick(&s, now, &set));
		int timeout = due < 0 ? -1 : due <= now ? 0 : (int)(due - now);
		nfds_t np = 1;

		pfd[0] = (struct pollfd){ .fd = s.sfd, .events = POLLIN };
		for (i = 0; i < s.n; i++)
			if (s.c[i].hb >= 0) {
				pfd[np] = (struct pollfd){ .fd = s.c[i].hb, .events = POLLIN };
				who[np++] = &s.c[i];
			}
		if (poll(pfd, np, timeout) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			goto shutdown;
		}
		now = now_ms();
		for (j = 1; j < np; j++)
			if (pfd[j].revents)
				read_beats(who[j], now);
		if (pfd[0].revents && read_signals(&s, &stop) != 0)
			goto shutdown;
	}
	ret = 0;
shutdown:
	shutdown_children(&s);
	if (ret == 0) {
		/* ring.h: the supervisor unlinks after a clean full shutdown. */
		if (shm_unlink(s.ring_name) != 0 && errno != ENOENT)
			logmsg("shm_unlink %s: %s", s.ring_name, strerror(errno));
		wdt_disarm(&s);
		logmsg("EXIT clean");
	}
	goto out;

usage:
	fprintf(stderr, "usage: %s [-W] [-w watchdog] [-r ring] [-T div] -c 'name path [args...]' ...\n",
		argv[0]);
out:
	/* Not disarmed on an unclean exit: the hardware watchdog stays as the backstop. */
	if (s.wdt >= 0 && close(s.wdt) != 0)
		logmsg("close watchdog: %s", strerror(errno));
	if (s.sfd >= 0 && close(s.sfd) != 0)
		logmsg("close signalfd: %s", strerror(errno));
	for (i = 0; i < s.n; i++)
		free(s.c[i].buf);
	return ret;
}
