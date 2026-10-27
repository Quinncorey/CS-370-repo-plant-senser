/* test_plog.c: append/recover/roll/retain/iterate tests for the sensor log (SYNTH data) */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "check.h"
#include "plog.h"

#define REC PLOG_REC_SIZE

static char base[1024];  /* well under PATH_MAX so derived paths fit */

static void mkpath(char *out, const char *name)
{
	snprintf(out, PATH_MAX, "%s/%s", base, name);
}

static void seg_path(char *out, const char *dir, uint64_t first)
{
	snprintf(out, PATH_MAX, "%.2000s/seg-%016" PRIx64 ".plog", dir, first);
}

static void rm_dir(const char *dir)
{
	char p[PATH_MAX];
	DIR *d = opendir(dir);
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
			snprintf(p, sizeof(p), "%.2000s/%.255s", dir, de->d_name);
			unlink(p);
		}
	closedir(d);
	rmdir(dir);
}

static long fsize(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 ? (long)st.st_size : -1;
}

static int count_segments(const char *dir)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	int n = 0;

	if (!d)
		return -1;
	while ((de = readdir(d)))
		if (strncmp(de->d_name, "seg-", 4) == 0)
			n++;
	closedir(d);
	return n;
}

static int flip_byte(const char *path, off_t off)
{
	unsigned char b;
	int fd = open(path, O_RDWR);
	int ret = -1;

	if (fd < 0)
		return -1;
	if (pread(fd, &b, 1, off) == 1) {
		b ^= 0x40;
		if (pwrite(fd, &b, 1, off) == 1)
			ret = 0;
	}
	close(fd);
	return ret;
}

static int append_raw(const char *path, const void *buf, size_t len)
{
	int fd = open(path, O_WRONLY | O_APPEND);
	int ret;

	if (fd < 0)
		return -1;
	ret = write(fd, buf, len) == (ssize_t)len ? 0 : -1;
	close(fd);
	return ret;
}

/* Appends n synthetic aggregates whose mono_s encodes their seq. */
static int append_n(struct plog *log, size_t n, uint16_t flags)
{
	struct plog_rec s[512];
	uint64_t seq = plog_next_seq(log);

	if (n > 512)
		return -1;
	for (size_t i = 0; i < n; i++) {
		s[i] = (struct plog_rec){ .flags = flags, .agg = {
			.mono_s = (uint32_t)(seq + i), .soil = 5000, .n = 10,
			.flags = PS_F_SYNTH,
		} };
	}
	return plog_append(log, s, n);
}

struct scan {
	uint64_t n, first, last;
	int errors;   /* -1 returns */
	int bad;      /* records whose mono_s != seq or seqs not consecutive */
};

static void scan_log(const char *dir, uint64_t from, struct scan *sc)
{
	struct plog_iter *it = plog_iter_open(dir, from);
	struct plog_rec r;
	int rc;

	memset(sc, 0, sizeof(*sc));
	if (!it) {
		sc->errors = 1000;
		return;
	}
	while ((rc = plog_iter_next(it, &r)) != 0) {
		if (rc < 0) {
			sc->errors++;
			continue;
		}
		if (sc->n == 0)
			sc->first = r.seq;
		else if (r.seq != sc->last + 1 && sc->errors == 0)
			sc->bad++;
		if (r.agg.mono_s != (uint32_t)r.seq || !(r.agg.flags & PS_F_SYNTH))
			sc->bad++;
		sc->last = r.seq;
		sc->n++;
	}
	plog_iter_close(it);
}

