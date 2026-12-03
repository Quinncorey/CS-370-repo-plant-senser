/* ring.h: shm ring layout (sampler -> store) */
#ifndef PLANTMON_RING_H
#define PLANTMON_RING_H

/*
 * Single-producer (sampler) / single-consumer (store) ring of 32 B plog_rec
 * (10 s aggregates and button events, crc/magic/seq left zero for the store)
 * in POSIX shm. head is written only by the producer, tail only by the consumer.
 * Indices are free-running uint32_t; capacity is a power of two so wraparound
 * is harmless. When full, the producer drops the new record and bumps
 * overruns (it never touches tail), so the store can log the gap.
 *
 * Lifecycle (decided 2026-10-24):
 *   create   the sampler, only if RING_SHM_NAME is missing: O_CREAT|O_EXCL,
 *            ftruncate to sizeof(struct pm_ring), set capacity and indices, and
 *            write magic LAST (release store), so a store attaching mid-setup sees
 *            a bad magic and retries.
 *   reuse    if it exists with the right magic and capacity, the sampler maps it
 *            as is. head/tail live in shm, so records not yet consumed survive a
 *            sampler or store kill (eval #4: 0 records lost).
 *   replace  wrong magic or capacity (e.g. left by an older build): the sampler
 *            unlinks and recreates it. A store can't be attached to such a ring
 *            (it checks the same two fields), so nobody is stranded on it.
 *   attach   the store: O_RDWR only, retry quietly until it exists and checks out.
 *   unlink   the supervisor, after a clean full shutdown. /dev/shm is cleared on
 *            reboot anyway.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "plantmon_uapi.h"

/* Name under /dev/shm. The leading slash is required by shm_open(); the file
 * itself shows up as /dev/shm/plantmon-ring. */
#define RING_SHM_NAME  "/plantmon-ring"
#define RING_MAGIC     0x504d5232u  /* "PMR2": 32 B plog_rec slots (was "PMRG", 16 B) */
#define RING_CAPACITY  64u          /* power of two; ~10 min of 0.1 Hz aggregates */

/* A power of two turns "index mod capacity" into "index & (capacity-1)", and
 * keeps head - tail correct when a uint32_t index wraps (4294967295 -> 0). */
_Static_assert((RING_CAPACITY & (RING_CAPACITY - 1)) == 0, "capacity must be a power of two");
/* The atomics live in memory shared by two PROCESSES. If they were not
 * lock-free, the compiler could use a hidden per-process lock that the other
 * process cannot see, and the ring would race. Fail the build instead. */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "ring needs lock-free 32-bit atomics in shm");

struct pm_ring {
	uint32_t magic;     /* RING_MAGIC once setup is complete; written last */
	uint32_t capacity;  /* == RING_CAPACITY; checked on attach to catch old builds */
	/* Each index gets its own 64-byte cache line. The sampler writes head and
	 * the store writes tail on different CPU cores; sharing a line would make
	 * the cores bounce it back and forth on every push/pop ("false sharing"). */
	_Alignas(64) _Atomic uint32_t head;     /* next slot to write; only the sampler stores */
	_Alignas(64) _Atomic uint32_t tail;     /* next slot to read; only the store stores */
	_Alignas(64) _Atomic uint32_t overruns; /* records dropped because the ring was full */
	struct plog_rec slots[RING_CAPACITY];   /* 64 x 32 B = 2 KiB of records */
};

/* Producer side (sampler only). Returns 0 on success, -1 if full (record
 * dropped, overruns++).
 *
 * Ordering: tail is read with ACQUIRE so we see the store's "done with that
 * slot" before we overwrite it. The record is copied in first, then head is
 * published with RELEASE, so the store can never see the new head before the
 * record bytes are in the slot. Our own head can be read RELAXED because no
 * other process writes it. */
static inline int ring_push(struct pm_ring *r, const struct plog_rec *s)
{
	uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
	uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

	/* Free-running indices: head - tail is the number of unread records,
	 * correct even after either one wraps past UINT32_MAX. */
	if (head - tail >= r->capacity) {
		/* Full: drop the NEW record rather than touch tail, which belongs to
		 * the store. overruns is only a counter, so relaxed is enough. */
		atomic_fetch_add_explicit(&r->overruns, 1, memory_order_relaxed);
		return -1;
	}
	r->slots[head & (r->capacity - 1)] = *s;   /* & is mod, since capacity is 2^n */
	atomic_store_explicit(&r->head, head + 1, memory_order_release); /* publish */
	return 0;
}

/* Consumer side (store only). Copies up to max records into buf; returns the
 * count.
 *
 * Ordering mirrors ring_push: ACQUIRE on head pairs with the sampler's
 * RELEASE, so every slot below head is fully written before we copy it. The
 * records are copied OUT first, then the new tail is RELEASEd, so the sampler
 * cannot reuse a slot we are still reading. Batching (one tail store for n
 * records) means one atomic write per wakeup, not one per record. */
static inline size_t ring_pop_batch(struct pm_ring *r, struct plog_rec *buf, size_t max)
{
	uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
	uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
	size_t n = head - tail;   /* unread count; see the wraparound note above */

	if (n > max)              /* take what fits; the rest waits for the next call */
		n = max;
	for (size_t i = 0; i < n; i++)
		buf[i] = r->slots[(tail + i) & (r->capacity - 1)];
	atomic_store_explicit(&r->tail, tail + (uint32_t)n, memory_order_release);
	return n;
}

#endif /* PLANTMON_RING_H */
