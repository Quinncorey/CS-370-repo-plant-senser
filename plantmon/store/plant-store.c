/* plant-store.c: T1 appender (CRC32 + seq), T2 flusher (fsync 1/min), T3 heartbeat, crash recovery
 *
 * usage: plant-store [-d dir] [-q mq_name] [-r ring] [-B boot_id_path] [-C clock_file] [-i sync_s]
 *                    [-b seg_bytes] [-m max_bytes] [-a max_days] [-H hold_recs] [-R headroom] [-S]
 *   -H  records held in memory during a storage fault (default 360 = 1 h, max 2160)
 *   -R  test only: seqs reserved past next_seq per seqmark write (default SEQ_HEADROOM)
 *   -q  summary queue name (default PM_MQ_NAME); tests pass a private one
 *   -r  shm ring name (default RING_SHM_NAME); tests pass a private one
 *   -B  file holding the kernel boot_id (default BOOT_ID_PATH); tests fake reboots with it
 *   -C  test only: read the clock sync state ("0"/"1") from this file instead of adjtimex
 *   -S  synthesize aggregates instead of reading the shm ring (all flagged PS_F_SYNTH;
 *       one per APPEND_PERIOD_S, i.e. faster than the real 0.1 Hz)
 * Log lines say [SYNTH]/[REPLAY] while the data is synthesized/replayed: [SYNTH]
 * always with -S, else per the newest ring record.
 *
 * Time: the store stamps the boot counter (<dir>/boot, bumped only when the
 * kernel boot_id changes) into every record, and ORs PS_F_TIME_UNSYNCED while
 * the clock is unsynced. Records are ordered by seq, never by mono_s, which
 * restarts each boot. Wall time is mono_s + the offset from the last
 * "CLOCK_SYNCED offset=<s> boot=<n>" line for that boot.
 *
 * Power cuts: <dir>/seqmark holds "<mark> run" while running, and no seq >= mark
 * is handed out until a higher mark is durable (reserve()). A clean exit rewrites
 * it as "<last_seq> clean". A new boot that finds "run" was an unclean reset: the
 * seqs from the recovered next_seq up to the mark may have been lost from the
 * page cache, so the store skips them (plog_skip_to) and logs SEQ_GAP from=<next>
 * to=<mark-1> lost<=<n>. Each new boot logs BOOT boot=<n> clean=0|1 and appends
 * one PM_EV_BOOT record; a same-boot restart logs BOOT ... restart only.
 *
 * After each append T1 sends one 8 B pm_mq_summary (proto.h). A full queue
 * (EAGAIN: analyzer down or behind) drops that doorbell and counts it, as proto.h
 * says: the records are already in the log and the analyzer catches up from its
 * own cursor. MQ_FULL dropped=N on the first drop and at most once a minute, then
 * MQ_FULL cleared dropped=N on the next good send. Any other send failure outside
 * a storage fault exits 2.
 *
 * Storage faults (DESIGN.md failure table):
 *   ENOSPC  delete the oldest sealed segment and retry (LOG_ROTATE deleted=1
 *           first_seq=<n> reason=enospc); with only the active segment left,
 *           treat it like EIO.
 *   EIO/EROFS on write  hold up to -H records in memory (stamped on arrival),
 *           set PM_STORE_F_IO_FAULT in every summary, retry every 10 s, drain
 *           oldest-first, then one GAP record for anything the full hold dropped.
 *           STORAGE_FAULT / STORAGE_HOLD_FULL / STORAGE_RECOVERED go to stderr and
 *           the system journal. A failed send during a fault is only logged.
 *   fdatasync failure  flag, journal (STORAGE_FAULT op=fdatasync), exit 2: a
 *           retried fsync can't be trusted, and plog_open's CRC scan finds what
 *           really reached the disk.
 *
 * Exit codes: 0 clean shutdown on SIGTERM/SIGINT or when the supervisor goes
 * away (heartbeat EPIPE), 1 startup failure, 2 runtime I/O failure (not a write
 * EIO/ENOSPC, which the store rides out).
 */

