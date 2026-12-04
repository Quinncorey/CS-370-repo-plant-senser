/* test_sampler.c: plant-sampler as a real process (no hardware): T1 faults, T2 records,
 * T3 heartbeat, startup
 *
 * usage: test_sampler <path-to-plant-sampler> [data-dir]
 * /dev/null opens like a bus but every I2C ioctl on it fails, so a run on it
 * walks the fault paths: BME280 nack at startup, no button, ADC_TIMEOUT,
 * I2C_BUS_STUCK on the first BME tick (5), I2C_RECOVERY failed on tick 10.
 * SIGHUP must reload the calibration, then SIGTERM must give exit 0 and EOF on
 * its stderr. Also checks the startup failures (no bus, bad flag, no or
 * uncalibrated plants.db) exit 1, and that -v runs without calibration. Then
 * checks T2's records reached the ring shaped for the store, and that a restart
 * reuses the ring with those unconsumed records still in it (eval #4). Last, as
 * a fake supervisor (a SEQPACKET pair via PLANTMON_HB_FD, like test_store_hb):
 * beats arrive in order from the sampler's pid, supervisor gone and SIGTERM both
 * give exit 0 with the sampler's end really closed, and a bad fd exits 1.
 * -U (Pico over USB serial, added 2026-12-04): a pseudo-terminal plays the Pico.
 * Good PM1 lines must reach the ring as valid, unlabeled records on the 12-bit
 * calibration; a seq jump, a line without the BME280, a bad line, silence, a Pico
 * reboot and an unplug each give their one log line; a missing tty is not fatal.
 * Builds its own plants.db (schema + seed + one plant on channel 0) and uses a
 * private shm ring, both removed at the end.
 */
#define _XOPEN_SOURCE 700   /* POSIX 2008 + posix_openpt/grantpt/unlockpt/ptsname */

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plantdb.h"
#include "ring.h"

#define TIMEOUT_MS 8000  /* longest quiet gap per wait; generous for ASan/valgrind */

static const char *sampler_bin;
static char schema[1100], seed[1100];
static char db_ok[1100], db_uncal[1100], db_pico[1100], ring_name[64];
static char out[8192];   /* everything the child wrote to stderr */
static size_t out_len;

/* A plants.db like install.sh makes, plus plant "Testpot" on channel 0, calibrated
 * (raw_dry/raw_wet, e.g. 20000/10000 on the ADS1115 scale) or not (both 0). */
static int make_db(char *path, size_t len, int32_t raw_dry, int32_t raw_wet)
{
	const char *tmp = getenv("TMPDIR");
	sqlite3 *db;
	int fd, ok;

	snprintf(path, len, "%s/samplerdb.XXXXXX", tmp ? tmp : "/tmp");
	if ((fd = mkstemp(path)) < 0)
		return -1;
	close(fd);
	if (sqlite3_open(path, &db) != SQLITE_OK)
		return -1;
	ok = plantdb_exec_file(db, schema) == 0 && plantdb_exec_file(db, seed) == 0;
	sqlite3_close(db);
	if (!ok || !(db = plantdb_open(path, 0)))
		return -1;
	ok = plantdb_add_plant(db, "Testpot", "succulent", "lab", 0, NULL) == 0 &&
	     (raw_dry == raw_wet || plantdb_set_calibration(db, 0, raw_dry, raw_wet) == 0);
	plantdb_close(db);
	return ok ? 0 : -1;
}

static void rm_db(const char *path)
{
	char p[1200];

	unlink(path);
	snprintf(p, sizeof(p), "%s-wal", path);
	unlink(p);
	snprintf(p, sizeof(p), "%s-shm", path);
	unlink(p);
}

/* Starts plant-sampler with argv; its stderr goes to *errfd, stdout to /dev/null.
 * hb: the PLANTMON_HB_FD value to pass, or NULL to run it unsupervised. */
