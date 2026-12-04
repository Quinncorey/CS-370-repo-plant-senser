/* plant-sampler.c: T1 reader, T2 10 s aggregator, T3 heartbeat
 *
 * T1, T2, T3, -S, calibration (-c, SIGHUP) and ring setup are implemented.
 * Owner: Quinn (capture). Producer side of the shm ring.
 *
 * usage: plant-sampler [-I i2c_dev | -U tty] [-G gpiochip] [-c plants.db] [-r ring]
 *                      [-S [-P secs]] [-R replay.csv [-x speed]] [-v]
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
 *   -U  read the sensors from a Pico 2 W on this USB serial tty (e.g. /dev/ttyACM0)
 *       instead of I2C: the BME280 and soil probe are wired to the Pico, which prints
 *       one "PM1 ..." line per second (format: pico.h). Soil is then the Pico's
 *       12-bit count, so plants.db must be calibrated on that scale. Not with -S/-R.
 *       The button stays on the Pi's GPIO27. Added 2026-12-04 in Larry's session
 *       (option B, PROMPTLOG 2026-12-02).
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
 * With -U, T1 also polls the tty and keeps the newest good line (pico_drain). Each
 *      tick uses that line if it is new since the last tick and under PICO_STALE_S
 *      old; otherwise soil is missing. The Pico's 1 s and our 1 s are separate
 *      clocks, so a tick now and then has no new line (one fewer read that window).
 *      PICO_LOST reason=silent|eof|err|open once per outage, the tty reopened every
 *      BUS_RETRY_S, PICO_RECOVERED on the first good line after it.
 *      PICO_GAP lost=N (seq skipped), PICO_RESTART (seq went back: Pico rebooted),
 *      PICO_BAD_LINES total=N (at most once a minute). A line without the BME280
 *      (t=- or rh=-) gives SENSOR_FAULT bme280 reason=pico_missing.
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

/*
 * Big picture: one process, four threads, data flows left to right.
 *
 *   timerfd (1 Hz) --+                 mutex + condvar
 *   button edges ----+--> T1 reader --> s->win / done[] / press[] --> T2 aggregator --> shm ring --> plant-store
 *                         (sensors)                                   (math + checks)
 *   T3 heartbeat: beats to the supervisor only while T1's tick counter moves
 *   main thread:  sets up, then sleeps in sigwait() until SIGTERM/SIGINT/SIGHUP
 *
 * Why split T1 and T2: T1 must hit every 1 s tick on time (eval #1 jitter).
 * Doing the 10 s math, validity checks and ring push in T1 would add work to
 * some ticks and not others. T2 does that off the clock.
 * With -S or -R a synth/replay source stands in for the sensors; nothing
 * else changes, so the same code paths get tested off-Pi.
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
#include "pico.h"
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
#define SYNTH_SEED           1u     /* fixed seed: every -S run gives the same data, so tests can compare */
#define PICO_STALE_S         3u     /* -U: no new line for this long = PICO_LOST reason=silent */
#define PICO_BAD_LOG_TICKS   60u    /* repeat PICO_BAD_LINES at most once a minute */

/* Globals, not struct fields, because logmsg() is called from places that
 * do not have the sampler struct. Set once before any thread starts, never
 * changed after, so no locking is needed. */
static int log_synth;  /* -S: every line ends in [SYNTH] (set before the first line) */
static int log_replay; /* -R: every line ends in [REPLAY] (same rule) */

struct closed_win {
	struct agg_window w;
	uint32_t mono_s;              /* closing tick's CLOCK_MONOTONIC seconds */
};

/* Everything the sampler owns. Fields are grouped by WHO may touch them:
 * "T1 only" / "T2 only" need no lock; anything both T1 and T2 touch is
 * under lock; stop/fatal/progress are atomics so any thread can read them. */
