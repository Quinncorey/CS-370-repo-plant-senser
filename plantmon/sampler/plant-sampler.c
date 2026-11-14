/* plant-sampler.c: T1 reader, T2 10 s aggregator, T3 heartbeat
 *
 * T1, T2, T3, -S, calibration (-c, SIGHUP) and ring setup are implemented.
 * Owner: Quinn (capture). Producer side of the shm ring.
 *
 * usage: plant-sampler [-I i2c_dev] [-G gpiochip] [-c plants.db] [-r ring] [-S [-P secs]]
 *                      [-R replay.csv [-x speed]] [-v]
 *   -I  I2C bus (default /dev/i2c-1)
 *   -G  GPIO chip holding GPIO27 (Pi 5: gpiochip0 or gpiochip4 depending on the
 *       kernel; confirm with gpioinfo on the board)
 *   -c  plants.db for the soil calibration (default /var/lib/plantmon/plants.db),
 *       opened read-only at startup and on SIGHUP, then closed. Missing: exit 1,
 *       except with -v (bring-up: runs uncalibrated, ring disabled)
 *   -r  shm ring name (default RING_SHM_NAME); tests use a private one
 *   -S  synthesize readings instead of touching I2C/GPIO (every record PS_F_SYNTH),
 *       so the pipeline runs off-Pi and in tests; every log line ends in [SYNTH].
 *       Needs the calibration (the curve lives inside its span), even with -v. On
 *       SIGHUP the curve keeps its startup span (T1 owns it; no lock for a test mode).
 *   -P  -S drying-cycle length in seconds (default 600): wet -> dry, then a
 *       synthetic watering + button event
 *   -R  replay recorded 10 s aggregates from a CSV (format: replay.h) instead of
 *       touching I2C/GPIO; not with -S. Every record PS_F_REPLAY, every log line
 *       ends in [REPLAY]. No plants.db needed (rows are already %). The whole file
 *       is checked at start (bad file: exit 1). A watered row also sends a button
 *       event. After the last row: REPLAY_DONE, then idle (still beating) until
 *       stopped, so the supervisor doesn't restart it and replay it all again.
 *   -x  -R speed, 1..1000 (default 1). Never drops: a full ring makes it wait, so
 *       the store's 1 Hz drain caps it near 640x; REPLAY_DONE logs the speed reached
 *   -v  print each 1 Hz reading (bring-up only; no effect with -R)
 *
 * In:  ADS1115 (0x48) and BME280 (0x76) through ioctl(I2C_RDWR) on the stock i2c-dev
 *      driver; the GPIO27 button through the GPIO v2 chardev (line events). No kernel
 *      module and no ADC interrupt: ALERT/RDY is not wired (ruling 1, 2026-10-24).
 * Out: 32 B plog_rec (plantmon_uapi.h) into the shm ring "/plantmon-ring" (ring.h):
 *      one pm_agg per 10 s window, plus one pm_event per accepted button press.
 *      crc/magic/seq stay zero; plant-store stamps them.
 *
 *  T1  reader: timerfd (CLOCK_MONOTONIC, 1 s absolute) + poll() on it and the GPIO line
 *      fd. Each tick: stamp CLOCK_MONOTONIC (eval #1), ADS1115 single-shot read (poll
 *      the OS bit to a deadline), and on every 5th tick a BME280 forced measurement,
 *      read on the next tick so T1 never blocks on the chip. Readings go into a
 *      mutex-protected window accumulator (sum/min/max/count, no allocation).
 *      Button: no kernel debounce, so timestamp_ns is the true first edge (eval #7).
 *      Edges within ~50 ms of an accepted press -> reason=bounce; more than ~10
 *      presses/day -> reason=rate. Accepted presses are handed to T2.
 *      Bus faults: retry once in the tick, then mark the reading missing. Both devices
 *      failing together = bus stuck: close + reopen the bus and re-probe, retried
 *      every 10 s. Userspace can't clock SCL while the stock driver owns the pins.
 *  T2  aggregator, the ring's ONLY producer (ring.h is single-producer): every 10 s
 *      it swaps out the window, computes means and the soil spread, runs the validity
 *      checks and ring_push()es one pm_agg. Woken early (condvar) to push a button
 *      pm_event at once. Ring full: ring_push drops and bumps overruns; T2 logs
 *      RING_FULL dropped=N (rate-limited).
 *        soil outside the calibrated dry..wet span (widened 5 %) or at a rail -> range
 *        min == max over 2 windows in a row                               -> flat
 *      Invalid soil is sent with PS_F_SOIL_INVALID, not dropped; a missing or
 *      out-of-range BME280 sets PS_F_BME_INVALID. Calibration comes from plants.db
 *      at startup and on SIGHUP (plantdb_load_profiles), never from a second source.
 *  T3  heartbeat: hb_init() in main before the threads start, hb_beat() every
 *      HB_PERIOD_S, but only while T1's progress counter moves, so a hung reader gets
 *      restarted. EPIPE -> clean shutdown, exit 0.
 *
 * Ring lifecycle: the sampler creates, reuses or replaces "/plantmon-ring" exactly as
 * ring.h describes; the supervisor unlinks it.
 *
 * Log lines: SENSOR_FAULT soil reason=range|flat value=...;
 *   SENSOR_FAULT bme280 reason=nack|id|range; ADC_TIMEOUT count=N / ADC_RECOVERED;
 *   I2C_BUS_STUCK / I2C_RECOVERY ok|failed; BUTTON_IGNORED reason=bounce|rate;
 *   RING_FULL dropped=N. Synth runs tag their lines [SYNTH].
 *
 * Shutdown (SIGTERM/SIGINT or heartbeat EPIPE): set stop, join threads, munmap the
 * ring, close the timerfd, GPIO line, I2C bus and hb fds. Every fd is O_CLOEXEC, so
 * none survives to the next restart.
 * Exit codes (same as plant-store): 0 clean, 1 startup failure, 2 runtime I/O failure.
 *
 * Done when: under the supervisor (or standalone with -S) the store logs one record
 * per 10 s and every button press, kill -9 gives RESTART plant-sampler with only the
 * open window lost, and make test / asan / memcheck are clean.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "ads1115.h"
#include "agg.h"
#include "bme280.h"
#include "button.h"
#include "heartbeat.h"
#include "i2c.h"
#include "plantdb.h"
#include "replay.h"
#include "ring_prod.h"
#include "synth.h"

#define DEFAULT_GPIOCHIP  "/dev/gpiochip0"  /* Pi 5: 0 or 4 depending on the kernel; confirm with gpioinfo */
#define DEFAULT_DB        "/var/lib/plantmon/plants.db"  /* install.sh's $STATE */
#define BME_EVERY         5u    /* ticks between BME280 triggers (~0.2 Hz) */
#define BUS_RETRY_S       10u   /* reopen interval while the bus is stuck */
#define ADC_LOG_EVERY     60u   /* repeat ADC_TIMEOUT at most once a minute */
#define WINDOW_TICKS      10u   /* one pm_agg per 10 s */
#define DONE_MAX          2u    /* closed windows T2 hasn't taken yet */
#define PRESS_MAX         8u    /* button events T2 hasn't taken yet */
#define RING_LOG_EVERY_S  60    /* repeat RING_FULL at most once a minute */
#define HB_STALL_S        3u    /* withhold beats once T1 has been idle this long */
#define SYNTH_CYCLE_DEFAULT  600u
#define SYNTH_CYCLE_MAX      604800u   /* one week */
#define SYNTH_SEED           1u

