/* plant-ui.c: the device's own display: LED on GPIO17 (+ the :8080 dashboard, Step 4)
 *
 * usage: plant-ui [-s socket] [-g gpiochip] [-n] [-T div]
 *   -s  analyzer push socket (default PM_UDS_PATH)
 *   -g  GPIO chip holding GPIO17 (default /dev/gpiochip0; Pi 5: 0 or 4 depending
 *       on the kernel, confirm with gpioinfo)
 *   -n  LED dry run: log on/off changes instead of touching GPIO (off-Pi, tests)
 *   -T  TEST ONLY: divide the 150 s silence limit and the reconnect backoff by div
 *       (1..10000); logs TEST_TIMING so a scaled run can't pass for a real one
 *
 * Threads:
 *  T1  LED: plays the ruled pattern (proto.h) for the latest state, in 10 ms steps.
 *  T2  subscriber: connects to the analyzer (connecting is subscribing; we never
 *      write), gates every push with pm_status_check, keeps the latest one, and
 *      reconnects with backoff 1, 2, 4 ... 30 s. No push for PM_UDS_SILENT_S:
 *      ANALYZER_SILENT, shown like SENSOR_FAULT. Next good push: ANALYZER_RECOVERED.
 *  T3  heartbeat 1 Hz while T1 and T2 both make progress, so a hung thread stops
 *      the beats and the supervisor restarts us. EPIPE: supervisor gone, exit 0.
 *  main  blocks TERM/INT/HUP before any thread starts, then sigwait()s.
 * Log lines end in [SYNTH]/[REPLAY] while the latest push carries that flag.
 * Exit: 0 clean (signal, or supervisor gone), 1 bad flags or setup, 2 runtime failure.
 * On exit: LED off, GPIO line released, every fd closed (all are CLOEXEC).
 * The pin (17) and the patterns are fixed for now; plantmon.conf parsing comes later.
 * STRETCH (not planned): an I2C OLED showing the same status line.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"
#include "plantmon_uapi.h"
#include "proto.h"
#include "status_text.h"

#define DEFAULT_GPIOCHIP  "/dev/gpiochip0"  /* Pi 5: 0 or 4 depending on the kernel */
#define HB_STALL_S        3u                /* withhold beats once a worker idles this long */
#define TEST_DIV_MAX      10000ul

enum { W_LED, W_SUB, N_WORKERS };
static const char *const worker_name[N_WORKERS] = { "LED thread", "subscriber" };

struct ui {
	const char *sock_path, *gpiochip;
	int dry_run;
	unsigned long test_div;            /* 1 in production */

	pthread_mutex_t lock;              /* guards latest, have, silent */
	struct pm_status latest;
	int have;                          /* a good push has arrived since start */
	int silent;                        /* ANALYZER_SILENT in effect */

	atomic_int stop, fatal;
	atomic_uint_fast64_t progress[N_WORKERS];
	int running[N_WORKERS];            /* set by main before T3 starts */
};

