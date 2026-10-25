/* plant-store.c: T1 appender (CRC32 + seq), T2 flusher (fsync 1/min), T3 heartbeat, crash recovery
 *
 * usage: plant-store [-d dir] [-q mq_name] [-B boot_id_path] [-C clock_file] [-i sync_s]
 *                    [-b seg_bytes] [-m max_bytes] [-a max_days] [-S]
 *   -q  summary queue name (default PM_MQ_NAME); tests pass a private one
 *   -B  file holding the kernel boot_id (default BOOT_ID_PATH); tests fake reboots with it
 *   -C  test only: read the clock sync state ("0"/"1") from this file instead of adjtimex
 *   -S  synthesize aggregates instead of reading the shm ring (all flagged PS_F_SYNTH;
 *       one per APPEND_PERIOD_S, i.e. faster than the real 0.1 Hz)
 *
 * Time: the store stamps the boot counter (<dir>/boot, bumped only when the
 * kernel boot_id changes) into every record, and ORs PS_F_TIME_UNSYNCED while
 * the clock is unsynced. Records are ordered by seq, never by mono_s, which
 * restarts each boot. Wall time is mono_s + the offset from the last
 * "CLOCK_SYNCED offset=<s> boot=<n>" line for that boot.
 *
 * After each append T1 sends one 8 B pm_mq_summary (proto.h). Any send failure,
 * full queue included, exits 2: the records are already in the log and the
 * analyzer catches up from its own cursor after the restart.
 *
 * Exit codes: 0 clean shutdown on SIGTERM/SIGINT or when the supervisor goes
 * away (heartbeat EPIPE), 1 startup failure, 2 runtime I/O failure.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <mqueue.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"
#include "plog.h"
#include "proto.h"
#include "ring.h"

#define DEFAULT_DIR     "/var/lib/plantmon/log"
#define APPEND_PERIOD_S 1
#define BATCH           256
#define HB_STALL_S      3   /* withhold beats once the appender is idle this long */
#define BOOT_ID_PATH    "/proc/sys/kernel/random/boot_id"
#define BOOT_FILE       "boot"
#define BOOT_TMP        "boot.tmp"
#define BOOT_ID_MAX     64  /* kernel gives a 36-char UUID; room for a test's fake id */

struct store {
	struct plog *log;
	uint16_t boot;         /* boot counter stamped into every record */
	const char *clock_file; /* -C: test override for the sync state, NULL = ask the kernel */
	int synced;            /* -1 not checked yet, else last clock_synced(); appender only */
	int adj_warned;
	mqd_t mq;              /* summary queue to the analyzer, write-only, non-blocking */
	struct pm_ring *ring;  /* NULL until attached (or in synth mode) */
	int synth;
	unsigned sync_s;
	uint64_t max_bytes, max_age_s;
	atomic_int stop;
	atomic_int fatal;
	atomic_uint_fast64_t progress;  /* appender loop count, read by T3 */
};

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	fputs("plant-store: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static uint32_t mono_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)ts.tv_sec;
}

/* Sleeps up to secs, waking early if stop is set. */
static void nap(struct store *st, unsigned secs)
{
	struct timespec ts = { 0, 100 * 1000000L };

	for (unsigned i = 0; i < secs * 10 && !atomic_load(&st->stop); i++)
		nanosleep(&ts, NULL);
}

static void die_async(struct store *st)
{
	atomic_store(&st->fatal, 1);
	kill(getpid(), SIGTERM);  /* main thread is in sigwait() */
}

static int ring_attach(struct store *st)
{
	struct pm_ring *r;
	int fd = shm_open(RING_SHM_NAME, O_RDWR, 0);

	if (fd < 0)
		return -1;  /* sampler not up yet; caller retries quietly */
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (close(fd) != 0)
		logmsg("close shm fd: %s", strerror(errno));
	if (r == MAP_FAILED) {
		logmsg("mmap %s: %s", RING_SHM_NAME, strerror(errno));
		return -1;
	}
	if (r->magic != RING_MAGIC || r->capacity != RING_CAPACITY) {
		logmsg("ring %s: bad magic/capacity", RING_SHM_NAME);
		munmap(r, sizeof(*r));
		return -1;
	}
	st->ring = r;
	logmsg("attached to %s", RING_SHM_NAME);
	return 0;
}

