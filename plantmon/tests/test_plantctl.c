/* test_plantctl.c: status_text wording + plantctl end to end (FAKE data)
 *
 * usage: test_plantctl <path-to-plantctl> <path-to-fake_analyzer> <data_dir>
 * Part 1 calls status_text.c directly: exact wording, faults as words, the
 * SYNTH/REPLAY label last, a line that doesn't fit refused, unterminated names,
 * and pm_status_check rejecting each bad field. Part 2 runs the real plantctl
 * against fake_analyzer scripts and checks its output and exit codes 0/1/2.
 * Part 3 runs plantctl plants / use -n on a scratch plants.db (schema + seed from
 * data_dir): listing, switching, creating, refusals (exit 1, db unchanged).
 */
#define _GNU_SOURCE  /* mkdtemp, pipe2 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "plantdb.h"
#include "plantmon_uapi.h"
#include "status_text.h"

static struct pm_status good(uint8_t state, uint8_t reason)
{
	struct pm_status st;

	memset(&st, 0, sizeof(st));
	st.magic = PM_STATUS_MAGIC;
	st.version = PM_STATUS_VERSION;
	st.kind = PM_PUSH_SNAPSHOT;
	st.state = state;
	st.reason = reason;
	st.sensors_ok = PM_SENS_SOIL | PM_SENS_BME;
	st.soil = 4100;
	st.temp = -250;             /* -2.50 C: the sign must survive */
	st.rh = 4000;
	st.drying_rate = -120;
	st.time_to_threshold_s = 30 * 3600;
	strcpy(st.plant_name, "Fern");
	strcpy(st.species, "Boston fern");
	return st;
}

static int ends_with(const char *s, const char *tail)
{
	size_t a = strlen(s), b = strlen(tail);

	return a >= b && strcmp(s + a - b, tail) == 0;
}

/* pm_status_check's verdict on st, "ok" when it passes. */
static const char *why(struct pm_status st)
{
	const char *r = pm_status_check(&st, sizeof(st));

	return r ? r : "ok";
}

static int test_text(void)
{
	char line[PM_LINE_MAX], small[40];
	struct pm_status st = good(PM_ST_WATER_SOON, PM_RS_TOO_DRY);

	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strcmp(line, "Fern (Boston fern): soil 41.0%, drying 1.2%/h, -2.5 C, 40% RH, "
	                   "~30 h to threshold, WATER_SOON (too dry)") == 0);

	/* both labels, still last, after a storage fault and stale data */
	st.flags = PS_F_SYNTH | PS_F_REPLAY;
	st.faults = PM_FAULT_STORAGE;
	st.data_age_s = 600;
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(ends_with(line, ", STORAGE FAULT, data 10 min old [SYNTH] [REPLAY]"));

	/* faults are words, and the numbers they make unusable are not shown */
	st = good(PM_ST_SENSOR_FAULT, PM_RS_PROBE);
	st.sensors_ok = PM_SENS_BME;
	st.time_to_threshold_s = PM_TTT_NONE;
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strstr(line, "soil -- (probe fault)") && !strstr(line, "41.0"));
	CHECK(strstr(line, "no forecast") && !strstr(line, "4294967295"));
	st.sensors_ok = PM_SENS_SOIL;
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strstr(line, "temp/RH -- (BME280 fault)") && !strstr(line, "-2.5"));

	/* forecast and age edges */
	st = good(PM_ST_WATER_NOW, PM_RS_TOO_DRY);
	st.time_to_threshold_s = 0;
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strstr(line, "at threshold now") != NULL);
	st.time_to_threshold_s = 3599;
	st.drying_rate = 50;
	st.data_age_s = 59;
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strstr(line, "<1 h to threshold") != NULL);
	CHECK(strstr(line, "wetting 0.5%/h") != NULL);
	CHECK(strstr(line, "min old") == NULL);

	/* doesn't fit: refused, never cut short (the label can't be lost) */
	st.flags = PS_F_SYNTH;
	CHECK(pm_status_line(&st, small, sizeof(small)) == -1);
	CHECK(pm_status_line(&st, small, 0) == -1);

	/* names without a NUL stay inside their 64 B */
	memset(st.plant_name, 'P', PM_NAME_LEN);
	memset(st.species, 'S', PM_NAME_LEN);
	REQUIRE(pm_status_line(&st, line, sizeof(line)) > 0);
	CHECK(strspn(line, "P") == PM_NAME_LEN && strncmp(line + PM_NAME_LEN, " (", 2) == 0);
	CHECK(strspn(line + PM_NAME_LEN + 2, "S") == PM_NAME_LEN &&
	      strncmp(line + 2 * PM_NAME_LEN + 2, "): ", 3) == 0);

	/* the gate */
	st = good(PM_ST_OK, PM_RS_NONE);
	CHECK(strcmp(why(st), "ok") == 0);
	CHECK(pm_status_check(&st, sizeof(st) - 1) != NULL);
	{ struct pm_status b = st; b.magic ^= 1;      CHECK(strcmp(why(b), "wrong magic") == 0); }
	{ struct pm_status b = st; b.version++;       CHECK(strcmp(why(b), "wrong version") == 0); }
	{ struct pm_status b = st; b.kind = 0;        CHECK(strcmp(why(b), "unknown kind") == 0); }
	{ struct pm_status b = st; b.kind = 4;        CHECK(strcmp(why(b), "unknown kind") == 0); }
	{ struct pm_status b = st; b.state = 7;       CHECK(strcmp(why(b), "unknown state") == 0); }
	{ struct pm_status b = st; b.reason = 9;      CHECK(strcmp(why(b), "unknown reason") == 0); }
	return 0;
}