struct sampler {
	const char *i2c_dev, *gpiochip;
	const char *db_path, *ring_name;
	int verbose;
	pthread_mutex_t lock;    /* guards soil_cal/calibrated and the T1 -> T2 queues */
	pthread_cond_t wake;     /* T1 -> T2: a window closed or a press was queued */
	struct plant_profile soil_cal;  /* plants.db raw_dry/raw_wet for AIN0 */
	int calibrated;          /* 1 once soil_cal holds a usable dry/wet pair */
	struct pm_ring *ring;    /* NULL in an uncalibrated -v bring-up run */
	int synth;               /* -S: readings come from syn, not I2C/GPIO */
	uint32_t synth_cycle;    /* -P */
	struct synth syn;        /* T1 only; its span is fixed at startup */
	const char *replay_path; /* -R: rows come from this CSV, not I2C/GPIO */
	unsigned speed;          /* -x (1..REPLAY_SPEED_MAX) */
	struct replay rp;        /* the replay thread only, after main opens it */
	struct agg_window win;   /* the open window, filled by T1 */
	struct closed_win done[DONE_MAX];
	unsigned done_n;         /* entries used in done[] */
	struct pm_event press[PRESS_MAX];
	unsigned press_n;        /* entries used in press[] */
	uint64_t behind;         /* queue entries dropped because T2 fell behind */
	enum agg_soil soil_state;  /* T2 only: last soil fault logged (OK = none) */
	uint64_t full_dropped;   /* T2 only: ring_push failures in the current full spell */
	int64_t full_logged_s;   /* T2 only: when RING_FULL was last logged */
	int i2c;                 /* bus fd; -1 while the bus is stuck */
	int tfd;                 /* 1 Hz timerfd */
	int btn;                 /* GPIO27 line fd; -1 if the button is unavailable */
	const char *pico_path;   /* -U: sensors come from the Pico on this tty, not I2C */
	int pico;                /* T1 only: the tty fd; -1 while lost */
	struct pico_rx prx;      /* T1 only: line assembler + newest reading */
	uint64_t pico_used;      /* T1 only: prx.good when tick() last took a line */
	uint64_t pico_seen;      /* T1 only: prx.good at the last seq check */
	uint64_t pico_last_ns;   /* T1 only: CLOCK_MONOTONIC of the newest good line (or the open) */
	uint64_t pico_bad;       /* T1 only: prx.bad when PICO_BAD_LINES was last logged */
	uint64_t pico_bad_tick;  /* T1 only: tick of that log line */
	uint32_t pico_seq;       /* T1 only: seq of the newest line */
	int pico_have_seq;       /* T1 only: pico_seq is set (not right after an open) */
	int pico_lost;           /* T1 only: PICO_LOST logged, PICO_RECOVERED not yet */
	struct bme280_calib cal; /* trim constants read from the BME280's own ROM */
	int bme_ok;              /* probed and configured; may trigger */
	int bme_pending;         /* triggered last tick; fetch this tick */
	int bme_fault;           /* SENSOR_FAULT logged, SENSOR_RECOVERED not yet */
	unsigned adc_fails;      /* consecutive failed soil reads */
	uint64_t ticks;          /* T1 ticks since start; drives the BME every-5th and window-of-10 */
	struct button_filter bf; /* debounce + daily-rate state (button.c) */
	unsigned bounces;        /* bounce edges since the last tick, logged as one line */
	atomic_int stop;         /* 1: every thread should finish its loop and return */
	atomic_int fatal;        /* 1: we are stopping because of an error -> exit 2 */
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

/* Same logger as the supervisor's, plus the [SYNTH]/[REPLAY] tag. Room for
 * the tag is reserved BEFORE formatting, so even a cut line keeps its label
 * (CLAUDE.md: fake data is labeled everywhere it appears). */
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

/* Called from a worker thread that hit an unrecoverable error. Worker threads
 * cannot exit the process cleanly themselves, so: mark fatal (exit code 2),
 * then send ourselves SIGTERM, which wakes main's sigwait() into the normal
 * shutdown path that joins every thread and closes every fd. */
static void die_async(struct sampler *s)
{
	atomic_store(&s->fatal, 1);
	kill(getpid(), SIGTERM);  /* main thread is in sigwait() */
}

/* Close and set to -1 in one step, so a second close_fd on the same field
 * (e.g. on the shutdown path) is harmless instead of closing a reused fd. */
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
	/* Any failure: forget the chip is configured, drop any pending forced
	 * measurement, and log only the FIRST failure of a run of them, so a
	 * disconnected sensor gives one line, not one every 5 s. */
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

/* Check the BME280 answers with chip ID 0x60 and read its trim constants.
 * Returns 0 or a negative errno; a failure is logged through bme_status(). */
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