static void close_mq(mqd_t q)
{
	if (mq_close(q) != 0)
		logmsg("mq_close: %s", strerror(errno));
}

/* Opens (creating if needed) the summary queue; refuses one whose attrs don't match proto.h. */
static mqd_t mq_setup(const char *name)
{
	struct mq_attr want = { .mq_maxmsg = PM_MQ_DEPTH, .mq_msgsize = PM_MQ_MSGSIZE }, got;
	mqd_t q = mq_open(name, O_WRONLY | O_CREAT | O_NONBLOCK, 0660, &want);

	if (q == (mqd_t)-1) {
		logmsg("mq_open %s: %s", name, strerror(errno));
		return q;
	}
	if (mq_getattr(q, &got) != 0) {
		logmsg("mq_getattr %s: %s", name, strerror(errno));
		goto bad;
	}
	if (got.mq_maxmsg != PM_MQ_DEPTH || got.mq_msgsize != (long)PM_MQ_MSGSIZE) {
		logmsg("mq %s: depth %ld msgsize %ld, want %d/%zu",
		       name, got.mq_maxmsg, got.mq_msgsize, PM_MQ_DEPTH, PM_MQ_MSGSIZE);
		goto bad;
	}
	return q;
bad:
	close_mq(q);
	return (mqd_t)-1;
}

/* One pm_mq_summary per successful append. -1 on any send failure (caller exits 2). */
static int doorbell(struct store *st, size_t n)
{
	struct pm_mq_summary m = {
		.next_seq_lo = (uint32_t)plog_next_seq(st->log),
		.appended = (uint16_t)n,   /* n <= BATCH (256) */
		.store_status = 0,         /* PM_STORE_F_IO_FAULT comes with the EIO item */
		.version = PM_MQ_VERSION,
	};

	if (mq_send(st->mq, (const char *)&m, sizeof(m), 0) != 0) {
		logmsg("mq_send: %s", strerror(errno));
		return -1;
	}
	return 0;
}

/* One synthetic aggregate: soil drying 80% -> 20% of range, temp/rh on a slow triangle. */
static void synth_tick(struct plog_rec *rec, uint64_t tick)
{
	int tri = (int)(tick % 600) < 300 ? (int)(tick % 600) : 600 - (int)(tick % 600);

	*rec = (struct plog_rec){ .agg = {
		.mono_s = mono_s(),
		.soil = (uint16_t)(8000 - tick % 6000), .soil_spread = 20,
		.temp = (int16_t)(2000 + tri), .rh = (uint16_t)(4500 - tri * 2),
		.flags = PS_F_SYNTH, .n = 10,
	} };
}

/*
 * Reads a one-line text file (relative to dirfd, or absolute) into buf, newline
 * stripped. 1: file missing and missing_ok. 0: ok. -1: failure (logged).
 */
static int read_text(int dirfd, const char *path, char *buf, size_t len, int missing_ok)
{
	ssize_t n;
	int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC), rc = -1;

	if (fd < 0) {
		if (errno == ENOENT && missing_ok)
			return 1;
		logmsg("open %s: %s", path, strerror(errno));
		return -1;
	}
	n = read(fd, buf, len - 1);
	if (n < 0) {
		logmsg("read %s: %s", path, strerror(errno));
		goto out;
	}
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	rc = 0;
out:
	if (close(fd) != 0) {
		logmsg("close %s: %s", path, strerror(errno));
		rc = -1;
	}
	return rc;
}

