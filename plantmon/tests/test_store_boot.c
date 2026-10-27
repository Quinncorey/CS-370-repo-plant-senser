/* test_store_boot.c: plant-store boot marker, seq reservation, SEQ_GAP after a power cut (SYNTH data)
 *
 * usage: test_store_boot <path-to-plant-store>
 * Runs plant-store -S with a fake boot_id (-B) on a private queue
 * /Plant_Queue_1_test_<pid>_<case>, then reads the log back with plog_iter.
 * A power cut is staged as SIGKILL + chopping the last records off the active
 * segment (the page cache that never reached the card) + a new boot_id.
 * Checks: a clean reboot logs BOOT clean=1 and leaves the seqs unbroken; a power
 * cut skips to the seqmark and logs SEQ_GAP from=<R> to=<mark-1>, with the
 * PM_EV_BOOT record first after the jump; a same-boot crash skips nothing; the
 * mark always stays ahead of the log; a bad seqmark fails startup.
 */
#define _XOPEN_SOURCE 700  /* nftw; implies POSIX 2008 */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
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
#define KILLED     (128 + SIGKILL)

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

/* Writes s to <base>/<name>: fake boot_id or a bad seqmark. */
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

/* Parses <base>/<name>/seqmark. 0 ok, -1 missing or malformed. */
static int read_mark(const char *name, uint64_t *mark, char state[8])
{
	char path[1100];
	FILE *f;
	int n;

	snprintf(path, sizeof(path), "%s/%s/seqmark", base, name);
	f = fopen(path, "r");
	if (!f)
		return -1;
	n = fscanf(f, "%" SCNu64 " %7s", mark, state);
	fclose(f);
	return n == 2 ? 0 : -1;
}

/*
 * Starts plant-store -S on <base>/<name> with -B <base>/id (and -R headroom if
 * nonzero), heartbeat disabled, stderr appended to <base>/<name>.err.
 */
