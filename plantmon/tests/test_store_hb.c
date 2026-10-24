/* test_store_hb.c: plant-store under a fake supervisor (SYNTH data)
 *
 * usage: test_store_hb <path-to-plant-store>
 * Hands plant-store one end of a SEQPACKET pair via PLANTMON_HB_FD, checks
 * its beats, then checks both clean shutdown paths (supervisor gone, SIGTERM).
 * Drains a private summary queue so the store's doorbells never fill it.
 */
#define _XOPEN_SOURCE 700  /* nftw; implies POSIX 2008 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "proto.h"

#define BEATS      3
#define TIMEOUT_MS 5000  /* per beat and per exit; generous for ASan/valgrind */

static const char *store_bin;
static char base[1024];
static char mq_name[64];
static mqd_t mq_rd;

/* Starts plant-store -S on <base>/<name> with sv[1] as its heartbeat fd. */
static pid_t spawn_store(int sv[2], const char *name)
{
	char dir[1100], fdstr[16];
	pid_t pid;

	snprintf(dir, sizeof(dir), "%s/%s", base, name);
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(sv[0]);
		close(sv[1]);
		return -1;
	}
	if (pid == 0) {
		snprintf(fdstr, sizeof(fdstr), "%d", sv[1]);
		close(sv[0]);
		if (setenv(HB_ENV, fdstr, 1) == 0)
			execl(store_bin, store_bin, "-S", "-d", dir, "-q", mq_name, (char *)NULL);
		perror("exec plant-store");
		_exit(127);
	}
	if (close(sv[1]) != 0)  /* only the child holds the store's end now */
		perror("close child end");
	return pid;
}

/* Waits up to TIMEOUT_MS for one beat. 1: got one, 0: timeout or error. */
static int wait_beat(int fd, struct hb_msg *m)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	struct pm_mq_summary s;

	while (mq_receive(mq_rd, (char *)&s, sizeof(s), NULL) > 0)
		;  /* keep the store's doorbells from filling the queue */
	if (poll(&p, 1, TIMEOUT_MS) != 1)
		return 0;
	return recv(fd, m, sizeof(*m), 0) == (ssize_t)sizeof(*m);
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

/* BEATS beats arrive in order, from the store's own pid. */
static int check_beats(int fd, pid_t pid)
{
	struct hb_msg m;

	for (uint64_t want = 0; want < BEATS; want++) {
		REQUIRE(wait_beat(fd, &m) == 1);
		CHECK(m.magic == HB_MAGIC);
		CHECK(m.pid == (uint32_t)pid);
		CHECK(m.seq == want);
	}
	return 0;
}

static int test_supervisor_gone(void)
{
	int sv[2];
	pid_t pid = spawn_store(sv, "gone");

	REQUIRE(pid > 0);
	check_beats(sv[0], pid);
	CHECK(close(sv[0]) == 0);   /* supervisor dies */
	CHECK(wait_exit(pid) == 0); /* clean shutdown, not 2 (the ECONNRESET bug) */
	return 0;
}

static int test_sigterm(void)
{
	struct hb_msg m;
	int sv[2];
	pid_t pid = spawn_store(sv, "term");

	REQUIRE(pid > 0);
	check_beats(sv[0], pid);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid) == 0);
	while (recv(sv[0], &m, sizeof(m), MSG_DONTWAIT) > 0)
		;                   /* drain beats sent before shutdown */
	CHECK(recv(sv[0], &m, sizeof(m), MSG_DONTWAIT) == 0);  /* EOF: no process still holds the store's end */
	CHECK(close(sv[0]) == 0);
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

	if (argc != 2) {
		fprintf(stderr, "usage: %s <plant-store>\n", argv[0]);
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/storehb.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(mq_name, sizeof(mq_name), "/Plant_Queue_1_test_%ld_hb", (long)getpid());
	mq_rd = mq_open(mq_name, O_RDONLY | O_CREAT | O_NONBLOCK, 0600,
			&(struct mq_attr){ .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = (long)PM_MQ_MSGSIZE });
	if (mq_rd == (mqd_t)-1) {
		perror(mq_name);
		return 1;
	}
	test_supervisor_gone();
	test_sigterm();
	if (mq_close(mq_rd) != 0 || mq_unlink(mq_name) != 0)
		perror(mq_name);
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_hb");
}
