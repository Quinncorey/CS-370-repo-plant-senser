/* test_analyzer.c: the real plant-analyzer binary end to end (SYNTH data)
 *
 * usage: test_analyzer <path-to-plant-analyzer> <data-dir>
 * The test plays the store: it writes a known drying curve into a private log with
 * plog (PS_F_SYNTH on every record), rings a private doorbell queue
 * (/Plant_Queue_1_test_<pid>_<case>, never the real name), and subscribes to the
 * analyzer's socket like plant-ui does. Checks:
 *   rebuild      MODEL_RELOADED counts every record; the SNAPSHOT carries the
 *                fitted rate, the forecast, SYNTH, plant and species
 *   restart      kill -9 + restart gives the same forecast
 *   reload       SIGHUP to fern: EVENT with the new species; broken db: using=previous
 *   clients      a 5th subscriber is refused
 *   button       a PM_EV_BUTTON record + doorbell: EVENT push and FIT_RESET
 *   heartbeat    beat 0 arrives; closing the supervisor's end -> exit 0
 *   no log       starts NOT_READY and stays up; wrong queue size -> exit 1
 *   stop         SIGTERM -> exit 0 and the socket file is gone
 */
#define _XOPEN_SOURCE 700  /* nftw, mkdtemp */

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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plantdb.h"
#include "plog.h"
#include "proto.h"

#define TIMEOUT_MS 10000  /* per wait; generous for ASan */
#define CURVE_H    5      /* hours of made-up drying */

static const char *an_bin, *data_dir;
static char base[512], logdir[600], dbpath[600], sock[600];
static char out[65536];  /* the analyzer's stderr */
static size_t out_len;
static uint64_t written;  /* records in the log */
static int errfd = -1;

/* --- setup --- */

static int make_db(const char *species)
{
	char schema[600], seed[600];
	sqlite3 *db;
	int rc = -1;

	snprintf(schema, sizeof(schema), "%s/schema.sql", data_dir);
	snprintf(seed, sizeof(seed), "%s/species_seed.sql", data_dir);
	unlink(dbpath);
	if (sqlite3_open(dbpath, &db) != SQLITE_OK)
		return -1;
	if (plantdb_exec_file(db, schema) == 0 && plantdb_exec_file(db, seed) == 0 &&
	    plantdb_add_plant(db, "Test pot", species, NULL, 0, NULL) == 0 &&
	    plantdb_set_calibration(db, 0, 20000, 10000) == 0)
		rc = 0;
	sqlite3_close(db);
	return rc;
}

static struct plog_rec agg_rec(uint32_t mono_s, uint16_t soil)
{
	struct plog_rec r;

	memset(&r, 0, sizeof(r));
	r.agg.mono_s = mono_s;
	r.agg.boot = 1;
	r.agg.soil = soil;
	r.agg.temp = 2200;
	r.agg.rh = 5000;
	r.agg.flags = PS_F_SYNTH;
	r.agg.n = 10;
	return r;
}

static int append(const struct plog_rec *recs, size_t n)
{
	struct plog_recovery rep;
	struct plog *log = plog_open(logdir, 0, &rep);
	int rc;

	if (!log)
		return -1;
	rc = plog_append(log, recs, n);
	if (plog_close(log) != 0)
		rc = -1;
	if (rc == 0)
		written += n;
	return rc;
}

/* 60 % of range drying at exactly 1 %/h for CURVE_H hours, one record per 10 s. */
static int write_curve(void)
{
	static struct plog_rec recs[CURVE_H * 360 + 1];
	size_t n = 0;

	for (uint32_t t = 0; t <= CURVE_H * 3600; t += 10)
		recs[n++] = agg_rec(1000 + t, (uint16_t)(6000 - t * 100 / 3600));
	return append(recs, n);
}

/* --- the analyzer process --- */

static void qname(char *q, size_t len, const char *tag)
{
	snprintf(q, len, "/Plant_Queue_1_test_%ld_%s", (long)getpid(), tag);
}