static pid_t spawn_store(const char *name, const char *q, unsigned headroom)
{
	char dir[1100], id[1100], err[1100], hr[16];
	pid_t pid;

	snprintf(dir, sizeof(dir), "%s/%s", base, name);
	snprintf(id, sizeof(id), "%s/id", base);
	snprintf(err, sizeof(err), "%s/%s.err", base, name);
	snprintf(hr, sizeof(hr), "%u", headroom);
	pid = fork();
	if (pid == 0) {
		int fd = open(err, O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
			_exit(127);
		close(fd);
		if (unsetenv(HB_ENV) == 0) {
			if (headroom)
				execl(store_bin, store_bin, "-S", "-d", dir, "-q", q,
				      "-B", id, "-R", hr, (char *)NULL);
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

/* Waits up to ms for one summary. 1: got one, 0: timeout or error. */
static int recv_one(mqd_t q, struct pm_mq_summary *m, int ms)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	ts.tv_sec += ms / 1000;
	return mq_timedreceive(q, (char *)m, sizeof(*m), NULL, &ts) == (ssize_t)sizeof(*m);
}

/*
 * One store run: drain leftovers, wait for n appends, then send sig.
 * Returns the exit code (KILLED for SIGKILL), or -1 if a summary never came.
 */
static int run_n(const char *name, const char *q, mqd_t r, int n, int sig, unsigned headroom)
{
	struct pm_mq_summary m;
	pid_t pid;
	int got = 1, rc;

	while (recv_one(r, &m, 0))
		;
	pid = spawn_store(name, q, headroom);
	if (pid <= 0)
		return -1;
	for (int i = 0; i < n && got; i++)
		got = recv_one(r, &m, TIMEOUT_MS);
	kill(pid, sig);
	rc = wait_exit(pid, TIMEOUT_MS);
	return got ? rc : -1;
}

struct scan {
	uint64_t n, next;     /* records read; last seq + 1 */
	int jumps;            /* seq != previous + 1 */
	uint64_t jump_from, jump_to;  /* last such jump: previous + 1 -> seq */
	int boots;            /* PM_EV_BOOT records */
	struct plog_rec boot_rec;     /* the last one */
	uint64_t boot_seq;
	int errors, unsynth;  /* -1 iter returns; records missing PS_F_SYNTH */
};

static void scan_log(const char *name, struct scan *sc)
{
	struct plog_iter *it;
	struct plog_rec rec;
	char dir[1100];
	int rc;

	memset(sc, 0, sizeof(*sc));
	snprintf(dir, sizeof(dir), "%s/%s", base, name);
	it = plog_iter_open(dir, 0);
	if (!it) {
		sc->errors = 1000;
		return;
	}
	while ((rc = plog_iter_next(it, &rec)) != 0) {
		if (rc < 0) {
			sc->errors++;
			continue;
		}
		if (sc->n && rec.seq != sc->next) {
			sc->jumps++;
			sc->jump_from = sc->next;
			sc->jump_to = rec.seq;
		}
		if ((rec.flags & PLOG_F_EVENT) && rec.ev.kind == PM_EV_BOOT) {
			sc->boots++;
			sc->boot_rec = rec;
			sc->boot_seq = rec.seq;
		}
		sc->unsynth += !(rec.agg.flags & PS_F_SYNTH);  /* same offset in every payload */
		sc->next = rec.seq + 1;
		sc->n++;
	}
	plog_iter_close(it);
}

/* Cuts the last k records off <base>/<name>'s first (and only) segment. */
static int chop(const char *name, uint64_t k)
{
	char path[1100];
	struct stat st;

	snprintf(path, sizeof(path), "%s/%s/seg-%016" PRIx64 ".plog", base, name, (uint64_t)0);
	if (stat(path, &st) != 0 || (uint64_t)st.st_size < k * PLOG_REC_SIZE)
		return -1;
	return truncate(path, st.st_size - (off_t)(k * PLOG_REC_SIZE));
}

/* SIGTERM, new boot_id: BOOT clean=1 twice, one BOOT record per boot, no gap. */
static int test_clean_reboot(void)
{
	struct scan sc;
	uint64_t mark;
	char q[64], state[8];
	mqd_t r;

	qname(q, sizeof(q), "clean");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-a\n") == 0);
	CHECK(run_n("clean", q, r, 2, SIGTERM, 0) == 0);
	REQUIRE(put("id", "fake-b\n") == 0);
	CHECK(run_n("clean", q, r, 2, SIGTERM, 0) == 0);
	CHECK(mq_close(r) == 0);

	CHECK(file_find("clean.err", "seqmark: first run, treated as clean") >= 0);
	CHECK(file_find("clean.err", "BOOT boot=1 clean=1 next_seq=0 [SYNTH]") >= 0);
	CHECK(file_find("clean.err", "BOOT boot=2 clean=1") >= 0);
	CHECK(file_find("clean.err", "SEQ_GAP") < 0);

	scan_log("clean", &sc);
	CHECK(!sc.errors && !sc.jumps && !sc.unsynth && sc.n >= 4);
	CHECK(sc.boots == 2);
	CHECK(sc.boot_rec.ev.boot == 2 && sc.boot_rec.ev.detail == PM_BOOT_CLEAN);
	CHECK(sc.boot_rec.ev.ts_ns != 0);
	CHECK(read_mark("clean", &mark, state) == 0);
	CHECK(mark == sc.next && strcmp(state, "clean") == 0);
	return 0;
}

#define CUT_RUN  4   /* appends before the power cut */
#define CUT_LOST 2   /* records that "never left the page cache" */

/* SIGKILL + chopped tail + new boot_id: skip to the mark, SEQ_GAP, BOOT record right after. */
static int test_power_cut(void)
{
	struct scan sc;
	uint64_t mark, r0;
	char q[64], state[8], want[128];
	mqd_t r;

	qname(q, sizeof(q), "cut");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-a\n") == 0);
	CHECK(run_n("cut", q, r, CUT_RUN, SIGKILL, 0) == KILLED);
	scan_log("cut", &sc);
	REQUIRE(sc.n >= CUT_RUN && !sc.jumps);
	REQUIRE(read_mark("cut", &mark, state) == 0);
	CHECK(strcmp(state, "run") == 0);
	CHECK(mark > sc.next);             /* the mark covers every seq handed out */
	REQUIRE(chop("cut", CUT_LOST) == 0);
	r0 = sc.next - CUT_LOST;          /* what plog_open will recover */

	REQUIRE(put("id", "fake-b\n") == 0);
	CHECK(run_n("cut", q, r, 2, SIGTERM, 0) == 0);
	CHECK(mq_close(r) == 0);

	snprintf(want, sizeof(want), "SEQ_GAP from=%" PRIu64 " to=%" PRIu64 " lost<=%" PRIu64 " boot=2",
		 r0, mark - 1, mark - r0);
	CHECK(file_find("cut.err", want) >= 0);
	snprintf(want, sizeof(want), "BOOT boot=2 clean=0 next_seq=%" PRIu64, mark);
	CHECK(file_find("cut.err", want) >= 0);

	scan_log("cut", &sc);
	CHECK(!sc.errors && !sc.unsynth);
	CHECK(sc.jumps == 1 && sc.jump_from == r0 && sc.jump_to == mark);
	CHECK(sc.boots == 2);              /* boot 1's record survived the chop (seq 0) */
	CHECK(sc.boot_seq == mark);        /* first record after the jump */
	CHECK(sc.boot_rec.ev.boot == 2 && sc.boot_rec.ev.detail == 0);
	return 0;
}

/* SIGKILL, same boot_id: the page cache survived, so no skip and no BOOT record. */
static int test_same_boot_crash(void)
{
	struct scan sc;
	char q[64];
	mqd_t r;

	qname(q, sizeof(q), "crash");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-c\n") == 0);
	CHECK(run_n("crash", q, r, 2, SIGKILL, 0) == KILLED);
	CHECK(run_n("crash", q, r, 2, SIGTERM, 0) == 0);
	CHECK(mq_close(r) == 0);

	CHECK(file_find("crash.err", "BOOT boot=1 restart") >= 0);
	CHECK(file_find("crash.err", "SEQ_GAP") < 0);
	scan_log("crash", &sc);
	CHECK(!sc.errors && !sc.jumps && !sc.unsynth && sc.n >= 4);
	CHECK(sc.boots == 1);
	return 0;
}

#define ROLL_HEADROOM 2
#define ROLL_RUN      8

/* -R 2: the mark is rewritten many times and is always ahead of the log, never far ahead. */
static int test_mark_rollover(void)
{
	struct scan sc;
	uint64_t mark;
	char q[64], state[8];
	mqd_t r;

	qname(q, sizeof(q), "roll");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(put("id", "fake-d\n") == 0);
	CHECK(run_n("roll", q, r, ROLL_RUN, SIGKILL, ROLL_HEADROOM) == KILLED);
	CHECK(mq_close(r) == 0);

	scan_log("roll", &sc);
	REQUIRE(sc.n >= ROLL_RUN);
	REQUIRE(read_mark("roll", &mark, state) == 0);
	CHECK(strcmp(state, "run") == 0);
	CHECK(mark >= sc.next);
	/* written at next=s as s+1+headroom; a kill between mark and append leaves s on disk */
	CHECK(mark <= sc.next + 1 + ROLL_HEADROOM);
	return 0;
}

/* An unparseable seqmark fails startup (exit 1) and is left as it was. */
static int test_bad_mark(void)
{
	char q[64], dir[1100];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "badmark");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	snprintf(dir, sizeof(dir), "%s/badmark", base);
	REQUIRE(mkdir(dir, 0755) == 0);
	REQUIRE(put("badmark/seqmark", "junk run\n") == 0);
	REQUIRE(put("id", "fake-e\n") == 0);
	pid = spawn_store("badmark", q, 0);
	REQUIRE(pid > 0);
	CHECK(wait_exit(pid, TIMEOUT_MS) == 1);
	CHECK(file_find("badmark.err", "seqmark: unparseable") >= 0);
	CHECK(file_find("badmark/seqmark", "junk run") == 0);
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
	static const char *const tags[] = { "clean", "cut", "crash", "roll", "badmark" };
	const char *tmp = getenv("TMPDIR");
	char q[64];

	if (argc != 2) {
		fprintf(stderr, "usage: %s <plant-store>\n", argv[0]);
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/storeboot.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_clean_reboot();
	test_power_cut();
	test_same_boot_crash();
	test_mark_rollover();
	test_bad_mark();
	for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		qname(q, sizeof(q), tags[i]);  /* unlink every queue, even after a REQUIRE bailed early */
		if (mq_unlink(q) != 0 && errno != ENOENT)
			perror(q);
	}
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_boot");
}