	/* Two-step "forced mode": tick N writes "measure now" (trigger), tick N+1
	 * reads the result (fetch). A measurement takes ~10 ms; splitting it over
	 * two ticks means T1 never sits waiting for the chip. */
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
		/* adc_fails++ % 60 == 0 logs on failure 1, 61, 121, ...: a dead ADC
		 * shows up once a minute instead of once a second. */
		if (s->adc_fails++ % ADC_LOG_EVERY == 0)
			logmsg("ADC_TIMEOUT count=%u err=%s", s->adc_fails, strerror(-rc));
	} else if (s->adc_fails) {
		logmsg("ADC_RECOVERED after=%u", s->adc_fails);
		s->adc_fails = 0;
	}
	return rc;
}

/* Both chips stopped answering at once, so the problem is the bus itself
 * (loose wire, a chip holding SDA low), not one sensor. Close it; tick()
 * tries bus_recover() every BUS_RETRY_S ticks while s->i2c is -1. */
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
 * Caller holds s->lock.
 * Generic over the two queues (done[] of closed_win, press[] of pm_event):
 * q is the array, sz one element's size, so the same code moves bytes for
 * either type. Dropping the OLDEST keeps the newest data, which is what the
 * forecast cares about. With T2 healthy these queues hold 0 or 1 entries. */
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

static uint64_t ts_ns(const struct timespec *t)
{
	return (uint64_t)t->tv_sec * 1000000000u + (uint64_t)t->tv_nsec;
}

/* -U: the Pico's tty failed (unplugged: EIO, or hung up: EPIPE). Close it; tick()
 * reopens every BUS_RETRY_S. Logged once per outage. */
static void pico_down(struct sampler *s, int rc)
{
	close_fd(&s->pico, "pico tty");
	if (s->pico_lost)
		return;
	s->pico_lost = 1;
	if (rc == -EPIPE)
		logmsg("PICO_LOST reason=eof");
	else
		logmsg("PICO_LOST reason=err err=%s", strerror(-rc));
}

/* -U: (re)open the tty. A missing Pico is not fatal: logged once, retried by tick(). */
static void pico_reopen(struct sampler *s)
{
	struct timespec now;
	int fd = pico_open(s->pico_path);

	if (fd < 0) {
		if (!s->pico_lost) {
			s->pico_lost = 1;
			logmsg("PICO_LOST reason=open err=%s", strerror(-fd));
		}
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &now);
	s->pico = fd;
	pico_rx_reset(&s->prx);
	s->pico_used = s->pico_seen = s->pico_bad = 0;
	s->pico_have_seq = 0;
	s->pico_last_ns = ts_ns(&now);  /* the silence clock starts at the open */
	logmsg("PICO_OPEN %s", s->pico_path);
}

/* -U, in T1 when the tty is readable: take in every complete line, then check the
 * seq numbers. lost = how far seq ran ahead of the lines we actually got. */
static void on_pico(struct sampler *s, short revents)
{
	struct timespec now;
	uint64_t got;
	uint32_t seq;
	int rc = pico_drain(s->pico, &s->prx);

	if (rc < 0) {
		pico_down(s, rc);
		return;
	}
	if (rc == 0 && (revents & (POLLHUP | POLLERR)) && !(revents & POLLIN)) {
		pico_down(s, -EPIPE);  /* hung up with nothing to read: don't spin on it */
		return;
	}
	if (s->prx.bad != s->pico_bad &&
	    (s->pico_bad == 0 || s->ticks - s->pico_bad_tick >= PICO_BAD_LOG_TICKS)) {
		logmsg("PICO_BAD_LINES total=%" PRIu64, s->prx.bad);
		s->pico_bad = s->prx.bad;
		s->pico_bad_tick = s->ticks;
	}
	if (rc == 0)
		return;
	clock_gettime(CLOCK_MONOTONIC, &now);
	s->pico_last_ns = ts_ns(&now);
	got = s->prx.good - s->pico_seen;
	seq = s->prx.last.seq;
	if (s->pico_have_seq) {
		uint64_t expect = (uint64_t)s->pico_seq + got;

		if (seq <= s->pico_seq)
			logmsg("PICO_RESTART seq=%" PRIu32 " was=%" PRIu32, seq, s->pico_seq);
		else if (seq > expect)
			logmsg("PICO_GAP lost=%" PRIu64, seq - expect);
	}
	s->pico_seen = s->prx.good;
	s->pico_seq = seq;
	s->pico_have_seq = 1;
}

/* -U part of tick(): the newest line, if it is new and fresh. Leaves *soil_rc at
 * its "missing" value otherwise. */
