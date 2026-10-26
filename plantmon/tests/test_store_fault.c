/* test_store_fault.c: plant-store's ENOSPC rotation, EIO hold and fsync EIO paths (SYNTH data)
 *
 * usage: test_store_fault <path-to-plant-store-fault>
 * Runs plant-store-fault -S (fault_shim.c linked in) with PLOG_FAULT_FILE=<case>.ctl and
 * stderr in <case>.err, drains a private mqueue, and checks:
 *   enospc    one injected ENOSPC deletes seg-0, logs LOG_ROTATE, loses nothing
 *   eio       EIO holds records, flags the doorbell, drains in order on recovery
 *   holdfull  -H 3: STORAGE_HOLD_FULL, then one SYNTH GAP record for the drops
 *   fsync     fdatasync EIO: IO_FAULT doorbell, STORAGE_FAULT line, exit 2
 * In every case the summaries' appended adds up to next_seq: no record unannounced.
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

#define TIMEOUT_MS 5000
#define FAULT_MS   30000  /* the store retries every 10 s; slack for ASan/valgrind */

static const char *store_bin;
static char base[1024];

struct seen {
	uint32_t last_seq, sum_appended;
	uint32_t faulted;  /* summaries with PM_STORE_F_IO_FAULT */
	int cleared;       /* status 0, appended 0 after a fault: the recovery doorbell */
};

struct logscan {
	uint64_t n, first, last;
	uint32_t gaps, lost;
	int bad;           /* iterator errors, seq breaks, or records not labeled SYNTH */
};

static void qname(char *out, size_t len, const char *tag)
{
	snprintf(out, len, "/Plant_Queue_1_test_%ld_f%s", (long)getpid(), tag);
}

static void cpath(char *out, size_t len, const char *name, const char *ext)
{
	snprintf(out, len, "%s/%s%s", base, name, ext);
}

static mqd_t open_reader(const char *q)
{
	struct mq_attr a = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = (long)PM_MQ_MSGSIZE };

	return mq_open(q, O_RDONLY | O_CREAT, 0600, &a);
}

static int set_ctl(const char *name, const char *line)
{
	char p[1100];
	FILE *f;

	cpath(p, sizeof(p), name, ".ctl");
	f = fopen(p, "w");
	if (!f)
		return -1;
	fputs(line, f);
	return fclose(f);
}

static int ctl_empty(const char *name)
{
	char p[1100];
	struct stat sb;

	cpath(p, sizeof(p), name, ".ctl");
	return stat(p, &sb) == 0 && sb.st_size == 0;
}

/* 1 if <name>.err contains needle. */
static int err_has(const char *name, const char *needle)
{
	static char buf[65536];
	char p[1100];
	size_t n;
	FILE *f;

	cpath(p, sizeof(p), name, ".err");
	f = fopen(p, "r");
	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

/* plant-store-fault -S on <base>/<name>, stderr to <name>.err, faults from <name>.ctl. */
static pid_t spawn_store(const char *name, const char *q, const char *opt, const char *val)
{
	char dir[1100], err[1100], ctl[1100];
	const char *argv[10] = { store_bin, "-S", "-d", dir, "-q", q, opt, val, NULL };
	pid_t pid;

	cpath(dir, sizeof(dir), name, "");
	cpath(err, sizeof(err), name, ".err");
	cpath(ctl, sizeof(ctl), name, ".ctl");
	pid = fork();
	if (pid == 0) {
		int fd = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0644);

		if (fd < 0 || dup2(fd, 2) < 0 || unsetenv(HB_ENV) != 0 ||
		    setenv("PLOG_FAULT_FILE", ctl, 1) != 0)
			_exit(127);
		close(fd);
		execv(store_bin, (char *const *)argv);
		_exit(127);
	}
	return pid;
}

static void note(struct seen *s, const struct pm_mq_summary *m)
{
	s->last_seq = m->next_seq_lo;
	s->sum_appended += m->appended;
	if (m->store_status & PM_STORE_F_IO_FAULT)
		s->faulted++;
	else if (s->faulted && m->appended == 0)
		s->cleared = 1;
}

