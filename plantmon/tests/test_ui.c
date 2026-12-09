/* test_ui.c: plant-ui end to end against fake_analyzer (FAKE data), off-Pi
 *
 * usage: test_ui <plant-ui> <fake_analyzer> <webdir>
 * The test plays the supervisor: it runs the real plant-ui with -n (LED dry run) and
 * -T 100 (TEST ONLY: 1.5 s silence), its stderr on a pipe and a heartbeat socketpair
 * on PLANTMON_HB_FD; its dashboard on 127.0.0.1 with a kernel-picked port (-p 0), so
 * a test run never opens :8080 on a shared machine. Every log line is kept with the ms it arrived; "LED on/off" lines
 * are only timestamped and counted (FAST logs 10 a second). Every beat is checked
 * (magic, pid), and the largest gap between beats must stay under 2.5 s through
 * backoff, silence and reconnects, so neither worker ever looks hung. All waiting
 * goes through pump()/find(), which keep reading, so beats are timed as sent.
 * After exit, EOF on both the pipe and the socket: nothing of plant-ui is left.
 * The oled case runs -o against a plain file (frames, rate, SYNTH label, a tty that
 * appears late) and a pty whose other end closes (the Pico unplugged: OLED_LOST).
 */
#define _GNU_SOURCE  /* pipe2, mkdtemp */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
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
static char web_dir[512];
static int extra_fd[16], n_extra;        /* client sockets a case opened; end_run closes */

static int track(int fd)
{
	if (fd >= 0 && n_extra < (int)(sizeof(extra_fd) / sizeof(extra_fd[0])))
		extra_fd[n_extra++] = fd;
	return fd;
}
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
	char *argv[24] = { (char *)ui_bin };
	int p[2], sp[2], n = 1;

	memset(r, 0, sizeof(*r));
	r->log_fd = r->hb_fd = -1;
	for (; *args && n < 23; args++)
		argv[n++] = (char *)*args;
	if (*args) {
		fprintf(stderr, "test_ui: start_ui: too many arguments\n");
		return -1;
	}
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
	for (int k = 0; k < n_extra; k++)
		close(extra_fd[k]);
	n_extra = 0;
}

static int scenario(struct run *r)
{
	const char *args[] = { "-n", "-T", "100", "-s", sock, "-l", "127.0.0.1", "-p", "0", NULL };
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
	const char *args[] = { "-n", "-s", sock, "-l", "127.0.0.1", "-p", "0", NULL };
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

/* The dashboard's port, from "HTTP listening on 127.0.0.1 port N", or -1. */
static int http_port(struct run *r)
{
	long i = find(r, 0, "HTTP listening on ", 3000);
	const char *p = i >= 0 ? strstr(lines[i].s, " port ") : NULL;

	return p ? atoi(p + 6) : -1;
}

static int tcp_connect(int port, int rcvbuf)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
	                         .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (rcvbuf)
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	return track(fd);
}

/* Reads fd into out until EOF (or a reset), cap, or timeout_ms, pumping the run
 * meanwhile. 1: the server closed it. 0: it didn't. */
static int read_all(struct run *r, int fd, char *out, size_t cap, size_t *got, int timeout_ms)
{
	int64_t deadline = now_ms() + timeout_ms;

	out[*got] = '\0';
	while (now_ms() < deadline && *got < cap - 1) {
		ssize_t n = recv(fd, out + *got, cap - 1 - *got, MSG_DONTWAIT);

		if (n > 0) {
			*got += (size_t)n;
			out[*got] = '\0';
		} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
			return 1;
		} else {
			pump(r, 5);
		}
	}
	return 0;
}

/* One raw request on a new connection, the whole reply into out. Status, or -1. */
static int http_do(struct run *r, int port, const char *req, char *out, size_t cap)
{
	size_t got = 0;
	int fd = tcp_connect(port, 0), code = -1;

	out[0] = '\0';
	if (fd >= 0 && send(fd, req, strlen(req), MSG_NOSIGNAL) == (ssize_t)strlen(req) &&
	    read_all(r, fd, out, cap, &got, 3000))
		sscanf(out, "HTTP/1.1 %d", &code);
	return code;
}