static void pico_tick(struct sampler *s, const struct timespec *now, int16_t *raw,
		      int *soil_rc, struct bme280_reading *rd, int *have_bme)
{
	uint64_t age;

	if (s->pico < 0) {
		if (s->ticks % BUS_RETRY_S == 0)
			pico_reopen(s);
		return;
	}
	age = ts_ns(now) - s->pico_last_ns;
	if (age >= (uint64_t)PICO_STALE_S * 1000000000u) {
		if (!s->pico_lost) {
			s->pico_lost = 1;
			logmsg("PICO_LOST reason=silent");
		}
		return;
	}
	if (s->prx.good == s->pico_used)
		return;  /* no new line since the last tick: one fewer read this window */
	s->pico_used = s->prx.good;
	if (s->pico_lost) {
		s->pico_lost = 0;
		logmsg("PICO_RECOVERED");
	}
	*raw = s->prx.last.soil;
	*soil_rc = 0;
	if (s->prx.last.have_bme) {
		rd->temp = s->prx.last.temp;
		rd->rh = s->prx.last.rh;
		*have_bme = 1;
		bme_status(s, 0, 0);  /* logs SENSOR_RECOVERED bme280 after a fault */
	} else if (!s->bme_fault) {
		s->bme_fault = 1;
		logmsg("SENSOR_FAULT bme280 reason=pico_missing");
	}
}

/* One 1 Hz tick of T1:
 *   1. timestamp first, so the time recorded is when the read began
 *   2. get readings: from synth (-S) or from the real chips
 *   3. under the lock: add them to the open 10 s window; every 10th tick,
 *      close the window, queue it for T2, start a fresh one, wake T2
 *   4. bump progress, which is what T3 watches to decide T1 is alive
 * The lock is held only for step 3, a few additions, so T2 can never make
 * T1 late by more than that. */
static void tick(struct sampler *s)
{
	struct timespec now;
	struct bme280_reading rd = { 0, 0 };
	int16_t raw = 0;
	int soil_rc = -EIO, bme_rc = 0, have_bme = 0;  /* soil starts "missing": only a good read sets 0 */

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
	} else if (s->pico_path) {
		pico_tick(s, &now, &raw, &soil_rc, &rd, &have_bme);
	} else {
		/* Bus stuck: try to reopen every 10 s, not every tick, so a dead bus
		 * does not spend each tick on a reopen + probe. */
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
		if (soil_rc == 0 && s->pico_path)  /* Pico ADC: 12 bits over 3.3 V */
			printf(" soil_raw=%d soil_v=%.3f seq=%" PRIu32, raw, raw * 3.3 / PICO_SOIL_MAX,
			       s->prx.last.seq);
		else if (soil_rc == 0)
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

/* timerfd delivers a count of expirations since the last read. Normally 1;
 * more means T1 was late (e.g. a slow I2C read) and missed ticks, which we
 * log, since eval #1 measures exactly that. */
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

/* Read every pending edge from the GPIO line (each has a kernel timestamp
 * taken at the interrupt, so it is accurate even if we read it late) and run
 * it through the debounce/rate filter in button.c. Bounces are only counted
 * here and logged once per tick, so a noisy switch gives 1 line, not 30. */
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
	struct pollfd pfd[3];

	while (!atomic_load(&s->stop)) {
		nfds_t n = 1, bi = 0, pi = 0;  /* 0 = not polled (slot 0 is the timer) */

		pfd[0] = (struct pollfd){ .fd = s->tfd, .events = POLLIN };
		if (s->btn >= 0) {
			bi = n;
			pfd[n++] = (struct pollfd){ .fd = s->btn, .events = POLLIN };
		}
		if (s->pico >= 0) {  /* -U only; tick() may close or reopen it */
			pi = n;
			pfd[n++] = (struct pollfd){ .fd = s->pico, .events = POLLIN };
		}
		/* The 1000 ms timeout is just a safety net so we re-check stop at
		 * least once a second; normally the timerfd wakes us first. */
		if (poll(pfd, n, 1000) < 0) {
			logmsg("poll: %s", strerror(errno));
			die_async(s);
			break;
		}
		/* Button before timer: a press that lands in the same wakeup as a tick
		 * gets queued before the tick, so its timestamp order is kept. */
		if (bi && pfd[bi].revents)
			on_button(s);
		if (pi && pfd[pi].revents)
			on_pico(s, pfd[pi].revents);
		if ((pfd[0].revents & POLLIN) && on_timer(s) < 0) {
			die_async(s);
			break;
		}
	}
	return NULL;
}