static pid_t spawn_env(char *const argv[], int *errfd, const char *hb)
{
	int p[2], nul;
	pid_t pid;

	if (pipe(p) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (pid == 0) {
		if (hb ? setenv(HB_ENV, hb, 1) != 0 : unsetenv(HB_ENV) != 0)
			_exit(127);
		nul = open("/dev/null", O_WRONLY);
		if (nul >= 0 && dup2(nul, STDOUT_FILENO) >= 0 && dup2(p[1], STDERR_FILENO) >= 0) {
			close(nul);
			close(p[0]);
			close(p[1]);
			execv(sampler_bin, argv);
		}
		perror("exec plant-sampler");
		_exit(127);
	}
	close(p[1]);
	out_len = 0;
	out[0] = '\0';
	*errfd = p[0];
	return pid;
}

static pid_t spawn(char *const argv[], int *errfd)
{
	return spawn_env(argv, errfd, NULL);
}

/* Reads stderr until needle shows up. Its position in out, or NULL on
 * TIMEOUT_MS of silence, EOF, or a full buffer. */
static const char *wait_for(int fd, const char *needle)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	const char *hit;
	ssize_t r;

	while (!(hit = strstr(out, needle))) {
		if (out_len >= sizeof(out) - 1 || poll(&p, 1, TIMEOUT_MS) != 1)
			return NULL;
		if ((r = read(fd, out + out_len, sizeof(out) - 1 - out_len)) <= 0)
			return NULL;
		out_len += (size_t)r;
		out[out_len] = '\0';
	}
	return hit;
}

/* Exit code of pid (128+sig if killed), or -1 if still running after TIMEOUT_MS. */
static int wait_exit(pid_t pid)
{
	struct timespec ts = { 0, 50 * 1000000L };
	int status;

	for (int i = 0; i < TIMEOUT_MS / 50; i++) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		if (r < 0)
			return -1;
		nanosleep(&ts, NULL);
	}
	kill(pid, SIGKILL);  /* hung: don't leave it running */
	waitpid(pid, &status, 0);
	return -1;
}

/* Drains stderr and checks EOF: nothing left holding the child's stderr. */
static void check_eof(int fd)
{
	char rest[256];

	while (read(fd, rest, sizeof(rest)) > 0)
		;
	CHECK(read(fd, rest, sizeof(rest)) == 0);
	close(fd);
}

static int test_fault_path(void)
{
	char *argv[] = { "plant-sampler", "-I", "/dev/null", "-G", "/nonexistent",
			 "-c", db_ok, "-r", ring_name, NULL };
	const char *started, *adc, *stuck, *recov;
	int fd;
	pid_t pid;

	shm_unlink(ring_name);  /* test_startup_fail's no-bus run already created it */
	REQUIRE((pid = spawn(argv, &fd)) > 0);
	CHECK(wait_for(fd, "CALIBRATION plant=Testpot species=succulent channel=0 raw_dry=20000 raw_wet=10000") != NULL);
	CHECK(wait_for(fd, "created") != NULL && strstr(out, ring_name) != NULL);
	CHECK(wait_for(fd, "SENSOR_FAULT bme280 reason=nack") != NULL);
	CHECK(wait_for(fd, "BUTTON_UNAVAILABLE chip=/nonexistent") != NULL);
	CHECK(wait_for(fd, "heartbeat disabled (no " HB_ENV ")") != NULL);
	CHECK((started = wait_for(fd, "started i2c=/dev/null")) != NULL);
	CHECK((adc = wait_for(fd, "ADC_TIMEOUT count=1")) != NULL);
	CHECK((stuck = wait_for(fd, "I2C_BUS_STUCK")) != NULL);
	CHECK((recov = wait_for(fd, "I2C_RECOVERY failed")) != NULL);
	CHECK(started && adc && stuck && recov && started < adc && adc < stuck && stuck < recov);
	CHECK(kill(pid, SIGHUP) == 0);
	CHECK(wait_for(fd, "CALIBRATION reloaded plant=Testpot") != NULL);
	CHECK(waitpid(pid, NULL, WNOHANG) == 0);  /* SIGHUP didn't stop it */
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	CHECK(wait_for(fd, "exit 0") != NULL);
	check_eof(fd);
	return 0;
}