static int get(struct run *r, int port, const char *path, char *out, size_t cap)
{
	char req[128];

	snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: t\r\n\r\n", path);
	return http_do(r, port, req, out, cap);
}

static const char *body_of(const char *resp)
{
	const char *b = strstr(resp, "\r\n\r\n");

	return b ? b + 4 : "";
}

/* 1 if body is exactly web_dir/name. */
static int same_as_file(const char *name, const char *body)
{
	static char want[65536];
	char path[600];
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "%s/%s", web_dir, name);
	if (!(f = fopen(path, "re")))
		return 0;
	n = fread(want, 1, sizeof(want) - 1, f);
	fclose(f);
	want[n] = '\0';
	return strlen(body) == n && memcmp(body, want, n) == 0;
}

struct sse {
	int fd;
	size_t len;
	char buf[65536], hit[4096];   /* hit: the message that matched */
};

/* Consumes SSE messages until one contains want; returns when it arrived (ms), or -1
 * on timeout or close. Counts keep-alives into *kas. */
static int64_t sse_wait(struct run *r, struct sse *s, const char *want, int timeout_ms, int *kas)
{
	int64_t deadline = now_ms() + timeout_ms;

	for (;;) {
		char *end;
		ssize_t n;

		while ((end = strstr(s->buf, "\n\n")) != NULL) {
			size_t used = (size_t)(end + 2 - s->buf);
			int match;

			*end = '\0';
			match = strstr(s->buf, want) != NULL;
			if (s->buf[0] == ':')
				(*kas)++;
			if (match) {   /* keep its start; the checks only need the first fields */
				size_t l = strlen(s->buf) < sizeof(s->hit) - 1 ? strlen(s->buf) : sizeof(s->hit) - 1;

				memcpy(s->hit, s->buf, l);
				s->hit[l] = '\0';
			}
			memmove(s->buf, end + 2, s->len - used + 1);
			s->len -= used;
			if (match)
				return now_ms();
		}
		if (now_ms() >= deadline)
			return -1;
		n = recv(s->fd, s->buf + s->len, sizeof(s->buf) - 1 - s->len, MSG_DONTWAIT);
		if (n > 0) {
			s->len += (size_t)n;
			s->buf[s->len] = '\0';
		} else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
			return -1;
		} else {
			pump(r, 5);
		}
	}
}

static int sse_open(struct sse *s, int port, int rcvbuf)
{
	static const char req[] = "GET /events HTTP/1.1\r\nHost: t\r\n\r\n";

	s->len = 0;
	s->buf[0] = '\0';
	s->fd = tcp_connect(port, rcvbuf);
	return s->fd >= 0 && send(s->fd, req, sizeof(req) - 1, MSG_NOSIGNAL) == (ssize_t)sizeof(req) - 1
	       ? 0 : -1;
}

