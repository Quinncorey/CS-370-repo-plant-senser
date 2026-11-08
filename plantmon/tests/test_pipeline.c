/* test_pipeline.c: sampler -S -> shm ring -> real plant-store -> plog on disk (SYNTH data)
 *
 * usage: test_pipeline <plant-store> <plant-sampler> <data-dir> <plant-supervisor>
 * The M3 checkpoint off-Pi: both real daemons, a private ring (-r) and queue (-q),
 * synthetic but labeled readings. Reads the log back and checks the sampler's
 * records arrived stamped by the store (magic, seq in order with no gap, boot)
 * and still labeled PS_F_SYNTH, with exactly one button event per synthetic
 * watering the sampler logged (none lost, none extra). The store, run without -S,
 * must still label its lines [SYNTH] from the records' flags.
 * Each daemon's stderr goes to <tmp>/<name>.log and is printed if a check fails.
 * Phase 2 runs the same pair under the real plant-supervisor (-W) and kill -9s the
 * sampler, then the store: both come back, the new log is one unbroken seq run
 * (no SEQ_GAP), and aggregates still land after both restarts.
 */
#define _XOPEN_SOURCE 700  /* nftw, mkdtemp; implies POSIX 2008 */

#include <fcntl.h>
#include <ftw.h>
#include <mqueue.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plantdb.h"
#include "plog.h"
#include "proto.h"

#define RUN_MS      13000  /* past the first window (tick 10) even with a slow (valgrind) start;
			    * -P 6 waters on ticks 7, 13, 19, ... */
#define SETTLE_MS   2500   /* the store polls the ring once a second */
#define TIMEOUT_MS  8000

static char base[1024], logdir[1100], db[1100], schema[1100], seed[1100];
static char mq_name[64], ring_name[64];
static char sup_logdir[1100], sup_ring[64];  /* phase 2: its own log and ring */
static mqd_t mq_rd;

/* plants.db with plant "Testpot" on channel 0, calibrated dry 20000 / wet 10000. */
static int make_db(void)
{
	sqlite3 *h;
	int ok;

	if (sqlite3_open(db, &h) != SQLITE_OK)
		return -1;
	ok = plantdb_exec_file(h, schema) == 0 && plantdb_exec_file(h, seed) == 0;
	sqlite3_close(h);
	if (!ok || !(h = plantdb_open(db, 0)))
		return -1;
	ok = plantdb_add_plant(h, "Testpot", "succulent", "lab", 0, NULL) == 0 &&
	     plantdb_set_calibration(h, 0, 20000, 10000) == 0;
	plantdb_close(h);
	return ok ? 0 : -1;
}

/* Starts argv unsupervised, its stderr in <base>/<name>.log. */
static pid_t start(const char *name, char *const argv[])
{
	char path[1200];
	pid_t pid;
	int fd;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if ((pid = fork()) != 0)
		return pid;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0 && dup2(fd, STDERR_FILENO) >= 0 && unsetenv(HB_ENV) == 0)
		execv(argv[0], argv);
	_exit(127);
}

/* Waits ms, draining the summary queue so the store never sees it full. */
static void drain_for(int ms)
{
	struct timespec ts = { 0, 100 * 1000000L };
	struct pm_mq_summary m;

	for (int i = 0; i < ms / 100; i++) {
		while (mq_receive(mq_rd, (char *)&m, sizeof(m), NULL) > 0)
			;
		nanosleep(&ts, NULL);
	}
}

/* Exit code of pid (128+sig if killed), or -1 if still running after TIMEOUT_MS. */
static int wait_exit(pid_t pid)
{
	int status;

	for (int i = 0; i < TIMEOUT_MS / 100; i++) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		if (r < 0)
			return -1;
		drain_for(100);
	}
	kill(pid, SIGKILL);  /* hung: don't leave it running */
	waitpid(pid, &status, 0);
	return -1;
}

/* How many lines of <base>/<name>.log contain needle. */
static int count_in_log(const char *name, const char *needle)
{
	char path[1200], line[512];
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, needle) != NULL;
	fclose(f);
	return n;
}

