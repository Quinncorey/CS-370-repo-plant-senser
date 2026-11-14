/* test_replay.c: the -R CSV reader, then sampler -R -> ring -> real plant-store -> disk
 *
 * usage: test_replay <plant-store> <plant-sampler>
 * Part 1 (unit, replay.o linked in): replay_parse_line takes exactly the format in
 * replay.h and rejects every near miss; replay_open checks the whole file (line
 * numbers, t_s order, the 128-character limit, no rows, missing file) and
 * replay_next notices a file changed after that check.
 * Part 2 (both real daemons, private ring and queue, no supervisor): a CSV replayed
 * at -x 1000 lands on disk row for row, every record PS_F_REPLAY and never
 * PS_F_SYNTH, one button event per watered row just before its aggregate, mono_s
 * steps equal to the t_s steps, and both daemons' lines end in [REPLAY].
 */
#define _XOPEN_SOURCE 700  /* nftw, mkdtemp */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <inttypes.h>
#include <mqueue.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"
#include "heartbeat.h"
#include "plog.h"
#include "proto.h"
#include "replay.h"

#define N(a) (sizeof(a) / sizeof((a)[0]))

/* CHECK, plus which input failed */
#define CASE(cond, what) do { \
	int before_ = check_failures; \
	CHECK(cond); \
	if (check_failures != before_) \
		fprintf(stderr, "  input: \"%s\"\n", what); \
} while (0)

#define ROWS        200
#define GAP_ROW     100      /* t_s jumps 60 s here instead of 10 */
#define DONE_MS     20000    /* ~2 s at the store's drain rate; room for valgrind */
#define SETTLE_MS   2500     /* the store polls the ring once a second */
#define TIMEOUT_MS  8000

static char base[1024];
static char logdir[1100], csv[1100], badcsv[1100], mq_name[64], ring_name[64];
static mqd_t mq_rd;
static struct replay_row want[ROWS];  /* what make_csv wrote, to compare with the disk */

struct good_case {
	const char *line;
	uint32_t t;
	int hs; uint16_t soil;
	int hb; int16_t temp; uint16_t rh;
	int w;
};

static const struct good_case good[] = {
	{ "0,72.50,22.10,48.00,0",        0,  1, 7250, 1, 2210, 4800, 0 },
	{ " 10 , 72.3 , , , 1 \r\n",      10, 1, 7230, 0, 0, 0, 1 },     /* spaces, CRLF, no BME */
	{ "20,,-5.5,0,0\n",               20, 0, 0,    1, -550, 0, 0 },  /* soil invalid */
	{ "30,0,-40,0,0",                 30, 1, 0,    1, -4000, 0, 0 }, /* every minimum */
	{ "4294967295,100,85,100,1",      4294967295u, 1, 10000, 1, 8500, 10000, 1 }, /* every maximum */
	{ "40,7,22.05,48.5,0",            40, 1, 700,  1, 2205, 4850, 0 },
};

static const char *const skip[] = { "", "\n", "\r\n", "   ", "# t_s,soil_pct", "  # indented" };

static const char *const bad[] = {
	"1,50,22,48",            /* 4 fields */
	"1,50,22,48,0,0",        /* 6 fields */
	"x,50,22,48,0", "-1,50,22,48,0", "1.5,50,22,48,0", ",50,22,48,0",
	"4294967296,50,22,48,0", /* t_s past u32 */
	"1,100.01,22,48,0", "1,-1,22,48,0", "1,72.,22,48,0", "1,72.123,22,48,0",
	"1,7a,22,48,0", "1,1234567,22,48,0", "1,.5,22,48,0",
	"1,50,22,,0", "1,50,,48,0",            /* temp/rh: both or neither */
	"1,50,85.01,48,0", "1,50,-40.01,48,0", "1,50,22,100.01,0", "1,50,22,-1,0",
	"1,50,22,48,2", "1,50,22,48,", "1,50,22,48,01", "1,50,22,48,yes",
};