static int log_synth;  /* -S: every line ends in [SYNTH] (set before the first line) */
static int log_replay; /* -R: every line ends in [REPLAY] (same rule) */

struct closed_win {
	struct agg_window w;
	uint32_t mono_s;              /* closing tick's CLOCK_MONOTONIC seconds */
};

struct sampler {
	const char *i2c_dev, *gpiochip;
	const char *db_path, *ring_name;
	int verbose;
	pthread_mutex_t lock;    /* guards soil_cal/calibrated and the T1 -> T2 queues */
	pthread_cond_t wake;     /* T1 -> T2: a window closed or a press was queued */
	struct plant_profile soil_cal;  /* plants.db raw_dry/raw_wet for AIN0 */
	int calibrated;
	struct pm_ring *ring;    /* NULL in an uncalibrated -v bring-up run */
	int synth;               /* -S: readings come from syn, not I2C/GPIO */
	uint32_t synth_cycle;    /* -P */
	struct synth syn;        /* T1 only; its span is fixed at startup */
	const char *replay_path; /* -R: rows come from this CSV, not I2C/GPIO */
	unsigned speed;          /* -x (1..REPLAY_SPEED_MAX) */
	struct replay rp;        /* the replay thread only, after main opens it */
	struct agg_window win;   /* the open window, filled by T1 */
	struct closed_win done[DONE_MAX];
	unsigned done_n;
	struct pm_event press[PRESS_MAX];
	unsigned press_n;
	uint64_t behind;         /* queue entries dropped because T2 fell behind */
	enum agg_soil soil_state;  /* T2 only: last soil fault logged (OK = none) */
	uint64_t full_dropped;   /* T2 only: ring_push failures in the current full spell */
	int64_t full_logged_s;   /* T2 only: when RING_FULL was last logged */
	int i2c;                 /* bus fd; -1 while the bus is stuck */
	int tfd;                 /* 1 Hz timerfd */
	int btn;                 /* GPIO27 line fd; -1 if the button is unavailable */
	struct bme280_calib cal;
	int bme_ok;              /* probed and configured; may trigger */
	int bme_pending;         /* triggered last tick; fetch this tick */
	int bme_fault;           /* SENSOR_FAULT logged, SENSOR_RECOVERED not yet */
	unsigned adc_fails;      /* consecutive failed soil reads */
	uint64_t ticks;
	struct button_filter bf;
	unsigned bounces;        /* bounce edges since the last tick, logged as one line */
	atomic_int stop;
	atomic_int fatal;
	atomic_uint_fast64_t progress;  /* tick count, watched by T3 */
};

/*
 * One whole line per write(): a write of <= PIPE_BUF (4096) bytes to a pipe is
 * atomic, so lines from daemons sharing one stderr never split into each other.
 * A message too long for the buffer is cut and ends in "...[CUT]"; the label
 * and the '\n' always fit, so a cut line is still labeled.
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
	static const char prefix[] = "plant-sampler: ", cut[] = "...[CUT]";
	const char *tag = log_synth ? " [SYNTH]" : log_replay ? " [REPLAY]" : "";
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
	errno = saved;  /* callers may still be looking at errno */
}

static void die_async(struct sampler *s)
{
	atomic_store(&s->fatal, 1);
	kill(getpid(), SIGTERM);  /* main thread is in sigwait() */
}

