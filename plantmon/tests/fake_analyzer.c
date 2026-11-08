/* fake_analyzer.c: a scripted analyzer for the UI tests (FAKE data, never measured)
 *
 * usage: fake_analyzer <socket-path> [step...]
 * Listens on <socket-path> (SOCK_SEQPACKET, like PM_UDS_PATH) and plays the steps to
 * each client that connects, one client at a time, then holds the connection open and
 * silent until the client leaves or SIGTERM. No steps: accept and say nothing.
 * Steps:
 *   <state>[+synth][+replay]  one pm_status push. States: not_ready ok water_soon
 *                             water_now overwatered env probe storage (probe and
 *                             storage are SENSOR_FAULT with reason PROBE / STORAGE)
 *   bad                       a push with the wrong magic
 *   short                     a 100 B message
 *   sleep:<ms>                wait before the next step
 *   burst:<n>                 n pushes 5 ms apart, alternating ok / not_ready (1..10000)
 * The first push is a SNAPSHOT, later ones are EVENTs. Every push names the plant
 * "FAKE plant" and every log line says [FAKE], so this can't pass for real data.
 * Exit codes: 0 on SIGTERM/SIGINT, 2 usage, 3 socket setup failed.
 */
#define _GNU_SOURCE  /* accept4 */

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "plantmon_uapi.h"
#include "proto.h"

#define STEP_MAX 64

static volatile sig_atomic_t stop;

static void on_term(int sig)
{
	(void)sig;
	stop = 1;
}

static const struct {
	const char *name;
	uint8_t state, reason;
	uint32_t ttt_s;
} states[] = {
	{ "not_ready",   PM_ST_NOT_READY,    PM_RS_NONE,    PM_TTT_NONE },
	{ "ok",          PM_ST_OK,           PM_RS_NONE,    72 * 3600 },
	{ "water_soon",  PM_ST_WATER_SOON,   PM_RS_TOO_DRY, 30 * 3600 },
	{ "water_now",   PM_ST_WATER_NOW,    PM_RS_TOO_DRY, 0 },
	{ "overwatered", PM_ST_OVERWATERED,  PM_RS_TOO_WET, PM_TTT_NONE },
	{ "env",         PM_ST_ENV_WARNING,  PM_RS_TEMP,    40 * 3600 },
	{ "probe",       PM_ST_SENSOR_FAULT, PM_RS_PROBE,   PM_TTT_NONE },
	{ "storage",     PM_ST_SENSOR_FAULT, PM_RS_STORAGE, PM_TTT_NONE },
};
#define N_STATES (sizeof(states) / sizeof(states[0]))

/* Fills *st for a <state>[+synth][+replay] step. 0, or -1: not a state step. */
static int build(const char *step, int first, struct pm_status *st)
{
	char buf[STEP_MAX], *save, *tok;
	size_t i;

	if (strlen(step) >= sizeof(buf))
		return -1;
	strcpy(buf, step);
	tok = strtok_r(buf, "+", &save);
	for (i = 0; tok && i < N_STATES; i++)
		if (strcmp(tok, states[i].name) == 0)
			break;
	if (!tok || i == N_STATES)
		return -1;

	memset(st, 0, sizeof(*st));
	while ((tok = strtok_r(NULL, "+", &save)) != NULL) {
		if (strcmp(tok, "synth") == 0)
			st->flags |= PS_F_SYNTH;
		else if (strcmp(tok, "replay") == 0)
			st->flags |= PS_F_REPLAY;
		else
			return -1;
	}
	st->magic = PM_STATUS_MAGIC;
	st->version = PM_STATUS_VERSION;
	st->kind = first ? PM_PUSH_SNAPSHOT : PM_PUSH_EVENT;
	st->state = states[i].state;
	st->reason = states[i].reason;
	st->sensors_ok = st->reason == PM_RS_PROBE ? PM_SENS_BME : PM_SENS_SOIL | PM_SENS_BME;
	if (st->reason == PM_RS_STORAGE)
		st->faults = PM_FAULT_STORAGE;
	st->soil = 4100;              /* 41.00 % of range */
	st->temp = 2350;              /* 23.50 C */
	st->rh = 4000;                /* 40.00 % RH */
	st->drying_rate = -120;       /* -1.20 % of range per hour */
	st->time_to_threshold_s = states[i].ttt_s;
	st->data_age_s = 5;
	snprintf(st->plant_name, sizeof(st->plant_name), "FAKE plant");
	snprintf(st->species, sizeof(st->species), "Boston fern");
	return 0;
}

/* sleep:<ms> -> ms, or -1. */
static long sleep_ms(const char *step)
{
	char *end;
	long ms;

	if (strncmp(step, "sleep:", 6) != 0)
		return -1;
	errno = 0;
	ms = strtol(step + 6, &end, 10);
	return errno || end == step + 6 || *end || ms < 0 || ms > 600000 ? -1 : ms;
}

/* burst:<n> -> n, or -1. */
static long burst_n(const char *step)
{
	char *end;
	long n;

	if (strncmp(step, "burst:", 6) != 0)
		return -1;
	errno = 0;
	n = strtol(step + 6, &end, 10);
	return errno || end == step + 6 || *end || n < 1 || n > 10000 ? -1 : n;
}

static int valid_step(const char *s)
{
	struct pm_status st;

	return strcmp(s, "bad") == 0 || strcmp(s, "short") == 0 ||
	       sleep_ms(s) >= 0 || burst_n(s) > 0 || build(s, 1, &st) == 0;
}

