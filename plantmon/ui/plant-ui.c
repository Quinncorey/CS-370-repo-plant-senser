/* plant-ui.c: the device's own display: LED on GPIO17, the :8080 dashboard, and the
 * OLED on the Pico (-o)
 *
 * usage: plant-ui [-s socket] [-g gpiochip] [-n] [-l addr] [-p port] [-w webdir] [-o tty]
 *                 [-T div]
 *   -s  analyzer push socket (default PM_UDS_PATH)
 *   -g  GPIO chip holding GPIO17 (default /dev/gpiochip0; Pi 5: 0 or 4 depending
 *       on the kernel, confirm with gpioinfo)
 *   -n  LED dry run: log on/off changes instead of touching GPIO (off-Pi, tests)
 *   -l  dashboard listen address, IPv4 or IPv6 (default 0.0.0.0). Peers are checked
 *       too: only loopback, private and link-local may connect (http.c)
 *   -p  dashboard port (default 8080; 0: the kernel picks, for tests; logged)
 *   -w  directory holding index.html, app.js, style.css, read once at start
 *       (default /usr/local/share/plantmon/web)
 *   -o  the Pico's tty (e.g. /dev/ttyACM0): once a second send it one D1 screen line
 *       for its OLED (ui/oled_text.h, ui/oled.h). Off without -o. A port that can't be
 *       opened, or goes away, is retried every 10 s; plant-ui runs on without it.
 *   -T  TEST ONLY: divide the 150 s silence limit and the reconnect backoff by div
 *       (1..10000), and the 15 s SSE keep-alive; logs TEST_TIMING so a scaled run can't pass for a real one
 *
 * Threads:
 *  T1  LED: plays the ruled pattern (proto.h) for the latest state, in 10 ms steps.
 *      With -o, also writes one D1 line a second to the Pico (non-blocking).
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
 * OLED log lines: OLED_OPEN, OLED_UNAVAILABLE and OLED_LOST (once per outage),
 * OLED_BUSY / OLED_BUSY_CLEARED (frames dropped because the tty was full).
 */
#define _GNU_SOURCE  /* accept4 (atomic SOCK_CLOEXEC on accepted sockets) */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"
#include "http.h"
#include "led.h"
#include "oled.h"
#include "oled_text.h"
#include "plantmon_uapi.h"
#include "proto.h"
#include "status_text.h"

#define DEFAULT_GPIOCHIP  "/dev/gpiochip0"  /* Pi 5: 0 or 4 depending on the kernel */
#define HB_STALL_S        3u                /* withhold beats once a worker idles this long */
#define TEST_DIV_MAX      10000ul
#define LED_STEP_MS       10u               /* T1 period; every pattern edge is a multiple */
#define BACKOFF_MAX_S     30u
#define SUB_POLL_MS       100
#define DEFAULT_LISTEN    "0.0.0.0"
#define DEFAULT_PORT      8080u
#define DEFAULT_WEB_DIR   "/usr/local/share/plantmon/web"  /* install.sh copies ui/web here (to do) */
#define WEB_FILE_MAX      (256 * 1024)
#define SSE_KEEPALIVE_MS  15000u  /* scaled by -T, TEST ONLY */
#define SSE_RETRY_MS      2000u   /* EventSource reconnect delay after a drop */
#define SSE_MSG_MAX       (HTTP_JSON_MAX + 32)
#define SSE_SNDBUF        16384   /* per stream (the kernel doubles it): a stalled browser
                                    * is dropped after ~30 messages, not ~800 KB */
#define OLED_PERIOD_MS    1000u   /* one D1 line a second */
#define OLED_RETRY_MS     10000u  /* reopen a missing or lost tty (scaled by -T) */
#define OLED_LINE_MAX     256     /* > D1_LINE_MAX (pico/d1.h); pm_oled_frame checks */

enum { W_LED, W_SUB, W_HTTP, N_WORKERS };
static const char *const worker_name[N_WORKERS] = { "LED thread", "subscriber", "HTTP server" };

/* The only files the dashboard serves, read once at start. */
static const struct {
	const char *name, *type;
	enum http_route route;
} web_files[] = {
	{ "index.html", "text/html; charset=utf-8",       R_INDEX },
	{ "app.js",     "text/javascript; charset=utf-8", R_APP_JS },
	{ "style.css",  "text/css; charset=utf-8",        R_STYLE_CSS },
};
#define N_WEB (sizeof(web_files) / sizeof(web_files[0]))