/* Runs argv to completion; checks exit code `want` and that `needle` was logged. */
static int expect_exit(char *const argv[], int want, const char *needle)
{
	int fd;
	pid_t pid;

	REQUIRE((pid = spawn(argv, &fd)) > 0);
	CHECK(wait_exit(pid) == want);
	CHECK(wait_for(fd, needle) != NULL);
	close(fd);
	return 0;
}

static int test_startup_fail(void)
{
	char *no_bus[] = { "plant-sampler", "-I", "/nonexistent", "-c", db_ok, "-r", ring_name, NULL };
	char *bad_flag[] = { "plant-sampler", "-x", NULL };
	char *no_db[] = { "plant-sampler", "-I", "/dev/null", "-c", "/nonexistent/plants.db", NULL };
	char *uncal[] = { "plant-sampler", "-I", "/dev/null", "-c", db_uncal, NULL };
	char *synth_uncal[] = { "plant-sampler", "-S", "-v", "-c", db_uncal, NULL };
	char *bad_p[] = { "plant-sampler", "-S", "-P", "1", NULL };
	char *pico_synth[] = { "plant-sampler", "-U", "/dev/null", "-S", "-c", db_ok, NULL };

	expect_exit(no_bus, 1, "open /nonexistent");
	expect_exit(bad_flag, 1, "usage:");
	expect_exit(no_db, 1, "CALIBRATION_MISSING db=/nonexistent/plants.db");
	expect_exit(uncal, 1, "CALIBRATION_MISSING plant=Testpot channel=0 (not calibrated)");
	expect_exit(synth_uncal, 1, "no usable calibration");  /* -S needs the span, even with -v */
	expect_exit(bad_p, 1, "-P: want 2..604800 seconds");
	expect_exit(pico_synth, 1, "-U can't be used with -S or -R");
	return 0;
}

/* -v without calibration: bring-up runs, no ring, still exits cleanly. */
static int test_bringup_uncalibrated(void)
{
	char *argv[] = { "plant-sampler", "-I", "/dev/null", "-G", "/nonexistent",
			 "-c", db_uncal, "-v", NULL };
	int fd;
	pid_t pid = spawn(argv, &fd);

	REQUIRE(pid > 0);
	CHECK(wait_for(fd, "CALIBRATION_MISSING bring-up only, ring disabled") != NULL);
	CHECK(wait_for(fd, "started i2c=/dev/null") != NULL);
	CHECK(strstr(out, "RING ") == NULL);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	check_eof(fd);
	return 0;
}

/* Maps the sampler's ring the way the store does. NULL if missing or not ready. */
static struct pm_ring *attach_ring(void)
{
	struct pm_ring *r;
	int fd = shm_open(ring_name, O_RDWR, 0);

	if (fd < 0)
		return NULL;
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (r == MAP_FAILED)
		return NULL;
	if (r->magic != RING_MAGIC || r->capacity != RING_CAPACITY) {
		munmap(r, sizeof(*r));
		return NULL;
	}
	return r;
}

/* After the fault run: its 10 s aggregates are in the ring, shaped for the store
 * (crc/magic/seq/boot zero) and flagged invalid. Peeks without consuming them. */
static int check_records(uint32_t *count, uint32_t *first_mono)
{
	struct pm_ring *r = attach_ring();
	uint32_t head, tail;

	REQUIRE(r != NULL);
	head = atomic_load(&r->head);
	tail = atomic_load(&r->tail);
	CHECK(head - tail >= 1);
	for (uint32_t i = tail; i != head; i++) {
		const struct plog_rec *p = &r->slots[i & (r->capacity - 1)];

		CHECK(p->flags == 0 && p->crc == 0 && p->magic == 0 && p->seq == 0);
		CHECK(p->agg.n == 0 && p->agg.boot == 0 && p->agg.mono_s > 0);
		CHECK(p->agg.flags == (PS_F_SOIL_INVALID | PS_F_BME_INVALID));
	}
	CHECK(atomic_load(&r->overruns) == 0);
	*count = head - tail;
	*first_mono = r->slots[tail & (r->capacity - 1)].agg.mono_s;
	munmap(r, sizeof(*r));
	return 0;
}

