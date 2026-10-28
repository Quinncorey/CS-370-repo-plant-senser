/* test_sampler_t1.c: plant-sampler's T1 fault paths and startup as a real process (no hardware)
 *
 * usage: test_sampler_t1 <path-to-plant-sampler> [data-dir]
 * /dev/null opens like a bus but every I2C ioctl on it fails, so a run on it
 * walks the fault paths: BME280 nack at startup, no button, ADC_TIMEOUT,
 * I2C_BUS_STUCK on the first BME tick (5), I2C_RECOVERY failed on tick 10.
 * SIGHUP must reload the calibration, then SIGTERM must give exit 0 and EOF on
 * its stderr. Also checks the startup failures (no bus, bad flag, no or
 * uncalibrated plants.db) exit 1, and that -v runs without calibration. Then
 * checks T2's records reached the ring shaped for the store, and that a restart
 * reuses the ring with those unconsumed records still in it (eval #4).
 * Builds its own plants.db (schema + seed + one plant on channel 0) and uses a
 * private shm ring, both removed at the end.
 */
#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "plantdb.h"
#include "ring.h"

#define TIMEOUT_MS 8000  /* longest quiet gap per wait; generous for ASan/valgrind */

static const char *sampler_bin;
static char schema[1100], seed[1100];
static char db_ok[1100], db_uncal[1100], ring_name[64];
static char out[8192];   /* everything the child wrote to stderr */
static size_t out_len;

/* A plants.db like install.sh makes, plus plant "Testpot" on channel 0, calibrated
 * (dry 20000, wet 10000) or not. 0 on success. */
static int make_db(char *path, size_t len, int calibrated)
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
	     (!calibrated || plantdb_set_calibration(db, 0, 20000, 10000) == 0);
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

/* Starts plant-sampler with argv; its stderr goes to *errfd, stdout to /dev/null. */
static pid_t spawn(char *const argv[], int *errfd)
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

	expect_exit(no_bus, 1, "open /nonexistent");
	expect_exit(bad_flag, 1, "usage:");
	expect_exit(no_db, 1, "CALIBRATION_MISSING db=/nonexistent/plants.db");
	expect_exit(uncal, 1, "CALIBRATION_MISSING plant=Testpot channel=0 (not calibrated)");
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
	if (make_db(db_ok, sizeof(db_ok), 1) != 0 || make_db(db_uncal, sizeof(db_uncal), 0) != 0) {
		fprintf(stderr, "test_sampler_t1: could not build test plants.db\n");
		return 1;
	}
	test_startup_fail();
	test_bringup_uncalibrated();
	test_fault_path();
	if (check_records(&count, &first_mono) == 0)
		test_restart_reuse(count, first_mono);
	rm_db(db_ok);
	rm_db(db_uncal);
	CHECK(shm_unlink(ring_name) == 0);  /* the sampler created it; the supervisor's job in production */
	CHECK_DONE("test_sampler_t1");
}
