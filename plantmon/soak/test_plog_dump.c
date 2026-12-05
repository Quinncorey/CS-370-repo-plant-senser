/* test_plog_dump.c: plog_dump CSV, wall time, -f and exit codes (SYNTH data)
 *
 * usage: test_plog_dump <plog_dump binary>
 * Writes small logs with plog_append, runs the real plog_dump on them with
 * TZ=UTC0 and compares stdout byte for byte with the expected CSV.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "check.h"
#include "plog.h"

static char base[1024];
static const char *dump_bin;

static void rm_dir(const char *dir)
{
	char p[PATH_MAX];
	DIR *d = opendir(dir);
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
			snprintf(p, sizeof(p), "%.2000s/%.200s", dir, de->d_name);
			if (unlink(p) != 0)
				rm_dir(p);
		}
	closedir(d);
	rmdir(dir);
}

/* Reads a whole small file into buf (NUL-terminated). */
static int slurp(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(buf, 1, len - 1, f);
	buf[n] = '\0';
	fclose(f);
	return 0;
}

/* Runs plog_dump with args; stdout/stderr go to files. Returns the exit code, -1 on error. */
static int run_dump(char *const args[], char *out, size_t outlen, char *err, size_t errlen)
{
	char op[PATH_MAX], ep[PATH_MAX];
	int st;
	pid_t pid;

	snprintf(op, sizeof(op), "%s/out", base);
	snprintf(ep, sizeof(ep), "%s/err", base);
	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		if (!freopen(op, "w", stdout) || !freopen(ep, "w", stderr))
			_exit(127);
		execv(dump_bin, args);
		_exit(127);
	}
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st))
		return -1;
	if (slurp(op, out, outlen) != 0 || slurp(ep, err, errlen) != 0)
		return -1;
	return WEXITSTATUS(st);
}

static struct plog_rec agg(uint16_t boot, uint32_t mono, uint16_t soil, uint16_t spread,
			   int16_t temp, uint16_t rh, uint8_t n, uint8_t flags)
{
	struct plog_rec r = { 0 };

	r.agg = (struct pm_agg){ .mono_s = mono, .boot = boot, .soil = soil, .soil_spread = spread,
				 .temp = temp, .rh = rh, .flags = flags, .n = n };
	return r;
}

static const char header[] = "seq,boot,mono_s,wall,kind,soil_pct,spread_pct,temp_c,rh_pct,n,lost,flags\n";