struct web_file {
	char *data;   /* NULL: missing, served as 404 */
	size_t len;
};

struct ui {
	const char *sock_path, *gpiochip;
	int dry_run;
	unsigned long test_div;            /* 1 in production */

	pthread_mutex_t lock;              /* guards latest, latest_ms, have, silent */
	struct pm_status latest;
	uint64_t latest_ms;                /* mono ms the latest good push arrived */
	int have;                          /* a good push has arrived since start */
	int silent;                        /* ANALYZER_SILENT in effect */
	atomic_int silent_shown;           /* T4 built a wake message with silent set */

	struct led_out led;                /* T1 only, after main opens it */

	const char *oled_path;             /* -o, or NULL: no OLED */
	struct oled_out oled;              /* T1 only; main closes it after T1 is joined */
	uint64_t oled_next_ms, oled_retry_ms;
	int oled_down, oled_busy, oled_bad; /* each logged once per episode */

	const char *web_dir;
	struct sockaddr_storage listen_ss; /* from -l and -p, checked in main */
	socklen_t listen_len;
	int http_fd;                       /* listening socket, or -1: dashboard unavailable */
	int wake_fd;                       /* eventfd: T2 -> T4 "state changed", or -1 */
	struct web_file web[N_WEB];

	atomic_int stop, fatal;
	atomic_uint_fast64_t progress[N_WORKERS];
	int running[N_WORKERS];            /* set by main before T3 starts */
};

static atomic_uint log_label;  /* PS_F_SYNTH | PS_F_REPLAY of the latest push */

/*
 * One whole line per write(): a write of <= PIPE_BUF (4096) bytes to a pipe is
 * atomic, so lines from daemons sharing one stderr (or from this daemon's own
 * threads) never split into each other. A message too long for the buffer is
 * cut and ends in "...[CUT]"; the labels and the '\n' always fit, so a cut line
 * is still labeled.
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
	static const char prefix[] = "plant-ui: ", cut[] = "...[CUT]";
	unsigned label = atomic_load(&log_label);
	const char *tag = (label & PS_F_SYNTH)
		? ((label & PS_F_REPLAY) ? " [SYNTH] [REPLAY]" : " [SYNTH]")
		: ((label & PS_F_REPLAY) ? " [REPLAY]" : "");
	char line[LOG_LINE_MAX];
	size_t taglen = strlen(tag);
	size_t room = sizeof(line) - taglen - 1;  /* text ends before the tags + '\n' */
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
	errno = saved;  /* callers may still be looking at errno */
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

static uint64_t scaled_ms(const struct ui *u, uint64_t ms);

/* T1, with -o: once every OLED_PERIOD_MS, one D1 line to the Pico. A port that can't
 * be opened, or goes away, is retried every OLED_RETRY_MS. Nothing here blocks. */