/*
 * Big picture:
 *
 *   shm ring (from sampler) --> T1 appender --> plog segment files on microSD
 *                                   |               (CRC32 + seq per record)
 *                                   `--> 8 B doorbell on the mqueue --> analyzer
 *   T2 flusher:   fdatasync() the log about once a minute
 *   T3 heartbeat: beats while T1's loop counter moves
 *   main thread:  setup, then sigwait() until SIGTERM/SIGINT
 *
 * Mechanism D in one sentence: every record gets a CRC32 and a sequence
 * number before it is written, so after any crash or power cut, plog_open()
 * can scan the files, keep every record whose CRC checks, and know exactly
 * which seqs are missing, instead of trusting whatever bytes happen to be
 * on the card.
 *
 * Why fsync only once a minute: an SD card wears out with every flush, and
 * a minute of 10 s aggregates is 6 records. Losing at most that on a power
 * cut is the trade-off (DESIGN.md), and the seqmark scheme above makes the
 * loss VISIBLE as a SEQ_GAP rather than silent.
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
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "heartbeat.h"
#include "plog.h"
#include "proto.h"
#include "ring.h"

#define DEFAULT_DIR     "/var/lib/plantmon/log"
#define APPEND_PERIOD_S 1     /* T1 drains the ring once a second */
#define BATCH           256   /* max records per drain; the ring holds 64, so one pop always empties it */
#define HB_STALL_S      3   /* withhold beats once the appender is idle this long */
#define BOOT_ID_PATH    "/proc/sys/kernel/random/boot_id"
#define BOOT_FILE       "boot"      /* our own boot counter, 1, 2, 3, ... */
#define BOOT_TMP        "boot.tmp"  /* written then rename()d over BOOT_FILE: atomic replace */
#define BOOT_ID_MAX     64  /* kernel gives a 36-char UUID; room for a test's fake id */
#define SEQMARK_FILE    "seqmark"
#define SEQMARK_TMP     "seqmark.tmp"  /* same tmp + rename trick as BOOT_TMP */
#define SEQ_HEADROOM    64    /* -R: seqs reserved past next_seq per mark write (~10 min at 0.1 Hz) */
#define HEADROOM_MAX    (1u << 20)
#define HOLD_DEFAULT    360   /* -H: 1 h of 10 s aggregates */
#define HOLD_MAX        2160  /* 6 h, 69 KB, static */
#define HOLD_RETRY_S    10    /* drain attempt interval during a fault */
#define FAULT_REPEAT_S  60    /* STORAGE_FAULT line + doorbell while still down */
#define MQ_LOG_EVERY_S  60    /* repeat MQ_FULL at most once a minute */

/* Records kept in RAM while the card is failing (EIO/EROFS). Static, not
 * malloc'd: a storage fault is exactly when we do not want a new failure mode,
 * and 2160 x 32 B = 69 KB is small. */
static struct plog_rec hold_buf[HOLD_MAX];  /* appender only */

/* Store state. T1 (appender) owns almost everything; fields T2/T3/main also
 * read are atomics, as marked. */
struct store {
	struct plog *log;      /* the open log (plog.c): segments, next seq, CRC */
	uint16_t boot;         /* boot counter stamped into every record */
	int dirfd;             /* log dir, held open for seqmark writes */
	uint64_t mark;         /* no seq >= mark is handed out until a higher mark is durable */
	unsigned headroom;     /* -R */
	uint64_t start_ns;     /* CLOCK_MONOTONIC at startup: the BOOT record's ts_ns */
	int boot_pending;      /* new boot: appender writes PM_EV_BOOT on its first pass */
	uint8_t boot_detail;   /* PM_BOOT_* for that record */
	const char *clock_file; /* -C: test override for the sync state, NULL = ask the kernel */
	int synced;            /* -1 not checked yet, else last clock_synced(); appender only */
	int adj_warned;        /* adjtimex() failure already logged once */
	mqd_t mq;              /* summary queue to the analyzer, write-only, non-blocking */
	atomic_uint_fast64_t mq_dropped;  /* doorbells dropped on a full queue since the last good send */
	atomic_uint mq_logged_s;          /* mono_s of the last MQ_FULL line */
	struct pm_ring *ring;  /* NULL until attached (or in synth mode) */
	const char *ring_name; /* -r */
	int synth;             /* -S: make records up instead of reading the ring */
	atomic_int fault_err;  /* errno of the current storage fault, 0 = none; flusher reads it */
	size_t hold_cap, held; /* hold_buf[0..held) are stamped, oldest first */
	uint32_t hold_dropped; /* records lost because the hold was full */
	uint32_t fault_since, fault_logged, retry_at;  /* mono_s */
	int hold_full_logged;  /* STORAGE_HOLD_FULL logged for this fault */
	atomic_int sync_failed;  /* flusher: fdatasync failed, exit 2 pending; flags the doorbell only */
	unsigned sync_s;       /* -i: seconds between fdatasyncs (default 60) */
	uint64_t max_bytes, max_age_s;  /* -m / -a: retention limits for rotation */
	atomic_int stop;
	atomic_int fatal;
	atomic_uint_fast64_t progress;  /* appender loop count, read by T3 */
};

/* [SYNTH]/[REPLAY] on every line: set at startup by -S, else follows the newest
 * record taken from the ring, so a sampler restarted without -S/-R clears it.
 * Lines before the first record carry no data and stay unlabeled. */
static atomic_uint log_label;  /* PS_F_SYNTH | PS_F_REPLAY */

/* One place picks the text, for logmsg and journal's syslog. */
static const char *label_tag(void)
{
	unsigned label = atomic_load(&log_label);

	return (label & PS_F_SYNTH)
		? ((label & PS_F_REPLAY) ? " [SYNTH] [REPLAY]" : " [SYNTH]")
		: ((label & PS_F_REPLAY) ? " [REPLAY]" : "");
}

/*
 * One whole line per write(): a write of <= PIPE_BUF (4096) bytes to a pipe is
 * atomic, so lines from daemons sharing one stderr never split into each other.
 * A message too long for the buffer is cut and ends in "...[CUT]"; the label
 * and the '\n' always fit, so a cut line is still labeled.
 */
#define LOG_LINE_MAX 512
_Static_assert(LOG_LINE_MAX <= 4096, "a log line must fit in PIPE_BUF");

static void log_write(const char *p, size_t len)
{
	while (len > 0) {
		ssize_t w = write(STDERR_FILENO, p, len);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return;  /* stderr itself failed: nowhere left to report it */
		}
		p += w;
		len -= (size_t)w;
	}
}

