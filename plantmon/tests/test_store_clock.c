/* test_store_clock.c: plant-store boot counter, clock sync markers, seq order (SYNTH data)
 *
 * usage: test_store_clock <path-to-plant-store>
 * Runs plant-store -S with a fake boot_id (-B) and a fake sync state (-C) on a
 * private queue /Plant_Queue_1_test_<pid>_<case>, then reads the log back with
 * plog_iter. Checks: the counter bumps only on a new boot_id; a bad boot file
 * fails startup; records carry PS_F_TIME_UNSYNCED until the clock syncs and the
 * CLOCK_* lines say so; the log is in seq order whatever mono_s does.
 */
#define _XOPEN_SOURCE 700  /* nftw; implies POSIX 2008 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <mqueue.h>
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
#include "plog.h"
#include "proto.h"

#define TIMEOUT_MS 5000   /* per message and per exit; generous for ASan/valgrind */
#define PER_RUN    2      /* appends to wait for in each boot-test run */

static const char *store_bin;
static char base[1024];

static void qname(char *out, size_t len, const char *tag)
{
	snprintf(out, len, "/Plant_Queue_1_test_%ld_%s", (long)getpid(), tag);
}

/* Opens (creating) q as the analyzer would, so the store's doorbells have a reader. */
static mqd_t open_reader(const char *q)
{
	struct mq_attr a = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = PM_MQ_MSGSIZE };

	return mq_open(q, O_RDONLY | O_CREAT, 0600, &a);
}

/* Writes s to <base>/<name>: fake boot_id, fake sync state, or a bad boot file. */
static int put(const char *name, const char *s)
{
	char path[1100];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", base, name);
	f = fopen(path, "w");
	if (!f)
		return -1;
	if (fputs(s, f) == EOF) {
		fclose(f);
		return -1;
	}
	return fclose(f) == 0 ? 0 : -1;
}

/* Offset of s in <base>/<name> (first 8 KB), or -1 if absent/unreadable. */
static long file_find(const char *name, const char *s)
{
	char path[1100], buf[8192], *p;
	size_t n;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", base, name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	p = strstr(buf, s);
	return p ? p - buf : -1;
}

/*
 * Starts plant-store -S on <base>/<name> with -B <base>/id (and -C <base>/clk
 * if fake_clock), heartbeat disabled, stderr appended to <base>/<name>.err.
 */
