/* test_store_mq.c: plant-store's summary doorbell over a private mqueue (SYNTH data)
 *
 * usage: test_store_mq <path-to-plant-store>
 * Runs plant-store -S with -q /Plant_Queue_1_test_<pid>_<case> (the mq namespace is
 * machine-wide, so never the real name) and checks: one 8 B summary per append,
 * a full queue drops doorbells but appends go on (also across a restart onto the
 * still-full queue), exit 1 before touching disk on a wrong-size queue.
 */
#define _XOPEN_SOURCE 700  /* nftw; implies POSIX 2008 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "proto.h"

#define MSGS       3
#define TIMEOUT_MS 5000   /* per message and per exit; generous for ASan/valgrind */
#define FULL_MS    30000  /* PM_MQ_DEPTH + 1 appends at 1/s, plus slack */

static const char *store_bin;
static char base[1024];
static char out[8192];   /* what the store wrote to stderr (test_full) */
static size_t out_len;

static void qname(char *out, size_t len, const char *tag)
{
	snprintf(out, len, "/Plant_Queue_1_test_%ld_%s", (long)getpid(), tag);
}

/* Opens (creating) q as the analyzer would; msgsize lets test_bad_attr make a wrong one. */
static mqd_t open_reader(const char *q, long msgsize)
{
	struct mq_attr a = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = msgsize };

	return mq_open(q, O_RDONLY | O_CREAT, 0600, &a);
}

/* Starts plant-store -S on <base>/<name>, heartbeat disabled, sending to q.
 * errfd: NULL inherits stderr; else *errfd gets a pipe from the store's stderr. */
static pid_t spawn_store(const char *name, const char *q, int *errfd)
{
	char dir[1100];
	int p[2] = { -1, -1 };
	pid_t pid;

	snprintf(dir, sizeof(dir), "%s/%s", base, name);
	if (errfd && pipe(p) != 0)
		return -1;
	pid = fork();
	if (pid == 0) {
		if (errfd && (dup2(p[1], STDERR_FILENO) < 0 || close(p[0]) != 0 || close(p[1]) != 0))
			_exit(127);
		if (unsetenv(HB_ENV) == 0)
			execl(store_bin, store_bin, "-S", "-d", dir, "-q", q, (char *)NULL);
		perror("exec plant-store");
		_exit(127);
	}
	if (errfd) {
		close(p[1]);
		if (pid < 0)
			close(p[0]);
		else
			*errfd = p[0];
	}
	return pid;
}

/* Reads stderr until needle shows up. Its position in out, or NULL after ms of
 * silence, EOF, or a full buffer. */
static const char *wait_for(int fd, const char *needle, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	const char *hit;
	ssize_t r;

	while (!(hit = strstr(out, needle))) {
		if (out_len >= sizeof(out) - 1 || poll(&p, 1, ms) != 1)
			return NULL;
		if ((r = read(fd, out + out_len, sizeof(out) - 1 - out_len)) <= 0)
			return NULL;
		out_len += (size_t)r;
		out[out_len] = '\0';
	}
	return hit;
}

/* Exit code of pid (128+sig if killed), or -1 if still running after ms. */
static int wait_exit(pid_t pid, int ms)
{
	struct timespec ts = { 0, 50 * 1000000L };
	int status;

	for (int i = 0; i < ms / 50; i++) {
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

/* Waits up to TIMEOUT_MS for one summary. 1: got one, 0: timeout or error. */
static int recv_one(mqd_t q, struct pm_mq_summary *m)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	ts.tv_sec += TIMEOUT_MS / 1000;
	return mq_timedreceive(q, (char *)m, sizeof(*m), NULL, &ts) == (ssize_t)sizeof(*m);
}

/* One summary per append: seq advances by 1, version 1, no fault bits. */
static int test_drain(void)
{
	struct pm_mq_summary m;
	char q[64];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "drain");
	r = open_reader(q, (long)PM_MQ_MSGSIZE);
	REQUIRE(r != (mqd_t)-1);
	pid = spawn_store("drain", q, NULL);
	REQUIRE(pid > 0);
	for (uint32_t i = 0; i < MSGS; i++) {
		int got = recv_one(r, &m);

		CHECK(got);
		if (!got)
			break;
		CHECK(m.version == PM_MQ_VERSION);
		CHECK(m.appended == 1);
		CHECK(m.store_status == 0);
		CHECK(m.next_seq_lo == i + 1);  /* fresh log: record i leaves next_seq at i+1 */
	}
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, TIMEOUT_MS) == 0);
	CHECK(mq_close(r) == 0);
	return 0;
}

/* Nobody reads (proto.h): once the queue fills, doorbells are dropped and counted,
 * appends go on, SIGTERM exits 0. A restart onto the still-full queue runs too. */
static int test_full(void)
{
	struct mq_attr a;
	const char *hit;
	unsigned long first = 0, second = 0;
	char q[64];
	int fd;
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "full");
	r = open_reader(q, (long)PM_MQ_MSGSIZE);
	REQUIRE(r != (mqd_t)-1);
	for (int run = 0; run < 2; run++) {
		out_len = 0;
		out[0] = '\0';
		pid = spawn_store("full", q, &fd);
		REQUIRE(pid > 0);
		CHECK(wait_for(fd, "MQ_FULL dropped=1", FULL_MS) != NULL);
		sleep(3);  /* 3 more appends at 1/s; MQ_FULL isn't repeated for a minute */
		CHECK(kill(pid, SIGTERM) == 0);
		CHECK(wait_exit(pid, TIMEOUT_MS) == 0);
		hit = wait_for(fd, "exit 0 (next_seq ", TIMEOUT_MS);
		CHECK(hit && sscanf(hit, "exit 0 (next_seq %lu", run ? &second : &first) == 1);
		CHECK(close(fd) == 0);
	}
	CHECK(first > PM_MQ_DEPTH + 2);  /* appends went on past the full queue */
	CHECK(second >= first + 3);      /* and resumed after the restart */
	CHECK(mq_getattr(r, &a) == 0 && a.mq_curmsgs == PM_MQ_DEPTH);
	CHECK(mq_close(r) == 0);
	return 0;
}

/* A pre-existing 16 B queue is refused at startup: exit 1, log dir never created. */
static int test_bad_attr(void)
{
	char q[64], dir[1100];
	struct stat sb;
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "bad");
	r = open_reader(q, 16);
	REQUIRE(r != (mqd_t)-1);
	pid = spawn_store("bad", q, NULL);
	REQUIRE(pid > 0);
	CHECK(wait_exit(pid, TIMEOUT_MS) == 1);
	snprintf(dir, sizeof(dir), "%s/bad", base);
	CHECK(stat(dir, &sb) != 0 && errno == ENOENT);
	CHECK(mq_close(r) == 0);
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
	static const char *const tags[] = { "drain", "full", "bad" };
	const char *tmp = getenv("TMPDIR");
	char q[64];

	if (argc != 2) {
		fprintf(stderr, "usage: %s <plant-store>\n", argv[0]);
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/storemq.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_drain();
	test_full();
	test_bad_attr();
	for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		qname(q, sizeof(q), tags[i]);  /* unlink every queue, even after a REQUIRE bailed early */
		if (mq_unlink(q) != 0 && errno != ENOENT)
			perror(q);
	}
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_mq");
}