/* 1 if the wall clock is NTP-synced, else 0. -C file ("0"/"1") overrides the kernel. */
static int clock_synced(struct store *st)
{
	struct timex tx = { .modes = 0 };  /* read-only query, needs no privilege */
	char buf[8];
	int r;

	if (st->clock_file) {
		if (read_text(AT_FDCWD, st->clock_file, buf, sizeof(buf), 0) != 0)
			return 0;  /* logged by read_text */
		return buf[0] == '1';
	}
	r = adjtimex(&tx);
	if (r < 0) {
		if (!st->adj_warned) {
			logmsg("adjtimex: %s; treating clock as unsynced", strerror(errno));
			st->adj_warned = 1;
		}
		return 0;
	}
	return r != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

/*
 * Logs the clock state on the first pass and on every change. The SYNCED
 * offset is the only source of wall time: wall = mono_s + offset (this boot).
 */
static void clock_check(struct store *st)
{
	struct timespec rt, mono;
	int s = clock_synced(st);

	if (s == st->synced)
		return;
	st->synced = s;
	if (!s) {
		logmsg("CLOCK_UNSYNCED boot=%u", st->boot);
		return;
	}
	clock_gettime(CLOCK_REALTIME, &rt);
	clock_gettime(CLOCK_MONOTONIC, &mono);
	logmsg("CLOCK_SYNCED offset=%lld boot=%u", (long long)(rt.tv_sec - mono.tv_sec), st->boot);
}

/* Fields the store owns, set just before append; the sampler leaves boot 0. */
static void stamp(const struct store *st, struct plog_rec *recs, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (!st->synced)  /* flags sits at the same offset in every payload */
			recs[i].agg.flags |= PS_F_TIME_UNSYNCED;
		if (recs[i].flags & PLOG_F_EVENT)
			recs[i].ev.boot = st->boot;
		else if (recs[i].flags & PLOG_F_GAP)
			recs[i].gap.boot = st->boot;
		else
			recs[i].agg.boot = st->boot;
	}
}

/* stamp + append + doorbell. -1 on any failure (caller exits 2). */
static int append(struct store *st, struct plog_rec *recs, size_t n)
{
	stamp(st, recs, n);
	if (plog_append(st->log, recs, n) != 0)
		return -1;
	return doorbell(st, n);
}

static void *appender(void *arg)
{
	struct store *st = arg;
	struct plog_rec buf[BATCH];
	uint32_t seen_overruns = 0;
	uint64_t tick = 0;

	while (!atomic_load(&st->stop)) {
		clock_check(st);
		if (st->synth) {
			synth_tick(buf, tick++);
			if (append(st, buf, 1) != 0)
				goto fail;
		} else if (!st->ring) {
			if (ring_attach(st) == 0)
				seen_overruns = atomic_load(&st->ring->overruns);
		} else {
			uint32_t ov = atomic_load(&st->ring->overruns);
			size_t n;

			if (ov != seen_overruns) {
				struct plog_rec gap = { .flags = PLOG_F_GAP,
					.gap = { .mono_s = mono_s(), .lost = ov - seen_overruns } };

				logmsg("ring overrun: %" PRIu32 " aggregates lost", ov - seen_overruns);
				if (append(st, &gap, 1) != 0)
					goto fail;
				seen_overruns = ov;
			}
			while ((n = ring_pop_batch(st->ring, buf, BATCH)) > 0)
				if (append(st, buf, n) != 0)
					goto fail;
		}
		atomic_fetch_add(&st->progress, 1);
		nap(st, APPEND_PERIOD_S);
	}
	return NULL;
fail:
	logmsg("append or doorbell failed; exiting for supervisor restart");
	die_async(st);
	return NULL;
}

static void *flusher(void *arg)
{
	struct store *st = arg;

	while (!atomic_load(&st->stop)) {
		nap(st, st->sync_s);
		if (atomic_load(&st->stop))
			break;  /* plog_close() does the final sync */
		if (plog_sync(st->log) != 0) {
			logmsg("fdatasync failed; exiting for supervisor restart");
			die_async(st);
			break;
		}
		if ((st->max_bytes || st->max_age_s) &&
		    plog_retain(st->log, st->max_bytes, st->max_age_s) != 0)
			logmsg("retention pass failed (will retry)");
	}
	return NULL;
}