static void close_fd(int *fd, const char *what)
{
	if (*fd >= 0 && close(*fd) < 0)
		logmsg("close %s: %s", what, strerror(errno));
	*fd = -1;
}

/* A bus-level failure: the chip didn't answer properly. -ENODEV (wrong chip) and
 * -ERANGE (bad measurement) mean it did answer. -ETIMEDOUT counts: it may be our
 * ADC deadline or the bus driver's own timeout, and the two can't be told apart. */
static int bus_err(int rc)
{
	return rc < 0 && rc != -ENODEV && rc != -ERANGE;
}

/* BME280 fault/recovery lines, once per transition. Any failure means re-probe
 * on the next BME tick, which also covers a brownout that wiped its settings. */
static void bme_status(struct sampler *s, int rc, uint8_t id)
{
	if (rc == 0) {
		if (s->bme_fault)
			logmsg("SENSOR_RECOVERED bme280");
		s->bme_fault = 0;
		return;
	}
	s->bme_ok = 0;
	s->bme_pending = 0;
	if (s->bme_fault)
		return;
	s->bme_fault = 1;
	if (rc == -ENODEV)
		logmsg("SENSOR_FAULT bme280 reason=id id=0x%02x", id);
	else if (rc == -ERANGE)
		logmsg("SENSOR_FAULT bme280 reason=range");
	else
		logmsg("SENSOR_FAULT bme280 reason=nack err=%s", strerror(-rc));
}

static int bme_probe(struct sampler *s)
{
	uint8_t id = 0;
	int rc = bme280_probe(s->i2c, &s->cal, &id);

	s->bme_ok = rc == 0;
	if (rc < 0)
		bme_status(s, rc, id);
	return rc;
}

/* Fetch last tick's measurement, or on every BME_EVERY-th tick (re-probe if
 * needed and) trigger a new one. 0 (also on ticks with nothing to do) or the error. */
static int bme_tick(struct sampler *s, struct bme280_reading *rd, int *have)
{
	int rc;

	*have = 0;
	if (s->bme_pending) {
		s->bme_pending = 0;
		rc = bme280_fetch(s->i2c, &s->cal, rd);
		bme_status(s, rc, 0);
		*have = rc == 0;
		return rc;
	}
	if (s->ticks % BME_EVERY != 0)
		return 0;
	if (!s->bme_ok && (rc = bme_probe(s)) < 0)
		return rc;
	if ((rc = bme280_trigger(s->i2c)) < 0)
		bme_status(s, rc, 0);
	else
		s->bme_pending = 1;
	return rc;
}

/* One soil read, retried once in the same tick. 0 with *raw, or the error. */
static int soil_read(struct sampler *s, int16_t *raw)
{
	int rc = ads1115_read(s->i2c, ADS1115_SOIL_AIN, raw);

	if (rc < 0)
		rc = ads1115_read(s->i2c, ADS1115_SOIL_AIN, raw);
	if (rc < 0) {
		if (s->adc_fails++ % ADC_LOG_EVERY == 0)
			logmsg("ADC_TIMEOUT count=%u err=%s", s->adc_fails, strerror(-rc));
	} else if (s->adc_fails) {
		logmsg("ADC_RECOVERED after=%u", s->adc_fails);
		s->adc_fails = 0;
	}
	return rc;
}

static void bus_down(struct sampler *s)
{
	int rc = i2c_close(s->i2c);

	logmsg("I2C_BUS_STUCK");
	if (rc < 0)
		logmsg("close %s: %s", s->i2c_dev, strerror(-rc));
	s->i2c = -1;
	s->bme_ok = 0;
	s->bme_pending = 0;
}

/* Reopen the bus and see whether either chip answers. Userspace can't clock SCL
 * while the stock driver owns the pins, so this is the recovery we have. */
static void bus_recover(struct sampler *s)
{
	int16_t raw;
	int adc_rc, bme_rc, rc, fd = i2c_open(s->i2c_dev);

	if (fd < 0) {
		logmsg("I2C_RECOVERY failed err=%s", strerror(-fd));
		return;
	}
	s->i2c = fd;
	adc_rc = ads1115_read(fd, ADS1115_SOIL_AIN, &raw);
	bme_rc = bme_probe(s);
	if (!bus_err(adc_rc) || !bus_err(bme_rc)) {
		logmsg("I2C_RECOVERY ok");
		return;
	}
	logmsg("I2C_RECOVERY failed");
	if ((rc = i2c_close(fd)) < 0)
		logmsg("close %s: %s", s->i2c_dev, strerror(-rc));
	s->i2c = -1;
}

/* Appends to a fixed queue; when full, drops the oldest (counted in s->behind).
 * Caller holds s->lock. */
static void enqueue(struct sampler *s, void *q, unsigned *n, unsigned max, size_t sz,
		    const void *item)
{
	char *base = q;

	if (*n == max) {
		memmove(base, base + sz, (max - 1) * sz);
		(*n)--;
		s->behind++;
	}
	memcpy(base + *n * sz, item, sz);
	(*n)++;
}

/* Hands a press to T2 (no-op in a bring-up run, which has no ring). */
static void queue_press(struct sampler *s, uint64_t ts_ns)
{
	struct pm_event ev = { .ts_ns = ts_ns, .kind = PM_EV_BUTTON };

	if (!s->ring)
		return;
	pthread_mutex_lock(&s->lock);
	enqueue(s, s->press, &s->press_n, PRESS_MAX, sizeof(ev), &ev);
	pthread_cond_signal(&s->wake);
	pthread_mutex_unlock(&s->lock);
}

