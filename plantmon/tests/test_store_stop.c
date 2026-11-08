/* test_store_stop.c: records pushed just before SIGTERM still reach the log (SYNTH data)
 *
 * usage: test_store_stop <path-to-plant-store>
 * A clean stop runs: supervisor SIGTERMs the sampler, the sampler drains its last
 * records into the ring and exits, the supervisor SIGTERMs the store at once, then
 * unlinks the ring. The store polls the ring once a second, so without a final pass
 * on stop, whatever arrived in that last second was lost. This test plays the
 * sampler: it pushes one aggregate, waits for the store to consume it, pushes
 * LAST more and sends SIGTERM straight away. All 1 + LAST must be in the log.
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plog.h"
#include "proto.h"
#include "ring_prod.h"

#define LAST       5
#define TIMEOUT_MS 8000  /* consume and exit; generous for valgrind */

static const char *store_bin;
static char base[1024], logdir[1100], errlog[1100], mq_name[64], ring_name[64];

/* One synthetic aggregate, as the sampler would push it. */
static int push_agg(struct pm_ring *r, unsigned i)
{
	struct plog_rec rec = { .flags = 0, .agg = { .mono_s = 100 + i, .boot = 1,
		.soil = 5000, .temp = 2100, .rh = 4500, .flags = PS_F_SYNTH, .n = 10 } };

	return ring_push(r, &rec);
}

static pid_t start_store(void)
{
	pid_t pid = fork();
	int fd;

	if (pid != 0)
		return pid;
	fd = open(errlog, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0 && dup2(fd, STDERR_FILENO) >= 0 && unsetenv(HB_ENV) == 0)
		execl(store_bin, store_bin, "-d", logdir, "-q", mq_name,
		      "-r", ring_name, (char *)NULL);
	_exit(127);
}

/* Exit code of pid (128+sig if killed), or -1 if still running after TIMEOUT_MS. */
static int wait_exit(pid_t pid)
{
	struct timespec ts = { 0, 50 * 1000000L };
	int status;

	for (int i = 0; i < TIMEOUT_MS / 50; i++) {
		pid_t w = waitpid(pid, &status, WNOHANG);

		if (w == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		if (w < 0)
			return -1;
		nanosleep(&ts, NULL);
	}
	kill(pid, SIGKILL);  /* hung: don't leave it running */
	waitpid(pid, &status, 0);
	return -1;
}

/* 1 once the store has popped everything pushed so far, 0 after TIMEOUT_MS. */
static int consumed(struct pm_ring *r)
{
	struct timespec ts = { 0, 50 * 1000000L };

	for (int i = 0; i < TIMEOUT_MS / 50; i++) {
		if (atomic_load(&r->tail) == atomic_load(&r->head))
			return 1;
		nanosleep(&ts, NULL);
	}
	return 0;
}

/* How many lines of the store's stderr contain both a and b. */
static int count_both(const char *a, const char *b)
{
	char line[512];
	int n = 0;
	FILE *f = fopen(errlog, "r");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, a) && strstr(line, b);
	fclose(f);
	return n;
}

static int check_log(void)
{
	struct plog_iter *it = plog_iter_open(logdir, 0);
	struct plog_rec rec;
	uint64_t next = 0;
	int rc, first = 1, aggs = 0;

	REQUIRE(it != NULL);
	while ((rc = plog_iter_next(it, &rec)) == 1) {
		CHECK(first || rec.seq == next);  /* in order, no gap */
		first = 0;
		next = rec.seq + 1;
		if (rec.flags == 0) {
			aggs++;
			CHECK(rec.agg.flags & PS_F_SYNTH);
		}
	}
	CHECK(rc == 0);
	plog_iter_close(it);
	if (aggs != 1 + LAST)
		fprintf(stderr, "test_store_stop: %d aggregates in the log, want %d\n", aggs, 1 + LAST);
	CHECK(aggs == 1 + LAST);
	return 0;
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
	enum ring_open_how how;
	struct pm_ring *ring;
	mqd_t mq;
	pid_t store;

	if (argc != 2) {
		fprintf(stderr, "usage: test_store_stop <path-to-plant-store>\n");
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/store_stop.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(logdir, sizeof(logdir), "%s/log", base);
	snprintf(errlog, sizeof(errlog), "%s/store.log", base);
	snprintf(mq_name, sizeof(mq_name), "/Plant_Queue_1_test_%ld_stop", (long)getpid());
	snprintf(ring_name, sizeof(ring_name), "/plantmon-ring-stop-%ld", (long)getpid());
	mq = mq_open(mq_name, O_RDONLY | O_CREAT | O_NONBLOCK, 0600,
		     &(struct mq_attr){ .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = (long)PM_MQ_MSGSIZE });
	ring = ring_prod_open(ring_name, &how);
	if (mq == (mqd_t)-1 || !ring) {
		perror("test_store_stop: setup");
		return 1;
	}

	CHECK(push_agg(ring, 0) == 0);
	if ((store = start_store()) < 0) {
		perror("test_store_stop: fork");
		return 1;
	}
	CHECK(consumed(ring));                /* the store is up and polling */
	for (unsigned i = 1; i <= LAST; i++)
		CHECK(push_agg(ring, i) == 0);
	CHECK(kill(store, SIGTERM) == 0);     /* well inside its 1 s poll gap */
	CHECK(wait_exit(store) == 0);
	CHECK(atomic_load(&ring->tail) == atomic_load(&ring->head));
	CHECK(count_both("exit 0 (next_seq", "[SYNTH]") == 1);
	check_log();

	if (ring_prod_close(ring) != 0 || shm_unlink(ring_name) != 0)
		perror(ring_name);
	if (mq_close(mq) != 0 || mq_unlink(mq_name) != 0)
		perror(mq_name);
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_stop");
}