/* T3: beats at HB_PERIOD_S while the appender is looping; a wedged appender goes silent. */
static void *heartbeat(void *arg)
{
	struct store *st = arg;
	uint_fast64_t seen = atomic_load(&st->progress);
	unsigned idle_s = 0;

	while (!atomic_load(&st->stop)) {
		uint_fast64_t p;

		nap(st, HB_PERIOD_S);
		if (atomic_load(&st->stop))
			break;
		p = atomic_load(&st->progress);
		if (p != seen) {
			seen = p;
			idle_s = 0;
		} else if (++idle_s >= HB_STALL_S) {
			if (idle_s == HB_STALL_S)
				logmsg("appender idle %us; withholding heartbeat", idle_s);
			continue;
		}
		if (hb_beat() == 0)
			continue;
		if (errno == EPIPE) {
			logmsg("supervisor gone; shutting down");
			kill(getpid(), SIGTERM);  /* clean exit 0, not fatal */
		} else {
			logmsg("heartbeat send: %s", strerror(errno));
			die_async(st);
		}
		break;
	}
	return NULL;
}

static int parse_u64(const char *s, uint64_t *out)
{
	char *end;

	errno = 0;
	*out = strtoull(s, &end, 10);
	if (errno || end == s || *end || *s == '-') {
		logmsg("bad number: %s", s);
		return -1;
	}
	return 0;
}

/* Writes "<id> <boot>\n" to BOOT_FILE atomically: tmp, fsync, rename, fsync dir. */
static int boot_save(int dirfd, const char *id, unsigned boot)
{
	int fd = openat(dirfd, BOOT_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (fd < 0) {
		logmsg("open %s: %s", BOOT_TMP, strerror(errno));
		return -1;
	}
	if (dprintf(fd, "%s %u\n", id, boot) < 0) {
		logmsg("write %s: %s", BOOT_TMP, strerror(errno));
		goto fail;
	}
	if (fsync(fd) != 0) {
		logmsg("fsync %s: %s", BOOT_TMP, strerror(errno));
		goto fail;
	}
	if (close(fd) != 0) {
		logmsg("close %s: %s", BOOT_TMP, strerror(errno));
		return -1;
	}
	if (renameat(dirfd, BOOT_TMP, dirfd, BOOT_FILE) != 0) {
		logmsg("rename %s: %s", BOOT_TMP, strerror(errno));
		return -1;
	}
	if (fsync(dirfd) != 0) {
		logmsg("fsync log dir: %s", strerror(errno));
		return -1;
	}
	return 0;
fail:
	close(fd);
	return -1;
}

/*
 * Boot counter: bumps only when the kernel boot_id changes, so a store
 * restart within one boot keeps its number. 0 = never stamped (old records).
 */
static int boot_setup(const char *dir, const char *id_path, uint16_t *out)
{
	char id[BOOT_ID_MAX], line[BOOT_ID_MAX + 16], old[BOOT_ID_MAX];
	unsigned cnt = 0, boot;
	int dirfd, r, end = 0, rc = -1;

	dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd < 0) {
		logmsg("open %s: %s", dir, strerror(errno));
		return -1;
	}
	if (read_text(AT_FDCWD, id_path, id, sizeof(id), 0) != 0)
		goto out;
	if (!id[0] || strchr(id, ' ')) {
		logmsg("%s: bad boot id", id_path);
		goto out;
	}
	r = read_text(dirfd, BOOT_FILE, line, sizeof(line), 1);
	if (r < 0)
		goto out;
	if (r == 0) {
		if (sscanf(line, "%63s %5u%n", old, &cnt, &end) != 2 || line[end] ||
		    cnt == 0 || cnt > UINT16_MAX) {
			logmsg("%s/%s: unparseable (\"%s\"); fix or remove it", dir, BOOT_FILE, line);
			goto out;
		}
		if (strcmp(old, id) == 0) {
			*out = (uint16_t)cnt;
			logmsg("boot %u (same boot, store restart)", cnt);
			rc = 0;
			goto out;
		}
	}
	boot = cnt + 1;
	if (boot > UINT16_MAX) {
		logmsg("boot counter wrapped at %u", UINT16_MAX);
		boot = 1;
	}
	if (boot_save(dirfd, id, boot) != 0)
		goto out;
	*out = (uint16_t)boot;
	logmsg("boot %u (new boot)", boot);
	rc = 0;
out:
	if (close(dirfd) != 0)
		logmsg("close %s: %s", dir, strerror(errno));
	return rc;
}