static void oled_step(struct ui *u, const struct pm_status *st, int have, int silent,
                      uint64_t latest_ms, uint64_t now)
{
	char line[OLED_LINE_MAX];
	uint32_t age = 0;
	int n, rc;

	if (!u->oled_path || now < u->oled_next_ms)
		return;
	u->oled_next_ms = now + OLED_PERIOD_MS;
	if (u->oled.fd < 0) {
		if (now < u->oled_retry_ms)
			return;
		rc = oled_out_open(&u->oled, u->oled_path);
		if (rc < 0) {
			if (!u->oled_down)
				logmsg("OLED_UNAVAILABLE %s: %s; retrying every %llu ms", u->oled_path,
				       strerror(-rc), (unsigned long long)scaled_ms(u, OLED_RETRY_MS));
			u->oled_down = 1;
			u->oled_retry_ms = now + scaled_ms(u, OLED_RETRY_MS);
			return;
		}
		logmsg("OLED_OPEN %s", u->oled_path);
		u->oled_down = 0;
	}
	if (have) {
		uint64_t a = st->data_age_s + (now - latest_ms) / 1000;

		age = a > UINT32_MAX ? UINT32_MAX : (uint32_t)a;
	}
	n = pm_oled_frame(have, silent, st, age, line, sizeof(line));
	if (n < 0) {  /* st passed pm_status_check, so this is a bug: say so once */
		if (!u->oled_bad)
			logmsg("OLED_FRAME_ERROR state=%u; frame not sent", (unsigned)st->state);
		u->oled_bad = 1;
		return;
	}
	u->oled_bad = 0;
	rc = oled_out_send(&u->oled, line, (size_t)n);
	if (rc == 0) {
		if (u->oled_busy)
			logmsg("OLED_BUSY_CLEARED dropped total=%llu", (unsigned long long)u->oled.dropped);
		u->oled_busy = 0;
	} else if (rc == 1) {
		if (!u->oled_busy)
			logmsg("OLED_BUSY tty full; frame dropped (total=%llu)",
			       (unsigned long long)u->oled.dropped);
		u->oled_busy = 1;
	} else {
		logmsg("OLED_LOST %s: %s; retrying every %llu ms", u->oled_path, strerror(-rc),
		       (unsigned long long)scaled_ms(u, OLED_RETRY_MS));
		u->oled_down = 1;
		u->oled_busy = 0;
		u->oled_retry_ms = now + scaled_ms(u, OLED_RETRY_MS);
	}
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
		uint64_t latest_ms;

		pthread_mutex_lock(&u->lock);
		st = u->latest;
		have = u->have;
		silent = u->silent;
		latest_ms = u->latest_ms;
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
		oled_step(u, &st, have, silent, latest_ms, mono_ms());
		atomic_fetch_add(&u->progress[W_LED], 1);
		nanosleep(&step, NULL);
	}
	return NULL;
}

/* T2 -> T4: the state changed, push it to every open dashboard. */
static void ui_wake(struct ui *u)
{
	uint64_t one = 1;

	if (u->wake_fd >= 0 && write(u->wake_fd, &one, sizeof(one)) < 0 && errno != EAGAIN)
		logmsg("wake HTTP server: %s", strerror(errno));
}

/* ms scaled by -T (TEST ONLY), never below one 10 ms step. */
static uint64_t scaled_ms(const struct ui *u, uint64_t ms)
{
	uint64_t v = ms / u->test_div;

	return v < 10 ? 10 : v;
}

#define SILENT_SHOW_MS 500

/* T2, right after ANALYZER_SILENT: wait (up to SILENT_SHOW_MS) until T4 has built a
 * dashboard message showing it. Otherwise a reconnect whose SNAPSHOT clears the
 * silence at once can land in the same wake, and the page never sees the silence.
 * No dashboard (no T4): nothing to wait for. */
static void wait_silence_shown(struct ui *u)
{
	struct timespec step = { 0, 1000000L };   /* 1 ms */

	if (u->http_fd < 0)
		return;
	for (int i = 0; i < SILENT_SHOW_MS; i++) {
		if (atomic_load(&u->silent_shown) || atomic_load(&u->stop))
			return;
		nanosleep(&step, NULL);
	}
	logmsg("ANALYZER_SILENT not on the dashboard after %d ms; reconnecting anyway",
	       SILENT_SHOW_MS);
}

/* Marks the analyzer silent once limit ms pass with no good push since last_ms.
 * 1 if it just became silent (logged here, and on the dashboard), else 0. */
static int check_silence(struct ui *u, uint64_t last_ms, uint64_t limit)
{
	uint64_t gap = mono_ms() - last_ms;
	int became = 0;

	pthread_mutex_lock(&u->lock);
	if (!u->silent && gap >= limit) {
		atomic_store(&u->silent_shown, 0);   /* before T4 can see silent set */
		u->silent = became = 1;
	}
	pthread_mutex_unlock(&u->lock);
	if (became) {
		logmsg("ANALYZER_SILENT no push for %llu ms", (unsigned long long)gap);
		ui_wake(u);
		wait_silence_shown(u);
	}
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
	ui_wake(u);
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

/* Reads dir/name into memory. 0, or -1 (logged; the file is then served as 404). */
static int load_file(const char *dir, const char *name, struct web_file *f)
{
	char path[512];
	struct stat sb;
	size_t got = 0;
	int fd, rc = -1;

	f->data = NULL;
	f->len = 0;
	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) {
		logmsg("WEB_FILE_MISSING %s/%s: path too long", dir, name);
		return -1;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		logmsg("WEB_FILE_MISSING %s: %s", path, strerror(errno));
		return -1;
	}
	if (fstat(fd, &sb) != 0) {
		logmsg("WEB_FILE_MISSING %s: fstat: %s", path, strerror(errno));
		goto out;
	}
	if (!S_ISREG(sb.st_mode) || sb.st_size > WEB_FILE_MAX) {
		logmsg("WEB_FILE_MISSING %s: not a regular file of at most %d KB", path,
		       WEB_FILE_MAX / 1024);
		goto out;
	}
	f->data = malloc(sb.st_size > 0 ? (size_t)sb.st_size : 1);
	if (!f->data) {
		logmsg("WEB_FILE_MISSING %s: out of memory", path);
		goto out;
	}
	while (got < (size_t)sb.st_size) {
		ssize_t r = read(fd, f->data + got, (size_t)sb.st_size - got);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			logmsg("WEB_FILE_MISSING %s: read: %s", path, r < 0 ? strerror(errno) : "file shrank");
			free(f->data);
			f->data = NULL;
			goto out;
		}
		got += (size_t)r;
	}
	f->len = got;
	rc = 0;