/* Every record kind, wall time for boot 1 only, -f, and exit 3 for a gap record. */
static int test_kinds(void)
{
	char dir[PATH_MAX], jp[PATH_MAX], out[4096], err[2048];
	struct plog_rec r[5];
	struct plog *log;
	FILE *j;
	int rc;

	snprintf(dir, sizeof(dir), "%s/kinds", base);
	snprintf(jp, sizeof(jp), "%s/journal.log", base);
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	r[0] = agg(1, 100, 4523, 120, 2150, 4500, 10, PS_F_SYNTH);
	memset(&r[1], 0, sizeof(r[1]));
	r[1].flags = PLOG_F_EVENT;
	r[1].ev = (struct pm_event){ .ts_ns = 105250000000ull, .boot = 1, .kind = PM_EV_BUTTON,
				     .flags = PS_F_SYNTH };
	memset(&r[2], 0, sizeof(r[2]));
	r[2].flags = PLOG_F_GAP;
	r[2].gap = (struct pm_gap){ .mono_s = 110, .boot = 1, .lost = 3, .flags = PS_F_SYNTH };
	memset(&r[3], 0, sizeof(r[3]));
	r[3].flags = PLOG_F_EVENT;
	r[3].ev = (struct pm_event){ .ts_ns = 200000000000ull, .boot = 2, .kind = PM_EV_BOOT,
				     .detail = PM_BOOT_CLEAN, .flags = PS_F_SYNTH | PS_F_TIME_UNSYNCED };
	r[4] = agg(2, 210, 0, 0, -125, 0, 0, PS_F_SYNTH | PS_F_TIME_UNSYNCED | PS_F_SOIL_INVALID);
	REQUIRE(plog_append(log, r, 5) == 0);
	REQUIRE(plog_close(log) == 0);

	j = fopen(jp, "w");
	REQUIRE(j);
	fprintf(j, "2023-11-14T22:13:21+0000 pi plant-supervisor[9]: plant-store: BOOT boot=1 clean=1\n"
		   "2023-11-14T22:13:21+0000 pi plant-supervisor[9]: plant-store: CLOCK_SYNCED offset=1700000000 boot=1\n"
		   "2023-11-14T22:20:00+0000 pi plant-supervisor[9]: plant-store: CLOCK_SYNCED offset=1700000500 boot=1\n");
	REQUIRE(fclose(j) == 0);

	rc = run_dump((char *[]){ "plog_dump", "-j", jp, dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 3);  /* the gap record */
	CHECK(strcmp(out, "seq,boot,mono_s,wall,kind,soil_pct,spread_pct,temp_c,rh_pct,n,lost,flags\n"
			  "0,1,100,2023-11-14T22:15:00+0000,agg,45.23,1.20,21.50,45.00,10,,synth\n"
			  "1,1,105.250,2023-11-14T22:15:05+0000,button,,,,,,,synth\n"
			  "2,1,110,2023-11-14T22:15:10+0000,gap,,,,,,3,synth\n"
			  "3,2,200.000,,boot_clean,,,,,,,synth|unsynced\n"
			  "4,2,210,,agg,0.00,0.00,-1.25,0.00,0,,synth|unsynced|soil_invalid\n") == 0);
	CHECK(strstr(err, "differs from the first"));  /* the second offset is reported, not used */
	CHECK(strstr(err, "rows=5 aggs=2 events=2 gap_recs=1 gap_lost=3"));
	CHECK(strstr(err, "jumps=0"));
	CHECK(strstr(err, "no_wall=2 wall_span_s=10"));

	/* -f 3 skips the gap record: clean */
	rc = run_dump((char *[]){ "plog_dump", "-f", "3", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 0);
	CHECK(strncmp(out, header, sizeof(header) - 1) == 0);
	CHECK(strstr(out, "\n3,2,200.000,,boot_clean,"));
	CHECK(!strstr(out, "\n2,"));
	CHECK(strstr(err, "rows=2 ") && strstr(err, "first_seq=3 last_seq=4"));

	/* -t: soak started 26 h 3 min 10 s before record 0 (wall 1700000100) */
	rc = run_dump((char *[]){ "plog_dump", "-j", jp, "-t", "1699906310", dir, NULL },
		      out, sizeof(out), err, sizeof(err));
	CHECK(rc == 3);
	CHECK(strncmp(out, "seq,boot,mono_s,wall,kind,soil_pct,spread_pct,temp_c,rh_pct,n,lost,flags,elapsed_s,since_start\n",
		      sizeof(header) - 2 + sizeof(",elapsed_s,since_start")) == 0);
	CHECK(strstr(out, "\n0,1,100,2023-11-14T22:15:00+0000,agg,45.23,1.20,21.50,45.00,10,,synth,93790,26h 3m\n"));
	CHECK(strstr(out, "\n1,1,105.250,2023-11-14T22:15:05+0000,button,,,,,,,synth,93795,26h 3m\n"));
	CHECK(strstr(out, "\n2,1,110,2023-11-14T22:15:10+0000,gap,,,,,,3,synth,93800,26h 3m\n"));
	CHECK(strstr(out, "\n4,2,210,,agg,0.00,0.00,-1.25,0.00,0,,synth|unsynced|soil_invalid,,\n"));  /* no wall */

	/* a record before the start counts down */
	rc = run_dump((char *[]){ "plog_dump", "-j", jp, "-t", "1700000200", dir, NULL },
		      out, sizeof(out), err, sizeof(err));
	CHECK(strstr(out, "\n0,1,100,2023-11-14T22:15:00+0000,agg,45.23,1.20,21.50,45.00,10,,synth,-100,-0h 1m\n"));
	rc = run_dump((char *[]){ "plog_dump", "-t", "12x", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 1);
	return 0;
}

/* A seq jump (plog_skip_to, as after a power cut) and -f below the first record both exit 3. */
static int test_jumps(void)
{
	char dir[PATH_MAX], out[4096], err[2048];
	struct plog_rec r[2] = { agg(1, 10, 5000, 0, 2000, 5000, 10, 0),
				 agg(1, 20, 5000, 0, 2000, 5000, 10, 0) };
	struct plog *log;
	int rc;

	snprintf(dir, sizeof(dir), "%s/jumps", base);
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	REQUIRE(plog_append(log, r, 2) == 0);   /* seq 0, 1 */
	REQUIRE(plog_skip_to(log, 5) == 0);
	REQUIRE(plog_append(log, r, 1) == 0);   /* seq 5 */
	REQUIRE(plog_close(log) == 0);

	rc = run_dump((char *[]){ "plog_dump", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 3);
	CHECK(strstr(err, "JUMP from=1 to=5"));
	CHECK(strstr(err, "jumps=1 jump_missing=3"));
	CHECK(strstr(out, "\n0,1,10,,agg,50.00,0.00,20.00,50.00,10,,\n"));  /* no journal: empty wall */

	rc = run_dump((char *[]){ "plog_dump", "-f", "3", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 3);
	CHECK(strstr(err, "jumps=1 jump_missing=2"));

	rc = run_dump((char *[]){ "plog_dump", "-f", "5", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 0);

	rc = run_dump((char *[]){ "plog_dump", "-f", "x", dir, NULL }, out, sizeof(out), err, sizeof(err));
	CHECK(rc == 1);
	CHECK(strstr(err, "usage:"));
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: %s <plog_dump>\n", argv[0]);
		return 1;
	}
	dump_bin = argv[1];
	if (setenv("TZ", "UTC0", 1) != 0) {
		perror("setenv");
		return 1;
	}
	snprintf(base, sizeof(base), "%s/test_plog_dump.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_kinds();
	test_jumps();
	rm_dir(base);
	CHECK_DONE("test_plog_dump");
}