static void tick(struct sampler *s)
{
	struct timespec now;
	struct bme280_reading rd = { 0, 0 };
	int16_t raw = 0;
	int soil_rc = -EIO, bme_rc = 0, have_bme = 0;

	clock_gettime(CLOCK_MONOTONIC, &now);  /* this read's own timestamp (eval #1) */
	s->ticks++;
	if (s->bounces) {
		logmsg("BUTTON_IGNORED reason=bounce count=%u", s->bounces);
		s->bounces = 0;
	}
	if (s->synth) {
		struct synth_tick st;

		synth_next(&s->syn, &st);
		raw = st.soil_raw;
		soil_rc = 0;
		have_bme = st.have_bme;
		rd.temp = st.temp;
		rd.rh = st.rh;
		if (st.watered) {
			uint64_t ts = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;

			logmsg("BUTTON_PRESS ts_ns=%" PRIu64 " (synth watering)", ts);
			queue_press(s, ts);
		}
	} else {
		if (s->i2c < 0 && s->ticks % BUS_RETRY_S == 0)
			bus_recover(s);
		if (s->i2c >= 0) {
			soil_rc = soil_read(s, &raw);
			bme_rc = bme_tick(s, &rd, &have_bme);
			/* Both chips failing on the bus in one tick: treat the bus as stuck. */
			if (bus_err(soil_rc) && bus_err(bme_rc))
				bus_down(s);
		}
	}
	if (s->ring) {  /* NULL in a bring-up run: no window, no T2 */
		pthread_mutex_lock(&s->lock);
		if (soil_rc == 0)
			agg_add_soil(&s->win, raw);
		if (have_bme)
			agg_add_bme(&s->win, rd.temp, rd.rh);
		if (s->ticks % WINDOW_TICKS == 0) {
			struct closed_win c = { s->win, (uint32_t)now.tv_sec };

			enqueue(s, s->done, &s->done_n, DONE_MAX, sizeof(c), &c);
			agg_reset(&s->win);
			pthread_cond_signal(&s->wake);
		}
		pthread_mutex_unlock(&s->lock);
	}
	if (s->verbose) {  /* bring-up only; stdout errors don't matter here */
		printf("t=%lld.%03ld tick=%" PRIu64, (long long)now.tv_sec,
		       now.tv_nsec / 1000000, s->ticks);
		if (soil_rc == 0)
			printf(" soil_raw=%d soil_mv=%.1f", raw, ads1115_to_uv(raw) / 1000.0);
		else
			printf(" soil=missing");
		if (have_bme)
			printf(" temp_c=%.2f rh=%.2f", rd.temp / 100.0, rd.rh / 100.0);
		puts(s->synth ? " [SYNTH]" : "");
		fflush(stdout);
	}
	atomic_fetch_add(&s->progress, 1);
}

static int on_timer(struct sampler *s)
{
	uint64_t exp;
	ssize_t r = read(s->tfd, &exp, sizeof(exp));

	if (r != (ssize_t)sizeof(exp)) {
		logmsg("timerfd read: %s", r < 0 ? strerror(errno) : "short read");
		return -1;
	}
	if (exp > 1)
		logmsg("TICK_MISSED n=%" PRIu64, exp - 1);
	tick(s);
	return 0;
}

static void on_button(struct sampler *s)
{
	struct button_edge e[BUTTON_READ_MAX];
	uint64_t lost = s->bf.lost;
	int n = button_read(s->btn, e, BUTTON_READ_MAX);

	if (n < 0) {
		logmsg("button read: %s; button disabled", strerror(-n));
		close_fd(&s->btn, "gpio line");
		return;
	}
	for (int i = 0; i < n; i++) {
		switch (button_filter_edge(&s->bf, &e[i])) {
		case BUTTON_PRESS:
			logmsg("BUTTON_PRESS ts_ns=%" PRIu64, e[i].ts_ns);
			queue_press(s, e[i].ts_ns);  /* to T2, which pushes it at once */
			break;
		case BUTTON_RATE:
			logmsg("BUTTON_IGNORED reason=rate ts_ns=%" PRIu64, e[i].ts_ns);
			break;
		case BUTTON_BOUNCE:
			s->bounces++;
			break;
		case BUTTON_NONE:
			break;
		}
	}
	if (s->bf.lost != lost)
		logmsg("BUTTON_EVENTS_LOST n=%" PRIu64, s->bf.lost - lost);
}

/* T1: tick on the timer, handle button edges in between. */
static void *reader(void *arg)
{
	struct sampler *s = arg;
	struct pollfd pfd[2];

	while (!atomic_load(&s->stop)) {
		nfds_t n = 1;

		pfd[0] = (struct pollfd){ .fd = s->tfd, .events = POLLIN };
		if (s->btn >= 0)
			pfd[n++] = (struct pollfd){ .fd = s->btn, .events = POLLIN };
		if (poll(pfd, n, 1000) < 0) {
			logmsg("poll: %s", strerror(errno));
			die_async(s);
			break;
		}
		if (n > 1 && pfd[1].revents)
			on_button(s);
		if ((pfd[0].revents & POLLIN) && on_timer(s) < 0) {
			die_async(s);
			break;
		}
	}
	return NULL;
}