static int dashboard(struct run *r)
{
	const char *args[] = { "-n", "-T", "100", "-s", sock, "-l", "127.0.0.1", "-p", "0",
	                       "-w", web_dir, NULL };
	const char *pushes[] = { "water_soon+synth", "sleep:300", "probe", NULL };
	const char *burst[] = { "burst:300", "water_now+synth", NULL };
	static char out[65536];
	static struct sse ev, slow;
	char big[3200];
	int64_t t0, t_soon, t_probe, t_sil;
	int port, fd, kas = 0, status;
	size_t got;
	long mark;

	REQUIRE(start_ui(r, args) == 0);
	REQUIRE(wait_beat(r, START_MS) == 0);
	REQUIRE((port = http_port(r)) > 0);
	CHECK(seen(r, 0, "WEB_FILE_MISSING") < 0);

	/* 1: the three files, byte for byte, with the type and the safety headers */
	CHECK(get(r, port, "/", out, sizeof(out)) == 200);
	CHECK(strstr(out, "Content-Type: text/html; charset=utf-8\r\n") != NULL);
	CHECK(strstr(out, "Content-Security-Policy: default-src 'self'\r\n") != NULL);
	CHECK(strstr(out, "Cache-Control: no-store\r\n") != NULL);
	CHECK(same_as_file("index.html", body_of(out)));
	CHECK(get(r, port, "/app.js", out, sizeof(out)) == 200 && strstr(out, "text/javascript"));
	CHECK(same_as_file("app.js", body_of(out)));
	CHECK(get(r, port, "/style.css", out, sizeof(out)) == 200 && strstr(out, "text/css"));
	CHECK(same_as_file("style.css", body_of(out)));
	CHECK(get(r, port, "/status.json", out, sizeof(out)) == 200);
	CHECK(strncmp(body_of(out), "{\"have_data\":false,", 19) == 0);

	/* 2: refusals */
	CHECK(get(r, port, "/../etc/passwd", out, sizeof(out)) == 404);
	CHECK(get(r, port, "/index.html", out, sizeof(out)) == 404);
	CHECK(http_do(r, port, "POST /status.json HTTP/1.1\r\n\r\n", out, sizeof(out)) == 405);
	CHECK(http_do(r, port, "HELLO\r\n\r\n", out, sizeof(out)) == 400);
	memset(big, 'a', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	memcpy(big, "GET / HTTP/1.1\r\nX: ", 19);
	CHECK(http_do(r, port, big, out, sizeof(out)) == 431);

	/* 3: half a request: closed at 5 s with nothing sent */
	REQUIRE((fd = tcp_connect(port, 0)) >= 0);
	REQUIRE(send(fd, "GET / HTTP/1.1\r\n", 16, MSG_NOSIGNAL) == 16);
	t0 = now_ms();
	got = 0;
	CHECK(read_all(r, fd, out, sizeof(out), &got, 8000) == 1 && got == 0);
	if (now_ms() - t0 < 4500 || now_ms() - t0 > 6500)
		fprintf(stderr, "test_ui: half request closed after %lld ms\n", (long long)(now_ms() - t0));
	CHECK(now_ms() - t0 >= 4500 && now_ms() - t0 <= 6500);
	CHECK(find(r, 0, "HTTP_TIMEOUT", 500) >= 0);

	/* 4: eight at once; the ninth is told 503 (it sends nothing, so the server's close
	 * can't turn into a reset that eats the reply); then there is room again */
	mark = (long)r->n;
	for (int k = 0; k < 8; k++)
		REQUIRE(tcp_connect(port, 0) >= 0);
	pump(r, 300);
	REQUIRE((fd = tcp_connect(port, 0)) >= 0);
	got = 0;
	CHECK(read_all(r, fd, out, sizeof(out), &got, 2000) == 1);
	CHECK(strncmp(out, "HTTP/1.1 503 ", 13) == 0);
	CHECK(find(r, (size_t)mark, "HTTP_BUSY", 500) >= 0);
	for (int k = 0; k < n_extra; k++)
		close(extra_fd[k]);
	n_extra = 0;
	pump(r, 300);
	CHECK(get(r, port, "/status.json", out, sizeof(out)) == 200);

	/* 5: SSE: snapshot + retry, pushes as they happen, silence, keep-alives */
	REQUIRE(sse_open(&ev, port, 0) == 0);
	CHECK(sse_wait(r, &ev, "retry: 2000\ndata: {\"have_data\":false", 2000, &kas) >= 0);
	REQUIRE(start_fake(r, pushes) > 0);
	REQUIRE((t_soon = sse_wait(r, &ev, "\"state_name\":\"WATER_SOON\"", 3000, &kas)) >= 0);
	CHECK(strstr(ev.hit, "\"flags\":1,") != NULL);              /* SYNTH reaches the page */
	REQUIRE((t_probe = sse_wait(r, &ev, "\"state_name\":\"SENSOR_FAULT\"", 2000, &kas)) >= 0);
	if (t_probe - t_soon < 250 || t_probe - t_soon > 700)
		fprintf(stderr, "test_ui: probe push %lld ms after the first\n", (long long)(t_probe - t_soon));
	CHECK(t_probe - t_soon >= 250 && t_probe - t_soon <= 700);  /* pushed, not polled */
	REQUIRE((t_sil = sse_wait(r, &ev, "\"analyzer_silent\":true", 3000, &kas)) >= 0);
	if (t_sil - t_probe < 1400 || t_sil - t_probe > 2500)
		fprintf(stderr, "test_ui: silent on the stream %lld ms after the probe push\n",
		        (long long)(t_sil - t_probe));
	CHECK(t_sil - t_probe >= 1400 && t_sil - t_probe <= 2500);
	kas = 0;
	sse_wait(r, &ev, "never matches", 1000, &kas);
	CHECK(kas >= 3);                                            /* every 150 ms at -T 100 */
	CHECK(stop_fake() == 0);

	/* 6: a dashboard that stops reading is dropped; the reading one keeps up */
	REQUIRE(sse_open(&slow, port, 1024) == 0);
	pump(r, 200);
	mark = (long)r->n;
	REQUIRE(start_fake(r, burst) > 0);
	CHECK(find(r, (size_t)mark, "HTTP_SSE_SLOW", 6000) >= 0);
	CHECK(sse_wait(r, &ev, "\"state_name\":\"WATER_NOW\"", 6000, &kas) >= 0);
	got = 0;
	CHECK(read_all(r, slow.fd, out, sizeof(out), &got, 5000) == 1);   /* EOF after its backlog */
	CHECK(stop_fake() == 0);

	/* 7: clean stop with everything above behind it */
	REQUIRE(kill(r->pid, SIGTERM) == 0);
	REQUIRE(reap_ui(r, 3000, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(drained(r));
	CHECK(!r->bad_beat);
	if (r->max_gap >= 2500)
		fprintf(stderr, "test_ui: largest gap between beats %lld ms\n", (long long)r->max_gap);
	CHECK(r->max_gap < 2500);
	CHECK(!r->overflow);
	return 0;
}

/* The whole of path (at most sizeof(buf) - 1 bytes) in a static buffer, or "". */
static const char *slurp(const char *path)
{
	static char buf[65536];
	FILE *f = fopen(path, "re");
	size_t n = 0;

	if (f) {
		n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
	}
	buf[n] = '\0';
	return buf;
}

/* Waits up to timeout_ms for needle in path, still reading plant-ui. 0, or -1. */
static int file_wait(struct run *r, const char *path, const char *needle, int timeout_ms)
{
	for (int64_t end = now_ms() + timeout_ms; now_ms() < end; pump(r, 50))
		if (strstr(slurp(path), needle))
			return 0;
	fprintf(stderr, "test_ui: '%s' not in %s after %d ms\n", needle, path, timeout_ms);
	return -1;
}

static int lines_in(const char *path)
{
	int n = 0;

	for (const char *p = slurp(path); *p; p++)
		n += *p == '\n';
	return n;
}

/* -o: one D1 line a second to the "tty" (a plain file here; the Pico parses the
 * lines, see pico/test_d1.c and tests/test_oled_text.c). WAITING before a push,
 * the state with its [SYNTH] label after one; a missing tty is logged once,
 * plant-ui keeps beating, and the tty is picked up when it appears. */
static int oled(struct run *r)
{
	char tty[80];
	const char *args[] = { "-n", "-T", "100", "-s", sock, "-l", "127.0.0.1", "-p", "0",
	                       "-o", tty, NULL };
	const char *script[] = { "water_soon+synth", NULL };
	int status, fd, before;
	long i;

	/* 1: a tty that is there: WAITING, then the pushed state with its label */
	snprintf(tty, sizeof(tty), "%s/tty", dir);
	REQUIRE((fd = open(tty, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) >= 0);
	close(fd);
	REQUIRE(start_ui(r, args) == 0);
	REQUIRE(wait_beat(r, START_MS) == 0);
	REQUIRE((i = find(r, 0, "OLED_OPEN", 2000)) >= 0);
	CHECK(strstr(lines[i].s, tty) != NULL);
	CHECK(file_wait(r, tty, "D1|WAITING||Waiting for analyzer|||\n", 2000) == 0);
	REQUIRE(start_fake(r, script) > 0);
	CHECK(file_wait(r, tty, "D1|WATER SOON|", 3000) == 0);
	CHECK(file_wait(r, tty, "[SYNTH]\n", 3000) == 0);
	before = lines_in(tty);
	pump(r, 3000);
	CHECK(lines_in(tty) - before >= 2 && lines_in(tty) - before <= 4);  /* ~1 a second */
	CHECK(count(r, 0, "OLED_") == 1);   /* just OLED_OPEN: no losses, no drops */
	REQUIRE(kill(r->pid, SIGTERM) == 0);
	REQUIRE(reap_ui(r, 3000, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(drained(r));
	CHECK(stop_fake() == 0);
	end_run(r);
	unlink(tty);

	/* 2: no tty yet: one OLED_UNAVAILABLE over many retries, beats go on, then found */
	REQUIRE(start_ui(r, args) == 0);
	REQUIRE(wait_beat(r, START_MS) == 0);
	REQUIRE(find(r, 0, "OLED_UNAVAILABLE", 2000) >= 0);
	pump(r, 1000);   /* -T 100: a retry every 100 ms */
	CHECK(count(r, 0, "OLED_UNAVAILABLE") == 1);
	REQUIRE((fd = open(tty, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) >= 0);
	close(fd);
	CHECK(find(r, 0, "OLED_OPEN", 2000) >= 0);
	CHECK(file_wait(r, tty, "D1|WAITING|", 2000) == 0);
	REQUIRE(kill(r->pid, SIGTERM) == 0);
	REQUIRE(reap_ui(r, 3000, &status) == 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(drained(r));
	CHECK(r->max_gap < 2500);
	end_run(r);
	unlink(tty);

	/* 3: the port goes away under it (Pico unplugged): a real tty, a pty, whose other
	 * end closes; writes then fail with EIO. OLED_LOST once, beats go on, clean exit. */
	{
		char pts[64], got[512];
		ssize_t n;
		int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);

		REQUIRE(m >= 0);
		if (fcntl(m, F_SETFL, O_NONBLOCK) != 0 || grantpt(m) != 0 || unlockpt(m) != 0 || !ptsname(m) ||
		    snprintf(pts, sizeof(pts), "%s", ptsname(m)) >= (int)sizeof(pts)) {
			close(m);
			REQUIRE(0);
		}
		args[10] = pts;
		if (start_ui(r, args) != 0 || wait_beat(r, START_MS) != 0 ||
		    find(r, 0, "OLED_OPEN", 2000) < 0) {
			close(m);
			REQUIRE(0);
		}
		pump(r, 1500);
		n = read(m, got, sizeof(got) - 1);   /* frames written so far: the pty holds them */
		got[n > 0 ? n : 0] = '\0';
		CHECK(strstr(got, "D1|WAITING|") != NULL);
		close(m);                            /* "unplug" */
		CHECK(find(r, 0, "OLED_LOST", 2500) >= 0);
		pump(r, 1000);                       /* retries fail quietly: same outage */
		CHECK(count(r, 0, "OLED_LOST") == 1);
		CHECK(count(r, 0, "OLED_UNAVAILABLE") == 0);
		REQUIRE(kill(r->pid, SIGTERM) == 0);
		REQUIRE(reap_ui(r, 3000, &status) == 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		CHECK(drained(r));
		CHECK(r->max_gap < 2500);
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
	if (argc != 4 || strlen(argv[3]) >= sizeof(web_dir)) {
		fprintf(stderr, "usage: test_ui <plant-ui> <fake_analyzer> <webdir>\n");
		return 2;
	}
	ui_bin = argv[1];
	fake_bin = argv[2];
	strcpy(web_dir, argv[3]);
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
	run_case("dashboard", dashboard);
	run_case("oled", oled);
	unlink(fake_log);
	CHECK(rmdir(dir) == 0);
	CHECK_DONE("test_ui");
}
