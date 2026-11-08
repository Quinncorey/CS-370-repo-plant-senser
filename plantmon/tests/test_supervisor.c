/* test_supervisor.c: plant-supervisor under scripted fake children (no sensor data)
 *
 * usage: test_supervisor <plant-supervisor> <fake_child>
 * Runs the real supervisor binary with -W (no watchdog), a private -r ring name, and
 * its stderr on a pipe. Every line is kept with the CLOCK_MONOTONIC ms it was read
 * at; cases search that history, so lines arriving in an unexpected order aren't lost.
 * The children inherit the same stderr, so pipe EOF after a clean stop means no
 * process from the run is left holding it: the orphan check.
 * Cases 1, 2, 5 run at real timing: they measure eval #4's 6 s and the clean stop.
 */
#define _GNU_SOURCE  /* pipe2 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"

#define MAX_LINES  4096
#define LINE_LEN   192
#define START_MS   5000    /* spawn + beat 0; generous for ASan */
#define RESTART_MS 6000    /* eval #4: a killed or stopped child beats again within 6 s */
#define STOP_MS    20000   /* clean stop: one child needs the full 5 s grace + SIGKILL */
#define PREFIX     "plant-supervisor: "

struct logline {
	int64_t t_ms;
	char s[LINE_LEN];
};

struct run {
	pid_t pid;            /* the supervisor; 0: not started or reaped */
	int fd;               /* read end of its stderr; -1: none */
	size_t n;             /* lines kept in lines[] */
	char part[LINE_LEN];  /* a line still waiting for its '\n' */
	size_t plen;
	int eof, overflow;
};

static const char *sup_bin, *child_bin;
static struct logline lines[MAX_LINES];  /* one run at a time */
static char ring_name[64];

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void keep_line(struct run *r, int64_t t)
{
	if (r->n == MAX_LINES) {
		r->overflow = 1;
	} else {
		memcpy(lines[r->n].s, r->part, r->plen);
		lines[r->n].s[r->plen] = '\0';
		lines[r->n++].t_ms = t;
	}
	r->plen = 0;
}

/* Waits until deadline for supervisor output and keeps the complete lines.
 * 1: read something (maybe no full line yet). 0: deadline or EOF. -1: error. */
static int read_more(struct run *r, int64_t deadline)
{
	struct pollfd pfd = { .fd = r->fd, .events = POLLIN };
	char buf[4096];
	int64_t left = deadline - now_ms(), t;
	ssize_t n, i;
	int pr;

	if (r->eof)
		return 0;
	pr = poll(&pfd, 1, left > 0 ? (int)left : 0);
	if (pr < 0 && errno != EINTR) {
		perror("test_supervisor: poll");
		return -1;
	}
	if (pr <= 0)
		return pr < 0;  /* EINTR: try again */
	n = read(r->fd, buf, sizeof(buf));
	if (n < 0) {
		if (errno == EINTR)
			return 1;
		perror("test_supervisor: read");
		return -1;
	}
	if (n == 0) {
		r->eof = 1;
		return 0;
	}
	t = now_ms();
	for (i = 0; i < n; i++) {
		if (buf[i] == '\n')
			keep_line(r, t);
		else if (r->plen < LINE_LEN - 1)
			r->part[r->plen++] = buf[i];
	}
	return 1;
}

/* Index of the first kept supervisor line at or after from that starts with want
 * (after the "plant-supervisor: " prefix), or -1. Reads nothing new. */
static long seen(const struct run *r, size_t from, const char *want)
{
	size_t i;

	for (i = from; i < r->n; i++)
		if (strncmp(lines[i].s, PREFIX, strlen(PREFIX)) == 0 &&
		    strncmp(lines[i].s + strlen(PREFIX), want, strlen(want)) == 0)
			return (long)i;
	return -1;
}

/* Like seen, but reads for up to timeout_ms for the line to show up. */
static long find(struct run *r, size_t from, const char *want, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;
	long i;

	while ((i = seen(r, from, want)) < 0)
		if (read_more(r, deadline) <= 0) {
			fprintf(stderr, "test_supervisor: no '%s' within %d ms\n", want, timeout_ms);
			return -1;
		}
	return i;
}

/* The pid=N on line i, or -1. */
static pid_t pid_at(long i)
{
	const char *p = strstr(lines[i].s, "pid=");

	return p ? (pid_t)strtol(p + 4, NULL, 10) : -1;
}