/* Sleeps up to secs, waking early if stop is set. Sleeps in 100 ms slices
 * instead of one sleep(secs), so shutdown never waits more than 0.1 s for
 * this thread to notice stop. */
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
			/* T1 stuck: stay silent on purpose. After 5 s of silence the
			 * supervisor SIGKILLs and restarts us, which is the fix for a hang. */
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
	/* full_dropped counts drops in the current "full spell". The first drop
	 * logs at once; after that at most once a minute; when a push succeeds
	 * again we log the total and reset. One line per minute, not per record. */
	now = mono_now_s();
	if (s->full_dropped++ == 0 || now - s->full_logged_s >= RING_LOG_EVERY_S) {
		logmsg("RING_FULL dropped=%" PRIu64, s->full_dropped);
		s->full_logged_s = now;
	}
}

/* Soil fault lines on change only; a missing window leaves the state alone.
 * MISSING (no soil reads at all this window) is ignored on purpose: it says
 * nothing new about whether the probe is in range, and the bus fault that
 * caused it was already logged by T1. */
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
 * head/tail the way ring_push does; ring.h itself is unchanged.
 * Same maths as ring_push's full test: capacity minus unread count. The
 * answer can only get BIGGER before we act on it (only the store frees
 * slots, and we are the only producer), so "room >= 2" stays true. */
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
 * Pacing example at -x 10: a row recorded 600 s after the first row is due
 * 60 s after the replay started. We nap until then, then also wait for ring
 * room, and only then push. A watered row needs 2 slots (event + agg), so
 * both go in together and the order is never split.
 * TODO(Larry): mono_s = start + recording offset, so at -x 100 records run ahead
 * of CLOCK_MONOTONIC. Does the analyzer want that, or the real push time? */
static void *replayer(void *arg)
{
	struct sampler *s = arg;
	struct replay_row row;
	struct plog_rec rec;
	const char *why = "";
	uint64_t t0 = mono_ns(), now, due, wall_ms;
	/* Replayed records are stamped from NOW (base_s), not the CSV's own
	 * times, so they line up with this boot's CLOCK_MONOTONIC. */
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
		rec.agg.n = row.have_soil ? WINDOW_TICKS : 0;  /* pretend 10 reads, as a live window would have */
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
 * On stop it drains first, so a press just before SIGTERM still reaches the ring.
 *
 * Pattern: hold the lock only to COPY the queues out and empty them, then
 * unlock and do the slow work (math, logging, ring pushes) on the copies.
 * T1 can queue the next window while we work. cal is copied too, so a
 * SIGHUP reload mid-window cannot change the calibration halfway through. */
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
			/* timedwait releases the lock while asleep and re-takes it before
			 * returning; that is why the loop body starts with the lock held. */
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
			/* agg_close (agg.c) turns the window into a pm_agg: raw ADC -> moisture %
			 * via cal, mean temp/rh, spread, validity flags; returns the soil verdict. */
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
	/* Look for the active plant on the soil input (AIN0). It must have been
	 * calibrated (raw_dry/raw_wet measured with plantctl); otherwise we have
	 * no way to turn a raw ADC count into a moisture %. */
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
	/* Swap under the lock: T2 copies soil_cal under the same lock, so it
	 * sees either the whole old profile or the whole new one, never half. */
	pthread_mutex_lock(&s->lock);
	s->soil_cal = p;
	s->calibrated = 1;
	pthread_mutex_unlock(&s->lock);
	log_cal("CALIBRATION reloaded", &p);
	if (!s->ring)
		logmsg("ring still disabled (bring-up run); restart to enable it");
}

/* main: parse flags, set everything up in a fixed order (cheapest and most
 * likely to fail first), start the threads, then become the signal handler.
 * Every resource starts at -1/NULL/0 in the initializer below, so the single
 * "out:" cleanup can close whatever got opened, however far setup got. */