int main(int argc, char **argv)
{
	struct store st = { .sync_s = 60, .synced = -1 };
	const char *dir = DEFAULT_DIR, *mq_name = PM_MQ_NAME, *id_path = BOOT_ID_PATH;
	uint64_t v, seg_bytes = 0, last_seq;
	struct plog_recovery rep;
	pthread_t t1, t2, t3;
	sigset_t set;
	int sig, opt, hb, rc = 0;

	while ((opt = getopt(argc, argv, "d:q:B:C:i:b:m:a:S")) != -1) {
		switch (opt) {
		case 'd': dir = optarg; break;
		case 'q': mq_name = optarg; break;
		case 'B': id_path = optarg; break;
		case 'C': st.clock_file = optarg; break;
		case 'i':
			if (parse_u64(optarg, &v) != 0 || v == 0 || v > 3600) {
				logmsg("-i: sync interval must be 1..3600 s");
				return 1;
			}
			st.sync_s = (unsigned)v;
			break;
		case 'b':
			if (parse_u64(optarg, &seg_bytes) != 0 || seg_bytes < PLOG_REC_SIZE) {
				logmsg("-b: segment size must be >= %u bytes", PLOG_REC_SIZE);
				return 1;
			}
			break;
		case 'm': if (parse_u64(optarg, &st.max_bytes) != 0) return 1; break;
		case 'a':
			if (parse_u64(optarg, &v) != 0)
				return 1;
			st.max_age_s = v * 86400u;
			break;
		case 'S': st.synth = 1; break;
		default:
			fprintf(stderr, "usage: %s [-d dir] [-q mq_name] [-B boot_id_path] [-C clock_file] [-i sync_s] [-b seg_bytes] [-m max_bytes] [-a max_days] [-S]\n",
				argv[0]);
			return 1;
		}
	}
	/* Block signals before creating threads so only sigwait() sees them. */
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	if (pthread_sigmask(SIG_BLOCK, &set, NULL) != 0) {
		logmsg("pthread_sigmask failed");
		return 1;
	}

	hb = hb_init();
	if (hb < 0) {
		logmsg("heartbeat fd from %s: %s", HB_ENV, strerror(errno));
		return 1;
	}
	logmsg("heartbeat %s", hb ? "enabled" : "disabled (no " HB_ENV ")");

	/* Before plog_open: a bad queue fails startup before anything touches disk. */
	st.mq = mq_setup(mq_name);
	if (st.mq == (mqd_t)-1) {
		hb_close();
		return 1;
	}
	st.log = plog_open(dir, (size_t)seg_bytes, &rep);
	if (!st.log) {
		logmsg("cannot open log in %s", dir);
		close_mq(st.mq);
		hb_close();
		return 1;
	}
	logmsg("recovered %s: next_seq %" PRIu64 ", %zu segment(s), %" PRIu64 " torn bytes dropped%s",
	       dir, rep.next_seq, rep.segments, rep.truncated_bytes,
	       st.synth ? " [SYNTH source]" : "");
	if (boot_setup(dir, id_path, &st.boot) != 0) {
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}

	if (pthread_create(&t1, NULL, appender, &st) != 0) {
		logmsg("pthread_create appender failed");
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}
	if (pthread_create(&t2, NULL, flusher, &st) != 0) {
		logmsg("pthread_create flusher failed");
		atomic_store(&st.stop, 1);
		pthread_join(t1, NULL);
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}
	if (pthread_create(&t3, NULL, heartbeat, &st) != 0) {
		logmsg("pthread_create heartbeat failed");
		atomic_store(&st.stop, 1);
		pthread_join(t1, NULL);
		pthread_join(t2, NULL);
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}

	if (sigwait(&set, &sig) != 0)
		logmsg("sigwait failed; shutting down");
	atomic_store(&st.stop, 1);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	pthread_join(t3, NULL);
	close_mq(st.mq);  /* no unlink: the supervisor owns that */
	if (hb_close() != 0)
		logmsg("close heartbeat fd: %s", strerror(errno));
	if (st.ring && munmap(st.ring, sizeof(*st.ring)) != 0)
		logmsg("munmap ring: %s", strerror(errno));
	last_seq = plog_next_seq(st.log);
	if (plog_close(st.log) != 0)
		rc = 2;
	if (atomic_load(&st.fatal))
		rc = 2;
	logmsg("exit %d (next_seq %" PRIu64 ")", rc, last_seq);
	return rc;
}