/* Sleeps up to secs, waking early if stop is set. */
static void nap(struct sampler *s, unsigned secs)
{
	struct timespec ts = { 0, 100 * 1000000L };

	for (unsigned i = 0; i < secs * 10 && !atomic_load(&s->stop); i++)
		nanosleep(&ts, NULL);
}

/* T3: beat once a second while T1 makes progress, so a hung reader stops the beats
 * and the supervisor restarts us. A stuck bus doesn't count: T1 still ticks, and a
 * restart wouldn't fix hardware. Supervisor gone (EPIPE): clean exit 0. */
static void *heartbeat(void *arg)
{
	struct sampler *s = arg;
	uint_fast64_t seen = atomic_load(&s->progress);
	unsigned idle_s = 0;

	while (!atomic_load(&s->stop)) {
		uint_fast64_t p;

		nap(s, HB_PERIOD_S);
		if (atomic_load(&s->stop))
			break;
		p = atomic_load(&s->progress);
		if (p != seen) {
			seen = p;
			idle_s = 0;
		} else if (++idle_s >= HB_STALL_S) {
			if (idle_s == HB_STALL_S)
				logmsg("reader idle %us; withholding heartbeat", idle_s);
			continue;
		}
		if (hb_beat() == 0)
			continue;
		if (errno == EPIPE) {
			logmsg("supervisor gone; shutting down");
			kill(getpid(), SIGTERM);  /* clean exit 0, not fatal */
		} else {
			logmsg("heartbeat send: %s", strerror(errno));
			die_async(s);
		}
		break;
	}
	return NULL;
}

static int64_t mono_now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/* ring_push with RING_FULL logging: first drop, then at most once a minute. */
static void push_rec(struct sampler *s, const struct plog_rec *r)
{
	int64_t now;

	if (ring_push(s->ring, r) == 0) {
		if (s->full_dropped) {
			logmsg("RING_FULL cleared dropped=%" PRIu64, s->full_dropped);
			s->full_dropped = 0;
		}
		return;
	}
	now = mono_now_s();
	if (s->full_dropped++ == 0 || now - s->full_logged_s >= RING_LOG_EVERY_S) {
		logmsg("RING_FULL dropped=%" PRIu64, s->full_dropped);
		s->full_logged_s = now;
	}
}

/* Soil fault lines on change only; a missing window leaves the state alone. */
static void soil_status(struct sampler *s, enum agg_soil v, int32_t mean)
{
	if (v == AGG_SOIL_MISSING || v == s->soil_state)
		return;
	if (v == AGG_SOIL_OK)
		logmsg("SENSOR_RECOVERED soil");
	else
		logmsg("SENSOR_FAULT soil reason=%s value=%" PRId32,
		       v == AGG_SOIL_RANGE ? "range" : "flat", mean);
	s->soil_state = v;
}

#define REPLAY_SPEED_MAX  1000u
#define REPLAY_STEP_NS    100000000L   /* 100 ms: how often a waiting replay checks stop */

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* Free slots, read from the producer side (only the store frees them). Reads
 * head/tail the way ring_push does; ring.h itself is unchanged. */
static uint32_t ring_room(struct pm_ring *r)
{
	uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
	uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

	return r->capacity - (head - tail);
}

/* Sleeps min(ns, 100 ms) and counts it as progress, so T3 keeps beating while
 * the replay waits on purpose. Returns nonzero once stop is set. */
static int replay_nap(struct sampler *s, uint64_t ns)
{
	struct timespec ts = { 0, ns < (uint64_t)REPLAY_STEP_NS ? (long)ns : REPLAY_STEP_NS };

	nanosleep(&ts, NULL);
	atomic_fetch_add(&s->progress, 1);
	return atomic_load(&s->stop);
}

/* -R: T1 and T2 in one thread, so the ring keeps its single producer. Row i goes
 * out (t_s - first t_s) / speed after the start, but never into a full ring: it
 * waits for room (the store drains once a second, so ~640x is the real ceiling)
 * and REPLAY_DONE reports the speed reached. soil_spread is 0 (a CSV has no spread).
 * TODO(Larry): mono_s = start + recording offset, so at -x 100 records run ahead
 * of CLOCK_MONOTONIC. Does the analyzer want that, or the real push time? */