out:
	if (close(fd) != 0)
		logmsg("close %s: %s", path, strerror(errno));
	return rc;
}

/* -l addr and -p port -> u->listen_ss. 0, or -1: addr is neither IPv4 nor IPv6. */
static int set_listen(struct ui *u, const char *addr, unsigned port)
{
	struct sockaddr_in *in4 = (struct sockaddr_in *)&u->listen_ss;
	struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&u->listen_ss;

	memset(&u->listen_ss, 0, sizeof(u->listen_ss));
	if (inet_pton(AF_INET, addr, &in4->sin_addr) == 1) {
		in4->sin_family = AF_INET;
		in4->sin_port = htons((uint16_t)port);
		u->listen_len = sizeof(*in4);
		return 0;
	}
	if (inet_pton(AF_INET6, addr, &in6->sin6_addr) == 1) {
		in6->sin6_family = AF_INET6;
		in6->sin6_port = htons((uint16_t)port);
		u->listen_len = sizeof(*in6);
		return 0;
	}
	return -1;
}

/* The listening socket, or -1 (HTTP_UNAVAILABLE logged; plant-ui runs on without
 * the dashboard). Logs the real port, which is how a -p 0 test finds it. */
static int http_listen(struct ui *u)
{
	struct sockaddr_storage got;
	socklen_t len = sizeof(got);
	char shown[INET6_ADDRSTRLEN] = "?";
	unsigned port = 0;
	int fd, one = 1;

	fd = socket(u->listen_ss.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		logmsg("HTTP_UNAVAILABLE socket: %s", strerror(errno));
		return -1;
	}
	/* a restart must bind at once, not wait out TIME_WAIT (eval #4: back within 6 s) */
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
		logmsg("setsockopt SO_REUSEADDR: %s", strerror(errno));
	if (bind(fd, (struct sockaddr *)&u->listen_ss, u->listen_len) != 0 ||
	    listen(fd, 16) != 0 || getsockname(fd, (struct sockaddr *)&got, &len) != 0) {
		logmsg("HTTP_UNAVAILABLE bind/listen: %s", strerror(errno));
		if (close(fd) != 0)
			logmsg("close listening socket: %s", strerror(errno));
		return -1;
	}
	if (got.ss_family == AF_INET) {
		inet_ntop(AF_INET, &((struct sockaddr_in *)&got)->sin_addr, shown, sizeof(shown));
		port = ntohs(((struct sockaddr_in *)&got)->sin_port);
	} else {
		inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&got)->sin6_addr, shown, sizeof(shown));
		port = ntohs(((struct sockaddr_in6 *)&got)->sin6_port);
	}
	logmsg("HTTP listening on %s port %u (LAN peers only)", shown, port);
	return fd;
}

#define HTTP_POLL_MS    100
#define HTTP_LOG_EVERY  10000u   /* ms between repeats of one refusal kind */

enum cstate { C_FREE, C_READ, C_SEND, C_SSE };

struct client {
	int fd;
	enum cstate st;
	uint64_t deadline_ms;            /* request + response within HTTP_REQ_TIMEOUT_MS */
	char in[HTTP_REQ_MAX];
	size_t in_len;
	char head[512];                  /* response head */
	size_t head_len;
	char small[SSE_MSG_MAX];         /* JSON, error body, or one SSE message */
	const char *body;                /* small, or a loaded web file */
	size_t body_len, sent;           /* sent counts head then body */
};