static int test_append_reopen(void)
{
	char dir[PATH_MAX];
	struct plog_recovery rep;
	struct plog *log;
	struct scan sc;

	mkpath(dir, "reopen");
	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 0 && rep.truncated_bytes == 0);
	CHECK(append_n(log, 100, 0) == 0);
	CHECK(plog_close(log) == 0);

	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 100 && rep.truncated_bytes == 0);
	CHECK(append_n(log, 50, 0) == 0);
	CHECK(plog_next_seq(log) == 150);
	CHECK(plog_close(log) == 0);

	scan_log(dir, 0, &sc);
	CHECK(sc.n == 150 && sc.first == 0 && sc.last == 149 && !sc.errors && !sc.bad);
	scan_log(dir, 120, &sc);
	CHECK(sc.n == 30 && sc.first == 120);
	rm_dir(dir);
	return 0;
}

/* A crash can leave any prefix of the last record on disk. */
static int test_torn_tail(void)
{
	char dir[PATH_MAX], seg[PATH_MAX];
	struct plog_recovery rep;
	struct plog *log;

	mkpath(dir, "torn");
	seg_path(seg, dir, 0);
	for (unsigned cut = 0; cut < REC; cut++) {
		log = plog_open(dir, 0, NULL);
		REQUIRE(log);
		CHECK(append_n(log, 11, 0) == 0);
		CHECK(plog_close(log) == 0);
		REQUIRE(truncate(seg, 10 * REC + cut) == 0);

		log = plog_open(dir, 0, &rep);
		REQUIRE(log);
		CHECK(rep.next_seq == 10);
		CHECK(rep.truncated_bytes == cut);
		CHECK(fsize(seg) == 10 * REC);
		CHECK(plog_close(log) == 0);
		rm_dir(dir);
	}
	return 0;
}

static int test_garbage_tail(void)
{
	char dir[PATH_MAX], seg[PATH_MAX], junk[REC];
	struct plog_recovery rep;
	struct plog *log;

	mkpath(dir, "garbage");
	seg_path(seg, dir, 0);
	memset(junk, 0xA5, sizeof(junk));
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 10, 0) == 0);
	CHECK(plog_close(log) == 0);
	REQUIRE(append_raw(seg, junk, sizeof(junk)) == 0);

	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 10 && rep.truncated_bytes == REC);
	CHECK(append_n(log, 1, 0) == 0);  /* lands right after record 9 */
	CHECK(plog_close(log) == 0);
	CHECK(fsize(seg) == 11 * REC);
	rm_dir(dir);
	return 0;
}

/* A bit flip in the active segment truncates from the bad record on (documented trade-off). */
static int test_bitflip_active(void)
{
	char dir[PATH_MAX], seg[PATH_MAX];
	struct plog_recovery rep;
	struct plog *log;
	struct scan sc;

	mkpath(dir, "bitflip");
	seg_path(seg, dir, 0);
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 100, 0) == 0);
	CHECK(plog_close(log) == 0);
	REQUIRE(flip_byte(seg, 40 * REC + 20) == 0);

	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 40 && rep.truncated_bytes == 60 * REC);
	CHECK(plog_close(log) == 0);
	scan_log(dir, 0, &sc);
	CHECK(sc.n == 40 && sc.last == 39 && !sc.errors && !sc.bad);
	rm_dir(dir);
	return 0;
}

static int test_roll_and_iterate(void)
{
	char dir[PATH_MAX], seg[PATH_MAX];
	struct plog_recovery rep;
	struct plog *log;
	struct scan sc;

	mkpath(dir, "roll");
	log = plog_open(dir, 10 * REC, NULL);
	REQUIRE(log);
	for (int i = 0; i < 35; i++)
		CHECK(append_n(log, 1, 0) == 0);
	CHECK(plog_close(log) == 0);
	CHECK(count_segments(dir) == 4);
	for (uint64_t f = 0; f <= 30; f += 10) {
		seg_path(seg, dir, f);
		CHECK(fsize(seg) == (f == 30 ? 5 : 10) * REC);
	}

	log = plog_open(dir, 10 * REC, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 35 && rep.segments == 4);
	CHECK(plog_close(log) == 0);

	scan_log(dir, 0, &sc);
	CHECK(sc.n == 35 && sc.last == 34 && !sc.errors && !sc.bad);
	scan_log(dir, 25, &sc);
	CHECK(sc.n == 10 && sc.first == 25);
	scan_log(dir, 1000, &sc);
	CHECK(sc.n == 0 && !sc.errors);
	rm_dir(dir);
	return 0;
}

