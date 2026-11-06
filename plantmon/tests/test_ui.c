/* test_ui.c: plant-ui end to end against fake_analyzer (FAKE data), off-Pi
 *
 * usage: test_ui <plant-ui> <fake_analyzer>
 * The test plays the supervisor: it runs the real plant-ui with -n (LED dry run) and
 * -T 100 (TEST ONLY: 1.5 s silence), its stderr on a pipe and a heartbeat socketpair
 * on PLANTMON_HB_FD. Every log line is kept with the ms it arrived; "LED on/off" lines
 * are only timestamped and counted (FAST logs 10 a second). Every beat is checked
 * (magic, pid), and the largest gap between beats must stay under 2.5 s through
 * backoff, silence and reconnects, so neither worker ever looks hung. All waiting
 * goes through pump()/find(), which keep reading, so beats are timed as sent.
 * After exit, EOF on both the pipe and the socket: nothing of plant-ui is left.
 */
#define _GNU_SOURCE  /* pipe2, mkdtemp */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"

#define MAX_LINES  2048
#define LINE_LEN   192
#define MAX_ONS    4096
#define START_MS   5000    /* exec + beat 0; generous for ASan and valgrind */
#define PREFIX     "plant-ui: "

struct run {
	pid_t pid;                 /* plant-ui; 0: not started or reaped */
	int log_fd, hb_fd;         /* our ends; -1: none */
	size_t n;                  /* lines kept */
	char part[LINE_LEN];
	size_t plen;
	int log_eof, hb_eof, overflow, bad_beat;
	unsigned beats;
	int64_t first_beat, last_beat, max_gap;
	size_t n_on;
	int64_t on_at[MAX_ONS];    /* when each "LED on" arrived */
};

static struct { int64_t t; char s[LINE_LEN]; } lines[MAX_LINES];
static const char *ui_bin, *fake_bin;
static char dir[] = "/tmp/tui-XXXXXX";   /* short: sun_path is 108 B */
static char sock[64], fake_log[64];

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void keep_line(struct run *r, int64_t t)
{
	r->part[r->plen] = '\0';
	if (strcmp(r->part, PREFIX "LED on") == 0) {
		if (r->n_on < MAX_ONS)
			r->on_at[r->n_on++] = t;
		else
			r->overflow = 1;
	} else if (strcmp(r->part, PREFIX "LED off") != 0) {
		if (r->n < MAX_LINES) {
			memcpy(lines[r->n].s, r->part, r->plen + 1);
			lines[r->n++].t = t;
		} else {
			r->overflow = 1;
		}
	}
	r->plen = 0;
}

static void take_beats(struct run *r, int64_t t)
{
	struct hb_msg m;
	ssize_t n;

	while ((n = recv(r->hb_fd, &m, sizeof(m), MSG_DONTWAIT)) > 0) {
		if (n != sizeof(m) || m.magic != HB_MAGIC || m.pid != (uint32_t)r->pid)
			r->bad_beat = 1;
		if (r->beats == 0)
			r->first_beat = t;
		else if (t - r->last_beat > r->max_gap)
			r->max_gap = t - r->last_beat;
		r->last_beat = t;
		r->beats++;
	}
	if (n == 0)
		r->hb_eof = 1;
}

/* Waits until deadline for log lines or beats. 1: read something. 0: deadline,
 * or both at EOF. -1: error. */
static int read_more(struct run *r, int64_t deadline)
{
	struct pollfd p[2] = { { .fd = r->log_eof ? -1 : r->log_fd, .events = POLLIN },
	                       { .fd = r->hb_eof ? -1 : r->hb_fd, .events = POLLIN } };
	int64_t left = deadline - now_ms(), t;
	char buf[4096];
	ssize_t n;
	int pr;

	if (r->log_eof && r->hb_eof)
		return 0;
	pr = poll(p, 2, left > 0 ? (int)left : 0);
	if (pr < 0)
		return errno == EINTR ? 1 : (perror("test_ui: poll"), -1);
	if (pr == 0)
		return 0;
	t = now_ms();
	if (p[1].revents)
		take_beats(r, t);
	if (p[0].revents) {
		n = read(r->log_fd, buf, sizeof(buf));
		if (n < 0 && errno != EINTR) {
			perror("test_ui: read");
			return -1;
		}
		if (n == 0)
			r->log_eof = 1;
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] == '\n')
				keep_line(r, t);
			else if (r->plen < LINE_LEN - 1)
				r->part[r->plen++] = buf[i];
		}
	}
	return 1;
}