static atomic_uint log_label;  /* PS_F_SYNTH | PS_F_REPLAY of the latest push */

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logmsg(const char *fmt, ...)
{
	unsigned label = atomic_load(&log_label);
	va_list ap;

	flockfile(stderr);  /* one whole line per call, even from several threads */
	fputs("plant-ui: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (label & PS_F_SYNTH)
		fputs(" [SYNTH]", stderr);
	if (label & PS_F_REPLAY)
		fputs(" [REPLAY]", stderr);
	fputc('\n', stderr);
	funlockfile(stderr);
}

static void die_async(struct ui *u)
{
	atomic_store(&u->fatal, 1);
	kill(getpid(), SIGTERM);  /* main is in sigwait() */
}

/* Sleeps up to ms, waking within 10 ms of stop being set. */
static void nap_ms(struct ui *u, unsigned ms)
{
	struct timespec ts = { 0, 10 * 1000000L };

	for (unsigned i = 0; i < ms / 10 && !atomic_load(&u->stop); i++)
		nanosleep(&ts, NULL);
}

/* T3: one beat a second while every running worker makes progress. */
static void *heartbeat(void *arg)
{
	struct ui *u = arg;
	uint_fast64_t seen[N_WORKERS];
	unsigned idle_s[N_WORKERS] = { 0 };

	for (int i = 0; i < N_WORKERS; i++)
		seen[i] = atomic_load(&u->progress[i]);
	while (!atomic_load(&u->stop)) {
		int stalled = 0;

		nap_ms(u, HB_PERIOD_S * 1000);
		if (atomic_load(&u->stop))
			break;
		for (int i = 0; i < N_WORKERS; i++) {
			uint_fast64_t p;

			if (!u->running[i])
				continue;
			p = atomic_load(&u->progress[i]);
			if (p != seen[i]) {
				seen[i] = p;
				idle_s[i] = 0;
			} else if (++idle_s[i] >= HB_STALL_S) {
				if (idle_s[i] == HB_STALL_S)
					logmsg("%s idle %us; withholding heartbeat", worker_name[i], idle_s[i]);
				stalled = 1;
			}
		}
		if (stalled || hb_beat() == 0)
			continue;
		if (errno == EPIPE) {
			logmsg("supervisor gone; shutting down");
			kill(getpid(), SIGTERM);  /* clean exit 0, not fatal */
		} else {
			logmsg("heartbeat send: %s", strerror(errno));
			die_async(u);
		}
		break;
	}
	return NULL;
}

static int usage(const char *argv0)
{
	fprintf(stderr, "usage: %s [-s socket] [-g gpiochip] [-n] [-T div]\n", argv0);
	return 1;
}

int main(int argc, char **argv)
{
	struct ui u = { .sock_path = PM_UDS_PATH, .gpiochip = DEFAULT_GPIOCHIP,
	                .test_div = 1, .lock = PTHREAD_MUTEX_INITIALIZER };
	struct sockaddr_un probe;
	sigset_t set;
	pthread_t t3;
	unsigned long ul;
	char *end;
	int opt, sig, rc, hb, ret, t3_started = 0;

	while ((opt = getopt(argc, argv, "s:g:nT:")) != -1) {
		switch (opt) {
		case 's':
			u.sock_path = optarg;
			break;
		case 'g':
			u.gpiochip = optarg;
			break;
		case 'n':
			u.dry_run = 1;
			break;
		case 'T':
			errno = 0;
			ul = strtoul(optarg, &end, 10);
			if (errno || end == optarg || *end || *optarg == '-' ||
			    ul < 1 || ul > TEST_DIV_MAX) {
				fprintf(stderr, "-T: want 1..%lu, got %s\n", TEST_DIV_MAX, optarg);
				return 1;
			}
			u.test_div = ul;
			break;
		default:
			return usage(argv[0]);
		}
	}
	if (optind != argc)
		return usage(argv[0]);
	if (strlen(u.sock_path) >= sizeof(probe.sun_path)) {
		fprintf(stderr, "plant-ui: socket path too long (max %zu bytes)\n",
		        sizeof(probe.sun_path) - 1);
		return 1;
	}

	/* Block signals before creating threads so only sigwait() sees them. */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGHUP);
	if ((rc = pthread_sigmask(SIG_BLOCK, &set, NULL)) != 0) {
		logmsg("pthread_sigmask: %s", strerror(rc));
		return 1;
	}
	/* Before anything else, so beat 0 reaches the supervisor right away. */
	if ((hb = hb_init()) < 0) {
		logmsg("heartbeat fd from %s: %s", HB_ENV, strerror(errno));
		return 1;
	}
	logmsg("heartbeat %s", hb ? "enabled" : "disabled (no " HB_ENV ")");
	if (u.test_div != 1)
		logmsg("TEST_TIMING div=%lu silent=%lums (TEST ONLY: not a real run)",
		       u.test_div, PM_UDS_SILENT_S * 1000ul / u.test_div);

	/* Chunks 2 and 3 start T1 (LED) and T2 (subscriber) here, before T3. */

	if ((rc = pthread_create(&t3, NULL, heartbeat, &u)) != 0) {
		logmsg("pthread_create heartbeat: %s", strerror(rc));
		atomic_store(&u.fatal, 1);  /* no heartbeat = unsupervisable: exit 2 */
		goto join;
	}
	t3_started = 1;
	logmsg("started socket=%s led=%s", u.sock_path, u.dry_run ? "dry-run" : u.gpiochip);
	for (;;) {
		if ((rc = sigwait(&set, &sig)) != 0) {
			logmsg("sigwait: %s; shutting down", strerror(rc));
			break;
		}
		if (sig != SIGHUP)
			break;
		logmsg("SIGHUP: nothing to reload");
	}
join:
	atomic_store(&u.stop, 1);
	if (t3_started && (rc = pthread_join(t3, NULL)) != 0)
		logmsg("pthread_join heartbeat: %s", strerror(rc));
	ret = atomic_load(&u.fatal) ? 2 : 0;
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	logmsg("exit %d", ret);
	return ret;
}