static void test_parse(void)
{
	struct replay_row r;
	const char *why;

	for (size_t i = 0; i < N(good); i++) {
		const struct good_case *c = &good[i];

		why = NULL;
		CASE(replay_parse_line(c->line, &r, &why) == 1, c->line);
		CASE(r.t_s == c->t && r.have_soil == c->hs && r.soil == c->soil &&
		     r.have_bme == c->hb && r.temp == c->temp && r.rh == c->rh &&
		     r.watered == c->w, c->line);
	}
	for (size_t i = 0; i < N(skip); i++)
		CASE(replay_parse_line(skip[i], &r, &why) == 0, skip[i]);
	for (size_t i = 0; i < N(bad); i++) {
		why = NULL;
		CASE(replay_parse_line(bad[i], &r, &why) == -1 && why && *why, bad[i]);
	}
}

static int write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	int ok;

	if (!f)
		return -1;
	ok = fputs(text, f) >= 0;
	return fclose(f) == 0 && ok ? 0 : -1;
}

/* replay_open() on a file holding text: its return; *bad and *why as it left them. */
static int open_text(const char *text, struct replay *r, unsigned *bad, const char **why)
{
	char path[1100];

	snprintf(path, sizeof(path), "%s/unit.csv", base);
	if (write_file(path, text) != 0)
		return -9;
	*why = "";
	return replay_open(r, path, why, bad);
}

static void test_files(void)
{
	char path[1100], text[300];
	struct replay r;
	struct replay_row row;
	const char *why;
	unsigned bad;

	/* comments and blank lines between rows, no final newline */
	CHECK(open_text("# hdr\n0,50,22,48,0\n\n10,49,,,1\n# c\n20,,22,48,0", &r, &bad, &why) == 0);
	CHECK(r.rows == 3);
	CHECK(replay_next(&r, &row, &why) == 1 && row.t_s == 0 && row.soil == 5000);
	CHECK(replay_next(&r, &row, &why) == 1 && row.t_s == 10 && !row.have_bme && row.watered);
	CHECK(replay_next(&r, &row, &why) == 1 && row.t_s == 20 && !row.have_soil);
	CHECK(replay_next(&r, &row, &why) == 0);
	CHECK(replay_close(&r) == 0 && replay_close(&r) == 0);  /* twice is safe */

	/* the first bad line is reported by number, and nothing stays open */
	CHECK(open_text("0,50,22,48,0\n10,50,22,48,0\n10,50,22,48,0\n", &r, &bad, &why) == -1);
	CHECK(bad == 3 && strstr(why, "greater") && r.f == NULL);
	CHECK(open_text("0,50,22,48,0\n# ok\n1,2,3\n", &r, &bad, &why) == -1 && bad == 3);

	/* 128 characters is the limit, then an error: never silently split */
	memset(text, ' ', sizeof(text));
	memcpy(text, "0,50,22,48,0", 12);
	strcpy(text + REPLAY_LINE_MAX, "\n");
	CHECK(open_text(text, &r, &bad, &why) == 0 && replay_close(&r) == 0);
	memset(text, ' ', sizeof(text));
	memcpy(text, "0,50,22,48,0", 12);
	strcpy(text + REPLAY_LINE_MAX + 1, "\n");
	CHECK(open_text(text, &r, &bad, &why) == -1 && bad == 1 && strstr(why, "longer"));

	CHECK(open_text("# nothing\n\n", &r, &bad, &why) == -1 && bad == 0 && !strcmp(why, "no rows"));
	snprintf(path, sizeof(path), "%s/missing.csv", base);
	errno = 0;
	CHECK(replay_open(&r, path, &why, &bad) == -1 && bad == 0 && errno == ENOENT);

	/* checked at start, then edited under us: replay_next says so */
	CHECK(open_text("0,50,22,48,0\n10,50,22,48,0\n", &r, &bad, &why) == 0);
	snprintf(path, sizeof(path), "%s/unit.csv", base);
	CHECK(write_file(path, "0,50,22,48,0\nzzz\n") == 0);
	CHECK(replay_next(&r, &row, &why) == 1);
	CHECK(replay_next(&r, &row, &why) == -1 && strstr(why, "changed"));
	CHECK(replay_close(&r) == 0);
}

