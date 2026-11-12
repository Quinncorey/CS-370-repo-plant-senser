/* test_logline.c: every log line is exactly one write() (SYNTH data)
 *
 * usage: test_logline <plant-supervisor> <plant-store> <plant-sampler> <plant-ui>
 *                     <data-dir> <web-dir>
 * Runs the real supervisor (-W) with plant-store, plant-sampler -S and plant-ui -n
 * (loopback, port 0, no analyzer) all sharing one stderr, as in production. That
 * stderr is a SOCK_SEQPACKET socket: the kernel keeps each write() as one message,
 * where a pipe or file would merge them, so the test sees write boundaries, even
 * the ones glibc's stdio makes internally (an LD_PRELOAD shim on write() can't).
 * Checks: every message is one whole line (one '\n', at the end) starting with a
 * daemon's prefix; all four daemons logged; every sampler line ends in [SYNTH].
 * The sampler is kill -9'd mid-run so the RESTART lines interleave too.
 */
#define _XOPEN_SOURCE 700  /* nftw, mkdtemp */

#include <errno.h>
#include <ftw.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plantdb.h"

#define MSG_MAX   1024   /* > LOG_LINE_MAX (512): anything longer shows as MSG_TRUNC */
#define RUN_MS    13000  /* past the sampler's first 10 s window, even under asan */
#define AFTER_MS  4000   /* after the kill -9: backoff 0 s, then the restart */
#define STOP_MS   15000  /* clean stop: children get SIGTERM, then the supervisor exits */

static const char *const who[] = {
	"plant-supervisor: ", "plant-store: ", "plant-sampler: ", "plant-ui: ",
};
#define NWHO    (sizeof(who) / sizeof(who[0]))
#define SAMPLER 2u       /* index of "plant-sampler: " */

static char base[1024], db[1100], schema[1100], seed[1100], logdir[1100];
static char mq_name[64], ring_name[64];
static int lines[NWHO], bad, unlabeled, restarted;
static pid_t sampler_pid = -1;

/* plants.db with "Testpot" on channel 0, calibrated dry 20000 / wet 10000
 * (same as test_pipeline). */
static int make_db(void)
{
	sqlite3 *h;
	int ok;

	if (sqlite3_open(db, &h) != SQLITE_OK)
		return -1;
	ok = plantdb_exec_file(h, schema) == 0 && plantdb_exec_file(h, seed) == 0;
	sqlite3_close(h);
	if (!ok || !(h = plantdb_open(db, 0)))
		return -1;
	ok = plantdb_add_plant(h, "Testpot", "succulent", "lab", 0, NULL) == 0 &&
	     plantdb_set_calibration(h, 0, 20000, 10000) == 0;
	plantdb_close(h);
	return ok ? 0 : -1;
}

/* One received write(). m is NUL-terminated at m[n]. */
static void check_msg(const char *m, size_t n, int truncated)
{
	const char *p;
	size_t k;

	for (k = 0; k < NWHO; k++)
		if (!strncmp(m, who[k], strlen(who[k])))
			break;
	if (truncated || n == 0 || m[n - 1] != '\n' || memchr(m, '\n', n - 1) || k == NWHO) {
		if (bad++ < 5)
			fprintf(stderr, "BAD write (%zu B%s): \"%.*s\"\n", n,
				truncated ? ", truncated" : "", (int)(n > 200 ? 200 : n), m);
		return;
	}
	lines[k]++;
	if (k == SAMPLER && (n < 9 || strcmp(m + n - 9, " [SYNTH]\n")))
		unlabeled++;
	if (k == 0 && (p = strstr(m, "SPAWN plant-sampler pid=")) != NULL)
		sampler_pid = (pid_t)strtol(p + strlen("SPAWN plant-sampler pid="), NULL, 10);
	if (k == 0 && strstr(m, "RESTART plant-sampler reason=signal sig=9 "))
		restarted++;
}

