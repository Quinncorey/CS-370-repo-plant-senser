/* plog.h: append-only, CRC-checked, segmented sensor log (mechanism D) */
#ifndef PLANTMON_PLOG_H
#define PLANTMON_PLOG_H

/*
 * On disk: <dir>/seg-<firstseq:016x>.plog, each a sequence of fixed 32 B
 * records in host byte order. Record i of a segment must carry
 * seq == firstseq + i; the CRC covers bytes 4..31.
 *
 * Crash contract: a record is durable once plog_sync() has returned after it
 * was appended. A crash loses at most the records appended since the last
 * sync and never damages earlier ones; plog_open() truncates the torn tail.
 *
 * Threading: one writer handle per directory. plog_append/plog_sync/
 * plog_retain may be called from different threads (internal mutex).
 * Readers (plog_iter_*) never modify files and may run concurrently.
 */

#include <stddef.h>
#include <stdint.h>

#include "plantmon_uapi.h"

#define PLOG_SEG_BYTES  (4u << 20) /* default roll size */

struct plog_recovery {
	uint64_t next_seq;        /* seq the next append will get */
	uint64_t truncated_bytes; /* torn/corrupt tail dropped from the last segment */
	size_t   segments;        /* segment files found */
};

struct plog;

/* Opens (creating dir and first segment if needed) and recovers. seg_bytes 0 = default. */
struct plog *plog_open(const char *dir, size_t seg_bytes, struct plog_recovery *rep);
/*
 * Appends n records, one write() per batch. Each record's flags and payload are
 * kept; crc, magic and seq are overwritten (the caller's array is not modified).
 */
int plog_append(struct plog *log, const struct plog_rec *recs, size_t n);
/* fdatasync the active segment. */
int plog_sync(struct plog *log);
/* Deletes oldest sealed segments while total > max_bytes or mtime older than max_age_s (0 = no limit). */
int plog_retain(struct plog *log, uint64_t max_bytes, uint64_t max_age_s);
/*
 * Deletes the oldest sealed segment (never the active one), for ENOSPC.
 * 0: deleted and the dir synced, *first = its first seq. 1: nothing sealed left.
 * -1: failure, including a failed dir fsync after the unlink (*first is still set).
 * plog_append leaves errno from the failed write, so callers can tell ENOSPC from EIO.
 */
int plog_drop_oldest(struct plog *log, uint64_t *first);
/*
 * Moves the next seq forward to seq (power-cut SEQ_GAP): syncs and seals the
 * active segment and starts seg-<seq>, so seqs in between are never used.
 * An empty active segment is removed rather than sealed. seq == next is a
 * no-op; seq < next fails with EINVAL. The skip is durable on return.
 */
int plog_skip_to(struct plog *log, uint64_t seq);
uint64_t plog_next_seq(struct plog *log);
/* Syncs and closes. Returns -1 if the final sync or close failed. */
int plog_close(struct plog *log);

/* Read-only iteration from the first record with seq >= from_seq. */
struct plog_iter;
struct plog_iter *plog_iter_open(const char *dir, uint64_t from_seq);
/*
 * 1: *out filled. 0: end of log (or invalid record at the live tail).
 * -1: invalid record inside a sealed segment; the iterator skips to the next
 * segment, so the caller may keep calling.
 */
int plog_iter_next(struct plog_iter *it, struct plog_rec *out);
void plog_iter_close(struct plog_iter *it);

struct plog_fsck {
	uint64_t records;          /* valid records */
	size_t   corrupt_segments; /* sealed segments with an invalid record */
};
int plog_fsck(const char *dir, struct plog_fsck *rep);

#endif /* PLANTMON_PLOG_H */