/* ---- Part 2: the daemons. Helpers copied from test_pipeline.c. ---- */

/* Starts argv unsupervised, its stderr in <base>/<name>.log. */
static pid_t start(const char *name, char *const argv[])
{
	char path[1200];
	pid_t pid;
	int fd;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if ((pid = fork()) != 0)
		return pid;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0 && dup2(fd, STDERR_FILENO) >= 0 && unsetenv(HB_ENV) == 0)
		execv(argv[0], argv);
	_exit(127);
}

/* Waits ms, draining the summary queue so the store never sees it full. */
static void drain_for(int ms)
{
	struct timespec ts = { 0, 100 * 1000000L };
	struct pm_mq_summary m;

	for (int i = 0; i < ms / 100; i++) {
		while (mq_receive(mq_rd, (char *)&m, sizeof(m), NULL) > 0)
			;
		nanosleep(&ts, NULL);
	}
}

/* Exit code of pid (128+sig if killed), or -1 if still running after TIMEOUT_MS. */
static int wait_exit(pid_t pid)
{
	int status;

	for (int i = 0; i < TIMEOUT_MS / 100; i++) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
		if (r < 0)
			return -1;
		drain_for(100);
	}
	kill(pid, SIGKILL);  /* hung: don't leave it running */
	waitpid(pid, &status, 0);
	return -1;
}

/* How many lines of <base>/<name>.log contain needle. */
static int count_in_log(const char *name, const char *needle)
{
	char path[1200], line[512];
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, needle) != NULL;
	fclose(f);
	return n;
}

/* How many lines of <base>/<name>.log contain both a and b. */
static int count_both(const char *name, const char *a, const char *b)
{
	char path[1200], line[512];
	int n = 0;
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, a) && strstr(line, b);
	fclose(f);
	return n;
}