/* Receives writes for ms. 1 once every writer has closed (EOF), 0 at the deadline, -1 on error. */
static int collect(int fd, int ms)
{
	struct timespec t0, now;
	char buf[MSG_MAX + 1];

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		struct iovec iov = { .iov_base = buf, .iov_len = MSG_MAX };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1 };
		long left;
		ssize_t n;

		clock_gettime(CLOCK_MONOTONIC, &now);
		left = ms - ((now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L);
		if (left <= 0)
			return 0;
		if (poll(&pf, 1, (int)left) < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			return -1;
		}
		if (!pf.revents)
			continue;
		n = recvmsg(fd, &mh, MSG_DONTWAIT);
		if (n == 0)
			return 1;
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			perror("recvmsg");
			return -1;
		}
		buf[n] = '\0';
		check_msg(buf, (size_t)n, (mh.msg_flags & MSG_TRUNC) != 0);
	}
}

static int run(char **argv)
{
	char store_spec[1400], sampler_spec[1400], ui_spec[1400];
	char *sup_argv[] = { argv[1], "-W", "-r", ring_name, "-c", store_spec,
			     "-c", sampler_spec, "-c", ui_spec, NULL };
	int sv[2], status, eof;
	pid_t sup;

	for (int i = 1; i <= 6; i++)
		REQUIRE(!strchr(argv[i], ' '));  /* -c specs are space-split */
	REQUIRE(!strchr(base, ' '));
	snprintf(store_spec, sizeof(store_spec), "plant-store %s -d %s -q %s -r %s",
		 argv[2], logdir, mq_name, ring_name);
	snprintf(sampler_spec, sizeof(sampler_spec), "plant-sampler %s -S -P 6 -c %s -r %s",
		 argv[3], db, ring_name);
	snprintf(ui_spec, sizeof(ui_spec),
		 "plant-ui %s -n -l 127.0.0.1 -p 0 -s test_logline.none.sock -w %s",
		 argv[4], argv[6]);  /* no analyzer listens there: plant-ui logs and retries */

	REQUIRE(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	if ((sup = fork()) == 0) {
		/* dup2 clears CLOEXEC on fd 2 only, so the children inherit just that */
		if (dup2(sv[1], STDERR_FILENO) >= 0 && unsetenv(HB_ENV) == 0)
			execv(sup_argv[0], sup_argv);
		_exit(127);
	}
	close(sv[1]);  /* ours: EOF must come when the last daemon's copy closes */
	REQUIRE(sup > 0);

	CHECK(collect(sv[0], RUN_MS) == 0);
	CHECK(sampler_pid > 0 && kill(sampler_pid, SIGKILL) == 0);
	CHECK(collect(sv[0], AFTER_MS) == 0);
	CHECK(kill(sup, SIGTERM) == 0);
	CHECK((eof = collect(sv[0], STOP_MS)) == 1);
	if (eof != 1)
		kill(sup, SIGKILL);  /* hung: don't leave it running */
	CHECK(waitpid(sup, &status, 0) == sup && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	close(sv[0]);

	CHECK(bad == 0);        /* every write() was one whole, prefixed line */
	CHECK(unlabeled == 0);  /* -S: every sampler line is [SYNTH], cut or not */
	CHECK(restarted == 1);
	for (size_t k = 0; k < NWHO; k++)
		if (lines[k] < 1) {
			fprintf(stderr, "no lines from \"%s\"\n", who[k]);
			check_failures++;
		}
	printf("test_logline: %d supervisor, %d store, %d sampler, %d ui lines\n",
	       lines[0], lines[1], lines[2], lines[3]);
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

	if (argc != 7) {
		fprintf(stderr, "usage: %s <plant-supervisor> <plant-store> <plant-sampler>"
			" <plant-ui> <data-dir> <web-dir>\n", argv[0]);
		return 2;
	}
	snprintf(schema, sizeof(schema), "%.1000s/schema.sql", argv[5]);
	snprintf(seed, sizeof(seed), "%.1000s/species_seed.sql", argv[5]);
	snprintf(base, sizeof(base), "%s/logline.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(logdir, sizeof(logdir), "%s/log", base);
	snprintf(db, sizeof(db), "%s/plants.db", base);
	snprintf(mq_name, sizeof(mq_name), "/Plant_Queue_1_test_%ld_line", (long)getpid());
	snprintf(ring_name, sizeof(ring_name), "/plantmon-ring-line-%ld", (long)getpid());
	if (make_db() != 0) {
		fprintf(stderr, "test_logline: setup failed\n");
		nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
		return 1;
	}
	(void)run(argv);
	mq_unlink(mq_name);     /* the store created it; nothing drains it here */
	shm_unlink(ring_name);  /* already gone after a clean stop; covers a failed run */
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_logline");
}
