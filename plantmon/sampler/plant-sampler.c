/* plant-sampler.c: T1 reader, T2 10 s aggregator, T3 heartbeat
 *
 * T1 is implemented (M3 step 5); T2, T3, -c and -S are still PLAN.
 * Owner: Quinn (capture). Producer side of the shm ring.
 *
 * usage: plant-sampler [-I i2c_dev] [-G gpiochip] [-v]   (planned: [-c plants.db] [-S])
 *   -I  I2C bus (default /dev/i2c-1)
 *   -G  GPIO chip holding GPIO27 (Pi 5: gpiochip0 or gpiochip4 depending on the
 *       kernel; confirm with gpioinfo on the board)
 *   -c  plants.db for the soil calibration (raw_dry/raw_wet), opened read-only
 *   -S  synthesize readings instead of touching I2C/GPIO (every record PS_F_SYNTH),
 *       so the pipeline runs off-Pi and in tests
 *   -v  print each 1 Hz reading (bring-up only)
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
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "ads1115.h"
#include "bme280.h"
#include "button.h"
#include "i2c.h"

#define DEFAULT_GPIOCHIP  "/dev/gpiochip0"  /* Pi 5: 0 or 4 depending on the kernel; confirm with gpioinfo */
#define BME_EVERY         5u    /* ticks between BME280 triggers (~0.2 Hz) */
#define BUS_RETRY_S       10u   /* reopen interval while the bus is stuck */
#define ADC_LOG_EVERY     60u   /* repeat ADC_TIMEOUT at most once a minute */

struct sampler {
	const char *i2c_dev, *gpiochip;
	int verbose;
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
	atomic_uint_fast64_t progress;  /* tick count, for T3's heartbeat (planned) */
};

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	fputs("plant-sampler: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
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
	if (s->i2c < 0 && s->ticks % BUS_RETRY_S == 0)
		bus_recover(s);
	if (s->i2c >= 0) {
		soil_rc = soil_read(s, &raw);
		bme_rc = bme_tick(s, &rd, &have_bme);
		/* Both chips failing on the bus in one tick: treat the bus as stuck. */
		if (bus_err(soil_rc) && bus_err(bme_rc))
			bus_down(s);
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
		putchar('\n');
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
		case BUTTON_PRESS:  /* T2 step: hand to T2 as a pm_event instead */
			logmsg("BUTTON_PRESS ts_ns=%" PRIu64, e[i].ts_ns);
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

int main(int argc, char **argv)
{
	struct sampler s = { .i2c_dev = I2C_DEFAULT_DEV, .gpiochip = DEFAULT_GPIOCHIP,
			     .i2c = -1, .tfd = -1, .btn = -1 };
	struct itimerspec its = { .it_interval = { 1, 0 } };
	sigset_t set;
	pthread_t t1;
	int opt, sig, rc, ret = 1;

	while ((opt = getopt(argc, argv, "I:G:v")) != -1) {
		switch (opt) {
		case 'I':
			s.i2c_dev = optarg;
			break;
		case 'G':
			s.gpiochip = optarg;
			break;
		case 'v':
			s.verbose = 1;
			break;
		default:
			fprintf(stderr, "usage: %s [-I i2c_dev] [-G gpiochip] [-v]\n", argv[0]);
			return 1;
		}
	}

	/* Block signals before creating threads so only sigwait() sees them. */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	if ((rc = pthread_sigmask(SIG_BLOCK, &set, NULL)) != 0) {
		logmsg("pthread_sigmask: %s", strerror(rc));
		return 1;
	}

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

	if ((rc = pthread_create(&t1, NULL, reader, &s)) != 0) {
		logmsg("pthread_create reader: %s", strerror(rc));
		goto out;
	}
	logmsg("started i2c=%s gpiochip=%s button=%s", s.i2c_dev, s.gpiochip,
	       s.btn >= 0 ? "ok" : "unavailable");
	if ((rc = sigwait(&set, &sig)) != 0)
		logmsg("sigwait: %s; shutting down", strerror(rc));
	atomic_store(&s.stop, 1);
	if ((rc = pthread_join(t1, NULL)) != 0)
		logmsg("pthread_join: %s", strerror(rc));
	ret = atomic_load(&s.fatal) ? 2 : 0;
out:
	if (s.i2c >= 0 && (rc = i2c_close(s.i2c)) < 0)
		logmsg("close %s: %s", s.i2c_dev, strerror(-rc));
	close_fd(&s.btn, "gpio line");
	close_fd(&s.tfd, "timerfd");
	logmsg("exit %d", ret);
	return ret;
}
