/* plant-analyzer.c: drying model + forecast, fed from the store's log, pushed over UDS
 *
 * Owner: Larry (claimed 2026-12-02). This is "the intelligence": all of it is ours.
 * No LLM/cloud calls, no pretrained models, no network (graded boundary in CLAUDE.md).
 *
 * In:  the store's 8 B mq doorbell (proto.h). The doorbell only says "the log grew";
 *      the records are read from the log itself (plog_iter_*) from our own cursor,
 *      the same path as the startup rebuild, so live and rebuilt views agree
 *      (ruling 3). Records already hold soil as 0.01 % of range.
 *      Plant + species profile from plants.db (plantdb_load_profiles), read-only.
 * Out: pm_status pushes on PM_UDS_PATH (proto.h): SNAPSHOT on accept, PERIODIC after
 *      each 1/min model pass, EVENT on a state change or a button press.
 *
 * One thread, one poll() loop (decided 2026-12-02, replaces the T1-T4 + mutex plan):
 *   signalfd   SIGTERM/SIGINT -> clean exit; SIGHUP -> reload plants.db
 *   timerfd    1 s tick: heartbeat, staleness, the 1/min model pass + PERIODIC push
 *   mq fd      doorbell -> read new records from the log          (step A2)
 *   UDS        listener + up to PM_UDS_MAX_CLIENTS subscribers    (step A4)
 * The heartbeat only beats from the loop, so a stuck loop stops beating and the
 * supervisor restarts us. No locks: nothing is shared between threads.
 *
 * Model (analyzer/model.[ch], a pure function; step A3), numbers ruled 2026-10-24:
 *  - slope: least squares of soil vs mono_s over the last W = 12 h, or since the fit
 *    last restarted if shorter. PS_F_SOIL_INVALID records are skipped.
 *  - forecast needs 3 h since the restart AND >= 80 % of the expected aggregates.
 *    time to threshold = (soil - species min) / -rate, only while drying.
 *  - the fit restarts on: PM_EV_BUTTON; soil >= 10 points above its 5 min minimum
 *    (watering); PM_EV_BOOT, a new boot number, or a seq jump (mono_s restarts).
 *  - states, first match wins: SENSOR_FAULT (probe invalid, store IO fault, no new
 *    record for > 30 s on our own clock), WATER_NOW, OVERWATERED, ENV_WARNING,
 *    NOT_READY (no forecast), WATER_SOON (forecast < N = 24 h), OK.
 *    Every change logs STATE from=... to=... reason=...
 * Replay: rates use the records' mono_s (recording time), so replayed rates stay true;
 * data age and staleness use our clock since the last new record, never mono_s.
 * Relay: out of scope (decided 2026-12-02).
 *
 * Flags of every record used are OR'd into each push, and log lines carry
 * [SYNTH]/[REPLAY] after the first such record, so made-up data stays labeled.
 * SIGHUP: reload plants.db; on failure keep the old profile (PROFILE_LOAD_FAILED).
 * Exit codes: 0 clean (SIGTERM/SIGINT, or the supervisor is gone), 1 startup failure,
 * 2 runtime failure.
 */
#define _GNU_SOURCE  /* signalfd, timerfd */

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "heartbeat.h"
#include "plantmon_uapi.h"
#include "proto.h"

#define DEFAULT_DIR  "/var/lib/plantmon/log"
#define DEFAULT_DB   "/var/lib/plantmon/plants.db"

struct analyzer {
	const char *dir, *mq_name, *sock_path, *db_path;
	int sig_fd, tick_fd;
	unsigned label;   /* PS_F_SYNTH | PS_F_REPLAY of the newest record, for log lines */
	int stop, rc;
};

/* --- logging: one whole line per write(), like the other daemons --- */

#define LOG_LINE_MAX 512
_Static_assert(LOG_LINE_MAX <= 4096, "a log line must fit in PIPE_BUF");

static unsigned log_label;  /* copy of analyzer.label; the loop is the only thread */

static const char *label_tag(void)
{
	return (log_label & PS_F_SYNTH)
		? ((log_label & PS_F_REPLAY) ? " [SYNTH] [REPLAY]" : " [SYNTH]")
		: ((log_label & PS_F_REPLAY) ? " [REPLAY]" : "");
}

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
	static const char prefix[] = "plant-analyzer: ", cut[] = "...[CUT]";
	const char *tag = label_tag();
	char line[LOG_LINE_MAX];
	size_t taglen = strlen(tag);
	size_t room = sizeof(line) - taglen - 1;  /* text ends before the tag + '\n' */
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
	memcpy(line + len, tag, taglen);
	len += taglen;
	line[len++] = '\n';
	log_write(line, len);
	errno = saved;
}

/* --- setup --- */