/* Keeps reading for ms (the only way this test waits). */
static void pump(struct run *r, int ms)
{
	int64_t deadline = now_ms() + ms;

	while (now_ms() < deadline && read_more(r, deadline) > 0)
		;
	if (now_ms() < deadline) {  /* both at EOF early: still wait out the time */
		int64_t left = deadline - now_ms();
		struct timespec ts = { left / 1000, (left % 1000) * 1000000L };

		nanosleep(&ts, NULL);
	}
}

/* Index of the first kept line at or after from that starts with want (after the
 * prefix), or -1. Reads nothing new. */
static long seen(const struct run *r, size_t from, const char *want)
{
	for (size_t i = from; i < r->n; i++)
		if (strncmp(lines[i].s, PREFIX, strlen(PREFIX)) == 0 &&
		    strncmp(lines[i].s + strlen(PREFIX), want, strlen(want)) == 0)
			return (long)i;
	return -1;
}

/* Like seen, but reads for up to timeout_ms for it to show up. */
static long find(struct run *r, size_t from, const char *want, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;
	long i;

	while ((i = seen(r, from, want)) < 0)
		if (read_more(r, deadline) <= 0) {
			fprintf(stderr, "test_ui: no '%s' within %d ms\n", want, timeout_ms);
			return -1;
		}
	return i;
}

/* Lines at or after from starting with want. */
static int count(const struct run *r, size_t from, const char *want)
{
	int c = 0;

	for (long i = seen(r, from, want); i >= 0; i = seen(r, (size_t)i + 1, want))
		c++;
	return c;
}

static pid_t cur_fake;   /* the running fake_analyzer, or 0; end_run kills it */

static int start_ui(struct run *r, const char *const *args)
{
	char *argv[12] = { (char *)ui_bin };
	int p[2], sp[2], n = 1;

	memset(r, 0, sizeof(*r));
	r->log_fd = r->hb_fd = -1;
	for (; *args && n < 11; args++)
		argv[n++] = (char *)*args;
	if (pipe2(p, O_CLOEXEC) != 0) {
		perror("test_ui: pipe2");
		return -1;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) != 0) {
		perror("test_ui: socketpair");
		close(p[0]);
		close(p[1]);
		return -1;
	}
	r->pid = fork();
	if (r->pid < 0) {
		perror("test_ui: fork");
		r->pid = 0;
		close(p[0]); close(p[1]); close(sp[0]); close(sp[1]);
		return -1;
	}
	if (r->pid == 0) {
		char env[16];
		int hb = dup(sp[1]);   /* dup clears CLOEXEC: plant-ui inherits this one */

		if (hb < 0 || dup2(p[1], STDERR_FILENO) < 0)
			_exit(127);
		snprintf(env, sizeof(env), "%d", hb);
		if (setenv(HB_ENV, env, 1) == 0)
			execv(ui_bin, argv);
		_exit(127);
	}
	close(p[1]);
	close(sp[1]);
	r->log_fd = p[0];
	r->hb_fd = sp[0];
	return 0;
}

/* Waits up to timeout_ms for beat 0. 0, or -1. */
static int wait_beat(struct run *r, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	while (r->beats == 0 && now_ms() < deadline && !(r->log_eof && r->hb_eof))
		if (read_more(r, deadline) < 0)
			break;
	return r->beats ? 0 : -1;
}

/* Waits up to timeout_ms for plant-ui to exit, still reading. 0, or -1. */
static int reap_ui(struct run *r, int timeout_ms, int *status)
{
	int64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		pid_t w = waitpid(r->pid, status, WNOHANG);

		if (w == r->pid) {
			r->pid = 0;
			return 0;
		}
		if (w < 0) {
			perror("test_ui: waitpid");
			return -1;
		}
		if (now_ms() >= deadline) {
			fprintf(stderr, "test_ui: plant-ui still running after %d ms\n", timeout_ms);
			return -1;
		}
		pump(r, 20);
	}
}

/* After exit: reads to EOF on both. 1 if both got there within 2 s. */
static int drained(struct run *r)
{
	int64_t deadline = now_ms() + 2000;

	while (read_more(r, deadline) > 0)
		;
	return r->log_eof && r->hb_eof;
}

static int file_has(const char *path, const char *needle)
{
	char buf[1024];
	FILE *f = fopen(path, "re");
	size_t n;

	if (!f)
		return 0;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return strstr(buf, needle) != NULL;
}