static pid_t spawn_store(const char *name, const char *q, int fake_clock)
{
	char dir[1100], id[1100], clk[1100], err[1100];
	pid_t pid;

	snprintf(dir, sizeof(dir), "%s/%s", base, name);
	snprintf(id, sizeof(id), "%s/id", base);
	snprintf(clk, sizeof(clk), "%s/clk", base);
	snprintf(err, sizeof(err), "%s/%s.err", base, name);
	pid = fork();
	if (pid == 0) {
		int fd = open(err, O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
			_exit(127);
		close(fd);
		if (unsetenv(HB_ENV) == 0) {
			if (fake_clock)
				execl(store_bin, store_bin, "-S", "-d", dir, "-q", q,
				      "-B", id, "-C", clk, (char *)NULL);
			else
				execl(store_bin, store_bin, "-S", "-d", dir, "-q", q,
				      "-B", id, (char *)NULL);
		}
		perror("exec plant-store");
		_exit(127);
	}
	return pid;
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

/* One store run: wait for n appends, then SIGTERM. 0 if all arrived and it exited 0. */
static int run_n(const char *name, const char *q, mqd_t r, int n)
{
	struct pm_mq_summary m;
	pid_t pid = spawn_store(name, q, 0);
	int got = 1, rc;

	if (pid <= 0)
		return -1;
	for (int i = 0; i < n && got; i++)
		got = recv_one(r, &m);
	kill(pid, SIGTERM);
	rc = wait_exit(pid, TIMEOUT_MS);
	return got && rc == 0 ? 0 : -1;
}

/* Same boot_id twice keeps boot 1; a new one gives boot 2. Log reads back 1..1 2..2 in seq order. */
static int test_boot(void)
{
	struct plog_iter *it;
	struct plog_rec rec;
	char q[64], dir[1100];
	uint64_t n = 0, n1 = 0;
	unsigned last = 0;
	int rc;
	mqd_t r;

	qname(q, sizeof(q), "boot");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-a\n") == 0);
	CHECK(run_n("boot", q, r, PER_RUN) == 0);
	CHECK(run_n("boot", q, r, PER_RUN) == 0);  /* same boot_id: a store restart */
	REQUIRE(put("id", "fake-b\n") == 0);
	CHECK(run_n("boot", q, r, PER_RUN) == 0);
	CHECK(mq_close(r) == 0);

	CHECK(file_find("boot.err", "boot 1 (new boot)") >= 0);
	CHECK(file_find("boot.err", "boot 1 (same boot, store restart)") >= 0);
	CHECK(file_find("boot.err", "boot 2 (new boot)") >= 0);
	CHECK(file_find("boot/boot", "fake-b 2\n") == 0);

	snprintf(dir, sizeof(dir), "%s/boot", base);
	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	while ((rc = plog_iter_next(it, &rec)) == 1) {
		unsigned b = rec.flags & PLOG_F_EVENT ? rec.ev.boot :
			     rec.flags & PLOG_F_GAP ? rec.gap.boot : rec.agg.boot;

		CHECK(rec.seq == n);
		CHECK(b == 1 || b == 2);
		CHECK(b >= last);  /* never back to an older boot */
		last = b;
		n1 += b == 1;
		n++;
	}
	CHECK(rc == 0);
	CHECK(n1 >= 2 * PER_RUN);   /* both boot-1 runs */
	CHECK(n - n1 >= PER_RUN);   /* the boot-2 run */
	plog_iter_close(it);
	return 0;
}

/* An unparseable boot file fails startup (exit 1) and is left as it was, not reset. */
static int test_bad_boot(void)
{
	char q[64], dir[1100];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "badboot");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	snprintf(dir, sizeof(dir), "%s/badboot", base);
	REQUIRE(mkdir(dir, 0755) == 0);
	REQUIRE(put("badboot/boot", "junk\n") == 0);
	REQUIRE(put("id", "fake-a\n") == 0);
	pid = spawn_store("badboot", q, 0);
	REQUIRE(pid > 0);
	CHECK(wait_exit(pid, TIMEOUT_MS) == 1);
	CHECK(file_find("badboot.err", "unparseable") >= 0);
	CHECK(file_find("badboot/boot", "junk") == 0);
	CHECK(mq_close(r) == 0);
	return 0;
}

#define PHASE      3      /* appends before and after the clock flip */

/* clk "0" -> CLOCK_UNSYNCED and flagged records; flip to "1" -> CLOCK_SYNCED offset= and clean records. */
static int test_clock(void)
{
	struct pm_mq_summary m;
	struct plog_iter *it;
	struct plog_rec rec;
	char q[64], dir[1100];
	int got = 1, rc, flagged = 0, clean = 0, order_ok = 1;
	long un, sy;
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "clock");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-c\n") == 0);
	REQUIRE(put("clk", "0\n") == 0);
	pid = spawn_store("clock", q, 1);
	REQUIRE(pid > 0);
	for (int i = 0; i < PHASE && got; i++)
		got = recv_one(r, &m);
	CHECK(put("clk", "1\n") == 0);
	/* +1: the pass already under way may still see the old state */
	for (int i = 0; i < PHASE + 1 && got; i++)
		got = recv_one(r, &m);
	CHECK(got);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, TIMEOUT_MS) == 0);
	CHECK(mq_close(r) == 0);

	un = file_find("clock.err", "CLOCK_UNSYNCED boot=1");
	sy = file_find("clock.err", "CLOCK_SYNCED offset=");
	CHECK(un >= 0);
	CHECK(sy > un);

	snprintf(dir, sizeof(dir), "%s/clock", base);
	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	while ((rc = plog_iter_next(it, &rec)) == 1) {
		CHECK(rec.agg.flags & PS_F_SYNTH);  /* ORed in, not overwritten */
		if (rec.agg.flags & PS_F_TIME_UNSYNCED) {
			if (clean)
				order_ok = 0;  /* flagged after the clock had synced */
			flagged++;
		} else {
			clean++;
		}
	}
	CHECK(rc == 0);
	CHECK(order_ok);
	CHECK(flagged >= PHASE);
	CHECK(clean >= PHASE);
	plog_iter_close(it);
	return 0;
}

/* Order is by seq, not time: mono_s drops at each fake reboot and the log still reads back in append order. */
static int test_seq_order(void)
{
	static const struct { uint32_t mono_s; uint16_t boot; } in[] = {
		{ 5000, 1 }, { 5010, 1 }, { 30, 2 }, { 40, 2 }, { 7, 3 },
	};
	const size_t n = sizeof(in) / sizeof(in[0]);
	struct plog_recovery rep;
	struct plog_iter *it;
	struct plog_rec rec;
	struct plog *log;
	char dir[1100];
	size_t i = 0;

	snprintf(dir, sizeof(dir), "%s/seqorder", base);
	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	for (size_t k = 0; k < n; k++) {
		struct plog_rec w = { .agg = {
			.mono_s = in[k].mono_s, .boot = in[k].boot, .flags = PS_F_SYNTH } };

		CHECK(plog_append(log, &w, 1) == 0);
	}
	CHECK(plog_close(log) == 0);

	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	while (i < n && plog_iter_next(it, &rec) == 1) {
		CHECK(rec.seq == i);
		CHECK(rec.agg.mono_s == in[i].mono_s);
		CHECK(rec.agg.boot == in[i].boot);
		i++;
	}
	CHECK(i == n);
	CHECK(plog_iter_next(it, &rec) == 0);  /* nothing extra */
	plog_iter_close(it);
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
	static const char *const tags[] = { "boot", "badboot", "clock" };
	const char *tmp = getenv("TMPDIR");
	char q[64];

	if (argc != 2) {
		fprintf(stderr, "usage: %s <plant-store>\n", argv[0]);
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/storeclk.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_boot();
	test_bad_boot();
	test_clock();
	test_seq_order();
	for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		qname(q, sizeof(q), tags[i]);  /* unlink every queue, even after a REQUIRE bailed early */
		if (mq_unlink(q) != 0 && errno != ENOENT)
			perror(q);
	}
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_clock");
}
