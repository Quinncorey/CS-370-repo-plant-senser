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
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"
#include "led.h"
#include "plantmon_uapi.h"
#include "proto.h"
#include "status_text.h"

#define DEFAULT_GPIOCHIP  "/dev/gpiochip0"  /* Pi 5: 0 or 4 depending on the kernel */
#define HB_STALL_S        3u                /* withhold beats once a worker idles this long */
#define TEST_DIV_MAX      10000ul
#define LED_STEP_MS       10u               /* T1 period; every pattern edge is a multiple */
#define BACKOFF_MAX_S     30u
#define SUB_POLL_MS       100

enum { W_LED, W_SUB, N_WORKERS };
static const char *const worker_name[N_WORKERS] = { "LED thread", "subscriber" };

struct ui {
	const char *sock_path, *gpiochip;
	int dry_run;
	unsigned long test_div;            /* 1 in production */

	pthread_mutex_t lock;              /* guards latest, latest_ms, have, silent */
	struct pm_status latest;
	uint64_t latest_ms;                /* mono ms the latest good push arrived */
	int have;                          /* a good push has arrived since start */
	int silent;                        /* ANALYZER_SILENT in effect */

	struct led_out led;                /* T1 only, after main opens it */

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

static uint64_t mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* T1: every LED_STEP_MS, pick the pattern for the latest state and drive the LED.
 * Pattern changes are logged; with -n every on/off change is too (tests read them).
 * A failing GPIO write is logged once (LED_FAULT) and retried on the next step. */
static void *led_thread(void *arg)
{
	struct ui *u = arg;
	struct timespec step = { 0, LED_STEP_MS * 1000000L };
	enum led_pattern last_p = LED_SOLID;
	int last_lab = -1, failing = 0;

	while (!atomic_load(&u->stop)) {
		struct pm_status st;
		enum led_pattern p;
		int have, silent, lab, on, rc;

		pthread_mutex_lock(&u->lock);
		st = u->latest;
		have = u->have;
		silent = u->silent;
		pthread_mutex_unlock(&u->lock);

		p = led_pick(have, silent, &st);
		lab = led_labeled(have, silent, &st);
		if (p != last_p || lab != last_lab) {
			logmsg("LED pattern=%s%s", led_pattern_name(p), lab ? " +label" : "");
			last_p = p;
			last_lab = lab;
		}
		on = led_level(p, lab, mono_ms());
		if (on != u->led.level) {
			rc = led_out_set(&u->led, on);
			if (rc < 0 && !failing) {
				logmsg("LED_FAULT set %s: %s", on ? "on" : "off", strerror(-rc));
				failing = 1;
			} else if (rc == 0) {
				if (failing)
					logmsg("LED_RECOVERED");
				failing = 0;
				if (u->led.dry_run)
					logmsg("LED %s", on ? "on" : "off");
			}
		}
		atomic_fetch_add(&u->progress[W_LED], 1);
		nanosleep(&step, NULL);
	}
	return NULL;
}

/* ms scaled by -T (TEST ONLY), never below one 10 ms step. */
static uint64_t scaled_ms(const struct ui *u, uint64_t ms)
{
	uint64_t v = ms / u->test_div;

	return v < 10 ? 10 : v;
}

/* Marks the analyzer silent once limit ms pass with no good push since last_ms.
 * 1 if it just became silent (logged here), else 0. */
static int check_silence(struct ui *u, uint64_t last_ms, uint64_t limit)
{
	uint64_t gap = mono_ms() - last_ms;
	int became = 0;

	pthread_mutex_lock(&u->lock);
	if (!u->silent && gap >= limit)
		u->silent = became = 1;
	pthread_mutex_unlock(&u->lock);
	if (became)
		logmsg("ANALYZER_SILENT no push for %llu ms", (unsigned long long)gap);
	return became;
}

/* Waits ms in 10 ms steps: still counts progress (so T3 keeps beating) and still
 * checks for silence, so a 30 s backoff can't hide it. */
static void sub_wait(struct ui *u, uint64_t ms, uint64_t last_ms, uint64_t limit)
{
	struct timespec step = { 0, 10 * 1000000L };

	for (uint64_t i = 0; i < ms / 10 && !atomic_load(&u->stop); i++) {
		nanosleep(&step, NULL);
		check_silence(u, last_ms, limit);
		atomic_fetch_add(&u->progress[W_SUB], 1);
	}
}

/* A connected SOCK_SEQPACKET fd to the analyzer, or -errno. */
static int sub_connect(const struct ui *u)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd, err;

	strcpy(addr.sun_path, u->sock_path);  /* length checked in main */
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
		return fd;
	err = errno;
	if (close(fd) != 0)
		logmsg("close unconnected socket: %s", strerror(errno));
	return -err;
}