static int test_sealed_corruption(void)
{
	char dir[PATH_MAX], seg[PATH_MAX];
	struct plog *log;
	struct plog_fsck fk;
	struct scan sc;

	mkpath(dir, "sealed");
	log = plog_open(dir, 10 * REC, NULL);
	REQUIRE(log);
	for (int i = 0; i < 35; i++)
		CHECK(append_n(log, 1, 0) == 0);
	CHECK(plog_close(log) == 0);
	seg_path(seg, dir, 10);
	REQUIRE(flip_byte(seg, 3 * REC + 12) == 0);

	/* Reader reports the bad segment and continues with the next one. */
	scan_log(dir, 0, &sc);
	CHECK(sc.errors == 1);
	CHECK(sc.n == 10 + 3 + 10 + 5);
	CHECK(plog_fsck(dir, &fk) == 0);
	CHECK(fk.records == 28 && fk.corrupt_segments == 1);

	/* Writer recovery only touches the active segment. */
	log = plog_open(dir, 10 * REC, NULL);
	REQUIRE(log);
	CHECK(plog_next_seq(log) == 35);
	CHECK(plog_close(log) == 0);
	CHECK(fsize(seg) == 10 * REC);
	rm_dir(dir);
	return 0;
}

static int test_iter_never_truncates(void)
{
	char dir[PATH_MAX], seg[PATH_MAX], junk[16];
	struct plog *log;
	struct scan sc;

	mkpath(dir, "iterro");
	seg_path(seg, dir, 0);
	memset(junk, 0x5A, sizeof(junk));
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 10, 0) == 0);
	CHECK(plog_close(log) == 0);
	REQUIRE(append_raw(seg, junk, sizeof(junk)) == 0);

	scan_log(dir, 0, &sc);
	CHECK(sc.n == 10 && !sc.errors);
	CHECK(fsize(seg) == 10 * REC + 16);
	rm_dir(dir);
	return 0;
}

static int test_live_tail(void)
{
	char dir[PATH_MAX];
	struct plog *log;
	struct plog_iter *it;
	struct plog_rec r;
	int n = 0;

	mkpath(dir, "live");
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 5, 0) == 0);
	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	while (plog_iter_next(it, &r) == 1)
		n++;
	CHECK(n == 5);
	CHECK(append_n(log, 3, 0) == 0);  /* writer keeps going; iterator resumes */
	while (plog_iter_next(it, &r) == 1)
		n++;
	CHECK(n == 8 && r.seq == 7);
	plog_iter_close(it);
	CHECK(plog_close(log) == 0);
	rm_dir(dir);
	return 0;
}

static int test_retention(void)
{
	char dir[PATH_MAX], seg[PATH_MAX];
	struct plog *log;
	struct scan sc;

	mkpath(dir, "retain");
	log = plog_open(dir, 10 * REC, NULL);
	REQUIRE(log);
	for (int i = 0; i < 35; i++)
		CHECK(append_n(log, 1, 0) == 0);
	/* total 35 recs = 1120 B; cap 700 B drops seg 0 (-> 800) then seg 10 (-> 480). */
	CHECK(plog_retain(log, 700, 0) == 0);
	CHECK(count_segments(dir) == 2);
	seg_path(seg, dir, 0);
	CHECK(fsize(seg) == -1);
	scan_log(dir, 0, &sc);
	CHECK(sc.n == 15 && sc.first == 20 && !sc.errors && !sc.bad);
	/* Never deletes the active segment. */
	CHECK(plog_retain(log, 1, 0) == 0);
	CHECK(count_segments(dir) == 1);
	seg_path(seg, dir, 30);
	CHECK(fsize(seg) == 5 * REC);
	/* Age-only limit with fresh files deletes nothing. */
	CHECK(plog_retain(log, 0, 3600) == 0);
	CHECK(count_segments(dir) == 1);
	CHECK(plog_close(log) == 0);
	rm_dir(dir);
	return 0;
}