int main(int argc, char **argv)
{
	struct sampler s = { .i2c_dev = I2C_DEFAULT_DEV, .gpiochip = DEFAULT_GPIOCHIP,
			     .db_path = DEFAULT_DB, .ring_name = RING_SHM_NAME,
			     .lock = PTHREAD_MUTEX_INITIALIZER, .synth_cycle = SYNTH_CYCLE_DEFAULT,
			     .i2c = -1, .tfd = -1, .btn = -1, .pico = -1 };
	struct itimerspec its = { .it_interval = { 1, 0 } };
	enum ring_open_how how;
	pthread_condattr_t ca;
	sigset_t set;
	pthread_t t1, t2, t3;
	unsigned long ul;
	char *end;
	int opt, sig, rc, ret = 1, cond_ok = 0, t2_started = 0, t3_started = 0, hb;

	/* --- 1. Flags. Bad input -> exit 1 before touching anything. --- */
	while ((opt = getopt(argc, argv, "I:G:c:r:SP:vR:x:U:")) != -1) {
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
			/* strtoul accepts "-5" by wrapping it to a huge number, hence the
			 * explicit *optarg == '-' check (same for -x below). */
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
		case 'U':
			s.pico_path = optarg;
			break;
		case 'v':
			s.verbose = 1;
			break;
		default:
			fprintf(stderr, "usage: %s [-I i2c_dev | -U tty] [-G gpiochip] [-c plants.db] [-r ring]"
				" [-S [-P secs]] [-R replay.csv [-x speed]] [-v]\n", argv[0]);
			return 1;
		}
	}
	if (s.replay_path && s.synth) {
		fprintf(stderr, "-R and -S can't be used together\n");
		return 1;
	}
	if (s.pico_path && (s.synth || s.replay_path)) {
		fprintf(stderr, "-U can't be used with -S or -R\n");
		return 1;
	}
	if (s.speed && !s.replay_path) {
		fprintf(stderr, "-x needs -R\n");
		return 1;
	}
	if (!s.speed)
		s.speed = 1;

	/* --- 2. Signals and heartbeat. --- */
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

	/* --- 3. Data source: replay file, or calibration (+ ring). --- */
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

	/* --- 4. Hardware (real runs only): I2C bus, BME280, button. --- */
	if (s.synth) {  /* no I2C, no GPIO: T1 reads from syn */
		synth_init(&s.syn, SYNTH_SEED, s.synth_cycle, s.soil_cal.raw_dry, s.soil_cal.raw_wet);
		logmsg("SYNTH: readings are generated, not measured (cycle=%us)", s.synth_cycle);
	} else if (!s.replay_path) {  /* a replay touches no hardware */
		if (s.pico_path) {
			pico_reopen(&s);  /* a missing Pico is logged and retried, not fatal */
		} else {
			if ((rc = i2c_open(s.i2c_dev)) < 0) {
				logmsg("open %s: %s", s.i2c_dev, strerror(-rc));
				goto out;
			}
			s.i2c = rc;
			bme_probe(&s);  /* a missing BME280 is logged and re-probed, not fatal */
		}
		if ((rc = button_open(s.gpiochip, BUTTON_GPIO_LINE)) < 0)
			logmsg("BUTTON_UNAVAILABLE chip=%s err=%s", s.gpiochip, strerror(-rc));
		else
			s.btn = rc;
	}

	/* --- 5. 1 Hz timerfd. it_interval {1,0} = repeat every 1 s; the first
	 *        expiry is "now + 1 s", absolute (TFD_TIMER_ABSTIME). --- */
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

	/* --- 6. Threads: T1 (reader or replayer), T2, T3. --- */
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
	logmsg("started i2c=%s gpiochip=%s button=%s%s%s",
	       s.synth ? "synth" : s.replay_path ? "replay" : s.pico_path ? "none" : s.i2c_dev,
	       s.synth || s.replay_path ? "none" : s.gpiochip, s.btn >= 0 ? "ok" : "unavailable",
	       s.pico_path ? " pico=" : "", s.pico_path ? s.pico_path : "");
	/* --- 7. Main thread waits for signals. SIGHUP = reload calibration
	 *        and keep going; anything else = shut down. sigwait() lets us
	 *        handle signals as ordinary code, not in an async handler. --- */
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
	/* --- 8. Shutdown. The broadcast below wakes T2 if it is asleep in
	 *        timedwait, so it sees stop, drains its queues and returns. --- */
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
	ret = atomic_load(&s.fatal) ? 2 : 0;  /* 2 = a thread died of an error (die_async) */
out:
	if (s.ring && (rc = ring_prod_close(s.ring)) < 0)
		logmsg("munmap ring: %s", strerror(-rc));
	if (s.i2c >= 0 && (rc = i2c_close(s.i2c)) < 0)
		logmsg("close %s: %s", s.i2c_dev, strerror(-rc));
	close_fd(&s.btn, "gpio line");
	close_fd(&s.pico, "pico tty");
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