/* Drains summaries until next_seq >= seq and (needle NULL or in <name>.err). 1 met, 0 timed out. */
static int pump(mqd_t q, struct seen *s, const char *name, uint32_t seq, const char *needle, int ms)
{
	struct pm_mq_summary m;
	struct timespec ts;

	for (int i = 0; i < ms / 100; i++) {
		if (s->last_seq >= seq && (!needle || err_has(name, needle)))
			return 1;
		if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
			return 0;
		ts.tv_nsec += 100 * 1000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		if (mq_timedreceive(q, (char *)&m, sizeof(m), NULL, &ts) == (ssize_t)sizeof(m))
			note(s, &m);
	}
	return 0;
}

/* Keeps draining for ms, no condition (lets held time pass, or collects trailing doorbells). */
static void linger(mqd_t q, struct seen *s, int ms)
{
	pump(q, s, "", UINT32_MAX, NULL, ms);
}

/* Exit code of pid (128+sig if killed), or -1 if still running after ms. Drains q meanwhile. */
static int wait_exit(pid_t pid, mqd_t q, struct seen *s, int ms)
{
	int status;

	for (int i = 0; i < ms / 100; i++) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid) {
			linger(q, s, 200);  /* anything sent just before exit */
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		}
		if (r < 0)
			return -1;
		linger(q, s, 100);
	}
	kill(pid, SIGKILL);
	waitpid(pid, &status, 0);
	return -1;
}

static void scan(const char *name, struct logscan *ls)
{
	char dir[1100];
	struct plog_iter *it;
	struct plog_rec r;
	int rc;

	memset(ls, 0, sizeof(*ls));
	cpath(dir, sizeof(dir), name, "");
	it = plog_iter_open(dir, 0);
	if (!it) {
		ls->bad = 1000;
		return;
	}
	while ((rc = plog_iter_next(it, &r)) != 0) {
		if (rc < 0) {
			ls->bad++;
			continue;
		}
		if ((ls->n && r.seq != ls->last + 1) || !(r.agg.flags & PS_F_SYNTH))
			ls->bad++;  /* flags sits at the same offset in every payload */
		if (!ls->n)
			ls->first = r.seq;
		if (r.flags & PLOG_F_GAP) {
			ls->gaps++;
			ls->lost += r.gap.lost;
		}
		ls->last = r.seq;
		ls->n++;
	}
	plog_iter_close(it);
}

/* -b 64 = 2 records/segment. One ENOSPC once seg-0 and seg-2 are sealed: seg-0 goes, nothing is lost. */
static int test_enospc(void)
{
	struct seen s = { 0 };
	struct logscan ls;
	struct stat sb;
	char q[64], seg0[1100];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "enospc");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	pid = spawn_store("enospc", q, "-b", "64");
	REQUIRE(pid > 0);
	CHECK(pump(r, &s, "enospc", 6, NULL, FAULT_MS));
	CHECK(set_ctl("enospc", "pwrite ENOSPC 1\n") == 0);
	CHECK(pump(r, &s, "enospc", 0, "LOG_ROTATE deleted=1 first_seq=0 reason=enospc", FAULT_MS));
	CHECK(ctl_empty("enospc"));
	CHECK(pump(r, &s, "enospc", s.last_seq + 2, NULL, FAULT_MS));
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, r, &s, TIMEOUT_MS) == 0);
	CHECK(!err_has("enospc", "STORAGE_FAULT") && s.faulted == 0);
	CHECK(s.sum_appended == s.last_seq);
	cpath(seg0, sizeof(seg0), "enospc", "/seg-0000000000000000.plog");
	CHECK(stat(seg0, &sb) != 0 && errno == ENOENT);
	scan("enospc", &ls);
	CHECK(ls.first == 2 && ls.last + 1 == s.last_seq && !ls.gaps && !ls.bad);
	CHECK(mq_close(r) == 0);
	return 0;
}