/* Plays the script to one client. 0, or -1: the client went away. */
static int play(int fd, char **steps, int n)
{
	int first = 1;

	for (int i = 0; i < n && !stop; i++) {
		struct pm_status st;
		char junk[100] = { 0 };
		const void *msg = &st;
		size_t len = sizeof(st);
		long ms = sleep_ms(steps[i]), nb = burst_n(steps[i]);

		if (nb > 0) {
			struct timespec gap = { 0, 5 * 1000000L };

			for (long k = 0; k < nb && !stop; k++) {
				build(k % 2 ? "ok" : "not_ready", first, &st);
				if (send(fd, &st, sizeof(st), MSG_NOSIGNAL) != (ssize_t)sizeof(st)) {
					fprintf(stderr, "fake_analyzer: [FAKE] send burst: %s\n", strerror(errno));
					return -1;
				}
				first = 0;
				nanosleep(&gap, NULL);
			}
			fprintf(stderr, "fake_analyzer: [FAKE] sent %s\n", steps[i]);
			continue;
		}
		if (ms >= 0) {
			struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
			nanosleep(&ts, NULL);   /* EINTR just ends the wait early */
			continue;
		}
		if (strcmp(steps[i], "short") == 0) {
			msg = junk;
			len = sizeof(junk);
		} else {
			build(strcmp(steps[i], "bad") == 0 ? "ok" : steps[i], first, &st);
			if (strcmp(steps[i], "bad") == 0)
				st.magic = 0xdeadbeefu;
		}
		if (send(fd, msg, len, MSG_NOSIGNAL) != (ssize_t)len) {
			fprintf(stderr, "fake_analyzer: [FAKE] send %s: %s\n", steps[i], strerror(errno));
			return -1;
		}
		fprintf(stderr, "fake_analyzer: [FAKE] sent %s\n", steps[i]);
		first = 0;
	}
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: fake_analyzer <socket-path> [step...]\n"
	        "  step: <state>[+synth][+replay] | bad | short | sleep:<ms> | burst:<n>\n");
	return 2;
}

/* Keeps a client open and silent until it hangs up or we are told to stop. */
static void hold(int fd)
{
	char c;

	while (!stop) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int r = poll(&p, 1, 100);

		if (r < 0 && errno != EINTR) {
			fprintf(stderr, "fake_analyzer: [FAKE] poll client: %s\n", strerror(errno));
			return;
		}
		if (r > 0) {
			/* the UI never writes (proto.h), so readable means hang-up or a rule break */
			if ((p.revents & POLLIN) && recv(fd, &c, 1, MSG_DONTWAIT) > 0)
				fprintf(stderr, "fake_analyzer: [FAKE] client wrote; proto.h says it never does\n");
			return;
		}
	}
}

int main(int argc, char **argv)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct sigaction sa;
	int lfd, rc = 3;

	if (argc < 2 || strlen(argv[1]) >= sizeof(addr.sun_path))
		return usage();
	for (int i = 2; i < argc; i++) {
		if (!valid_step(argv[i])) {
			fprintf(stderr, "fake_analyzer: bad step '%s'\n", argv[i]);
			return usage();
		}
	}
	strcpy(addr.sun_path, argv[1]);

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_term;     /* no SA_RESTART: poll returns EINTR at once */
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0) {
		fprintf(stderr, "fake_analyzer: sigaction: %s\n", strerror(errno));
		return 3;
	}

	lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (lfd < 0) {
		fprintf(stderr, "fake_analyzer: socket: %s\n", strerror(errno));
		return 3;
	}
	if (unlink(addr.sun_path) != 0 && errno != ENOENT) {
		fprintf(stderr, "fake_analyzer: unlink %s: %s\n", addr.sun_path, strerror(errno));
		goto out;
	}
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fprintf(stderr, "fake_analyzer: bind %s: %s\n", addr.sun_path, strerror(errno));
		goto out;
	}
	if (listen(lfd, PM_UDS_MAX_CLIENTS) != 0) {
		fprintf(stderr, "fake_analyzer: listen: %s\n", strerror(errno));
		goto unlink_out;
	}
	fprintf(stderr, "fake_analyzer: [FAKE] listening on %s, %d steps\n", addr.sun_path, argc - 2);

	while (!stop) {
		struct pollfd p = { .fd = lfd, .events = POLLIN };
		int cfd, r = poll(&p, 1, 100);

		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			fprintf(stderr, "fake_analyzer: poll: %s\n", strerror(errno));
			goto unlink_out;
		}
		if (r == 0)
			continue;
		cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			fprintf(stderr, "fake_analyzer: accept: %s\n", strerror(errno));
			goto unlink_out;
		}
		fprintf(stderr, "fake_analyzer: [FAKE] client connected\n");
		if (play(cfd, argv + 2, argc - 2) == 0)
			hold(cfd);
		if (close(cfd) != 0)
			fprintf(stderr, "fake_analyzer: close client: %s\n", strerror(errno));
		fprintf(stderr, "fake_analyzer: [FAKE] client gone\n");
	}
	rc = 0;
unlink_out:
	if (unlink(addr.sun_path) != 0)
		fprintf(stderr, "fake_analyzer: unlink %s: %s\n", addr.sun_path, strerror(errno));
out:
	if (close(lfd) != 0)
		fprintf(stderr, "fake_analyzer: close: %s\n", strerror(errno));
	return rc;
}