/* Blocks SIGTERM/SIGINT/SIGHUP and returns a signalfd for them, or -1. */
static int signals_setup(void)
{
	sigset_t set;
	int fd;

	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) {
		logmsg("sigprocmask: %s", strerror(errno));
		return -1;
	}
	fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	if (fd < 0)
		logmsg("signalfd: %s", strerror(errno));
	return fd;
}

/* A 1 s periodic CLOCK_MONOTONIC timerfd, or -1. */
static int tick_setup(void)
{
	struct itimerspec its = { .it_interval = { HB_PERIOD_S, 0 }, .it_value = { HB_PERIOD_S, 0 } };
	int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

	if (fd < 0) {
		logmsg("timerfd_create: %s", strerror(errno));
		return -1;
	}
	if (timerfd_settime(fd, 0, &its, NULL) != 0) {
		logmsg("timerfd_settime: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

/* --- loop handlers --- */

static void on_signal(struct analyzer *a)
{
	struct signalfd_siginfo si;
	ssize_t n;

	while ((n = read(a->sig_fd, &si, sizeof(si))) == (ssize_t)sizeof(si)) {
		if (si.ssi_signo == SIGHUP) {
			logmsg("SIGHUP: reload not implemented yet (step A5)");
		} else {
			logmsg("signal %u: shutting down", si.ssi_signo);
			a->stop = 1;
		}
	}
	if (n < 0 && errno != EAGAIN && errno != EINTR) {
		logmsg("read signalfd: %s", strerror(errno));
		a->stop = 1;
		a->rc = 2;
	}
}

static void on_tick(struct analyzer *a)
{
	uint64_t expirations;

	if (read(a->tick_fd, &expirations, sizeof(expirations)) < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return;
		logmsg("read timerfd: %s", strerror(errno));
		a->stop = 1;
		a->rc = 2;
		return;
	}
	if (hb_beat() != 0) {
		if (errno == EPIPE) {
			logmsg("supervisor gone (heartbeat EPIPE): shutting down");
		} else {
			logmsg("heartbeat: %s", strerror(errno));
			a->rc = 2;
		}
		a->stop = 1;
	}
}

static int run(struct analyzer *a)
{
	enum { P_SIG, P_TICK, P_N };
	struct pollfd pfd[P_N] = {
		[P_SIG]  = { .fd = a->sig_fd,  .events = POLLIN },
		[P_TICK] = { .fd = a->tick_fd, .events = POLLIN },
	};

	while (!a->stop) {
		if (poll(pfd, P_N, -1) < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s", strerror(errno));
			return 2;
		}
		if (pfd[P_SIG].revents)
			on_signal(a);
		if (!a->stop && pfd[P_TICK].revents)
			on_tick(a);
	}
	return a->rc;
}

static int usage(void)
{
	fprintf(stderr,
		"usage: plant-analyzer [-d logdir] [-q mqname] [-s socket] [-c plants.db]\n"
		"  -d  the store's log directory (default " DEFAULT_DIR ")\n"
		"  -q  doorbell queue name (default " PM_MQ_NAME ")\n"
		"  -s  status socket path (default " PM_UDS_PATH ")\n"
		"  -c  plants.db (default " DEFAULT_DB ")\n");
	return 1;
}

int main(int argc, char **argv)
{
	struct analyzer a = {
		.dir = DEFAULT_DIR, .mq_name = PM_MQ_NAME, .sock_path = PM_UDS_PATH,
		.db_path = DEFAULT_DB, .sig_fd = -1, .tick_fd = -1,
	};
	int opt, hb, rc;

	while ((opt = getopt(argc, argv, "d:q:s:c:")) != -1) {
		switch (opt) {
		case 'd': a.dir = optarg; break;
		case 'q': a.mq_name = optarg; break;
		case 's': a.sock_path = optarg; break;
		case 'c': a.db_path = optarg; break;
		default:  return usage();
		}
	}
	if (optind != argc)
		return usage();

	/* Signals first: blocked before anything else, so none is lost during setup. */
	a.sig_fd = signals_setup();
	if (a.sig_fd < 0)
		return 1;
	hb = hb_init();
	if (hb < 0) {
		logmsg("heartbeat fd from %s: %s", HB_ENV, strerror(errno));
		close(a.sig_fd);
		return 1;
	}
	logmsg("heartbeat %s", hb ? "enabled" : "disabled (no " HB_ENV ")");
	a.tick_fd = tick_setup();
	if (a.tick_fd < 0) {
		hb_close();
		close(a.sig_fd);
		return 1;
	}
	logmsg("started: log %s, queue %s, socket %s, db %s",
	       a.dir, a.mq_name, a.sock_path, a.db_path);

	rc = run(&a);

	if (close(a.tick_fd) != 0)
		logmsg("close timerfd: %s", strerror(errno));
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	if (close(a.sig_fd) != 0)
		logmsg("close signalfd: %s", strerror(errno));
	logmsg("exit %d", rc);
	return rc;
}
