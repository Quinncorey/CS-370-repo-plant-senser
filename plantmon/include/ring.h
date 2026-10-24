/* ring.h: shm ring layout (sampler -> store) */
#ifndef PLANTMON_RING_H
#define PLANTMON_RING_H

/*
 * Single-producer (sampler) / single-consumer (store) ring of 32 B plog_rec
 * (one 10 s aggregate each, crc/magic/seq left zero for the store) in POSIX
 * shm. head is written only by the producer, tail only by the consumer.
 * Indices are free-running uint32_t; capacity is a power of two so wraparound
 * is harmless. When full, the producer drops the new record and bumps
 * overruns (it never touches tail), so the store can log the gap.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "plantmon_uapi.h"

#define RING_SHM_NAME  "/plantmon-ring"
#define RING_MAGIC     0x504d5247u  /* "PMRG" */
#define RING_CAPACITY  64u          /* power of two; ~10 min of 0.1 Hz aggregates */

_Static_assert((RING_CAPACITY & (RING_CAPACITY - 1)) == 0, "capacity must be a power of two");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "ring needs lock-free 32-bit atomics in shm");

struct pm_ring {
	uint32_t magic;
	uint32_t capacity;
	_Alignas(64) _Atomic uint32_t head;     /* producer */
	_Alignas(64) _Atomic uint32_t tail;     /* consumer */
	_Alignas(64) _Atomic uint32_t overruns; /* producer */
	struct plog_rec slots[RING_CAPACITY];
};

/* Producer side. Returns 0 on success, -1 if full (record dropped, overruns++). */
static inline int ring_push(struct pm_ring *r, const struct plog_rec *s)
{
	uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
	uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

	if (head - tail >= r->capacity) {
		atomic_fetch_add_explicit(&r->overruns, 1, memory_order_relaxed);
		return -1;
	}
	r->slots[head & (r->capacity - 1)] = *s;
	atomic_store_explicit(&r->head, head + 1, memory_order_release);
	return 0;
}

/* Consumer side. Copies up to max records into buf; returns the count. */
static inline size_t ring_pop_batch(struct pm_ring *r, struct plog_rec *buf, size_t max)
{
	uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
	uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
	size_t n = head - tail;

	if (n > max)
		n = max;
	for (size_t i = 0; i < n; i++)
		buf[i] = r->slots[(tail + i) & (r->capacity - 1)];
	atomic_store_explicit(&r->tail, tail + (uint32_t)n, memory_order_release);
	return n;
}

#endif /* PLANTMON_RING_H */