/* Starts the analyzer with stderr to a pipe (errfd). hb_fd >= 0: passed as HB_ENV. */
static pid_t spawn(const char *dir, const char *q, int hb_fd)
{
	int p[2];
	pid_t pid;

	if (pipe(p) != 0)
		return -1;
	out_len = 0;
	out[0] = '\0';
	pid = fork();
	if (pid == 0) {
		char hb[16];

		if (dup2(p[1], STDERR_FILENO) < 0)
			_exit(127);
		close(p[0]);
		close(p[1]);
		if (hb_fd >= 0) {
			snprintf(hb, sizeof(hb), "%d", hb_fd);
			setenv(HB_ENV, hb, 1);
		} else {
			unsetenv(HB_ENV);
		}
		execl(an_bin, an_bin, "-d", dir, "-q", q, "-s", sock, "-c", dbpath, (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	if (pid < 0) {
		close(p[0]);
		return -1;
	}
	errfd = p[0];
	return pid;
}

/* Reads the analyzer's stderr until needle appears (searching from *from). */
static const char *wait_for(const char *needle, size_t from)
{
	struct pollfd p = { .fd = errfd, .events = POLLIN };
	const char *hit;
	ssize_t r;

	while (!(hit = strstr(out + from, needle))) {
		if (out_len >= sizeof(out) - 1 || poll(&p, 1, TIMEOUT_MS) != 1)
			return NULL;
		if ((r = read(errfd, out + out_len, sizeof(out) - 1 - out_len)) <= 0)
			return NULL;
		out_len += (size_t)r;
		out[out_len] = '\0';
	}
	return hit;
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
	kill(pid, SIGKILL);
	waitpid(pid, &status, 0);
	return -1;
}

static void reap(pid_t pid)
{
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
	if (errfd >= 0)
		close(errfd);
	errfd = -1;
}

/* --- subscribers --- */

static int subscribe(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	if (strlen(sock) >= sizeof(addr.sun_path)) {
		close(fd);
		return -1;
	}
	memcpy(addr.sun_path, sock, strlen(sock) + 1);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Next push of the given kind (others are skipped). 1: got it, 0: EOF, -1: timeout/bad. */
static int next_push(int fd, uint8_t kind, struct pm_status *st)
{
	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		ssize_t n;

		if (poll(&p, 1, TIMEOUT_MS) != 1)
			return -1;
		n = recv(fd, st, sizeof(*st), 0);
		if (n == 0)
			return 0;
		if (n != (ssize_t)sizeof(*st) || st->magic != PM_STATUS_MAGIC ||
		    st->version != PM_STATUS_VERSION)
			return -1;
		if (st->kind == kind)
			return 1;
	}
}

static int doorbell(mqd_t q)
{
	struct pm_mq_summary m = { .next_seq_lo = (uint32_t)written, .appended = 1,
				   .version = PM_MQ_VERSION };

	return mq_send(q, (const char *)&m, sizeof(m), 0);
}

/* --- cases --- */

static uint32_t first_ttt;
static int32_t first_rate;

/* Rebuild, SNAPSHOT contents, then kill -9 + restart gives the same answer. */
static int test_rebuild_restart(const char *q)
{
	struct pm_status st;
	char want[64];
	pid_t pid;
	int fd;

	pid = spawn(logdir, q, -1);
	REQUIRE(pid > 0);
	snprintf(want, sizeof(want), "MODEL_RELOADED records=%llu ", (unsigned long long)written);
	CHECK(wait_for(want, 0) != NULL);
	REQUIRE(wait_for("listening on", 0) != NULL);
	CHECK(strstr(out, "PROFILE plant=\"Test pot\" species=pothos") != NULL);
	CHECK(strstr(out, "[SYNTH]") != NULL);

	fd = subscribe();
	REQUIRE(fd >= 0);
	REQUIRE(next_push(fd, PM_PUSH_SNAPSHOT, &st) == 1);
	CHECK(st.state == PM_ST_OK);
	CHECK(st.drying_rate >= -101 && st.drying_rate <= -99);   /* 1.00 %/h */
	/* ends at 55 %, pothos min 30 %: 25 h, within 1 % */
	CHECK(st.time_to_threshold_s >= 25 * 3600 * 99 / 100 &&
	      st.time_to_threshold_s <= 25 * 3600 * 101 / 100);
	CHECK(st.soil == 5500);
	CHECK(st.flags & PS_F_SYNTH);
	CHECK(st.sensors_ok == (PM_SENS_SOIL | PM_SENS_BME));
	CHECK(strcmp(st.plant_name, "Test pot") == 0 && strcmp(st.species, "pothos") == 0);
	first_ttt = st.time_to_threshold_s;
	first_rate = st.drying_rate;
	close(fd);

	kill(pid, SIGKILL);
	CHECK(wait_exit(pid) == 128 + SIGKILL);
	reap(-1);

	pid = spawn(logdir, q, -1);   /* the stale socket file is still there: replaced */
	REQUIRE(pid > 0);
	CHECK(wait_for(want, 0) != NULL);
	REQUIRE(wait_for("listening on", 0) != NULL);
	fd = subscribe();
	REQUIRE(fd >= 0);
	REQUIRE(next_push(fd, PM_PUSH_SNAPSHOT, &st) == 1);
	CHECK(st.time_to_threshold_s == first_ttt);
	CHECK(st.drying_rate == first_rate);
	close(fd);
	kill(pid, SIGTERM);
	CHECK(wait_exit(pid) == 0);
	reap(-1);
	return 0;
}

/* SIGHUP reload, client limit, button EVENT, SIGTERM cleanup: one analyzer. */
static int test_live(const char *q, mqd_t mq)
{
	struct pm_status st;
	struct plog_rec r[2];
	struct stat sb;
	int fd, extra[PM_UDS_MAX_CLIENTS];
	size_t mark;
	pid_t pid;

	REQUIRE(make_db("pothos") == 0);
	pid = spawn(logdir, q, -1);
	REQUIRE(pid > 0);
	REQUIRE(wait_for("listening on", 0) != NULL);
	fd = subscribe();
	REQUIRE(fd >= 0);
	REQUIRE(next_push(fd, PM_PUSH_SNAPSHOT, &st) == 1);
	CHECK(st.state == PM_ST_OK);

	/* reload to fern (50-85 %): still OK at 55 %, but the name changed -> EVENT */
	REQUIRE(make_db("fern") == 0);
	mark = out_len;
	kill(pid, SIGHUP);
	CHECK(wait_for("PROFILE_RELOADED", mark) != NULL);
	CHECK(next_push(fd, PM_PUSH_EVENT, &st) == 1);
	CHECK(strcmp(st.species, "fern") == 0);
	CHECK(st.time_to_threshold_s >= 5 * 3600 * 99 / 100 &&   /* 55 -> 50 %: 5 h */
	      st.time_to_threshold_s <= 5 * 3600 * 101 / 100);
	CHECK(st.state == PM_ST_WATER_SOON);

	/* broken db: the fern profile stays */
	{
		FILE *f = fopen(dbpath, "w");

		REQUIRE(f != NULL);
		fputs("not a database\n", f);
		fclose(f);
	}
	mark = out_len;
	kill(pid, SIGHUP);
	CHECK(wait_for("PROFILE_LOAD_FAILED using=previous", mark) != NULL);

	/* 4 subscribers max: fd + 3 more get a SNAPSHOT, the next is closed */
	for (int i = 0; i < PM_UDS_MAX_CLIENTS; i++) {
		extra[i] = subscribe();
		CHECK(extra[i] >= 0);
	}
	for (int i = 0; i < PM_UDS_MAX_CLIENTS - 1; i++)
		CHECK(next_push(extra[i], PM_PUSH_SNAPSHOT, &st) == 1);
	CHECK(next_push(extra[PM_UDS_MAX_CLIENTS - 1], PM_PUSH_SNAPSHOT, &st) == 0);
	CHECK(wait_for("CLIENT_REFUSED", 0) != NULL);
	for (int i = 0; i < PM_UDS_MAX_CLIENTS; i++)
		if (extra[i] >= 0)
			close(extra[i]);

	/* "I watered it": the button record, then a wet aggregate, then the doorbell */
	memset(&r[0], 0, sizeof(r[0]));
	r[0].flags = PLOG_F_EVENT;
	r[0].ev.boot = 1;
	r[0].ev.kind = PM_EV_BUTTON;
	r[0].ev.flags = PS_F_SYNTH;
	r[1] = agg_rec(1000 + CURVE_H * 3600 + 10, 8000);
	REQUIRE(append(r, 2) == 0);
	mark = out_len;
	REQUIRE(doorbell(mq) == 0);
	CHECK(wait_for("FIT_RESET reason=button", mark) != NULL);
	CHECK(next_push(fd, PM_PUSH_EVENT, &st) == 1);
	CHECK(st.soil == 8000);
	CHECK(st.state == PM_ST_NOT_READY);   /* fit restarted: one point */
	CHECK(st.time_to_threshold_s == PM_TTT_NONE);
	CHECK(wait_for("to=NOT_READY", mark) != NULL);  /* read this press's STATE line */

	/* A second press while already NOT_READY: the state doesn't change, but the
	 * press alone must still push an EVENT (eval #7 times exactly this). */
	r[1] = agg_rec(1000 + CURVE_H * 3600 + 20, 7990);
	REQUIRE(append(r, 2) == 0);
	mark = out_len;
	REQUIRE(doorbell(mq) == 0);
	CHECK(wait_for("FIT_RESET reason=button", mark) != NULL);
	CHECK(next_push(fd, PM_PUSH_EVENT, &st) == 1);
	CHECK(st.state == PM_ST_NOT_READY && st.soil == 7990);
	CHECK(strstr(out + mark, "STATE from=") == NULL);  /* really no state change */

	kill(pid, SIGTERM);
	CHECK(next_push(fd, PM_PUSH_EVENT, &st) == 0);   /* closed on the way out */
	close(fd);
	CHECK(wait_exit(pid) == 0);
	CHECK(stat(sock, &sb) != 0 && errno == ENOENT);
	CHECK(wait_for("exit 0", 0) != NULL);
	reap(-1);
	REQUIRE(make_db("pothos") == 0);
	return 0;
}

/* Beat 0 arrives; when the supervisor's end closes, the analyzer exits 0. */
static int test_heartbeat(const char *q)
{
	struct pollfd p;
	struct hb_msg m;
	int sv[2];
	pid_t pid;

	/* our end must not leak into the child, or its peer never looks closed */
	REQUIRE(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	REQUIRE(fcntl(sv[1], F_SETFD, 0) == 0);
	pid = spawn(logdir, q, sv[1]);
	close(sv[1]);
	REQUIRE(pid > 0);
	p = (struct pollfd){ .fd = sv[0], .events = POLLIN };
	CHECK(poll(&p, 1, TIMEOUT_MS) == 1);
	CHECK(recv(sv[0], &m, sizeof(m), 0) == (ssize_t)sizeof(m));
	CHECK(m.magic == HB_MAGIC && m.seq == 0 && m.pid == (uint32_t)pid);
	close(sv[0]);
	CHECK(wait_exit(pid) == 0);
	CHECK(wait_for("heartbeat EPIPE", 0) != NULL);
	reap(-1);
	return 0;
}

/* No log yet: NOT_READY and stays up. A wrong-size queue: exit 1. */
static int test_no_log_bad_queue(const char *q)
{
	struct mq_attr bad = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = 16 };
	struct pm_status st;
	char missing[700], q2[64];
	mqd_t m;
	pid_t pid;
	int fd;

	snprintf(missing, sizeof(missing), "%s/no-such-log", base);
	pid = spawn(missing, q, -1);
	REQUIRE(pid > 0);
	CHECK(wait_for("NOT_READY: no log yet", 0) != NULL);
	REQUIRE(wait_for("listening on", 0) != NULL);
	fd = subscribe();
	REQUIRE(fd >= 0);
	CHECK(next_push(fd, PM_PUSH_SNAPSHOT, &st) == 1);
	CHECK(st.state == PM_ST_NOT_READY);
	close(fd);
	kill(pid, SIGTERM);
	CHECK(wait_exit(pid) == 0);
	reap(-1);

	qname(q2, sizeof(q2), "bad");
	m = mq_open(q2, O_RDONLY | O_CREAT, 0600, &bad);
	REQUIRE(m != (mqd_t)-1);
	pid = spawn(logdir, q2, -1);
	REQUIRE(pid > 0);
	CHECK(wait_exit(pid) == 1);
	CHECK(wait_for("msgsize 16, want 8/8", 0) != NULL);
	reap(-1);
	mq_close(m);
	mq_unlink(q2);
	return 0;
}

static int rm_one(const char *path, const struct stat *sb, int flag, struct FTW *ftw)
{
	(void)sb; (void)flag; (void)ftw;
	return remove(path);
}

int main(int argc, char **argv)
{
	struct mq_attr want = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = PM_MQ_MSGSIZE };
	char q[64];
	mqd_t mq;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <plant-analyzer> <data-dir>\n", argv[0]);
		return 2;
	}
	an_bin = argv[1];
	data_dir = argv[2];
	signal(SIGPIPE, SIG_IGN);
	snprintf(base, sizeof(base), "/tmp/test_analyzer.XXXXXX");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(logdir, sizeof(logdir), "%s/log", base);
	snprintf(dbpath, sizeof(dbpath), "%s/plants.db", base);
	snprintf(sock, sizeof(sock), "%s/a.sock", base);
	qname(q, sizeof(q), "main");
	mq = mq_open(q, O_WRONLY | O_CREAT | O_NONBLOCK, 0600, &want);  /* we are the store */

	if (mq == (mqd_t)-1 || make_db("pothos") != 0 || write_curve() != 0) {
		fprintf(stderr, "test_analyzer: setup failed: %s\n", strerror(errno));
		check_failures++;
	} else {
		test_rebuild_restart(q);
		test_live(q, mq);
		test_heartbeat(q);
		test_no_log_bad_queue(q);
	}
	if (check_failures && out_len)
		fprintf(stderr, "--- last analyzer stderr ---\n%s", out);
	if (mq != (mqd_t)-1) {
		mq_close(mq);
		mq_unlink(q);
	}
	nftw(base, rm_one, 16, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_analyzer");
}