struct limit {
	uint64_t last_ms;
	unsigned skipped;
};

/* A refusal line at most once per HTTP_LOG_EVERY, saying how many were skipped. */
static void log_limited(struct limit *l, uint64_t now, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
static void log_limited(struct limit *l, uint64_t now, const char *fmt, ...)
{
	char line[256];
	va_list ap;

	if (l->last_ms && now - l->last_ms < HTTP_LOG_EVERY) {
		l->skipped++;
		return;
	}
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (l->skipped)
		logmsg("%s (%u more not logged)", line, l->skipped);
	else
		logmsg("%s", line);
	l->last_ms = now;
	l->skipped = 0;
}

/* A copy of the shared state for one response (and, in 4.2b, one SSE push). */
static void ui_view(struct ui *u, struct http_view *v)
{
	uint64_t now = mono_ms();

	pthread_mutex_lock(&u->lock);
	v->st = u->latest;
	v->have = u->have;
	v->silent = u->silent;
	v->received_age_ms = u->have ? now - u->latest_ms : 0;
	pthread_mutex_unlock(&u->lock);
}

static void drop(struct client *c)
{
	if (c->fd >= 0 && close(c->fd) != 0)
		logmsg("close HTTP client: %s", strerror(errno));
	c->fd = -1;
	c->st = C_FREE;
}

static void respond(struct client *c, int code, const char *reason, const char *type,
                    const char *body, size_t len)
{
	int n = snprintf(c->head, sizeof(c->head),
	                 "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
	                 "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
	                 "Content-Security-Policy: default-src 'self'\r\nConnection: close\r\n\r\n",
	                 code, reason, type, len);

	c->head_len = n > 0 && (size_t)n < sizeof(c->head) ? (size_t)n : 0;
	c->body = body;
	c->body_len = c->head_len ? len : 0;   /* a head that didn't fit: send nothing, close */
	c->sent = 0;
	c->st = C_SEND;
}

static void respond_text(struct client *c, int code, const char *reason)
{
	int n = snprintf(c->small, sizeof(c->small), "%d %s\n", code, reason);

	respond(c, code, reason, "text/plain; charset=utf-8", c->small, (size_t)n);
}

/* Sends what it can; closes once everything is out (Connection: close). */
static void on_writable(struct client *c)
{
	while (c->sent < c->head_len + c->body_len) {
		const char *p = c->sent < c->head_len ? c->head + c->sent
		                                       : c->body + (c->sent - c->head_len);
		size_t left = c->sent < c->head_len ? c->head_len - c->sent
		                                     : c->head_len + c->body_len - c->sent;
		ssize_t n = send(c->fd, p, left, MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
			return;   /* poll for POLLOUT */
		if (n < 0) {
			drop(c);  /* the browser went away: nothing to log */
			return;
		}
		c->sent += (size_t)n;
	}
	if (c->st == C_SSE) {
		c->deadline_ms = UINT64_MAX;   /* idle stream: no deadline */
		return;
	}
	drop(c);
}

static int pending(const struct client *c)
{
	return c->sent < c->head_len + c->body_len;
}

/* One SSE message for the current state into out (with the retry hint if first).
 * Length, or -1. */
static int sse_message(struct ui *u, char *out, size_t cap, int first)
{
	char json[HTTP_JSON_MAX];
	struct http_view v;
	int n;

	ui_view(u, &v);
	if (!first && v.silent)   /* the wake path only: not a new client's first snapshot */
		atomic_store(&u->silent_shown, 1);
	if (http_status_json(&v, json, sizeof(json)) < 0)
		return -1;
	if (first)
		n = snprintf(out, cap, "retry: %u\ndata: %s\n\n", SSE_RETRY_MS, json);
	else
		n = snprintf(out, cap, "data: %s\n\n", json);
	return n > 0 && (size_t)n < cap ? n : -1;
}

/* Queues one message for an SSE client. One still sending the last: dropped. */
static void sse_queue(struct client *c, const char *msg, size_t len, uint64_t now,
                      struct limit *slow)
{
	if (pending(c)) {
		log_limited(slow, now, "HTTP_SSE_SLOW a dashboard fell behind; dropped (it reconnects)");
		drop(c);
		return;
	}
	memcpy(c->small, msg, len);
	c->head_len = 0;
	c->body = c->small;
	c->body_len = len;
	c->sent = 0;
	c->deadline_ms = now + HTTP_REQ_TIMEOUT_MS;   /* fully sent within 5 s, or dropped */
	on_writable(c);
}

static void on_request(struct ui *u, struct client *c)
{
	struct http_req req;
	struct http_view v;
	enum http_route r;
	int n;

	switch (http_parse(c->in, c->in_len, &req)) {
	case HTTP_MORE:
		return;
	case HTTP_TOO_BIG:
		respond_text(c, 431, "Request Header Fields Too Large");
		return;
	case HTTP_BAD:
		respond_text(c, 400, "Bad Request");
		return;
	case HTTP_OK:
		break;
	}
	switch (r = http_route(&req)) {
	case R_BAD_METHOD:
		respond_text(c, 405, "Method Not Allowed");
		return;
	case R_STATUS:
		ui_view(u, &v);
		n = http_status_json(&v, c->small, sizeof(c->small));
		if (n < 0)
			respond_text(c, 500, "Internal Server Error");
		else
			respond(c, 200, "OK", "application/json", c->small, (size_t)n);
		return;
	case R_EVENTS:
		/* Cap the kernel's buffer so "fell behind" means a few messages, not the
		 * megabytes loopback autotuning would allow (measured 2026-11-05). */
		n = SSE_SNDBUF;
		if (setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &n, sizeof(n)) != 0)
			logmsg("setsockopt SO_SNDBUF on a dashboard stream: %s", strerror(errno));
		n = sse_message(u, c->small, sizeof(c->small), 1);
		c->head_len = (size_t)snprintf(c->head, sizeof(c->head),
		        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
		        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
		        "Content-Security-Policy: default-src 'self'\r\n\r\n");
		c->body = c->small;
		c->body_len = n > 0 ? (size_t)n : 0;   /* no snapshot: the first wake sends one */
		c->sent = 0;
		c->st = C_SSE;
		return;
	case R_NOT_FOUND:
		respond_text(c, 404, "Not Found");
		return;
	default:
		for (size_t i = 0; i < N_WEB; i++)
			if (web_files[i].route == r && u->web[i].data) {
				respond(c, 200, "OK", web_files[i].type, u->web[i].data, u->web[i].len);
				return;
			}
		respond_text(c, 404, "Not Found");   /* the file was missing at start */
	}
}

static void on_accept(struct ui *u, struct client *cl, uint64_t now,
                      struct limit *rejected, struct limit *busy)
{
	static const char full[] = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\n"
	                           "Content-Length: 0\r\n\r\n";

	for (;;) {
		struct sockaddr_storage ss;
		socklen_t len = sizeof(ss);
		char shown[INET6_ADDRSTRLEN] = "?";
		size_t i;
		int fd = accept4(u->http_fd, (struct sockaddr *)&ss, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (fd < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED)
				log_limited(busy, now, "HTTP accept: %s", strerror(errno));
			return;
		}
		if (!http_peer_ok((struct sockaddr *)&ss, len)) {
			inet_ntop(ss.ss_family, ss.ss_family == AF_INET
			          ? (void *)&((struct sockaddr_in *)&ss)->sin_addr
			          : (void *)&((struct sockaddr_in6 *)&ss)->sin6_addr, shown, sizeof(shown));
			log_limited(rejected, now, "HTTP_REJECT %s: not a LAN peer", shown);
			if (close(fd) != 0)
				logmsg("close rejected client: %s", strerror(errno));
			continue;
		}
		for (i = 0; i < HTTP_MAX_CLIENTS && cl[i].st != C_FREE; i++)
			;
		if (i == HTTP_MAX_CLIENTS) {
			(void)send(fd, full, sizeof(full) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);  /* best effort */
			log_limited(busy, now, "HTTP_BUSY %d clients already", HTTP_MAX_CLIENTS);
			if (close(fd) != 0)
				logmsg("close busy client: %s", strerror(errno));
			continue;
		}
		cl[i].fd = fd;
		cl[i].st = C_READ;
		cl[i].in_len = 0;
		cl[i].deadline_ms = now + HTTP_REQ_TIMEOUT_MS;
	}
}

/* T4: the dashboard. One poll loop; nothing in it blocks. */
static void *http_thread(void *arg)
{
	static struct client cl[HTTP_MAX_CLIENTS];   /* T4 only: ~33 KB, allocated once */
	struct limit rejected = { 0 }, busy = { 0 }, timeout = { 0 }, slow = { 0 };
	struct ui *u = arg;
	struct pollfd p[2 + HTTP_MAX_CLIENTS];        /* + the wake eventfd, last */
	uint64_t last_ka = mono_ms(), ka_ms = scaled_ms(u, SSE_KEEPALIVE_MS);
	char msg[SSE_MSG_MAX];

	for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++) {
		cl[i].fd = -1;
		cl[i].st = C_FREE;
	}
	while (!atomic_load(&u->stop)) {
		uint64_t now;
		int r;

		p[0] = (struct pollfd){ .fd = u->http_fd, .events = POLLIN };
		for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++)
			p[1 + i] = (struct pollfd){ .fd = cl[i].st == C_FREE ? -1 : cl[i].fd,
			        .events = cl[i].st == C_READ ? POLLIN : cl[i].st == C_SEND ? POLLOUT
			                : pending(&cl[i]) ? POLLOUT : POLLIN };  /* SSE idle: see it leave */
		p[1 + HTTP_MAX_CLIENTS] = (struct pollfd){ .fd = u->wake_fd, .events = POLLIN };
		r = poll(p, 2 + HTTP_MAX_CLIENTS, HTTP_POLL_MS);
		if (r < 0 && errno != EINTR) {
			logmsg("HTTP poll: %s", strerror(errno));
			nap_ms(u, HTTP_POLL_MS);
		}
		now = mono_ms();
		for (size_t i = 0; r > 0 && i < HTTP_MAX_CLIENTS; i++) {
			struct client *c = &cl[i];
			short ev = p[1 + i].revents;

			if (c->st == C_FREE || !ev)
				continue;
			if (c->st == C_READ && (ev & POLLIN)) {
				ssize_t n = recv(c->fd, c->in + c->in_len, sizeof(c->in) - c->in_len, 0);

				if (n > 0) {
					c->in_len += (size_t)n;
					on_request(u, c);
					if (c->st != C_READ)
						on_writable(c);   /* a reply, or the SSE head + first snapshot */
				} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
					drop(c);
				}
			} else if (c->st == C_SEND && (ev & POLLOUT)) {
				on_writable(c);
			} else if (c->st == C_SSE) {
				if (ev & POLLOUT) {
					on_writable(c);
				} else {   /* EventSource never sends: readable means it left (or junk) */
					char junk[256];
					ssize_t n = recv(c->fd, junk, sizeof(junk), 0);

					if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
						drop(c);
				}
			} else if (ev & (POLLERR | POLLHUP | POLLNVAL)) {
				drop(c);
			}
		}
		if (r > 0 && (p[1 + HTTP_MAX_CLIENTS].revents & POLLIN)) {
			uint64_t cnt;
			int n;

			if (read(u->wake_fd, &cnt, sizeof(cnt)) < 0 && errno != EAGAIN)
				logmsg("read wake eventfd: %s", strerror(errno));
			if ((n = sse_message(u, msg, sizeof(msg), 0)) > 0)
				for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++)
					if (cl[i].st == C_SSE)
						sse_queue(&cl[i], msg, (size_t)n, now, &slow);
		}
		if (now - last_ka >= ka_ms) {
			static const char ka[] = ": keep-alive\n\n";

			for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++)
				if (cl[i].st == C_SSE && !pending(&cl[i]))
					sse_queue(&cl[i], ka, sizeof(ka) - 1, now, &slow);
			last_ka = now;
		}
		if (r > 0 && (p[0].revents & POLLIN))
			on_accept(u, cl, now, &rejected, &busy);
		for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++)
			if (cl[i].st != C_FREE && now >= cl[i].deadline_ms) {
				log_limited(&timeout, now, "HTTP_TIMEOUT a client took over %d ms",
				            HTTP_REQ_TIMEOUT_MS);
				drop(&cl[i]);
			}
		atomic_fetch_add(&u->progress[W_HTTP], 1);
	}
	for (size_t i = 0; i < HTTP_MAX_CLIENTS; i++)
		drop(&cl[i]);
	return NULL;
}