/* How many lines of <base>/<name>.log contain both a and b. */
static int count_both(const char *name, const char *a, const char *b)
{
	char path[1200], line[512];
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, a) && strstr(line, b);
	fclose(f);
	return n;
}

/* pid on the last "SPAWN <name> pid=" line of <base>/supervisor.log, or -1. */
static pid_t spawned_pid(const char *name)
{
	char path[1200], line[512], want[64];
	const char *p;
	pid_t pid = -1;
	FILE *f;

	snprintf(path, sizeof(path), "%s/supervisor.log", base);
	snprintf(want, sizeof(want), "SPAWN %s pid=", name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f))
		if ((p = strstr(line, want)) != NULL)
			pid = (pid_t)strtol(p + strlen(want), NULL, 10);
	fclose(f);
	return pid;
}

static void show_log(const char *name)
{
	char path[1200], line[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return;
	fprintf(stderr, "--- %s ---\n", path);
	while (fgets(line, sizeof(line), f))
		fputs(line, stderr);
	fclose(f);
}

/* The log in dir: stamped by the store, in order, still labeled synthetic, at least
 * min_aggs aggregates, and one button event per watering logged in <who>.log
 * (exact), or no more than were logged (a kill -9 can take an unpushed one). */
static int check_log(const char *dir, const char *who, int min_aggs, int exact)
{
	struct plog_iter *it = plog_iter_open(dir, 0);
	struct plog_rec rec;
	uint64_t next = 0;
	int rc, first = 1, aggs = 0, presses = 0, other = 0;
	int waterings = count_in_log(who, "(synth watering)");

	REQUIRE(it != NULL);
	while ((rc = plog_iter_next(it, &rec)) == 1) {
		CHECK(rec.magic == PLOG_MAGIC);
		CHECK(first || rec.seq == next);  /* in order, no gap */
		first = 0;
		next = rec.seq + 1;
		if (rec.flags == PLOG_F_EVENT && rec.ev.kind == PM_EV_BUTTON) {
			presses++;
			CHECK((rec.ev.flags & PS_F_SYNTH) && rec.ev.boot != 0);
		} else if (rec.flags == 0) {
			aggs++;
			CHECK(rec.agg.flags & PS_F_SYNTH);
			CHECK(!(rec.agg.flags & (PS_F_SOIL_INVALID | PS_F_BME_INVALID)));
			CHECK(rec.agg.n == 10 && rec.agg.boot != 0);
		} else {
			other++;  /* the store's own PM_EV_BOOT on a new boot counter */
		}
	}
	CHECK(rc == 0);  /* clean end: no bad CRC anywhere */
	plog_iter_close(it);
	CHECK(aggs >= min_aggs && other <= 1);
	if (exact)
		CHECK(waterings >= 1 && presses == waterings);  /* none lost between sampler and disk */
	else
		CHECK(presses >= 1 && presses <= waterings);
	return 0;
}

/* Phase 2. Timeline: sampler 1 runs past its first window and is killed at ~13 s;
 * the store is killed 3 s later, while sampler 2 is mid-window; sampler 2's first
 * aggregate (~23 s) can only reach the disk through store 2. */
static int supervised(char *sup_bin, const char *store_bin, const char *sampler_bin)
{
	char store_spec[1400], sampler_spec[1400];
	char *sup_argv[] = { sup_bin, "-W", "-r", sup_ring,
			     "-c", store_spec, "-c", sampler_spec, NULL };
	pid_t sup, pid;

	REQUIRE(!strchr(base, ' ') && !strchr(store_bin, ' ') && !strchr(sampler_bin, ' '));
	snprintf(store_spec, sizeof(store_spec), "plant-store %s -d %s -q %s -r %s",
		 store_bin, sup_logdir, mq_name, sup_ring);
	snprintf(sampler_spec, sizeof(sampler_spec), "plant-sampler %s -S -P 6 -c %s -r %s",
		 sampler_bin, db, sup_ring);
	REQUIRE((sup = start("supervisor", sup_argv)) > 0);
	drain_for(RUN_MS);
	CHECK((pid = spawned_pid("plant-sampler")) > 0 && kill(pid, SIGKILL) == 0);
	drain_for(3000);
	CHECK((pid = spawned_pid("plant-store")) > 0 && kill(pid, SIGKILL) == 0);
	drain_for(RUN_MS);
	CHECK(kill(sup, SIGTERM) == 0);
	CHECK(wait_exit(sup) == 0);

	CHECK(count_in_log("supervisor", "RESTART plant-sampler reason=signal sig=9 ") == 1);
	CHECK(count_in_log("supervisor", "RESTART plant-store reason=signal sig=9 ") == 1);
	CHECK(count_in_log("supervisor", "RESTART ") == 2);          /* nothing else restarted */
	CHECK(count_in_log("supervisor", "SEQ_GAP") == 0);
	CHECK(count_in_log("supervisor", " restart next_seq=") == 1);  /* same boot: no BOOT record */
	CHECK(count_both("supervisor", "exit 0 (next_seq", "[SYNTH]") == 1);
	CHECK(count_in_log("supervisor", "EXIT clean") == 1);
	return check_log(sup_logdir, "supervisor", 2, 0);
}

static int rm_one(const char *path, const struct stat *sb, int type, struct FTW *ftw)
{
	(void)sb; (void)type; (void)ftw;
	if (remove(path) != 0)
		perror(path);
	return 0;
}

int main(int argc, char **argv)
{
	const char *tmp = getenv("TMPDIR");
	const char *dir = argc > 3 ? argv[3] : "data";
	pid_t store, sampler;

	if (argc != 5) {
		fprintf(stderr, "usage: %s <plant-store> <plant-sampler> <data-dir> <plant-supervisor>\n",
			argv[0]);
		return 2;
	}
	snprintf(schema, sizeof(schema), "%.1000s/schema.sql", dir);
	snprintf(seed, sizeof(seed), "%.1000s/species_seed.sql", dir);
	snprintf(base, sizeof(base), "%s/pipeline.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(logdir, sizeof(logdir), "%s/log", base);
	snprintf(sup_logdir, sizeof(sup_logdir), "%s/log2", base);
	snprintf(db, sizeof(db), "%s/plants.db", base);
	snprintf(mq_name, sizeof(mq_name), "/Plant_Queue_1_test_%ld_pipe", (long)getpid());
	snprintf(ring_name, sizeof(ring_name), "/plantmon-ring-pipe-%ld", (long)getpid());
	snprintf(sup_ring, sizeof(sup_ring), "/plantmon-ring-sup-%ld", (long)getpid());
	mq_rd = mq_open(mq_name, O_RDONLY | O_CREAT | O_NONBLOCK, 0600,
			&(struct mq_attr){ .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = (long)PM_MQ_MSGSIZE });
	if (make_db() != 0 || mq_rd == (mqd_t)-1) {
		fprintf(stderr, "test_pipeline: setup failed\n");
		return 1;
	}

	{
		char *store_argv[] = { argv[1], "-d", logdir, "-q", mq_name, "-r", ring_name, NULL };
		char *sampler_argv[] = { argv[2], "-S", "-P", "6", "-c", db, "-r", ring_name, NULL };

		store = start("store", store_argv);
		drain_for(500);
		sampler = start("sampler", sampler_argv);
	}
	CHECK(store > 0 && sampler > 0);
	drain_for(RUN_MS);
	CHECK(kill(sampler, SIGTERM) == 0);
	CHECK(wait_exit(sampler) == 0);   /* T2 drained into the ring */
	drain_for(SETTLE_MS);             /* the store takes the last records */
	CHECK(kill(store, SIGTERM) == 0);
	CHECK(wait_exit(store) == 0);
	CHECK(count_both("store", "exit 0 (next_seq", "[SYNTH]") == 1);  /* labeled from the ring's flags; the store has no -S */
	check_log(logdir, "sampler", 1, 1);
	if (check_failures) {
		show_log("sampler");
		show_log("store");
	} else {
		int before = check_failures;

		(void)supervised(argv[4], argv[1], argv[2]);
		if (check_failures != before)
			show_log("supervisor");
	}

	if (mq_close(mq_rd) != 0 || mq_unlink(mq_name) != 0)
		perror(mq_name);
	shm_unlink(ring_name);  /* the supervisor's job in production */
	shm_unlink(sup_ring);   /* already gone after its clean exit; this covers a failed run */
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_pipeline");
}