static int test_drop_oldest(void)
{
	char dir[PATH_MAX];
	struct plog *log;
	struct scan sc;
	uint64_t first = 99;

	mkpath(dir, "drop");
	log = plog_open(dir, 10 * REC, NULL);
	REQUIRE(log);
	for (int i = 0; i < 25; i++)  /* segs 0, 10, 20 (active, 5 recs) */
		CHECK(append_n(log, 1, 0) == 0);
	CHECK(plog_drop_oldest(log, &first) == 0 && first == 0);
	CHECK(plog_drop_oldest(log, &first) == 0 && first == 10);
	/* Never the active segment. */
	CHECK(plog_drop_oldest(log, &first) == 1 && first == 10);
	CHECK(count_segments(dir) == 1);
	scan_log(dir, 0, &sc);
	CHECK(sc.n == 5 && sc.first == 20 && !sc.errors && !sc.bad);
	/* The log still appends after a drop. */
	CHECK(append_n(log, 1, 0) == 0 && plog_next_seq(log) == 26);
	CHECK(plog_close(log) == 0);
	rm_dir(dir);
	return 0;
}

/* A skip leaves one jump in the log; readers and recovery cross it. */
static int test_skip_to(void)
{
	char dir[PATH_MAX];
	struct plog_recovery rep;
	struct plog_fsck fs;
	struct plog *log;
	struct scan sc;

	mkpath(dir, "skip");
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 10, 0) == 0);
	errno = 0;
	CHECK(plog_skip_to(log, 5) == -1 && errno == EINVAL);
	CHECK(plog_skip_to(log, 10) == 0 && count_segments(dir) == 1);  /* no-op */
	CHECK(plog_skip_to(log, 74) == 0 && plog_next_seq(log) == 74);
	CHECK(count_segments(dir) == 2);
	CHECK(plog_close(log) == 0);

	/* Durable before anything lands past it: a reopen resumes at 74. */
	log = plog_open(dir, 0, &rep);
	REQUIRE(log);
	CHECK(rep.next_seq == 74 && rep.truncated_bytes == 0);
	CHECK(append_n(log, 6, 0) == 0);
	CHECK(plog_close(log) == 0);

	scan_log(dir, 0, &sc);  /* bad == 1: exactly the one jump, 9 -> 74 */
	CHECK(sc.n == 16 && sc.first == 0 && sc.last == 79 && !sc.errors && sc.bad == 1);
	scan_log(dir, 40, &sc);  /* from inside the gap */
	CHECK(sc.n == 6 && sc.first == 74 && !sc.errors && !sc.bad);
	CHECK(plog_fsck(dir, &fs) == 0 && fs.records == 16 && fs.corrupt_segments == 0);
	rm_dir(dir);
	return 0;
}

/* Skipping from an empty active segment removes it instead of sealing it. */
static int test_skip_empty(void)
{
	char dir[PATH_MAX], p[PATH_MAX];
	struct plog *log;
	struct scan sc;

	mkpath(dir, "skipempty");
	log = plog_open(dir, 0, NULL);  /* fresh: empty seg 0 */
	REQUIRE(log);
	CHECK(plog_skip_to(log, 100) == 0);
	CHECK(count_segments(dir) == 1);
	seg_path(p, dir, 0);
	CHECK(fsize(p) == -1);
	seg_path(p, dir, 100);
	CHECK(fsize(p) == 0);
	CHECK(append_n(log, 3, 0) == 0);
	CHECK(plog_close(log) == 0);
	scan_log(dir, 0, &sc);
	CHECK(sc.n == 3 && sc.first == 100 && sc.last == 102 && !sc.errors && !sc.bad);
	rm_dir(dir);
	return 0;
}