/* "name <fake_child> mode" for one -c flag. */
static void spec(char *buf, size_t len, const char *name, const char *mode)
{
	snprintf(buf, len, "%s %s %s", name, child_bin, mode);
}

/* The in_s=N on line i, or -1. */
static long in_s_at(long i)
{
	const char *p = strstr(lines[i].s, "in_s=");

	return p ? strtol(p + 5, NULL, 10) : -1;
}

/* Open fds of pid, counted from /proc/<pid>/fd; -1 on error. */
static int count_fds(pid_t pid)
{
	char path[64];
	struct dirent *e;
	DIR *d;
	int n = 0;

	snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
	d = opendir(path);
	if (!d) {
		perror("test_supervisor: opendir");
		return -1;
	}
	errno = 0;
	while ((e = readdir(d)) != NULL)
		if (e->d_name[0] != '.')
			n++;
	if (errno != 0) {
		perror("test_supervisor: readdir");
		n = -1;
	}
	if (closedir(d) != 0) {
		perror("test_supervisor: closedir");
		n = -1;
	}
	return n;
}

static int start_sup(struct run *r, char *const argv[])
{
	int p[2];

	if (pipe2(p, O_CLOEXEC) != 0) {
		perror("test_supervisor: pipe2");
		return -1;
	}
	r->pid = fork();
	if (r->pid < 0) {
		perror("test_supervisor: fork");
		r->pid = 0;
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (r->pid == 0) {
		if (dup2(p[1], STDERR_FILENO) >= 0)  /* dup2 clears CLOEXEC on fd 2 */
			execv(sup_bin, argv);
		_exit(127);
	}
	close(p[1]);
	r->fd = p[0];
	return 0;
}

/* Waits up to timeout_ms for the supervisor to exit, draining its log meanwhile
 * (a full pipe would block it). 0: reaped, *status set. -1: timeout or error. */
static int reap_sup(struct run *r, int timeout_ms, int *status)
{
	const struct timespec tick = { 0, 10 * 1000 * 1000 };
	int64_t deadline = now_ms() + timeout_ms;
	pid_t w;

	for (;;) {
		w = waitpid(r->pid, status, WNOHANG);
		if (w == r->pid) {
			r->pid = 0;
			return 0;
		}
		if (w < 0) {
			perror("test_supervisor: waitpid");
			return -1;
		}
		if (now_ms() >= deadline) {
			fprintf(stderr, "test_supervisor: supervisor still running after %d ms\n", timeout_ms);
			return -1;
		}
		if (r->eof)
			(void)nanosleep(&tick, NULL);
		else if (read_more(r, now_ms() + 50) < 0)
			return -1;
	}
}

/* SIGTERM, exit 0 within STOP_MS, "EXIT clean", then pipe EOF: no orphans. */
static int stop_clean(struct run *r)
{
	int64_t deadline;
	int status;

	REQUIRE(kill(r->pid, SIGTERM) == 0);
	REQUIRE(reap_sup(r, STOP_MS, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	deadline = now_ms() + 2000;
	while (read_more(r, deadline) > 0)
		;
	CHECK(r->eof);  /* every child is gone, or one still holds our stderr */
	CHECK(seen(r, 0, "EXIT clean") >= 0);
	return 0;
}

/* After every case. If the case bailed out with the supervisor still up, SIGKILL it
 * and every child it spawned without logging an EXIT, so nothing outlives the case. */
static void end_run(struct run *r)
{
	char want[48];
	int status;
	size_t i;

	if (r->pid > 0) {
		if (kill(r->pid, SIGKILL) != 0 || waitpid(r->pid, &status, 0) != r->pid)
			perror("test_supervisor: kill supervisor");
		r->pid = 0;
		while (read_more(r, now_ms() + 100) > 0)
			;
		for (i = 0; i < r->n; i++) {
			if (seen(r, i, "SPAWN ") != (long)i)
				continue;
			snprintf(want, sizeof(want), "pid=%d ", (int)pid_at((long)i));
			for (size_t j = i + 1; j < r->n; j++)
				if (seen(r, j, "EXIT ") == (long)j && strstr(lines[j].s, want))
					goto next;
			(void)kill(pid_at((long)i), SIGKILL);
next:			;
		}
	}
	CHECK(!r->overflow);
	if (r->fd >= 0 && close(r->fd) != 0)
		perror("test_supervisor: close");
	r->fd = -1;
}

/* Waits for "SPAWN <name>" at or after from, then that pid's first beat. Returns the
 * pid, or -1. *at gets the BEAT0 line's index. */
static pid_t wait_started(struct run *r, size_t from, const char *name, int timeout_ms, long *at)
{
	char want[64];
	pid_t pid;
	long i;

	snprintf(want, sizeof(want), "SPAWN %s ", name);
	if ((i = find(r, from, want, timeout_ms)) < 0 || (pid = pid_at(i)) <= 0)
		return -1;
	snprintf(want, sizeof(want), "BEAT0 %s pid=%d ", name, (int)pid);
	if ((i = find(r, (size_t)i, want, timeout_ms)) < 0)
		return -1;
	if (at)
		*at = i;
	return pid;
}

/* 1: kill -9 a child -> RESTART reason=signal, a new pid beating within 6 s;
 * the other child is not touched. */
static int case_kill9(struct run *r)
{
	char a[256], b[256];
	char *argv[] = { "plant-supervisor", "-W", "-r", ring_name, "-c", a, "-c", b, NULL };
	pid_t a1, a2, b1;
	size_t mark;
	int64_t t0;
	long i;

	spec(a, sizeof(a), "a", "beat");
	spec(b, sizeof(b), "b", "beat");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE((a1 = wait_started(r, 0, "a", START_MS, NULL)) > 0);
	REQUIRE((b1 = wait_started(r, 0, "b", START_MS, NULL)) > 0);

	mark = r->n;
	t0 = now_ms();
	REQUIRE(kill(a1, SIGKILL) == 0);
	REQUIRE((i = find(r, mark, "RESTART a reason=signal sig=9 ", RESTART_MS)) >= 0);
	REQUIRE((a2 = wait_started(r, (size_t)i, "a", RESTART_MS, &i)) > 0);
	CHECK(a2 != a1);
	CHECK(lines[i].t_ms - t0 <= RESTART_MS);
	CHECK(seen(r, mark, "RESTART b ") < 0);
	CHECK(kill(b1, 0) == 0);
	return stop_clean(r);
}

/* 2: SIGSTOP a child -> SILENT after 5 s of no beats, SIGKILL, RESTART
 * reason=heartbeat, a new pid beating within 6 s of the stop. */
static int case_sigstop(struct run *r)
{
	char a[256], want[64];
	char *argv[] = { "plant-supervisor", "-W", "-r", ring_name, "-c", a, NULL };
	pid_t a1, a2;
	size_t mark;
	int64_t t0;
	long i;

	spec(a, sizeof(a), "a", "beat");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE((a1 = wait_started(r, 0, "a", START_MS, NULL)) > 0);

	mark = r->n;
	t0 = now_ms();
	REQUIRE(kill(a1, SIGSTOP) == 0);
	REQUIRE((i = find(r, mark, "SILENT a ", RESTART_MS)) >= 0);
	/* The last beat was at most 1 s before the stop, so silence ends 4-5 s after it. */
	CHECK(lines[i].t_ms - t0 >= 3900);
	snprintf(want, sizeof(want), "EXIT a pid=%d signal=9", (int)a1);
	REQUIRE(find(r, (size_t)i, want, RESTART_MS) >= 0);
	REQUIRE((i = find(r, (size_t)i, "RESTART a reason=heartbeat ", RESTART_MS)) >= 0);
	REQUIRE((a2 = wait_started(r, (size_t)i, "a", RESTART_MS, &i)) > 0);
	CHECK(a2 != a1);
	CHECK(lines[i].t_ms - t0 <= RESTART_MS);
	return stop_clean(r);
}

/* 5: SIGTERM the supervisor -> children stopped in reverse start order (d, s, a),
 * the stubborn one SIGKILLed after its 5 s grace, exit 0, no orphans. */
static int case_shutdown(struct run *r)
{
	char a[256], s[256], d[256], want[64];
	char *argv[] = { "plant-supervisor", "-W", "-r", ring_name,
			 "-c", a, "-c", s, "-c", d, NULL };
	pid_t pa, ps, pd;
	long ea, es, ed, kill_s;
	size_t mark;

	spec(a, sizeof(a), "a", "beat");
	spec(s, sizeof(s), "s", "stubborn");
	spec(d, sizeof(d), "d", "silent");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE((pa = wait_started(r, 0, "a", START_MS, NULL)) > 0);
	REQUIRE((ps = wait_started(r, 0, "s", START_MS, NULL)) > 0);  /* SIG_IGN is set by now */
	REQUIRE((ea = find(r, 0, "SPAWN d ", START_MS)) >= 0 && (pd = pid_at(ea)) > 0);

	mark = r->n;
	if (stop_clean(r) != 0)
		return -1;
	snprintf(want, sizeof(want), "EXIT d pid=%d ", (int)pd);
	ed = seen(r, mark, want);
	snprintf(want, sizeof(want), "STOP_TIMEOUT s pid=%d ", (int)ps);
	kill_s = seen(r, mark, want);
	snprintf(want, sizeof(want), "EXIT s pid=%d signal=9", (int)ps);
	es = seen(r, mark, want);
	snprintf(want, sizeof(want), "EXIT a pid=%d status=0", (int)pa);
	ea = seen(r, mark, want);
	CHECK(ed >= 0 && kill_s > ed && es > kill_s && ea > es);
	CHECK(lines[es].t_ms - lines[ed].t_ms >= 4900);  /* s got its full 5 s grace */
	CHECK(kill(pa, 0) != 0 && errno == ESRCH);
	CHECK(kill(ps, 0) != 0 && errno == ESRCH);
	CHECK(kill(pd, 0) != 0 && errno == ESRCH);
	return 0;
}

/* 3: a child that never beats is killed when the first-beat limit runs out: 60 s,
 * scaled to 3 s by -T 20 (above the 1 s floor, so this tests the scaling). */
static int case_first_beat(struct run *r)
{
	char a[256], d[256];
	char *argv[] = { "plant-supervisor", "-W", "-T", "20", "-r", ring_name,
			 "-c", a, "-c", d, NULL };
	pid_t pa, pd;
	long sp, i;

	spec(a, sizeof(a), "a", "beat");
	spec(d, sizeof(d), "d", "silent");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE(find(r, 0, "TEST_TIMING divisor=20", START_MS) >= 0);
	REQUIRE((pa = wait_started(r, 0, "a", START_MS, NULL)) > 0);
	REQUIRE((sp = find(r, 0, "SPAWN d ", START_MS)) >= 0 && (pd = pid_at(sp)) > 0);

	REQUIRE((i = find(r, (size_t)sp, "SILENT d ", 5000)) >= 0);
	CHECK(lines[i].t_ms - lines[sp].t_ms >= 2950);
	CHECK(lines[i].t_ms - lines[sp].t_ms <= 4000);
	CHECK(seen(r, (size_t)sp, "BEAT0 d ") < 0);
	REQUIRE((i = find(r, (size_t)i, "RESTART d reason=heartbeat ", RESTART_MS)) >= 0);
	REQUIRE((i = find(r, (size_t)i, "SPAWN d ", RESTART_MS)) >= 0);
	CHECK(pid_at(i) != pd);
	CHECK(seen(r, 0, "RESTART a ") < 0);
	CHECK(kill(pa, 0) == 0);
	return stop_clean(r);
}

/* 4: a crash-looping child at -T 100. RESTART in_s runs 0,1,2,4,8,16,30,30,30 and
 * each real gap is in_s * 10 ms; the 10th failure logs GIVE_UP and in_s=600; the
 * next try comes 6 s later (10 min / 100) and is still given up. The other child
 * is never touched. */
static const long crash_in_s[] = { 0, 1, 2, 4, 8, 16, 30, 30, 30, 600 };
#define N_CRASH (sizeof(crash_in_s) / sizeof(crash_in_s[0]))

static int case_crash_loop(struct run *r)
{
	char a[256], b[256];
	char *argv[] = { "plant-supervisor", "-W", "-T", "100", "-r", ring_name,
			 "-c", a, "-c", b, NULL };
	long rs[N_CRASH], sp, gi, i;
	size_t k, from = 0;
	int64_t gap;
	pid_t pa;

	spec(a, sizeof(a), "a", "beat");
	spec(b, sizeof(b), "b", "exit 1 1");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE(find(r, 0, "TEST_TIMING divisor=100", START_MS) >= 0);
	REQUIRE((pa = wait_started(r, 0, "a", START_MS, NULL)) > 0);

	for (k = 0; k < N_CRASH; k++) {
		REQUIRE((rs[k] = find(r, from, "RESTART b reason=exit status=1 ", RESTART_MS)) >= 0);
		CHECK(in_s_at(rs[k]) == crash_in_s[k]);
		if (k + 1 == N_CRASH)
			break;
		REQUIRE((sp = find(r, (size_t)rs[k], "SPAWN b ", RESTART_MS)) >= 0);
		gap = lines[sp].t_ms - lines[rs[k]].t_ms;
		CHECK(gap >= crash_in_s[k] * 10 - 20);   /* read times: a few ms of slack */
		CHECK(gap <= crash_in_s[k] * 10 + 250);
		from = (size_t)sp + 1;
	}
	gi = seen(r, 0, "GIVE_UP b ");
	CHECK(gi > rs[N_CRASH - 2] && gi < rs[N_CRASH - 1]);  /* on the 10th, not before */

	REQUIRE((sp = find(r, (size_t)rs[N_CRASH - 1], "SPAWN b ", 8000)) >= 0);
	gap = lines[sp].t_ms - lines[rs[N_CRASH - 1]].t_ms;
	CHECK(gap >= 5900 && gap <= 6500);
	REQUIRE((i = find(r, (size_t)sp, "RESTART b ", RESTART_MS)) >= 0);
	CHECK(in_s_at(i) == 600);
	CHECK(seen(r, 0, "RESTART a ") < 0);
	CHECK(kill(pa, 0) == 0);
	return stop_clean(r);
}

/* 6: no fd growth over 100 kill -9 restarts. At -T 10000 the healthy mark is 30 ms;
 * each child runs 50 ms first, so every restart is immediate and GIVE_UP never fires. */
#define FD_RESTARTS 100

static int case_fd_churn(struct run *r)
{
	char a[256];
	char *argv[] = { "plant-supervisor", "-W", "-T", "10000", "-r", ring_name, "-c", a, NULL };
	const struct timespec healthy = { 0, 50 * 1000 * 1000 };
	int k, fds0, fds, restarts = 0, delayed = 0;
	pid_t pid;
	long i;
	size_t j;

	spec(a, sizeof(a), "a", "beat");
	REQUIRE(start_sup(r, argv) == 0);
	REQUIRE((pid = wait_started(r, 0, "a", START_MS, &i)) > 0);
	REQUIRE((fds0 = count_fds(r->pid)) > 0);
	for (k = 0; k < FD_RESTARTS; k++) {
		(void)nanosleep(&healthy, NULL);
		REQUIRE(kill(pid, SIGKILL) == 0);
		REQUIRE((pid = wait_started(r, (size_t)i + 1, "a", RESTART_MS, &i)) > 0);
	}
	REQUIRE((fds = count_fds(r->pid)) >= 0);
	if (fds != fds0)
		fprintf(stderr, "test_supervisor: supervisor fds %d before, %d after\n", fds0, fds);
	CHECK(fds == fds0);
	for (j = 0; j < r->n; j++)
		if (seen(r, j, "RESTART a ") == (long)j) {
			restarts++;
			delayed += in_s_at((long)j) != 0;
		}
	CHECK(restarts == FD_RESTARTS);
	CHECK(delayed == 0);
	CHECK(seen(r, 0, "GIVE_UP ") < 0);
	return stop_clean(r);
}

static void run_case(const char *name, int (*fn)(struct run *))
{
	struct run r = { .fd = -1 };
	int before = check_failures;
	int64_t t0 = now_ms();
	size_t i;

	(void)fn(&r);
	end_run(&r);
	if (check_failures != before)
		for (i = 0; i < r.n; i++)
			fprintf(stderr, "  [%lld] %s\n", (long long)(lines[i].t_ms - t0), lines[i].s);
	printf("  %s: %s (%lld ms)\n", name, check_failures == before ? "ok" : "FAILED",
	       (long long)(now_ms() - t0));
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: test_supervisor <plant-supervisor> <fake_child>\n");
		return 2;
	}
	sup_bin = argv[1];
	child_bin = argv[2];
	snprintf(ring_name, sizeof(ring_name), "/plantmon-test-sup-%d", (int)getpid());

	run_case("1 kill -9", case_kill9);
	run_case("2 SIGSTOP", case_sigstop);
	run_case("3 first beat", case_first_beat);
	run_case("4 crash loop", case_crash_loop);
	run_case("5 shutdown", case_shutdown);
	run_case("6 fd churn", case_fd_churn);
	CHECK_DONE("test_supervisor");
}