/* Restart on the same ring: reused, and the records nobody consumed are still there (eval #4). */
static int test_restart_reuse(uint32_t count, uint32_t first_mono)
{
	char *argv[] = { "plant-sampler", "-I", "/dev/null", "-G", "/nonexistent",
			 "-c", db_ok, "-r", ring_name, NULL };
	struct plog_rec recs[RING_CAPACITY];
	struct pm_ring *r;
	size_t n;
	int fd;
	pid_t pid;

	REQUIRE((pid = spawn(argv, &fd)) > 0);
	CHECK(wait_for(fd, "reused") != NULL && strstr(out, ring_name) != NULL);
	CHECK(wait_for(fd, "started i2c=/dev/null") != NULL);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	check_eof(fd);
	REQUIRE((r = attach_ring()) != NULL);
	n = ring_pop_batch(r, recs, RING_CAPACITY);
	CHECK(n >= count && n > 0 && recs[0].agg.mono_s == first_mono);
	munmap(r, sizeof(*r));
	return 0;
}

/* A fake supervisor's socketpair: sv[0] stays here (close-on-exec, so the sampler
 * never inherits it), sv[1] is handed to the sampler. *env gets "<sv[1]>". */
static int hb_pair(int sv[2], char *env, size_t len)
{
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
		return -1;
	if (fcntl(sv[1], F_SETFD, 0) != 0) {  /* the sampler's end must survive exec */
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	snprintf(env, len, "%d", sv[1]);
	return 0;
}

/* Waits up to TIMEOUT_MS for one beat. 1: got one, 0: timeout or error. */
static int wait_beat(int fd, struct hb_msg *m)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };

	if (poll(&p, 1, TIMEOUT_MS) != 1)
		return 0;
	return recv(fd, m, sizeof(*m), 0) == (ssize_t)sizeof(*m);
}

/* Starts a supervised sampler and checks 3 beats arrive in order, from its own pid. */
static pid_t start_supervised(int sv[2], int *errfd)
{
	char *argv[] = { "plant-sampler", "-I", "/dev/null", "-G", "/nonexistent",
			 "-c", db_ok, "-r", ring_name, NULL };
	struct hb_msg m;
	char env[16];
	pid_t pid;

	if (hb_pair(sv, env, sizeof(env)) != 0)
		return -1;
	pid = spawn_env(argv, errfd, env);
	close(sv[1]);  /* only the sampler holds its end now */
	if (pid < 0) {
		close(sv[0]);
		return -1;
	}
	CHECK(wait_for(*errfd, "heartbeat enabled") != NULL);
	for (uint64_t want = 0; want < 3; want++) {
		CHECK(wait_beat(sv[0], &m) == 1);
		CHECK(m.magic == HB_MAGIC && m.pid == (uint32_t)pid && m.seq == want);
	}
	return pid;
}

/* Supervisor dies: the sampler notices (EPIPE) and exits 0, not 2, with no orphan left. */
static int test_hb_supervisor_gone(void)
{
	int sv[2], fd;
	pid_t pid;

	REQUIRE((pid = start_supervised(sv, &fd)) > 0);
	CHECK(close(sv[0]) == 0);
	CHECK(wait_for(fd, "supervisor gone; shutting down") != NULL);
	CHECK(wait_exit(pid) == 0);
	check_eof(fd);
	return 0;
}

/* SIGTERM: exit 0, and the sampler's end of the pair is really closed (EOF here). */
static int test_hb_sigterm(void)
{
	struct hb_msg m;
	int sv[2], fd;
	pid_t pid;

	REQUIRE((pid = start_supervised(sv, &fd)) > 0);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	check_eof(fd);
	while (recv(sv[0], &m, sizeof(m), MSG_DONTWAIT) > 0)
		;  /* beats sent before shutdown */
	CHECK(recv(sv[0], &m, sizeof(m), MSG_DONTWAIT) == 0);
	CHECK(close(sv[0]) == 0);
	return 0;
}