static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* printf-style logger, one atomic write per line (see above). Room for the
 * [SYNTH]/[REPLAY] label is reserved BEFORE formatting, so even a cut line
 * keeps its label (CLAUDE.md: fake data is labeled everywhere it appears). */
static void logmsg(const char *fmt, ...)
{
	static const char prefix[] = "plant-store: ", cut[] = "...[CUT]";
	const char *tag = label_tag();
	char line[LOG_LINE_MAX];
	size_t taglen = strlen(tag);
	size_t room = sizeof(line) - taglen - 1;  /* text ends before the tag + '\n' */
	size_t len = sizeof(prefix) - 1;
	int saved = errno, n;
	va_list ap;

	memcpy(line, prefix, len);
	va_start(ap, fmt);
	n = vsnprintf(line + len, room - len, fmt, ap);
	va_end(ap);
	if (n < 0) {
		memcpy(line + len, "LOG_FORMAT_ERROR", 16);
		n = 16;
	}
	if ((size_t)n >= room - len) {  /* didn't fit: keep what did, mark the cut */
		len = room - 1;
		memcpy(line + len - (sizeof(cut) - 1), cut, sizeof(cut) - 1);
	} else {
		len += (size_t)n;
	}
	memcpy(line + len, tag, taglen);
	len += taglen;
	line[len++] = '\n';
	log_write(line, len);
	errno = saved;  /* callers may still be looking at errno */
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

/* Consumer side of ring.h's lifecycle: open the existing shm object (never
 * create it, that is the sampler's job), map it, and only accept it if magic
 * and capacity match. The sampler writes magic LAST, so a bad magic can mean
 * "still being set up"; we just retry next second. The fd can be closed
 * right after mmap: the mapping keeps the shared memory alive by itself. */
static int ring_attach(struct store *st)
{
	struct pm_ring *r;
	int fd = shm_open(st->ring_name, O_RDWR, 0);

	if (fd < 0)
		return -1;  /* sampler not up yet; caller retries quietly */
	r = mmap(NULL, sizeof(*r), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (close(fd) != 0)
		logmsg("close shm fd: %s", strerror(errno));
	if (r == MAP_FAILED) {
		logmsg("mmap %s: %s", st->ring_name, strerror(errno));
		return -1;
	}
	if (r->magic != RING_MAGIC || r->capacity != RING_CAPACITY) {
		logmsg("ring %s: bad magic/capacity", st->ring_name);
		munmap(r, sizeof(*r));
		return -1;
	}
	st->ring = r;
	logmsg("attached to %s", st->ring_name);
	return 0;
}

static void close_mq(mqd_t q)
{
	if (mq_close(q) != 0)
		logmsg("mq_close: %s", strerror(errno));
}

/* Opens (creating if needed) the summary queue; refuses one whose attrs don't match proto.h.
 * O_NONBLOCK so a full queue returns EAGAIN instead of blocking T1: a slow
 * analyzer must never stall the logging. If the queue already exists with
 * other sizes (an old build, or the kernel's msg_max limit), we refuse it
 * rather than send messages the analyzer would read wrong. */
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

/*
 * One pm_mq_summary per successful append (n = 0: fault state change only).
 * -1 on a send failure other than a full queue, outside a storage fault (caller
 * exits 2); during one it is only logged, since exiting would throw the hold away.
 *
 * The message is a doorbell, not the data: it only says "the log now ends at
 * seq X". The analyzer reads the records from the log itself, from its own
 * cursor. That is why dropping one on a full queue loses nothing: the next
 * doorbell carries a newer next_seq and the analyzer catches up.
 * next_seq_lo is the low 32 bits only, to fit 8 B; the analyzer widens it.
 */
static int doorbell(struct store *st, size_t n)
{
	int faulted = atomic_load(&st->fault_err) || atomic_load(&st->sync_failed);
	struct pm_mq_summary m = {
		.next_seq_lo = (uint32_t)plog_next_seq(st->log),
		.appended = (uint16_t)n,   /* n <= BATCH (256) */
		.store_status = faulted ? PM_STORE_F_IO_FAULT : 0,
		.version = PM_MQ_VERSION,
	};
	uint64_t d;
	uint32_t now;
	int e;

	if (mq_send(st->mq, (const char *)&m, sizeof(m), 0) == 0) {
		if ((d = atomic_exchange(&st->mq_dropped, 0)) != 0)
			logmsg("MQ_FULL cleared dropped=%" PRIu64, d);
		return 0;
	}
	e = errno;
	if (e == EAGAIN) {  /* proto.h: drop and count; the log already has the records */
		d = atomic_fetch_add(&st->mq_dropped, 1) + 1;
		now = mono_s();
		if (d == 1 || now - atomic_load(&st->mq_logged_s) >= MQ_LOG_EVERY_S) {
			logmsg("MQ_FULL dropped=%" PRIu64 " (analyzer not reading)", d);
			atomic_store(&st->mq_logged_s, now);
		}
		return 0;
	}
	logmsg("mq_send: %s", strerror(e));
	return faulted ? 0 : -1;
}

/* One synthetic aggregate: soil drying 80% -> 20% of range, temp/rh on a slow triangle. */
static void synth_tick(struct plog_rec *rec, uint64_t tick)
{
	/* tri goes 0 -> 300 -> 0 over 600 ticks: a triangle wave, so temp rises
	 * 20.00 -> 23.00 C and falls back while rh moves the other way, roughly
	 * how a room behaves over a day, compressed. */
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
	/* adjtimex() with modes = 0 only asks the kernel about NTP state.
	 * STA_UNSYNC set (or TIME_ERROR returned) means the wall clock may be
	 * wrong, e.g. a Pi just booted with no RTC and no network yet. */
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
	/* offset = realtime - monotonic, taken back to back. Logging it once
	 * lets anyone turn a record's mono_s into a wall time later, even for
	 * records written BEFORE the clock synced (same boot, same offset). */
	clock_gettime(CLOCK_REALTIME, &rt);
	clock_gettime(CLOCK_MONOTONIC, &mono);
	logmsg("CLOCK_SYNCED offset=%lld boot=%u", (long long)(rt.tv_sec - mono.tv_sec), st->boot);
}

/* Fields the store owns, set just before append; the sampler leaves boot 0. */
static void stamp(const struct store *st, struct plog_rec *recs, size_t n)
{
	/* recs[i] is a union: agg, ev and gap overlay the same 32 bytes. The
	 * flags byte sits at the same offset in all three, so writing .agg.flags
	 * works for any kind. boot sits at different offsets, so it needs the
	 * per-kind branch below. */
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

/* LOG_ROTATE / STORAGE_* lines: stderr and the system journal, since the log dir may be what broke. */
static void journal(const struct store *st, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void journal(const struct store *st, const char *fmt, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	(void)st;  /* label comes from log_label now; st kept so call sites stay as they are */
	logmsg("%s", line);
	syslog(LOG_ERR, "%s%s", line, label_tag());
}

/* Errors the store rides out by holding records; anything else exits 2. */
static int is_storage_fault(int e)
{
	return e == EIO || e == EROFS || e == ENOSPC;
}

/* Writes "<line>\n" to name atomically: tmp, fsync, rename, fsync dir. -1 keeps errno for the caller.
 *
 * Why so many steps for one line of text: the classic "atomic replace".
 *   1. write the new contents to name.tmp
 *   2. fsync(tmp)            the new bytes are on the card
 *   3. rename(tmp -> name)   POSIX guarantees readers see the old file or the
 *                            new one, never a half-written mix
 *   4. fsync(dir)            the rename itself (a directory entry) is on the card
 * A power cut at any point leaves either the old line or the new one. */
static int save_line(int dirfd, const char *tmp, const char *name, const char *line)
{
	int fd = openat(dirfd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), e;
	const char *op = "open";

	if (fd < 0)
		goto fail;
	op = "write";
	if (dprintf(fd, "%s\n", line) < 0)
		goto fail;
	op = "fsync";
	if (fsync(fd) != 0)
		goto fail;
	op = "close";
	e = close(fd);
	fd = -1;
	if (e != 0)
		goto fail;
	op = "rename";
	if (renameat(dirfd, tmp, dirfd, name) != 0)
		goto fail;
	op = "fsync dir after";
	if (fsync(dirfd) != 0)
		goto fail;
	return 0;
fail:
	e = errno;
	logmsg("%s %s: %s", op, tmp, strerror(e));
	if (fd >= 0)
		close(fd);
	errno = e;
	return -1;
}

/* "<mark> run" while seqs are being handed out, "<last_seq> clean" after a clean exit. */
static int seqmark_save(struct store *st, uint64_t mark, int clean)
{
	char line[48];

	snprintf(line, sizeof(line), "%" PRIu64 " %s", mark, clean ? "clean" : "run");
	if (save_line(st->dirfd, SEQMARK_TMP, SEQMARK_FILE, line) != 0)
		return -1;
	st->mark = mark;
	return 0;
}

/* 1: missing (first run, or a log from before seqmark). 0: ok. -1: unreadable or unparseable. */
static int seqmark_load(struct store *st, const char *dir, uint64_t *mark, int *clean)
{
	char line[48], state[8];
	int r, end = 0;

	r = read_text(st->dirfd, SEQMARK_FILE, line, sizeof(line), 1);
	if (r != 0)
		return r;
	/* %n records how many chars sscanf consumed, so line[end] != 0 catches
	 * trailing junk like "123 run xyz". line[0] == '-' rejects negatives,
	 * which SCNu64 would otherwise wrap into huge numbers. */
	if (sscanf(line, "%" SCNu64 " %7s%n", mark, state, &end) != 2 || line[end] ||
	    line[0] == '-' || (strcmp(state, "run") != 0 && strcmp(state, "clean") != 0)) {
		logmsg("%s/%s: unparseable (\"%s\"); fix or remove it", dir, SEQMARK_FILE, line);
		return -1;
	}
	*clean = strcmp(state, "clean") == 0;
	return 0;
}

/* Keeps the durable mark ahead of every seq this append hands out. 0 ok, -1 with errno.
 *
 * Example with headroom 64: mark = 100 on disk. Appending seqs 90..95:
 * 96 <= 100, nothing to do. Appending 98..101: 102 > 100, so first make
 * "166 run" durable, THEN write. After a power cut we know no seq >= 166 was
 * ever used, so restarting at 166 can never reuse a seq that might exist in
 * a lost page-cache write. Cost: one small fsync per 64 records. */
static int reserve(struct store *st, size_t n)
{
	uint64_t next = plog_next_seq(st->log);

	if (next + n <= st->mark)
		return 0;
	return seqmark_save(st, next + n + st->headroom, 0);
}

/*
 * plog_append, rotating out of ENOSPC: drops the oldest sealed segment and
 * retries until the write lands or nothing sealed is left. n <= BATCH is one
 * write in plog, so a failed attempt wrote nothing. 0 ok, else -1 with errno.
 */
static int write_recs(struct store *st, const struct plog_rec *recs, size_t n)
{
	uint64_t first = 0;
	int r;

	while (reserve(st, n) != 0 || plog_append(st->log, recs, n) != 0) {
		if (errno != ENOSPC)
			return -1;
		/* Card full: delete the oldest sealed segment (old data is the least
		 * valuable) and try again. If only the segment we are writing is left,
		 * give up and let the caller treat it as a storage fault (hold in RAM). */
		r = plog_drop_oldest(st->log, &first);
		if (r == 1) {
			journal(st, "LOG_ROTATE deleted=0 reason=enospc (only the active segment is left)");
		} else if (r < 0) {
			journal(st, "LOG_ROTATE failed first_seq=%" PRIu64 " reason=enospc", first);
		} else {
			journal(st, "LOG_ROTATE deleted=1 first_seq=%" PRIu64 " reason=enospc", first);
			continue;
		}
		errno = ENOSPC;  /* journal()/plog may have clobbered it */
		return -1;
	}
	return 0;
}

/* write + doorbell, no stamping. 0 ok, 1 storage fault (nothing written), -1 exit 2.
 * 1 means "the card failed, go into hold mode"; it is not fatal. Only an
 * error that is not a storage fault (a bug, a bad fd) returns -1 -> exit 2. */
static int commit(struct store *st, const struct plog_rec *recs, size_t n)
{
	if (write_recs(st, recs, n) != 0) {
		if (is_storage_fault(errno)) {
			atomic_store(&st->fault_err, errno);
			return 1;
		}
		logmsg("append: %s", strerror(errno));
		return -1;
	}
	return doorbell(st, n);
}

static const char *err_name(int e)
{
	return e == EIO ? "EIO" : e == EROFS ? "EROFS" : e == ENOSPC ? "ENOSPC" : "other";
}

/*
 * Storage-fault state machine, in one picture:
 *
 *   NORMAL --commit() returns 1--> FAULT (fault_err = EIO/EROFS/ENOSPC)
 *     ^                              | every pass: new records -> hold_buf
 *     |                              | every 10 s: drain() tries to write it
 *     `---- drain() wrote it all ----'
 *
 * While in FAULT, nothing is lost until hold_buf is full (1 h by default);
 * after that new records are counted, and one GAP record with the count is
 * written on recovery, so the log says exactly how much is missing.
 */

/* First failure: log it, tell the analyzer. commit() already set fault_err. */
static void fault_enter(struct store *st)
{
	st->fault_since = st->fault_logged = st->retry_at = mono_s();
	journal(st, "STORAGE_FAULT err=%s held=%zu", err_name(atomic_load(&st->fault_err)), st->held);
	doorbell(st, 0);  /* can't fail fatally now */
}

/* Copies what fits; the rest is counted for one GAP record on recovery. */
static void hold_add(struct store *st, const struct plog_rec *recs, size_t n)
{
	/* k = how many still fit; n - k = how many are dropped and counted. */
	size_t k = st->hold_cap - st->held < n ? st->hold_cap - st->held : n;

	memcpy(hold_buf + st->held, recs, k * sizeof(*recs));
	st->held += k;
	st->hold_dropped += (uint32_t)(n - k);
	if (st->held == st->hold_cap && !st->hold_full_logged) {
		journal(st, "STORAGE_HOLD_FULL cap=%zu; newer records are dropped and counted", st->hold_cap);
		st->hold_full_logged = 1;
	}
}

/* New records in: stamped once, here, then written or held. 0 ok, -1 exit 2.
 * Stamped on ARRIVAL, not when finally written, so a record held for 40
 * minutes still carries the unsynced flag and boot it arrived with. */
static int take(struct store *st, struct plog_rec *recs, size_t n)
{
	int r;

	stamp(st, recs, n);
	if (!atomic_load(&st->fault_err)) {
		r = commit(st, recs, n);
		if (r <= 0)
			return r;
		fault_enter(st);
	}
	hold_add(st, recs, n);
	return 0;
}

/* Writes the hold oldest-first, then the GAP for drops, then clears the fault. 0 ok or still down, -1 exit 2. */
static int drain(struct store *st)
{
	size_t total = st->held;
	int r;

	/* Write in BATCH-sized pieces, oldest first, and only shift the buffer
	 * after a piece is safely written: if the card fails again halfway,
	 * everything not yet written is still in hold_buf, in order. */
	while (st->held) {
		size_t k = st->held < BATCH ? st->held : BATCH;

		r = commit(st, hold_buf, k);
		if (r != 0)
			return r < 0 ? -1 : 0;  /* 1: still faulted, keep everything */
		memmove(hold_buf, hold_buf + k, (st->held - k) * sizeof(*hold_buf));
		st->held -= k;
	}
	if (st->hold_dropped) {
		struct plog_rec gap = { .flags = PLOG_F_GAP, .gap = { .mono_s = mono_s(),
			.lost = st->hold_dropped, .flags = st->synth ? PS_F_SYNTH : 0 } };

		stamp(st, &gap, 1);
		r = commit(st, &gap, 1);
		if (r != 0)
			return r < 0 ? -1 : 0;
		st->hold_dropped = 0;
	}
	journal(st, "STORAGE_RECOVERED held=%zu faulted_s=%" PRIu32, total, mono_s() - st->fault_since);
	atomic_store(&st->fault_err, 0);
	st->hold_full_logged = 0;
	return doorbell(st, 0);  /* status 0; outside a fault again, so a failure exits 2 */
}

/* Called each appender pass during a fault. */
static int fault_retry(struct store *st)
{
	uint32_t now = mono_s();

	if (now - st->retry_at < HOLD_RETRY_S)
		return 0;
	st->retry_at = now;
	if (drain(st) != 0)
		return -1;
	if (atomic_load(&st->fault_err) && now - st->fault_logged >= FAULT_REPEAT_S) {
		st->fault_logged = now;
		journal(st, "STORAGE_FAULT err=%s held=%zu faulted_s=%" PRIu32 " (still)",
			err_name(atomic_load(&st->fault_err)), st->held, now - st->fault_since);
		doorbell(st, 0);
	}
	return 0;
}

/* How many records the appender may take in now. Normally a full BATCH.
 * During a fault, only what still fits in hold_buf: once it is full we stop
 * popping, so the RING fills and overruns instead, and the overrun counter
 * becomes our record of what was lost. */
static size_t room(const struct store *st)
{
	size_t free_ = st->hold_cap - st->held;

	return !atomic_load(&st->fault_err) ? BATCH : free_ < BATCH ? free_ : BATCH;
}

/* Moves what the ring holds into the log (or the hold, during a fault).
 * 0, or -1: the append or doorbell failed and the store must exit. */
static int pop_ring(struct store *st, struct plog_rec *buf)
{
	size_t n, r;

	while ((r = room(st)) > 0 && (n = ring_pop_batch(st->ring, buf, r)) > 0) {
		/* label follows the newest record; flags sits at the same offset in every payload */
		atomic_store(&log_label, buf[n - 1].agg.flags & (PS_F_SYNTH | PS_F_REPLAY));
		if (take(st, buf, n) != 0)
			return -1;
	}
	return 0;
}

/* T1, once a second:
 *   1. check the clock sync state (logs on change)
 *   2. if in a storage fault, maybe retry the hold
 *   3. first pass of a new boot: write the PM_EV_BOOT record
 *   4. get records: synth, or attach to the ring, or pop from it
 *      (a change in ring->overruns becomes a GAP record first)
 *   5. bump progress for T3, nap 1 s */
static void *appender(void *arg)
{
	struct store *st = arg;
	struct plog_rec buf[BATCH];
	uint32_t seen_overruns = 0;
	uint64_t tick = 0;

	while (!atomic_load(&st->stop)) {
		clock_check(st);
		if (atomic_load(&st->fault_err) && fault_retry(st) != 0)
			goto fail;
		if (st->boot_pending) {
			struct plog_rec ev = { .flags = PLOG_F_EVENT, .ev = { .ts_ns = st->start_ns,
				.kind = PM_EV_BOOT, .detail = st->boot_detail,
				.flags = st->synth ? PS_F_SYNTH : 0 } };

			if (take(st, &ev, 1) != 0)
				goto fail;
			st->boot_pending = 0;
		}
		if (st->synth) {
			synth_tick(buf, tick++);
			if (take(st, buf, 1) != 0)  /* full hold: counted in hold_dropped */
				goto fail;
		} else if (!st->ring) {
			if (ring_attach(st) == 0)
				seen_overruns = atomic_load(&st->ring->overruns);
		} else {
			uint32_t ov = atomic_load(&st->ring->overruns);

			/* Full hold: stop popping; the ring overruns and this records it later. */
			if (ov != seen_overruns && room(st) > 0) {
				struct plog_rec gap = { .flags = PLOG_F_GAP,
					.gap = { .mono_s = mono_s(), .lost = ov - seen_overruns } };

				logmsg("ring overrun: %" PRIu32 " aggregates lost", ov - seen_overruns);
				if (take(st, &gap, 1) != 0)
					goto fail;
				seen_overruns = ov;
			}
			if (pop_ring(st, buf) != 0)
				goto fail;
		}
		atomic_fetch_add(&st->progress, 1);
		nap(st, APPEND_PERIOD_S);
	}
	/* Stopping: one last pass, so what the sampler pushed during its own shutdown
	 * (up to APPEND_PERIOD_S of records) reaches the log before the supervisor
	 * unlinks the ring. The supervisor stops the sampler first, so nothing follows. */
	if (st->ring && pop_ring(st, buf) != 0)
		goto fail;
	return NULL;
fail:
	logmsg("append or doorbell failed; exiting for supervisor restart");
	die_async(st);
	return NULL;
}

/* T2: every sync_s seconds, fdatasync the active segment, then enforce the
 * size/age retention limits. A separate thread so a slow flush on a busy SD
 * card (it can take 100s of ms) never delays T1's appends. */
static void *flusher(void *arg)
{
	struct store *st = arg;

	while (!atomic_load(&st->stop)) {
		nap(st, st->sync_s);
		if (atomic_load(&st->stop))
			break;  /* plog_close() does the final sync */
		if (atomic_load(&st->fault_err))
			continue;  /* nothing new on disk; a failed sync would exit 2 and lose the hold */
		if (plog_sync(st->log) != 0) {
			int e = errno;

			/* fsyncgate: dirty pages may already be dropped, so a retry can't be trusted. Record where, then restart.
			 * ("fsyncgate", PostgreSQL 2018: when fsync fails, Linux may already
			 * have thrown the dirty pages away and marked them clean, so a second
			 * fsync "succeeds" without writing anything. The only safe reaction is
			 * to stop, restart, and let plog_open's CRC scan see what is really on
			 * disk.) */
			atomic_store(&st->sync_failed, 1);
			journal(st, "STORAGE_FAULT op=fdatasync err=%s (%s); exiting for supervisor restart",
				err_name(e), strerror(e));
			doorbell(st, 0);  /* best effort: tells the analyzer before we go */
			die_async(st);
			break;
		}
		if ((st->max_bytes || st->max_age_s) &&
		    plog_retain(st->log, st->max_bytes, st->max_age_s) != 0)
			logmsg("retention pass failed (will retry)");
	}
	return NULL;
}

/* T3: beats at HB_PERIOD_S while the appender is looping; a wedged appender goes silent.
 * Same design as plant-sampler's T3: silence on purpose when T1 is stuck,
 * so the supervisor's 5 s silence rule restarts us. */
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

/* Same strtoull checks as the sampler: no empty string, no trailing junk,
 * no leading '-' (strtoull would wrap it to a huge number). */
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

/* Writes "<id> <boot>\n" to BOOT_FILE atomically. */
static int boot_save(int dirfd, const char *id, unsigned boot)
{
	char line[BOOT_ID_MAX + 16];

	snprintf(line, sizeof(line), "%s %u", id, boot);
	return save_line(dirfd, BOOT_TMP, BOOT_FILE, line);
}

/*
 * Boot counter: bumps only when the kernel boot_id changes, so a store
 * restart within one boot keeps its number. 0 = never stamped (old records).
 *
 * The kernel makes up a random UUID at every boot (/proc/sys/kernel/random/
 * boot_id). We keep "<last uuid> <counter>" in <dir>/boot. Same uuid as last
 * time -> the store restarted but the Pi did not: keep the counter. Different
 * uuid -> the Pi rebooted: counter + 1. That lets every record say which boot
 * it came from, which matters because mono_s starts again at 0 each boot.
 */
static int boot_setup(const char *dir, const char *id_path, uint16_t *out, int *new_boot)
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
		/* %63s fits old[64] with its '\0'; %5u caps the counter at 5 digits. */
		if (sscanf(line, "%63s %5u%n", old, &cnt, &end) != 2 || line[end] ||
		    cnt == 0 || cnt > UINT16_MAX) {
			logmsg("%s/%s: unparseable (\"%s\"); fix or remove it", dir, BOOT_FILE, line);
			goto out;
		}
		if (strcmp(old, id) == 0) {
			*out = (uint16_t)cnt;
			*new_boot = 0;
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
	*new_boot = 1;
	logmsg("boot %u (new boot)", boot);
	rc = 0;
out:
	if (close(dirfd) != 0)
		logmsg("close %s: %s", dir, strerror(errno));
	return rc;
}

/*
 * Startup half of the seq reservation. A new boot whose mark still says "run"
 * was an unclean reset (power cut, watchdog): seqs up to the mark may have been
 * handed out and lost from the page cache, so skip them. A store restart in the
 * same boot loses nothing (the page cache survived). Then marks "run" before
 * any append. 0 ok, -1 exit 1.
 *
 * The three cases, with plog's recovered next_seq = 500:
 *   "520 clean" (or no file)  last exit was clean: nothing lost, go on at 500
 *   "564 run", new boot       power cut / watchdog: 500..563 may have been
 *                             handed out and lost; skip to 564, log SEQ_GAP
 *   "564 run", same boot      only the store died; the kernel still has its
 *                             writes in the page cache, so nothing is lost
 *   "480 run"                 mark behind the log (should not happen): trust
 *                             the CRC-checked log, log SEQMARK_STALE
 */
static int seqmark_start(struct store *st, const char *dir, int new_boot)
{
	uint64_t mark = 0, next = plog_next_seq(st->log);
	int r, clean = 1;

	r = seqmark_load(st, dir, &mark, &clean);
	if (r < 0)
		return -1;
	if (r == 1)
		logmsg("no %s/%s: first run, treated as clean", dir, SEQMARK_FILE);
	if (!clean && mark < next) {
		logmsg("SEQMARK_STALE mark=%" PRIu64 " next_seq=%" PRIu64 "; continuing from next_seq",
		       mark, next);
	} else if (!clean && new_boot && mark > next) {
		if (plog_skip_to(st->log, mark) != 0) {
			logmsg("skip to seq %" PRIu64 ": %s", mark, strerror(errno));
			return -1;
		}
		journal(st, "SEQ_GAP from=%" PRIu64 " to=%" PRIu64 " lost<=%" PRIu64 " boot=%u",
			next, mark - 1, mark - next, st->boot);
		next = mark;
	}
	/* Write "<next + headroom> run" BEFORE the first append, so this run is
	 * covered from its very first record. */
	if (new_boot)
		logmsg("BOOT boot=%u clean=%d next_seq=%" PRIu64, st->boot, clean, next);
	else
		logmsg("BOOT boot=%u restart next_seq=%" PRIu64, st->boot, next);
	st->boot_pending = new_boot;
	st->boot_detail = clean ? PM_BOOT_CLEAN : 0;
	return seqmark_save(st, next + st->headroom, 0);
}

static void dir_close(struct store *st)
{
	if (st->dirfd >= 0 && close(st->dirfd) != 0)
		logmsg("close log dir: %s", strerror(errno));
	st->dirfd = -1;
}

/* main: parse flags, open things in an order where each failure exits 1 with
 * nothing half-done on disk, start the threads, wait for a signal, shut down.
 * Each early-exit path closes exactly what was opened before it. */
int main(int argc, char **argv)
{
	struct store st = { .sync_s = 60, .synced = -1, .hold_cap = HOLD_DEFAULT,
			    .dirfd = -1, .headroom = SEQ_HEADROOM, .ring_name = RING_SHM_NAME };
	const char *dir = DEFAULT_DIR, *mq_name = PM_MQ_NAME, *id_path = BOOT_ID_PATH;
	uint64_t v, seg_bytes = 0, last_seq;
	struct plog_recovery rep;
	struct timespec now;
	pthread_t t1, t2, t3;
	sigset_t set;
	int sig, opt, hb, new_boot = 0, rc = 0;

	/* Taken first thing: it becomes the BOOT record's timestamp. */
	clock_gettime(CLOCK_MONOTONIC, &now);
	st.start_ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;

	/* --- 1. Flags. Every number is range-checked; bad input -> exit 1. --- */
	while ((opt = getopt(argc, argv, "d:q:r:B:C:i:b:m:a:H:R:S")) != -1) {
		switch (opt) {
		case 'd': dir = optarg; break;
		case 'q': mq_name = optarg; break;
		case 'r': st.ring_name = optarg; break;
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
		case 'H':
			if (parse_u64(optarg, &v) != 0 || v == 0 || v > HOLD_MAX) {
				logmsg("-H: hold must be 1..%d records", HOLD_MAX);
				return 1;
			}
			st.hold_cap = (size_t)v;
			break;
		case 'R':
			if (parse_u64(optarg, &v) != 0 || v == 0 || v > HEADROOM_MAX) {
				logmsg("-R: headroom must be 1..%u seqs", HEADROOM_MAX);
				return 1;
			}
			st.headroom = (unsigned)v;
			break;
		case 'S': st.synth = 1; atomic_store(&log_label, PS_F_SYNTH); break;
		default:
			fprintf(stderr, "usage: %s [-d dir] [-q mq_name] [-r ring] [-B boot_id_path] [-C clock_file] [-i sync_s] [-b seg_bytes] [-m max_bytes] [-a max_days] [-H hold_recs] [-R headroom] [-S]\n",
				argv[0]);
			return 1;
		}
	}
	/* --- 2. syslog, signals, heartbeat. --- */
	/* Storage faults only; lazy CLOEXEC socket, so early-exit paths leak nothing. */
	openlog("plant-store", LOG_PID, LOG_DAEMON);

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

	/* --- 3. Open in order: mqueue, log (runs crash recovery: CRC scan,
	 *        torn tail cut off), boot counter, seqmark. --- */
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
	if (boot_setup(dir, id_path, &st.boot, &new_boot) != 0) {
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}
	st.dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (st.dirfd < 0)
		logmsg("open %s: %s", dir, strerror(errno));
	if (st.dirfd < 0 || seqmark_start(&st, dir, new_boot) != 0) {
		dir_close(&st);
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}

	/* --- 4. Threads. If a later one fails, stop and join the earlier ones
	 *        before returning, so no thread outlives the resources it uses. --- */
	if (pthread_create(&t1, NULL, appender, &st) != 0) {
		logmsg("pthread_create appender failed");
		dir_close(&st);
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}
	if (pthread_create(&t2, NULL, flusher, &st) != 0) {
		logmsg("pthread_create flusher failed");
		atomic_store(&st.stop, 1);
		pthread_join(t1, NULL);
		dir_close(&st);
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
		dir_close(&st);
		close_mq(st.mq);
		plog_close(st.log);
		hb_close();
		return 1;
	}

	/* --- 5. Wait for SIGTERM/SIGINT (or die_async's self-SIGTERM). --- */
	if (sigwait(&set, &sig) != 0)
		logmsg("sigwait failed; shutting down");
	/* --- 6. Shutdown: stop + join all threads (T1 does a last ring drain),
	 *        then plog_close (final fdatasync), then mark "clean". --- */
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
	/* Only a clean exit vouches that every seq up to last_seq is on disk. */
	if (rc == 0 && seqmark_save(&st, last_seq, 1) != 0)
		logmsg("seqmark left at \"run\"; the next new boot will report a SEQ_GAP it didn't need");
	dir_close(&st);
	closelog();
	logmsg("exit %d (next_seq %" PRIu64 ")", rc, last_seq);
	return rc;
}