static void show_log(const char *name)
{
	char path[1200], line[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return;
	fprintf(stderr, "--- %s ---\n", path);
	while (fgets(line, sizeof(line), f))
		fputs(line, stderr);
	fclose(f);
}

/* Lines in <base>/<name>.log; *unlabeled gets those not ending in " [REPLAY]". */
static int count_lines(const char *name, int *unlabeled)
{
	char path[1200], line[512];
	size_t len;
	int n = 0;
	FILE *f;

	*unlabeled = 0;
	snprintf(path, sizeof(path), "%s/%s.log", base, name);
	if (!(f = fopen(path, "r")))
		return -1;
	while (fgets(line, sizeof(line), f)) {
		n++;
		len = strlen(line);
		*unlabeled += len < 10 || strcmp(line + len - 10, " [REPLAY]\n") != 0;
	}
	fclose(f);
	return n;
}

static uint32_t t_of(int i) { return (uint32_t)(i * 10 + (i >= GAP_ROW ? 50 : 0)); }

/* 200 rows: soil drifts down, row 7 has no soil, row 9 no BME, rows 50 and 120 watered. */
static int make_csv(void)
{
	char soil[16], temp[16], rh[16];
	FILE *f = fopen(csv, "w");
	int ok;

	if (!f)
		return -1;
	ok = fputs("# t_s,soil_pct,temp_c,rh_pct,watered\n", f) >= 0;
	for (int i = 0; i < ROWS && ok; i++) {
		struct replay_row *w = &want[i];

		w->t_s = t_of(i);
		w->have_soil = i != 7;
		w->soil = w->have_soil ? (uint16_t)(8000 - i * 15) : 0;
		w->have_bme = i != 9;
		w->temp = w->have_bme ? (int16_t)(2000 + i) : 0;
		w->rh = w->have_bme ? (uint16_t)(5000 - i * 3) : 0;
		w->watered = i == 50 || i == 120;
		soil[0] = temp[0] = rh[0] = '\0';  /* empty field = no reading */
		if (w->have_soil)
			snprintf(soil, sizeof(soil), "%u.%02u", w->soil / 100u, w->soil % 100u);
		if (w->have_bme) {  /* every temp here is positive, so %d.%02d is exact */
			snprintf(temp, sizeof(temp), "%d.%02d", w->temp / 100, w->temp % 100);
			snprintf(rh, sizeof(rh), "%u.%02u", w->rh / 100u, w->rh % 100u);
		}
		ok = fprintf(f, "%" PRIu32 ",%s,%s,%s,%d\n", w->t_s, soil, temp, rh, w->watered) > 0;
	}
	return fclose(f) == 0 && ok ? 0 : -1;
}

/* The log: in order, every record replayed and never synthetic, row for row equal
 * to want[], one button event just before each watered row, mono_s steps = t_s steps. */
static int check_disk(void)
{
	struct plog_iter *it = plog_iter_open(logdir, 0);
	struct plog_rec rec;
	uint64_t next = 0, ev_ts = 0;
	uint32_t mono0 = 0;
	int rc, first = 1, i = 0, presses = 0, boots = 0, ev_pending = 0;

	REQUIRE(it != NULL);
	while ((rc = plog_iter_next(it, &rec)) == 1) {
		int before = check_failures;

		CHECK(rec.magic == PLOG_MAGIC && (first || rec.seq == next));
		first = 0;
		next = rec.seq + 1;
		if (rec.flags == PLOG_F_EVENT && rec.ev.kind == PM_EV_BOOT) {
			boots++;  /* the store's own, on a new boot counter */
			continue;
		}
		if (rec.flags == PLOG_F_EVENT) {
			CHECK(rec.ev.kind == PM_EV_BUTTON && rec.ev.boot != 0);
			CHECK((rec.ev.flags & PS_F_REPLAY) && !(rec.ev.flags & PS_F_SYNTH));
			CHECK(i < ROWS && want[i].watered && !ev_pending);  /* right before its row */
			ev_pending = 1;
			ev_ts = rec.ev.ts_ns;
			presses++;
		} else {
			const struct replay_row *w = &want[i];
			const struct pm_agg *a = &rec.agg;
			unsigned inv = (w->have_soil ? 0u : PS_F_SOIL_INVALID) |
				       (w->have_bme ? 0u : PS_F_BME_INVALID);

			REQUIRE(rec.flags == 0 && i < ROWS);
			CHECK((a->flags & PS_F_REPLAY) && !(a->flags & PS_F_SYNTH));
			CHECK((a->flags & (PS_F_SOIL_INVALID | PS_F_BME_INVALID)) == inv);
			CHECK(a->soil == w->soil && a->temp == w->temp && a->rh == w->rh);
			CHECK(a->n == (w->have_soil ? 10 : 0) && a->soil_spread == 0 && a->boot != 0);
			if (i == 0)
				mono0 = a->mono_s;
			CHECK(a->mono_s - mono0 == w->t_s - want[0].t_s);
			CHECK(ev_pending == w->watered);
			CHECK(!ev_pending || ev_ts == (uint64_t)a->mono_s * 1000000000u);
			ev_pending = 0;
			i++;
		}
		if (check_failures != before)
			fprintf(stderr, "  at seq %" PRIu64 " (csv row %d)\n", rec.seq, i);
	}
	CHECK(rc == 0);  /* clean end: no bad CRC */
	plog_iter_close(it);
	CHECK(i == ROWS && presses == 2 && boots <= 1);
	return 0;
}

/* Flag and file errors: exit 1 before touching the ring. */
static void test_refusals(const char *sampler)
{
	char *both[] = { (char *)sampler, "-R", csv, "-S", NULL };
	char *fast[] = { (char *)sampler, "-R", csv, "-x", "1001", NULL };
	char *lone[] = { (char *)sampler, "-x", "5", NULL };
	char *badf[] = { (char *)sampler, "-R", badcsv, "-r", ring_name, NULL };

	CHECK(write_file(badcsv, "0,50,22,48,0\n10,50,,48,0\n") == 0);
	CHECK(wait_exit(start("refuse", both)) == 1);
	CHECK(wait_exit(start("refuse", fast)) == 1);
	CHECK(wait_exit(start("refuse", lone)) == 1);
	CHECK(wait_exit(start("refuse", badf)) == 1);
	CHECK(count_both("refuse", "REPLAY_BAD_FILE", " line 2: ") == 1);  /* last run's log */
}

static void test_pipeline_run(const char *store_bin, const char *sampler_bin)
{
	char *store_argv[] = { (char *)store_bin, "-d", logdir, "-q", mq_name, "-r", ring_name, NULL };
	char *sampler_argv[] = { (char *)sampler_bin, "-R", csv, "-x", "1000", "-r", ring_name, NULL };
	pid_t store, sampler;
	int done = 0, n, unlabeled;

	store = start("store", store_argv);
	drain_for(500);
	sampler = start("sampler", sampler_argv);  /* no -c: a replay needs no plants.db */
	CHECK(store > 0 && sampler > 0);
	for (int ms = 0; ms < DONE_MS && !done; ms += 100) {
		done = count_in_log("sampler", "REPLAY_DONE rows=200 ") == 1;
		drain_for(100);
	}
	CHECK(done);
	drain_for(SETTLE_MS);
	CHECK(kill(sampler, SIGTERM) == 0 && wait_exit(sampler) == 0);
	CHECK(kill(store, SIGTERM) == 0 && wait_exit(store) == 0);

	CHECK(count_both("sampler", "REPLAY_DONE", " speed=") == 1);
	CHECK(count_in_log("sampler", "REPLAY_STOPPED") == 0);
	CHECK((n = count_lines("sampler", &unlabeled)) > 3 && unlabeled == 0);
	CHECK(count_both("store", "exit 0 (next_seq", "[REPLAY]") == 1);  /* R3a: from the ring's flags */
	CHECK(count_in_log("store", "[SYNTH]") == 0);
	check_disk();
	if (check_failures) {
		show_log("sampler");
		show_log("store");
	}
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

	if (argc != 3) {
		fprintf(stderr, "usage: %s <plant-store> <plant-sampler>\n", argv[0]);
		return 2;
	}
	snprintf(base, sizeof(base), "%s/replay.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(logdir, sizeof(logdir), "%s/log", base);
	snprintf(csv, sizeof(csv), "%s/run.csv", base);
	snprintf(badcsv, sizeof(badcsv), "%s/bad.csv", base);
	snprintf(mq_name, sizeof(mq_name), "/Plant_Queue_1_test_%ld_replay", (long)getpid());
	snprintf(ring_name, sizeof(ring_name), "/plantmon-ring-replay-%ld", (long)getpid());
	mq_rd = mq_open(mq_name, O_RDONLY | O_CREAT | O_NONBLOCK, 0600,
			&(struct mq_attr){ .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = (long)PM_MQ_MSGSIZE });
	if (mq_rd == (mqd_t)-1 || make_csv() != 0) {
		fprintf(stderr, "test_replay: setup failed\n");
		return 1;
	}

	test_parse();
	test_files();
	test_refusals(argv[2]);
	if (!check_failures)  /* the daemons only once the reader itself is right */
		test_pipeline_run(argv[1], argv[2]);

	if (mq_close(mq_rd) != 0 || mq_unlink(mq_name) != 0)
		perror(mq_name);
	shm_unlink(ring_name);  /* the supervisor's job in production */
	nftw(base, rm_one, 8, FTW_DEPTH | FTW_PHYS);
	CHECK_DONE("test_replay");
}