/* A broken PLANTMON_HB_FD is a startup failure. */
static int test_hb_bad_fd(void)
{
	char *argv[] = { "plant-sampler", "-I", "/dev/null", "-c", db_ok, "-r", ring_name, NULL };
	int fd;
	pid_t pid;

	REQUIRE((pid = spawn_env(argv, &fd, "999")) > 0);
	CHECK(wait_exit(pid) == 1);
	CHECK(wait_for(fd, "heartbeat fd from " HB_ENV) != NULL);
	close(fd);
	return 0;
}

/* -S: no hardware, valid labeled windows, a synthetic watering -> labeled button event,
 * every log line tagged [SYNTH]. -P 6: the first watering lands on tick 7, inside
 * wait_for's 8 s quiet limit (a healthy synth run logs nothing else); then wait past
 * tick 10 so one window has closed, and stop before the second watering (-P 6
 * waters every 6 ticks: 7, 13, ...). */
static int test_synth_run(void)
{
	char *argv[] = { "plant-sampler", "-S", "-P", "6", "-c", db_ok, "-r", ring_name, NULL };
	struct timespec past_window = { 4, 500 * 1000000L };
	struct plog_rec recs[RING_CAPACITY];
	int fd, aggs = 0, events = 0;
	struct pm_ring *r;
	size_t n;
	pid_t pid;

	shm_unlink(ring_name);  /* start from an empty ring */
	REQUIRE((pid = spawn(argv, &fd)) > 0);
	CHECK(wait_for(fd, "SYNTH: readings are generated, not measured (cycle=6s) [SYNTH]") != NULL);
	CHECK(wait_for(fd, "started i2c=synth gpiochip=none") != NULL);
	CHECK(wait_for(fd, "(synth watering) [SYNTH]") != NULL);
	nanosleep(&past_window, NULL);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	CHECK(wait_for(fd, "exit 0 [SYNTH]") != NULL);
	CHECK(strstr(out, "I2C") == NULL && strstr(out, "BUTTON_UNAVAILABLE") == NULL);  /* no hardware touched */
	check_eof(fd);

	REQUIRE((r = attach_ring()) != NULL);
	n = ring_pop_batch(r, recs, RING_CAPACITY);
	for (size_t i = 0; i < n; i++) {
		if (recs[i].flags == PLOG_F_EVENT) {
			events++;
			CHECK(recs[i].ev.kind == PM_EV_BUTTON && recs[i].ev.flags == PS_F_SYNTH);
			CHECK(recs[i].ev.ts_ns > 0);
		} else {
			aggs++;
			CHECK(recs[i].flags == 0 && recs[i].agg.flags == PS_F_SYNTH);  /* valid, labeled */
			CHECK(recs[i].agg.n == 10 && recs[i].agg.soil >= 1900 && recs[i].agg.soil <= 8600);
			CHECK(recs[i].agg.temp >= 1900 && recs[i].agg.temp <= 2500);
		}
	}
	CHECK(aggs >= 1 && events == 1);
	munmap(r, sizeof(*r));
	return 0;
}

/* ---- -U: a pseudo-terminal stands in for the Pico on /dev/ttyACM0 ---- */

#define PICO_DRY 3300   /* 12-bit Pico ADC: higher = drier (capacitive probe) */
#define PICO_WET 1300

/* How many times needle appears in out. */
static int count_of(const char *needle)
{
	int c = 0;

	for (const char *p = out; (p = strstr(p, needle)) != NULL; p++)
		c++;
	return c;
}

/* Writes one line as the Pico would (SDK "\r\n"), then waits gap_ms. */
static int pico_say(int master, const char *line, int gap_ms)
{
	char buf[128];
	struct timespec ts = { gap_ms / 1000, (gap_ms % 1000) * 1000000L };
	int n = snprintf(buf, sizeof(buf), "%s\r\n", line);

	if (n < 0 || (size_t)n >= sizeof(buf) || write(master, buf, (size_t)n) != n)
		return -1;
	nanosleep(&ts, NULL);
	return 0;
}

/* seq first..last at 4 lines/s, so every 1 s tick sees a new line. A tick takes
 * only the newest line (seq + 4 per tick), so soil is 2995 + seq % 7, which still
 * changes from tick to tick; a window of equal reads would be a flat probe.
 * bme 0 sends "t=- rh=-". */