/* fake_analyzer on sock with steps (NULL-terminated, at most 8), up once its
 * "listening" line (printed after listen()) is in its log file. pid, or -1. While
 * it starts, r keeps being read, so beats stay timed as sent. */
static pid_t start_fake(struct run *r, const char *const *steps)
{
	char *argv[11] = { (char *)fake_bin, sock };
	int n = 2, fd;

	for (; *steps && n < 10; steps++)
		argv[n++] = (char *)*steps;
	fd = open(fake_log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	cur_fake = fork();
	if (cur_fake == 0) {
		dup2(fd, 2);
		execv(fake_bin, argv);
		_exit(127);
	}
	close(fd);
	if (cur_fake < 0)
		return cur_fake = 0, -1;
	for (int64_t end = now_ms() + 10000; now_ms() < end; pump(r, 10))
		if (file_has(fake_log, "listening"))
			return cur_fake;
	return -1;
}

/* SIGTERM and reap the fake. 0 if it exited 0 (which also removed the socket). */
static int stop_fake(void)
{
	int status;

	if (cur_fake <= 0 || kill(cur_fake, SIGTERM) != 0 || waitpid(cur_fake, &status, 0) != cur_fake)
		return -1;
	cur_fake = 0;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* After every case: nothing it started outlives it. */
static void end_run(struct run *r)
{
	if (r->pid > 0 && kill(r->pid, SIGKILL) == 0)
		waitpid(r->pid, NULL, 0);
	r->pid = 0;
	if (cur_fake > 0 && kill(cur_fake, SIGKILL) == 0)
		waitpid(cur_fake, NULL, 0);
	cur_fake = 0;
	if (r->log_fd >= 0)
		close(r->log_fd);
	if (r->hb_fd >= 0)
		close(r->hb_fd);
	r->log_fd = r->hb_fd = -1;
	unlink(sock);   /* a SIGKILLed fake can't remove it */
}

static int scenario(struct run *r)
{
	const char *args[] = { "-n", "-T", "100", "-s", sock, NULL };
	const char *script[] = { "water_soon+synth", "sleep:200", "bad", "short",
	                         "sleep:200", "probe", NULL };
	const char *ok[] = { "ok", NULL };
	int64_t t_probe;
	size_t ons;
	long i, j;
	int status;

	/* 1: no analyzer yet: beats, NOT_READY (not dark), one UNREACHABLE, then silent */
	REQUIRE(start_ui(r, args) == 0);
	REQUIRE(wait_beat(r, START_MS) == 0);
	CHECK(find(r, 0, "TEST_TIMING div=100 silent=1500ms", 1000) >= 0);
	CHECK(find(r, 0, "LED pattern=BLIP_2S", 1000) >= 0);
	REQUIRE((i = find(r, 0, "ANALYZER_SILENT", 4000)) >= 0);
	CHECK(find(r, (size_t)i, "LED pattern=FAST", 1000) >= 0);
	CHECK(count(r, 0, "ANALYZER_UNREACHABLE") == 1);   /* once per outage, not per retry */

	/* 2: pushes: SYNTH labels the log and the LED; bad ones are rejected; probe fault */
	j = (long)r->n;
	REQUIRE(start_fake(r, script) > 0);
	REQUIRE((i = find(r, (size_t)j, "ANALYZER_CONNECTED", 3000)) >= 0);
	CHECK(find(r, (size_t)i, "ANALYZER_RECOVERED", 1000) >= 0);
	REQUIRE((i = find(r, (size_t)i, "STATUS WATER_SOON (too dry) kind=SNAPSHOT [SYNTH]", 1000)) >= 0);
	CHECK(find(r, (size_t)i, "LED pattern=SLOW +label [SYNTH]", 1000) >= 0);
	CHECK(find(r, (size_t)i, "PUSH_REJECTED wrong magic (160 B)", 1000) >= 0);
	CHECK(find(r, (size_t)i, "PUSH_REJECTED wrong size (100 B)", 1000) >= 0);
	REQUIRE((i = find(r, (size_t)i, "STATUS SENSOR_FAULT (probe fault) kind=EVENT", 1000)) >= 0);
	CHECK(strstr(lines[i].s, "[SYNTH]") == NULL);      /* the label follows the newest push */
	CHECK(find(r, (size_t)i, "LED pattern=FAST", 1000) >= 0);
	t_probe = lines[i].t;
	ons = r->n_on;
	pump(r, 1000);
	CHECK(r->n_on - ons >= 4 && r->n_on - ons <= 6);   /* FAST = 5 Hz */

	/* 3: silence while connected: fault, reconnect, the fake replays: recovered */
	REQUIRE((j = find(r, (size_t)i, "ANALYZER_SILENT", 3000)) >= 0);
	if (lines[j].t - t_probe < 1400 || lines[j].t - t_probe > 2500)
		fprintf(stderr, "test_ui: silent after %lld ms\n", (long long)(lines[j].t - t_probe));
	CHECK(lines[j].t - t_probe >= 1400 && lines[j].t - t_probe <= 2500);
	CHECK(find(r, (size_t)j, "reconnecting after silence", 500) >= 0);
	CHECK(find(r, (size_t)j, "ANALYZER_CONNECTED", 1000) >= 0);
	CHECK(find(r, (size_t)j, "ANALYZER_RECOVERED", 1000) >= 0);

	/* 4: analyzer gone (one UNREACHABLE over many retries), then back */
	CHECK(stop_fake() == 0);
	j = (long)r->n;
	REQUIRE(find(r, (size_t)j, "ANALYZER_DISCONNECTED", 1000) >= 0);
	pump(r, 1000);
	CHECK(count(r, (size_t)j, "ANALYZER_UNREACHABLE") == 1);
	REQUIRE(start_fake(r, ok) > 0);
	REQUIRE((i = find(r, (size_t)j, "ANALYZER_CONNECTED", 2000)) >= 0);
	CHECK(find(r, (size_t)i, "STATUS OK kind=SNAPSHOT", 1000) >= 0);
	CHECK(find(r, (size_t)i, "LED pattern=BLIP_10S", 1000) >= 0);

	/* 5: clean stop: exit 0, EOF on both (nothing left), beats valid and steady */
	REQUIRE(kill(r->pid, SIGTERM) == 0);
	REQUIRE(reap_ui(r, 3000, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(drained(r));
	CHECK(seen(r, 0, "exit 0") >= 0);
	CHECK(!r->bad_beat && r->beats >= 5);
	if (r->max_gap >= 2500)
		fprintf(stderr, "test_ui: largest gap between beats %lld ms\n", (long long)r->max_gap);
	CHECK(r->max_gap < 2500);
	CHECK(!r->overflow);
	CHECK(stop_fake() == 0);
	return 0;
}

/* The supervisor goes away: the next beat gets EPIPE, plant-ui exits 0. */
static int supervisor_gone(struct run *r)
{
	const char *args[] = { "-n", "-s", sock, NULL };
	int status;

	REQUIRE(start_ui(r, args) == 0);
	REQUIRE(wait_beat(r, START_MS) == 0);
	REQUIRE(close(r->hb_fd) == 0);
	r->hb_fd = -1;
	r->hb_eof = 1;
	REQUIRE(find(r, 0, "supervisor gone; shutting down", 3000) >= 0);
	REQUIRE(reap_ui(r, 3000, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(drained(r));
	return 0;
}

/* Bad flags: exit 1 before anything starts. */
static int usage_errors(struct run *r)
{
	static char longp[120];
	const char *const cases[][3] = { { "-x", NULL }, { "-T", "0", NULL }, { "-s", longp, NULL } };
	int status;

	memset(longp, 'a', sizeof(longp) - 1);
	for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
		REQUIRE(start_ui(r, cases[k]) == 0);
		REQUIRE(reap_ui(r, 3000, &status) == 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 1);
		CHECK(r->beats == 0);
		end_run(r);
	}
	return 0;
}

static void run_case(const char *name, int (*fn)(struct run *))
{
	static struct run r;   /* static: on_at[] is 32 KB */
	int64_t t0 = now_ms();
	int before = check_failures;

	fn(&r);
	end_run(&r);
	printf("  %s: %s (%lld ms)\n", name, check_failures == before ? "ok" : "FAILED",
	       (long long)(now_ms() - t0));
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: test_ui <plant-ui> <fake_analyzer>\n");
		return 2;
	}
	ui_bin = argv[1];
	fake_bin = argv[2];
	signal(SIGPIPE, SIG_IGN);
	if (!mkdtemp(dir)) {
		perror("test_ui: mkdtemp");
		return 1;
	}
	snprintf(sock, sizeof(sock), "%s/a.sock", dir);
	snprintf(fake_log, sizeof(fake_log), "%s/fake.log", dir);
	run_case("scenario", scenario);
	run_case("supervisor gone", supervisor_gone);
	run_case("usage", usage_errors);
	unlink(fake_log);
	CHECK(rmdir(dir) == 0);
	CHECK_DONE("test_ui");
}