static void *replayer(void *arg)
{
	struct sampler *s = arg;
	struct replay_row row;
	struct plog_rec rec;
	const char *why = "";
	uint64_t t0 = mono_ns(), now, due, wall_ms;
	uint32_t base_s = (uint32_t)(t0 / 1000000000u), first = 0, off = 0, rows = 0;
	int rc, throttled = 0;

	while ((rc = replay_next(&s->rp, &row, &why)) == 1) {
		if (rows == 0)
			first = row.t_s;
		off = row.t_s - first;
		due = t0 + (uint64_t)off * 1000000000u / s->speed;
		while ((now = mono_ns()) < due)
			if (replay_nap(s, due - now))
				goto stopped;
		while (ring_room(s->ring) < (row.watered ? 2u : 1u)) {
			if (throttled++ == 0)
				logmsg("REPLAY_THROTTLED ring full; going as fast as the store drains");
			if (replay_nap(s, REPLAY_STEP_NS))
				goto stopped;
		}
		if (row.watered) {  /* event first, as T2 does: eval #7 */
			memset(&rec, 0, sizeof(rec));
			rec.flags = PLOG_F_EVENT;
			rec.ev.ts_ns = (uint64_t)(base_s + off) * 1000000000u;
			rec.ev.kind = PM_EV_BUTTON;
			rec.ev.flags = PS_F_REPLAY;
			push_rec(s, &rec);
		}
		memset(&rec, 0, sizeof(rec));  /* flags 0 = pm_agg; crc/magic/seq/boot: the store's */
		rec.agg.mono_s = base_s + off;
		rec.agg.soil = row.soil;
		rec.agg.temp = row.temp;
		rec.agg.rh = row.rh;
		rec.agg.n = row.have_soil ? WINDOW_TICKS : 0;
		rec.agg.flags = PS_F_REPLAY | (row.have_soil ? 0 : PS_F_SOIL_INVALID) |
				(row.have_bme ? 0 : PS_F_BME_INVALID);
		push_rec(s, &rec);
		rows++;
		atomic_fetch_add(&s->progress, 1);
		if (atomic_load(&s->stop))
			goto stopped;
	}
	if (rc < 0) {
		logmsg("REPLAY_FAILED line=%u rows_sent=%" PRIu32 ": %s", s->rp.line, rows, why);
		die_async(s);
		return NULL;
	}
	wall_ms = (mono_ns() - t0) / 1000000u;
	if (off > 0 && wall_ms > 0)
		logmsg("REPLAY_DONE rows=%" PRIu32 " span_s=%" PRIu32 " wall_ms=%" PRIu64
		       " speed=%.0fx (asked %ux); idle until stopped",
		       rows, off, wall_ms, off * 1000.0 / (double)wall_ms, s->speed);
	else
		logmsg("REPLAY_DONE rows=%" PRIu32 " span_s=%" PRIu32 "; idle until stopped", rows, off);
	while (!replay_nap(s, REPLAY_STEP_NS))
		;  /* stay up: exiting would get us restarted and replay it all again */
	return NULL;
stopped:
	logmsg("REPLAY_STOPPED rows=%" PRIu32 " of %" PRIu32, rows, s->rp.rows);
	return NULL;
}

/* T2: the ring's only producer. Takes what T1 queued, then works without the lock.
 * On stop it drains first, so a press just before SIGTERM still reaches the ring. */
static void *aggregator(void *arg)
{
	struct sampler *s = arg;
	struct closed_win done[DONE_MAX];
	struct pm_event press[PRESS_MAX];
	struct plant_profile cal;
	struct plog_rec rec;
	struct timespec dl;
	unsigned nd, np;
	uint64_t behind;
	int32_t mean;
	uint8_t label = s->synth ? PS_F_SYNTH : 0;  /* set before T2 starts, read-only after */

	pthread_mutex_lock(&s->lock);
	for (;;) {
		if (s->done_n == 0 && s->press_n == 0) {
			if (atomic_load(&s->stop))
				break;
			clock_gettime(CLOCK_MONOTONIC, &dl);
			dl.tv_sec += 1;  /* safety net; T1's signal and stop's broadcast wake us sooner */
			pthread_cond_timedwait(&s->wake, &s->lock, &dl);
			continue;
		}
		nd = s->done_n;
		np = s->press_n;
		memcpy(done, s->done, nd * sizeof(done[0]));
		memcpy(press, s->press, np * sizeof(press[0]));
		behind = s->behind;
		s->done_n = s->press_n = 0;
		s->behind = 0;
		cal = s->soil_cal;
		pthread_mutex_unlock(&s->lock);

		if (behind)
			logmsg("T2_BEHIND dropped=%" PRIu64, behind);
		for (unsigned i = 0; i < np; i++) {  /* presses first: eval #7 latency */
			memset(&rec, 0, sizeof(rec));
			rec.flags = PLOG_F_EVENT;
			rec.ev = press[i];
			rec.ev.flags |= label;
			push_rec(s, &rec);
		}
		for (unsigned i = 0; i < nd; i++) {
			memset(&rec, 0, sizeof(rec));  /* flags 0 = pm_agg; crc/magic/seq: the store's */
			soil_status(s, agg_close(&done[i].w, &cal, done[i].mono_s, &rec.agg, &mean), mean);
			rec.agg.flags |= label;
			push_rec(s, &rec);
		}
		pthread_mutex_lock(&s->lock);
	}
	pthread_mutex_unlock(&s->lock);
	return NULL;
}

/* Reads plants.db once: the active plant on the soil channel and its calibration.
 * 0 with *out filled, or -1 with the reason logged. The db is closed again so
 * SQLite stays off the sensor path. */
static int load_calibration(const char *path, struct plant_profile *out)
{
	struct plant_profile *v = NULL;
	size_t n = 0;
	sqlite3 *db = plantdb_open(path, 1);
	int ret = -1;

	if (!db) {
		logmsg("CALIBRATION_MISSING db=%s (cannot open)", path);
		return -1;
	}
	if (plantdb_load_profiles(db, &v, &n) != 0) {
		logmsg("CALIBRATION_MISSING db=%s (cannot read profiles)", path);
		goto out;
	}
	for (size_t i = 0; i < n; i++) {
		if (v[i].channel != (int)ADS1115_SOIL_AIN)
			continue;
		if (!v[i].calibrated) {
			logmsg("CALIBRATION_MISSING plant=%s channel=%d (not calibrated)",
			       v[i].name, v[i].channel);
			goto out;
		}
		*out = v[i];
		ret = 0;
		goto out;
	}
	logmsg("CALIBRATION_MISSING no active plant on channel %u", ADS1115_SOIL_AIN);
out:
	free(v);
	plantdb_close(db);
	return ret;
}