static int pico_lines(int master, uint32_t first, uint32_t last, int bme)
{
	char line[96];

	for (uint32_t q = first; q <= last; q++) {
		snprintf(line, sizeof(line), "PM1 seq=%u soil=%d %s", (unsigned)q, 2995 + (int)(q % 7),
			 bme ? "t=2241 rh=4105" : "t=- rh=-");
		REQUIRE(pico_say(master, line, 250) == 0);
	}
	return 0;
}

/* No Pico at start: logged, the sampler keeps running (and keeps retrying). */
static int test_pico_missing(void)
{
	char *argv[] = { "plant-sampler", "-U", "/nonexistent/ttyACM9", "-G", "/nonexistent",
			 "-c", db_pico, "-r", ring_name, NULL };
	int fd;
	pid_t pid;

	REQUIRE((pid = spawn(argv, &fd)) > 0);
	CHECK(wait_for(fd, "PICO_LOST reason=open err=No such file or directory") != NULL);
	CHECK(wait_for(fd, "started i2c=none gpiochip=/nonexistent button=unavailable"
		       " pico=/nonexistent/ttyACM9") != NULL);
	CHECK(waitpid(pid, NULL, WNOHANG) == 0);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	CHECK(strstr(out, "I2C") == NULL);  /* -U never touches the I2C bus */
	check_eof(fd);
	return 0;
}