static int usage(const char *argv0)
{
	fprintf(stderr, "usage: %s [-s socket] [-g gpiochip] [-n] [-l addr] [-p port] [-w webdir]"
	        " [-o tty] [-T div]\n", argv0);
	return 1;
}

int main(int argc, char **argv)
{
	struct ui u = { .sock_path = PM_UDS_PATH, .gpiochip = DEFAULT_GPIOCHIP,
	                .test_div = 1, .lock = PTHREAD_MUTEX_INITIALIZER,
	                .web_dir = DEFAULT_WEB_DIR, .http_fd = -1, .wake_fd = -1 };
	const char *listen_addr = DEFAULT_LISTEN;
	unsigned long port = DEFAULT_PORT;
	struct sockaddr_un probe;
	sigset_t set;
	pthread_t t1, t2, t3, t4;
	unsigned long ul;
	char *end;
	int opt, sig, rc, hb, ret, t3_started = 0;

	oled_out_init(&u.oled);
	while ((opt = getopt(argc, argv, "s:g:nT:l:p:w:o:")) != -1) {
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
		case 'l':
			listen_addr = optarg;
			break;
		case 'p':
			errno = 0;
			port = strtoul(optarg, &end, 10);
			if (errno || end == optarg || *end || *optarg == '-' || port > 65535) {
				fprintf(stderr, "-p: want 0..65535, got %s\n", optarg);
				return 1;
			}
			break;
		case 'w':
			u.web_dir = optarg;
			break;
		case 'o':
			u.oled_path = optarg;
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
	if (set_listen(&u, listen_addr, (unsigned)port) != 0) {
		fprintf(stderr, "-l: want an IPv4 or IPv6 address, got %s\n", listen_addr);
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
	/* Same rule for the dashboard: a missing file is a 404, a busy port no dashboard. */
	for (size_t i = 0; i < N_WEB; i++)
		load_file(u.web_dir, web_files[i].name, &u.web[i]);
	u.http_fd = http_listen(&u);
	if (u.http_fd >= 0) {   /* T2 wakes T4 through this; without it no live dashboard */
		u.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (u.wake_fd < 0) {
			logmsg("HTTP_UNAVAILABLE eventfd: %s", strerror(errno));
			if (close(u.http_fd) != 0)
				logmsg("close listening socket: %s", strerror(errno));
			u.http_fd = -1;
		}
	}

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
	if (u.http_fd >= 0) {   /* no dashboard: no T4, and T3 watches only T1 and T2 */
		if ((rc = pthread_create(&t4, NULL, http_thread, &u)) != 0) {
			logmsg("pthread_create HTTP server: %s", strerror(rc));
			atomic_store(&u.fatal, 1);
			goto join;
		}
		u.running[W_HTTP] = 1;
	}

	if ((rc = pthread_create(&t3, NULL, heartbeat, &u)) != 0) {
		logmsg("pthread_create heartbeat: %s", strerror(rc));
		atomic_store(&u.fatal, 1);  /* no heartbeat = unsupervisable: exit 2 */
		goto join;
	}
	t3_started = 1;
	logmsg("started socket=%s led=%s oled=%s", u.sock_path, u.dry_run ? "dry-run" : u.gpiochip,
	       u.oled_path ? u.oled_path : "off");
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
	if (u.running[W_HTTP] && (rc = pthread_join(t4, NULL)) != 0)
		logmsg("pthread_join HTTP server: %s", strerror(rc));
	if (t3_started && (rc = pthread_join(t3, NULL)) != 0)
		logmsg("pthread_join heartbeat: %s", strerror(rc));
	/* After T1 is gone: LED off, line released. */
	if ((rc = led_out_close(&u.led)) < 0)
		logmsg("LED off/release: %s", strerror(-rc));
	if ((rc = oled_out_close(&u.oled)) < 0)   /* after T1 too: T1 is its only writer */
		logmsg("close OLED tty: %s", strerror(-rc));
	if (u.http_fd >= 0 && close(u.http_fd) != 0)
		logmsg("close listening socket: %s", strerror(errno));
	if (u.wake_fd >= 0 && close(u.wake_fd) != 0)
		logmsg("close wake eventfd: %s", strerror(errno));
	for (size_t i = 0; i < N_WEB; i++)
		free(u.web[i].data);
	ret = atomic_load(&u.fatal) ? 2 : 0;
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	logmsg("exit %d", ret);
	return ret;
}