static void log_cal(const char *what, const struct plant_profile *p)
{
	logmsg("%s plant=%s species=%s channel=%d raw_dry=%" PRId32 " raw_wet=%" PRId32,
	       what, p->name, p->species, p->channel, p->raw_dry, p->raw_wet);
}

/* SIGHUP: re-read the calibration; a failed read keeps what we had. */
static void reload_calibration(struct sampler *s)
{
	struct plant_profile p;

	if (load_calibration(s->db_path, &p) != 0) {
		logmsg("CALIBRATION_RELOAD_FAILED using=%s", s->calibrated ? "previous" : "none");
		return;
	}
	pthread_mutex_lock(&s->lock);
	s->soil_cal = p;
	s->calibrated = 1;
	pthread_mutex_unlock(&s->lock);
	log_cal("CALIBRATION reloaded", &p);
	if (!s->ring)
		logmsg("ring still disabled (bring-up run); restart to enable it");
}

int main(int argc, char **argv)
{
	struct sampler s = { .i2c_dev = I2C_DEFAULT_DEV, .gpiochip = DEFAULT_GPIOCHIP,
			     .db_path = DEFAULT_DB, .ring_name = RING_SHM_NAME,
			     .lock = PTHREAD_MUTEX_INITIALIZER, .synth_cycle = SYNTH_CYCLE_DEFAULT,
			     .i2c = -1, .tfd = -1, .btn = -1 };
	struct itimerspec its = { .it_interval = { 1, 0 } };
	enum ring_open_how how;
	pthread_condattr_t ca;
	sigset_t set;
	pthread_t t1, t2, t3;
	unsigned long ul;
	char *end;
	int opt, sig, rc, ret = 1, cond_ok = 0, t2_started = 0, t3_started = 0, hb;

	while ((opt = getopt(argc, argv, "I:G:c:r:SP:vR:x:")) != -1) {
		switch (opt) {
		case 'I':
			s.i2c_dev = optarg;
			break;
		case 'G':
			s.gpiochip = optarg;
			break;
		case 'c':
			s.db_path = optarg;
			break;
		case 'r':
			s.ring_name = optarg;
			break;
		case 'S':
			s.synth = log_synth = 1;
			break;
		case 'P':
			errno = 0;
			ul = strtoul(optarg, &end, 10);
			if (errno || end == optarg || *end || *optarg == '-' ||
			    ul < 2 || ul > SYNTH_CYCLE_MAX) {
				fprintf(stderr, "-P: want 2..%u seconds, got %s\n", SYNTH_CYCLE_MAX, optarg);
				return 1;
			}
			s.synth_cycle = (uint32_t)ul;
			break;
		case 'R':
			s.replay_path = optarg;
			log_replay = 1;
			break;
		case 'x':
			errno = 0;
			ul = strtoul(optarg, &end, 10);
			if (errno || end == optarg || *end || *optarg == '-' ||
			    ul < 1 || ul > REPLAY_SPEED_MAX) {
				fprintf(stderr, "-x: want 1..%u, got %s\n", REPLAY_SPEED_MAX, optarg);
				return 1;
			}
			s.speed = (unsigned)ul;
			break;
		case 'v':
			s.verbose = 1;
			break;
		default:
			fprintf(stderr, "usage: %s [-I i2c_dev] [-G gpiochip] [-c plants.db] [-r ring]"
				" [-S [-P secs]] [-R replay.csv [-x speed]] [-v]\n", argv[0]);
			return 1;
		}
	}
	if (s.replay_path && s.synth) {
		fprintf(stderr, "-R and -S can't be used together\n");
		return 1;
	}
	if (s.speed && !s.replay_path) {
		fprintf(stderr, "-x needs -R\n");
		return 1;
	}
	if (!s.speed)
		s.speed = 1;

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
	/* A CLOCK_MONOTONIC condvar, so an NTP step can't stretch T2's timed wait. */
	if ((rc = pthread_condattr_init(&ca)) != 0) {
		logmsg("pthread_condattr_init: %s", strerror(rc));
		goto out;
	}
	if ((rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC)) != 0 ||
	    (rc = pthread_cond_init(&s.wake, &ca)) != 0) {
		logmsg("condvar setup: %s", strerror(rc));
		pthread_condattr_destroy(&ca);
		goto out;
	}
	pthread_condattr_destroy(&ca);
	cond_ok = 1;

	/* Calibration first: cheap, and a missing one should fail before any hardware.
	 * A replay has none: its rows are already %, and the file is checked instead. */
	if (s.replay_path) {
		const char *why = "";
		unsigned bad = 0;

		errno = 0;  /* so "no rows" doesn't print a stale errno */
		if (replay_open(&s.rp, s.replay_path, &why, &bad) != 0) {
			if (bad)
				logmsg("REPLAY_BAD_FILE %s line %u: %s", s.replay_path, bad, why);
			else if (errno)
				logmsg("REPLAY_BAD_FILE %s: %s: %s", s.replay_path, why, strerror(errno));
			else
				logmsg("REPLAY_BAD_FILE %s: %s", s.replay_path, why);
			goto out;
		}
		logmsg("REPLAY %s rows=%" PRIu32 " speed=%ux: recorded data, not measured",
		       s.replay_path, s.rp.rows, s.speed);
	} else if (load_calibration(s.db_path, &s.soil_cal) == 0) {
		s.calibrated = 1;
		log_cal("CALIBRATION", &s.soil_cal);
	} else if (!s.verbose || s.synth) {  /* -S's curve lives inside the span */
		logmsg("no usable calibration in %s; calibrate first (raw values: run with -v)", s.db_path);
		goto out;
	} else {
		logmsg("CALIBRATION_MISSING bring-up only, ring disabled");
	}
	if (s.calibrated || s.replay_path) {
		if (!(s.ring = ring_prod_open(s.ring_name, &how))) {
			logmsg("ring %s: %s", s.ring_name, strerror(errno));
			goto out;
		}
		logmsg("RING %s %s", s.ring_name, how == RING_CREATED ? "created" :
		       how == RING_REUSED ? "reused" : "replaced");
	}

	if (s.synth) {  /* no I2C, no GPIO: T1 reads from syn */
		synth_init(&s.syn, SYNTH_SEED, s.synth_cycle, s.soil_cal.raw_dry, s.soil_cal.raw_wet);
		logmsg("SYNTH: readings are generated, not measured (cycle=%us)", s.synth_cycle);
	} else if (!s.replay_path) {  /* a replay touches no hardware */
		if ((rc = i2c_open(s.i2c_dev)) < 0) {
			logmsg("open %s: %s", s.i2c_dev, strerror(-rc));
			goto out;
		}
		s.i2c = rc;
		bme_probe(&s);  /* a missing BME280 is logged and re-probed, not fatal */
		if ((rc = button_open(s.gpiochip, BUTTON_GPIO_LINE)) < 0)
			logmsg("BUTTON_UNAVAILABLE chip=%s err=%s", s.gpiochip, strerror(-rc));
		else
			s.btn = rc;
	}

	if (!s.replay_path) {  /* the replay thread paces itself */
		if ((s.tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC)) < 0) {
			logmsg("timerfd_create: %s", strerror(errno));
			goto out;
		}
		/* Absolute schedule: ticks stay on one phase and missed ones are counted. */
		clock_gettime(CLOCK_MONOTONIC, &its.it_value);
		its.it_value.tv_sec += 1;
		if (timerfd_settime(s.tfd, TFD_TIMER_ABSTIME, &its, NULL) < 0) {
			logmsg("timerfd_settime: %s", strerror(errno));
			goto out;
		}
	}

	/* -R: t1 is the replay thread, which is also the ring's only producer. */
	if ((rc = pthread_create(&t1, NULL, s.replay_path ? replayer : reader, &s)) != 0) {
		logmsg("pthread_create %s: %s", s.replay_path ? "replayer" : "reader", strerror(rc));
		goto out;
	}
	if (s.ring && !s.replay_path) {  /* bring-up and replay runs have no T2 */
		if ((rc = pthread_create(&t2, NULL, aggregator, &s)) != 0) {
			logmsg("pthread_create aggregator: %s", strerror(rc));
			die_async(&s);  /* T1 is running: stop it the normal way, exit 2 */
		} else {
			t2_started = 1;
		}
	}
	if ((rc = pthread_create(&t3, NULL, heartbeat, &s)) != 0) {
		logmsg("pthread_create heartbeat: %s", strerror(rc));
		die_async(&s);  /* no heartbeat = unsupervisable: stop, exit 2 */
	} else {
		t3_started = 1;
	}
	logmsg("started i2c=%s gpiochip=%s button=%s",
	       s.synth ? "synth" : s.replay_path ? "replay" : s.i2c_dev,
	       s.synth || s.replay_path ? "none" : s.gpiochip, s.btn >= 0 ? "ok" : "unavailable");
	for (;;) {
		if ((rc = sigwait(&set, &sig)) != 0) {
			logmsg("sigwait: %s; shutting down", strerror(rc));
			break;
		}
		if (sig != SIGHUP)
			break;
		if (s.replay_path)
			logmsg("SIGHUP ignored: replay has no calibration");
		else
			reload_calibration(&s);
	}
	/* T1 first (nothing new gets queued), then T2 drains what's left and exits. */
	atomic_store(&s.stop, 1);
	if ((rc = pthread_join(t1, NULL)) != 0)
		logmsg("pthread_join reader: %s", strerror(rc));
	if (t2_started) {
		pthread_mutex_lock(&s.lock);
		pthread_cond_broadcast(&s.wake);
		pthread_mutex_unlock(&s.lock);
		if ((rc = pthread_join(t2, NULL)) != 0)
			logmsg("pthread_join aggregator: %s", strerror(rc));
	}
	if (t3_started && (rc = pthread_join(t3, NULL)) != 0)
		logmsg("pthread_join heartbeat: %s", strerror(rc));
	ret = atomic_load(&s.fatal) ? 2 : 0;
out:
	if (s.ring && (rc = ring_prod_close(s.ring)) < 0)
		logmsg("munmap ring: %s", strerror(-rc));
	if (s.i2c >= 0 && (rc = i2c_close(s.i2c)) < 0)
		logmsg("close %s: %s", s.i2c_dev, strerror(-rc));
	close_fd(&s.btn, "gpio line");
	close_fd(&s.tfd, "timerfd");
	if (replay_close(&s.rp) != 0)  /* no-op unless -R opened it */
		logmsg("close %s: %s", s.replay_path, strerror(errno));
	if (cond_ok)
		pthread_cond_destroy(&s.wake);
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	logmsg("exit %d", ret);
	return ret;
}