static int test_pico_run(void)
{
	char slave[64], *argv[] = { "plant-sampler", "-U", slave, "-G", "/nonexistent",
				    "-c", db_pico, "-r", ring_name, NULL };
	struct plog_rec recs[RING_CAPACITY];
	struct pm_ring *r;
	const char *name;
	int master, fd, good = 0;
	size_t n;
	pid_t pid;

	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	REQUIRE(master >= 0);
	REQUIRE(grantpt(master) == 0 && unlockpt(master) == 0);
	REQUIRE((name = ptsname(master)) != NULL && strlen(name) < sizeof(slave));
	strcpy(slave, name);
	shm_unlink(ring_name);
	if ((pid = spawn(argv, &fd)) <= 0) {
		close(master);
		REQUIRE(pid > 0);
	}
	CHECK(wait_for(fd, "CALIBRATION plant=Testpot species=succulent channel=0 raw_dry=3300 raw_wet=1300") != NULL);
	CHECK(wait_for(fd, "PICO_OPEN /dev/pts/") != NULL);
	CHECK(wait_for(fd, "pico=/dev/pts/") != NULL);

	/* The startup banner is skipped, then 12 s of good lines: >= 1 full window. */
	CHECK(pico_say(master, "=== Pico 2 W sensor test ===", 0) == 0);
	CHECK(pico_say(master, "# FOUND chip at 0x76 ID=0x60 (BME280 OK)", 0) == 0);
	CHECK(pico_lines(master, 1, 48, 1) == 0);

	/* seq 49..53 never arrive. */
	CHECK(pico_lines(master, 54, 54, 1) == 0);
	CHECK(wait_for(fd, "PICO_GAP lost=5") != NULL);

	/* BME280 gone on the Pico, alone for 1.5 s so a tick takes it; then back. */
	CHECK(pico_say(master, "PM1 seq=55 soil=3000 t=- rh=-", 1500) == 0);
	CHECK(wait_for(fd, "SENSOR_FAULT bme280 reason=pico_missing") != NULL);
	CHECK(pico_lines(master, 56, 59, 1) == 0);
	CHECK(wait_for(fd, "SENSOR_RECOVERED bme280") != NULL);

	/* A broken PM1 line is counted, not used. */
	CHECK(pico_say(master, "PM1 seq=60 soil=40.5 t=1 rh=1", 0) == 0);
	CHECK(wait_for(fd, "PICO_BAD_LINES total=1") != NULL);

	/* Silence > PICO_STALE_S, then lines again. */
	CHECK(wait_for(fd, "PICO_LOST reason=silent") != NULL);
	CHECK(pico_lines(master, 61, 64, 1) == 0);
	CHECK(wait_for(fd, "PICO_RECOVERED") != NULL);

	/* The Pico reboots: seq starts over. */
	CHECK(pico_lines(master, 1, 2, 1) == 0);
	CHECK(wait_for(fd, "PICO_RESTART seq=1 was=64") != NULL);

	/* Unplugged: the tty hangs up. Logged once; the sampler keeps running. */
	close(master);
	CHECK(wait_for(fd, "PICO_LOST reason=e") != NULL);  /* err (EIO on Linux) or eof */
	CHECK(waitpid(pid, NULL, WNOHANG) == 0);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	CHECK(wait_for(fd, "exit 0") != NULL);
	CHECK(strstr(out, "[SYNTH]") == NULL && strstr(out, "[REPLAY]") == NULL);  /* measured data */
	/* Each event logged exactly once: no false gaps from the 4 lines/s stream, the
	 * unplug not repeated by the reopen tries. The second gap is the bad line 60: it
	 * never arrived as a reading, so seq 61 shows it missing. */
	CHECK(count_of("PICO_GAP") == 2 && strstr(out, "PICO_GAP lost=1") != NULL);
	CHECK(count_of("PICO_RESTART") == 1 && count_of("SENSOR_FAULT soil") == 0);
	CHECK(count_of("PICO_LOST") == 2 && count_of("PICO_RECOVERED") == 1);
	CHECK(count_of("PICO_BAD_LINES") == 1 && count_of("PICO_OPEN") == 1);
	check_eof(fd);

	/* The good windows reached the ring: valid, unlabeled, on the 12-bit calibration.
	 * soil 2995..3001 raw = (raw - 3300) / (1300 - 3300) = 14.95..15.25 % (0.01 %). */
	REQUIRE((r = attach_ring()) != NULL);
	n = ring_pop_batch(r, recs, RING_CAPACITY);
	for (size_t i = 0; i < n; i++) {
		if (recs[i].flags != 0 || (recs[i].agg.flags & PS_F_SOIL_INVALID))
			continue;
		CHECK(!(recs[i].agg.flags & (PS_F_SYNTH | PS_F_REPLAY)));
		CHECK(recs[i].agg.soil >= 1495 && recs[i].agg.soil <= 1525);
		if (!(recs[i].agg.flags & PS_F_BME_INVALID))
			CHECK(recs[i].agg.temp == 2241 && recs[i].agg.rh == 4105);
		good++;
	}
	CHECK(good >= 1);
	CHECK(atomic_load(&r->overruns) == 0);
	munmap(r, sizeof(*r));
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 2 ? argv[2] : "data";
	uint32_t count = 0, first_mono = 0;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <plant-sampler> [data-dir]\n", argv[0]);
		return 2;
	}
	sampler_bin = argv[1];
	snprintf(schema, sizeof(schema), "%.1000s/schema.sql", dir);
	snprintf(seed, sizeof(seed), "%.1000s/species_seed.sql", dir);
	snprintf(ring_name, sizeof(ring_name), "/plantmon-ring-t1-%ld", (long)getpid());
	if (make_db(db_ok, sizeof(db_ok), 20000, 10000) != 0 || make_db(db_uncal, sizeof(db_uncal), 0, 0) != 0 ||
	    make_db(db_pico, sizeof(db_pico), PICO_DRY, PICO_WET) != 0) {
		fprintf(stderr, "test_sampler: could not build test plants.db\n");
		return 1;
	}
	test_startup_fail();
	test_bringup_uncalibrated();
	test_fault_path();
	if (check_records(&count, &first_mono) == 0)
		test_restart_reuse(count, first_mono);
	test_hb_bad_fd();
	test_hb_supervisor_gone();
	test_hb_sigterm();
	test_synth_run();
	test_pico_missing();
	test_pico_run();
	rm_db(db_ok);
	rm_db(db_uncal);
	rm_db(db_pico);
	CHECK(shm_unlink(ring_name) == 0);  /* the sampler created it; the supervisor's job in production */
	CHECK_DONE("test_sampler");
}