/* EIO for a few seconds: nothing written, IO_FAULT doorbells, then an in-order drain. */
static int test_eio(void)
{
	struct seen s = { 0 };
	struct logscan ls;
	uint32_t held_at;
	char q[64];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "eio");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	pid = spawn_store("eio", q, NULL, NULL);
	REQUIRE(pid > 0);
	CHECK(pump(r, &s, "eio", 3, NULL, FAULT_MS));
	CHECK(set_ctl("eio", "pwrite EIO\n") == 0);
	CHECK(pump(r, &s, "eio", 0, "STORAGE_FAULT err=EIO", FAULT_MS));
	held_at = s.last_seq;
	linger(r, &s, 3000);
	CHECK(s.faulted >= 1);  /* after linger: the line is logged before the doorbell is sent */
	CHECK(s.last_seq == held_at);  /* held, not written */
	CHECK(set_ctl("eio", "") == 0);
	CHECK(pump(r, &s, "eio", 0, "STORAGE_RECOVERED", FAULT_MS));
	linger(r, &s, 2500);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, r, &s, TIMEOUT_MS) == 0);
	CHECK(s.cleared && s.last_seq > held_at + 3);
	CHECK(s.sum_appended == s.last_seq);
	scan("eio", &ls);
	CHECK(ls.first == 0 && ls.last + 1 == s.last_seq && !ls.gaps && !ls.bad);
	CHECK(mq_close(r) == 0);
	return 0;
}

/* -H 3: the hold fills, later ticks are counted, recovery writes one SYNTH GAP for them. */
static int test_holdfull(void)
{
	struct seen s = { 0 };
	struct logscan ls;
	char q[64];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "holdfull");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	pid = spawn_store("holdfull", q, "-H", "3");
	REQUIRE(pid > 0);
	CHECK(pump(r, &s, "holdfull", 2, NULL, FAULT_MS));
	CHECK(set_ctl("holdfull", "pwrite EIO\n") == 0);
	CHECK(pump(r, &s, "holdfull", 0, "STORAGE_HOLD_FULL cap=3", FAULT_MS));
	linger(r, &s, 3000);  /* a few more ticks dropped */
	CHECK(set_ctl("holdfull", "") == 0);
	CHECK(pump(r, &s, "holdfull", 0, "STORAGE_RECOVERED", FAULT_MS));
	linger(r, &s, 2500);
	CHECK(kill(pid, SIGTERM) == 0);
	CHECK(wait_exit(pid, r, &s, TIMEOUT_MS) == 0);
	CHECK(s.sum_appended == s.last_seq);
	scan("holdfull", &ls);
	CHECK(ls.gaps == 1 && ls.lost >= 2);
	CHECK(ls.first == 0 && ls.last + 1 == s.last_seq && !ls.bad);
	CHECK(mq_close(r) == 0);
	return 0;
}

/* -i 1 with fdatasync failing from the start: flag, journal line, exit 2. */
static int test_fsync(void)
{
	struct seen s = { 0 };
	char q[64];
	mqd_t r;
	pid_t pid;

	qname(q, sizeof(q), "fsync");
	r = open_reader(q);
	REQUIRE(r != (mqd_t)-1);
	REQUIRE(set_ctl("fsync", "fdatasync EIO\n") == 0);  /* startup only fsyncs, so it still starts */
	pid = spawn_store("fsync", q, "-i", "1");
	REQUIRE(pid > 0);
	CHECK(wait_exit(pid, r, &s, FAULT_MS) == 2);
	CHECK(s.faulted >= 1);
	CHECK(err_has("fsync", "STORAGE_FAULT op=fdatasync err=EIO"));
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
	static const char *const tags[] = { "enospc", "eio", "holdfull", "fsync" };
	const char *tmp = getenv("TMPDIR");
	char q[64];

	if (argc != 2) {
		fprintf(stderr, "usage: %s <plant-store-fault>\n", argv[0]);
		return 2;
	}
	store_bin = argv[1];
	snprintf(base, sizeof(base), "%s/storefault.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_enospc();
	test_eio();
	test_holdfull();
	test_fsync();
	for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
		qname(q, sizeof(q), tags[i]);
		if (mq_unlink(q) != 0 && errno != ENOENT)
			perror(q);
	}
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_store_fault");
}