static const char *ctl_bin, *fake_bin;
static char dir[] = "/tmp/tpc-XXXXXX";   /* short: sun_path is 108 B */
static char sock[64], fake_log[64];

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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

/* Starts fake_analyzer on sock with steps (NULL-terminated, at most 4) and waits for
 * its "listening" line, printed after listen(). Its stderr goes to a file, not a
 * pipe, so it can't die of SIGPIPE mid-case. pid, or -1. */
static pid_t start_fake(const char *const *steps)
{
	char *argv[7] = { (char *)fake_bin, sock };
	int n = 2, fd;
	pid_t pid;

	for (; *steps && n < 6; steps++)
		argv[n++] = (char *)*steps;
	fd = open(fake_log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	pid = fork();
	if (pid == 0) {
		dup2(fd, 2);
		execv(fake_bin, argv);
		_exit(127);
	}
	close(fd);
	if (pid < 0)
		return -1;
	for (int64_t end = now_ms() + 10000; now_ms() < end; ) {
		struct timespec ts = { 0, 10 * 1000000L };

		if (file_has(fake_log, "listening"))
			return pid;
		nanosleep(&ts, NULL);
	}
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	return -1;
}

/* SIGTERM and reap. 0 if it exited 0 (which also removed the socket). */
static int stop_fake(pid_t pid)
{
	int status;

	if (kill(pid, SIGTERM) != 0 || waitpid(pid, &status, 0) != pid)
		return -1;
	return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* Runs plantctl with args (NULL-terminated, at most 8); stdout and stderr into out.
 * Its exit status, or -1. *ms: how long it ran. */
static int run_ctl(const char *const *args, char *out, size_t cap, int64_t *ms)
{
	char *argv[10] = { (char *)ctl_bin };
	int64_t t0 = now_ms();
	int p[2], n = 1, status;
	size_t got = 0;
	pid_t pid;

	for (; *args && n < 9; args++)
		argv[n++] = (char *)*args;
	if (pipe2(p, O_CLOEXEC) != 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(p[1], 1);
		dup2(p[1], 2);
		execv(ctl_bin, argv);
		_exit(127);
	}
	close(p[1]);
	while (got < cap - 1) {
		ssize_t r = read(p[0], out + got, cap - 1 - got);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	out[got] = '\0';
	close(p[0]);
	if (waitpid(pid, &status, 0) != pid)
		return -1;
	*ms = now_ms() - t0;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static const struct {
	const char *name;
	const char *steps[2];   /* fake_analyzer script, NULL-terminated */
	int code;
	const char *want;       /* must appear in the output */
	const char *tail;       /* output must end with this, or NULL */
} cases[] = {
	{ "synth",     { "water_soon+synth" }, 0, "FAKE plant (Boston fern): soil 41.0%",
	                                          "WATER_SOON (too dry) [SYNTH]\n" },
	{ "replay",    { "ok+replay" }, 0, "~72 h to threshold", ", OK [REPLAY]\n" },
	{ "unlabeled", { "ok" },        0, "~72 h to threshold", ", OK\n" },
	{ "probe",     { "probe" },     0, "soil -- (probe fault)", "SENSOR_FAULT (probe fault)\n" },
	{ "storage",   { "storage" },   0, "no forecast", "SENSOR_FAULT (storage fault)\n" },
	{ "bad",       { "bad" },       2, "bad reply from analyzer: wrong magic", NULL },
	{ "short",     { "short" },     2, "bad reply from analyzer: wrong size (100 B)", NULL },
	{ "silent",    { NULL },        2, "analyzer sent nothing in 5 s", NULL },
};

static int test_live(void)
{
	const char *on_sock[] = { "-s", sock, NULL };
	char out[1024], longp[120];
	int64_t ms;

	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		pid_t pid = start_fake(cases[i].steps);
		int code, ok;

		REQUIRE(pid > 0);
		code = run_ctl(on_sock, out, sizeof(out), &ms);
		ok = code == cases[i].code && strstr(out, cases[i].want) &&
		     (!cases[i].tail || ends_with(out, cases[i].tail));
		if (!ok)
			fprintf(stderr, "case %s: exit %d, output: %s\n", cases[i].name, code, out);
		CHECK(ok);
		if (strcmp(cases[i].name, "silent") == 0)
			CHECK(ms >= 4900 && ms < 15000);
		CHECK(stop_fake(pid) == 0);
	}

	/* nothing listening */
	CHECK(run_ctl(on_sock, out, sizeof(out), &ms) == 2 && strstr(out, "analyzer unreachable"));
	/* usage */
	{ const char *a[] = { "-x", NULL };   CHECK(run_ctl(a, out, sizeof(out), &ms) == 1); }
	{ const char *a[] = { "extra", NULL }; CHECK(run_ctl(a, out, sizeof(out), &ms) == 1); }
	memset(longp, 'a', sizeof(longp) - 1);
	longp[sizeof(longp) - 1] = '\0';
	{ const char *a[] = { "-s", longp, NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 1 && strstr(out, "socket path too long")); }
	return 0;
}

/* The plant name on the probe, as the analyzer would pick it ("" if none). */
static const char *probe_plant(const char *db_path)
{
	static char name[64];
	struct plant_profile *p = NULL;
	size_t n = 0;
	sqlite3 *db = plantdb_open(db_path, 1);

	name[0] = '\0';
	if (db && plantdb_load_profiles(db, &p, &n) == 0)
		for (size_t i = 0; i < n; i++)
			if (p[i].channel >= 0) {
				snprintf(name, sizeof(name), "%s", p[i].name);
				break;
			}
	free(p);
	plantdb_close(db);
	return name;
}

static int test_db(const char *data_dir)
{
	char db_path[96], schema[600], seed[600], out[2048];
	sqlite3 *db;
	int64_t ms;

	snprintf(db_path, sizeof(db_path), "%s/plants.db", dir);
	snprintf(schema, sizeof(schema), "%.500s/schema.sql", data_dir);
	snprintf(seed, sizeof(seed), "%.500s/species_seed.sql", data_dir);
	REQUIRE(sqlite3_open(db_path, &db) == SQLITE_OK);
	if (plantdb_exec_file(db, schema) != 0 || plantdb_exec_file(db, seed) != 0) {
		sqlite3_close(db);
		REQUIRE(0);
	}
	sqlite3_close(db);

	{ const char *a[] = { "-d", db_path, "plants", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 0);
	  CHECK(strstr(out, "no plants yet") && strstr(out, "species: basil, cactus, fern")); }
	/* refusals: exit 1, nothing changes */
	{ const char *a[] = { "-d", db_path, "-n", "use", "Olive", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 1 && strstr(out, "give its species too")); }
	{ const char *a[] = { "-d", db_path, "-n", "use", "Olive", "triffid", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 1 && strstr(out, "no species 'triffid'")); }
	{ const char *a[] = { "-d", db_path, "-n", "use", "", "fern", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 1 && strstr(out, "1 to 63 bytes")); }
	CHECK(strcmp(probe_plant(db_path), "") == 0);
	/* create, switch, switch back */
	{ const char *a[] = { "-d", db_path, "-n", "use", "Olive tree", "fern", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 0);
	  CHECK(strstr(out, "added: Olive tree is on the probe now (channel 0)") != NULL); }
	{ const char *a[] = { "-d", db_path, "-n", "use", "Basil", "basil", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 0); }
	CHECK(strcmp(probe_plant(db_path), "Basil") == 0);   /* though Olive tree's id is lower */
	{ const char *a[] = { "-d", db_path, "plants", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 0);
	  CHECK(strstr(out, "* Basil") && strstr(out, "(on the probe)") && strstr(out, "  Olive tree")); }
	{ const char *a[] = { "-d", db_path, "-n", "use", "Olive tree", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 0 && strstr(out, "Olive tree is on the probe")); }
	CHECK(strcmp(probe_plant(db_path), "Olive tree") == 0);
	/* without -n: the database changes; the reload can't be confirmed here (no real
	 * analyzer on this socket), so exit 2 with the reason */
	{ const char *a[] = { "-d", db_path, "-s", sock, "use", "Basil", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 2); }
	CHECK(strcmp(probe_plant(db_path), "Basil") == 0);
	/* a db that isn't there: exit 2, not created */
	{ const char *a[] = { "-d", "/nonexistent/plants.db", "plants", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 2 && strstr(out, "cannot open")); }
	{ const char *a[] = { "-d", db_path, "use", NULL };
	  CHECK(run_ctl(a, out, sizeof(out), &ms) == 1); }
	CHECK(unlink(db_path) == 0);
	/* WAL mode: a read-only connection that closes last leaves these behind */
	{ char side[128];
	  snprintf(side, sizeof(side), "%s-wal", db_path); (void)unlink(side);
	  snprintf(side, sizeof(side), "%s-shm", db_path); (void)unlink(side); }
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: test_plantctl <plantctl> <fake_analyzer> <data_dir>\n");
		return 2;
	}
	ctl_bin = argv[1];
	fake_bin = argv[2];

	test_text();
	if (!mkdtemp(dir)) {
		perror("test_plantctl: mkdtemp");
		return 1;
	}
	snprintf(sock, sizeof(sock), "%s/a.sock", dir);
	snprintf(fake_log, sizeof(fake_log), "%s/fake.log", dir);
	test_live();
	test_db(argv[3]);
	CHECK(unlink(fake_log) == 0);
	CHECK(rmdir(dir) == 0);   /* fails if a stopped fake left its socket behind */
	CHECK_DONE("test_plantctl");
}