/* One received message: gate it, store it, log what changed. */
static void take_push(struct ui *u, const unsigned char *buf, ssize_t n, int *first,
                      uint64_t *last_ms)
{
	static const char *const kinds[] = { [PM_PUSH_SNAPSHOT] = "SNAPSHOT",
	                                     [PM_PUSH_PERIODIC] = "PERIODIC",
	                                     [PM_PUSH_EVENT] = "EVENT" };
	const char *bad = pm_status_check(buf, (size_t)n);
	struct pm_status st, prev;
	int was_have, was_silent;
	uint64_t now;

	if (bad) {
		logmsg("PUSH_REJECTED %s (%zd B); keeping the last good state", bad, n);
		return;   /* not a push: the silence clock keeps running */
	}
	memcpy(&st, buf, sizeof(st));
	now = mono_ms();
	pthread_mutex_lock(&u->lock);
	prev = u->latest;
	was_have = u->have;
	was_silent = u->silent;
	u->latest = st;
	u->latest_ms = now;
	u->have = 1;
	u->silent = 0;
	pthread_mutex_unlock(&u->lock);
	*last_ms = now;
	atomic_store(&log_label, st.flags & (PS_F_SYNTH | PS_F_REPLAY));
	if (was_silent)
		logmsg("ANALYZER_RECOVERED");
	if (*first || !was_have || st.state != prev.state || st.reason != prev.reason ||
	    st.faults != prev.faults || st.sensors_ok != prev.sensors_ok ||
	    st.flags != prev.flags) {
		const char *why = pm_reason_text(st.reason);

		logmsg("STATUS %s%s%s%s kind=%s", pm_state_name(st.state), *why ? " (" : "",
		       why, *why ? ")" : "", kinds[st.kind]);
	}
	*first = 0;
}

/* T2: stay subscribed. Connect (backoff 1, 2, 4 ... 30 s), read pushes, and treat
 * PM_UDS_SILENT_S without a good push as a fault, then reconnect (proto.h). */
static void *subscriber(void *arg)
{
	struct ui *u = arg;
	unsigned char buf[sizeof(struct pm_status) + 1];  /* +1: oversized reads as 161 B */
	uint64_t limit = scaled_ms(u, PM_UDS_SILENT_S * 1000ull), last_ms = mono_ms();
	unsigned backoff_s = 1;
	int fd = -1, first = 1, down_logged = 0;

	while (!atomic_load(&u->stop)) {
		struct pollfd p;
		ssize_t n;
		int r;

		if (fd < 0) {
			fd = sub_connect(u);
			if (fd < 0) {
				if (!down_logged)
					logmsg("ANALYZER_UNREACHABLE %s: %s; retrying with backoff",
					       u->sock_path, strerror(-fd));
				down_logged = 1;
				sub_wait(u, scaled_ms(u, backoff_s * 1000ull), last_ms, limit);
				backoff_s = backoff_s * 2 > BACKOFF_MAX_S ? BACKOFF_MAX_S : backoff_s * 2;
				continue;
			}
			logmsg("ANALYZER_CONNECTED %s", u->sock_path);
			down_logged = 0;
			first = 1;
			backoff_s = 1;
		}
		p = (struct pollfd){ .fd = fd, .events = POLLIN };
		r = poll(&p, 1, SUB_POLL_MS);
		if (r < 0 && errno != EINTR) {
			logmsg("poll analyzer socket: %s; reconnecting", strerror(errno));
			goto drop;
		}
		if (r > 0) {
			n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
			if (n > 0) {
				take_push(u, buf, n, &first, &last_ms);
			} else if (n == 0) {
				logmsg("ANALYZER_DISCONNECTED");
				goto drop;
			} else if (errno != EAGAIN && errno != EINTR) {
				logmsg("ANALYZER_DISCONNECTED recv: %s", strerror(errno));
				goto drop;
			}
		}
		if (check_silence(u, last_ms, limit)) {
			logmsg("reconnecting after silence");
			goto drop;
		}
		atomic_fetch_add(&u->progress[W_SUB], 1);
		continue;
drop:
		if (close(fd) != 0)
			logmsg("close analyzer socket: %s", strerror(errno));
		fd = -1;
		atomic_fetch_add(&u->progress[W_SUB], 1);
	}
	if (fd >= 0 && close(fd) != 0)
		logmsg("close analyzer socket: %s", strerror(errno));
	return NULL;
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
	pthread_t t1, t2, t3;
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

	/* The LED is not worth dying for: without it the dashboard still works, and a
	 * restart wouldn't fix the hardware. */
	if ((rc = led_out_open(&u.led, u.gpiochip, LED_GPIO_LINE, u.dry_run)) < 0)
		logmsg("LED_UNAVAILABLE %s line %u: %s", u.gpiochip, LED_GPIO_LINE, strerror(-rc));

	/* Workers before T3, so T3 sees running[] set. */
	if ((rc = pthread_create(&t1, NULL, led_thread, &u)) != 0) {
		logmsg("pthread_create LED thread: %s", strerror(rc));
		atomic_store(&u.fatal, 1);
		goto join;
	}
	u.running[W_LED] = 1;
	if ((rc = pthread_create(&t2, NULL, subscriber, &u)) != 0) {
		logmsg("pthread_create subscriber: %s", strerror(rc));
		atomic_store(&u.fatal, 1);
		goto join;
	}
	u.running[W_SUB] = 1;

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
	if (u.running[W_LED] && (rc = pthread_join(t1, NULL)) != 0)
		logmsg("pthread_join LED thread: %s", strerror(rc));
	if (u.running[W_SUB] && (rc = pthread_join(t2, NULL)) != 0)
		logmsg("pthread_join subscriber: %s", strerror(rc));
	if (t3_started && (rc = pthread_join(t3, NULL)) != 0)
		logmsg("pthread_join heartbeat: %s", strerror(rc));
	/* After T1 is gone: LED off, line released. */
	if ((rc = led_out_close(&u.led)) < 0)
		logmsg("LED off/release: %s", strerror(-rc));
	ret = atomic_load(&u.fatal) ? 2 : 0;
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	logmsg("exit %d", ret);
	return ret;
}