static int test_flags(void)
{
	char dir[PATH_MAX];
	struct plog *log;
	struct plog_iter *it;
	struct plog_rec r;

	mkpath(dir, "flags");
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	CHECK(append_n(log, 1, PLOG_F_GAP) == 0);
	CHECK(plog_close(log) == 0);
	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	CHECK(plog_iter_next(it, &r) == 1);
	CHECK(r.flags == PLOG_F_GAP && (r.gap.flags & PS_F_SYNTH));
	plog_iter_close(it);
	rm_dir(dir);
	return 0;
}

/* Every payload field survives append + iterate; header fields are stamped by plog, not the caller. */
static int test_payload_roundtrip(void)
{
	char dir[PATH_MAX];
	struct plog *log;
	struct plog_iter *it;
	struct plog_rec in[3], keep[3], r;

	mkpath(dir, "payload");
	log = plog_open(dir, 0, NULL);
	REQUIRE(log);
	in[0] = (struct plog_rec){ .crc = 0xdeadbeef, .magic = 0x1234, .seq = 99, .agg = {
		.mono_s = 123456, .boot = 7, .soil = 6543, .soil_spread = 21,
		.temp = -512, .rh = 4321, .flags = PS_F_REPLAY | PS_F_BME_INVALID, .n = 9,
	} };
	in[1] = (struct plog_rec){ .flags = PLOG_F_GAP, .gap = {
		.mono_s = 123466, .boot = 7, .lost = 70000, .flags = PS_F_SYNTH,
	} };
	in[2] = (struct plog_rec){ .flags = PLOG_F_EVENT, .ev = {
		.ts_ns = 0x0123456789abcdefull, .boot = 7, .kind = PM_EV_BUTTON,
		.flags = PS_F_REPLAY,
	} };
	memcpy(keep, in, sizeof(in));
	CHECK(plog_append(log, in, 3) == 0);
	CHECK(memcmp(keep, in, sizeof(in)) == 0);  /* caller's array untouched */
	CHECK(plog_close(log) == 0);

	it = plog_iter_open(dir, 0);
	REQUIRE(it);
	CHECK(plog_iter_next(it, &r) == 1);
	CHECK(r.seq == 0 && r.magic == PLOG_MAGIC && r.flags == 0);
	CHECK(r.agg.mono_s == 123456 && r.agg.boot == 7 && r.agg.soil == 6543 &&
	      r.agg.soil_spread == 21 && r.agg.temp == -512 && r.agg.rh == 4321 &&
	      r.agg.flags == (PS_F_REPLAY | PS_F_BME_INVALID) && r.agg.n == 9);
	CHECK(plog_iter_next(it, &r) == 1);
	CHECK(r.seq == 1 && r.flags == PLOG_F_GAP);
	CHECK(r.gap.mono_s == 123466 && r.gap.boot == 7 && r.gap.lost == 70000 &&
	      r.gap.flags == PS_F_SYNTH);
	CHECK(plog_iter_next(it, &r) == 1);
	CHECK(r.seq == 2 && r.flags == PLOG_F_EVENT);
	CHECK(r.ev.ts_ns == 0x0123456789abcdefull && r.ev.boot == 7 &&
	      r.ev.kind == PM_EV_BUTTON && r.ev.flags == PS_F_REPLAY);
	CHECK(plog_iter_next(it, &r) == 0);
	plog_iter_close(it);
	rm_dir(dir);
	return 0;
}

int main(void)
{
	const char *tmp = getenv("TMPDIR");

	snprintf(base, sizeof(base), "%s/plogtest.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	test_append_reopen();
	test_torn_tail();
	test_garbage_tail();
	test_bitflip_active();
	test_roll_and_iterate();
	test_sealed_corruption();
	test_iter_never_truncates();
	test_live_tail();
	test_retention();
	test_drop_oldest();
	test_skip_to();
	test_skip_empty();
	test_flags();
	test_payload_roundtrip();
	rmdir(base);
	CHECK_DONE("test_plog");
}
