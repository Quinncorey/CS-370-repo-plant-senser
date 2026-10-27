/* plantmon_uapi.h: 16 B 10 s aggregate and 32 B log/ring record (shared wire format) */
#ifndef PLANTMON_UAPI_H
#define PLANTMON_UAPI_H

#include <stdint.h>
#include <stddef.h>

/* pm_agg.flags / pm_gap.flags: copied unchanged by every downstream layer */
#define PS_F_SYNTH          0x01u  /* generated, not measured */
#define PS_F_REPLAY         0x02u  /* replayed from a recording */
#define PS_F_TIME_UNSYNCED  0x04u  /* wall clock not synchronized (no RTC/NTP) */
#define PS_F_SOIL_INVALID   0x08u  /* soil probe failed range|flat check; soil fields unusable */
#define PS_F_BME_INVALID    0x10u  /* BME280 missing or out of range; temp/rh unusable */

/* One 10 s window of 1 Hz reads, built by the sampler. */
struct pm_agg {
	uint32_t mono_s;       /* CLOCK_MONOTONIC seconds at window end */
	uint16_t boot;         /* boot counter; mono_s restarts each boot */
	uint16_t soil;         /* 0.01 % of this pot's calibrated dry..wet range, mean */
	uint16_t soil_spread;  /* 0.01 % of range, max - min over the window */
	int16_t  temp;         /* 0.01 C, mean */
	uint16_t rh;           /* 0.01 % RH, mean */
	uint8_t  flags;        /* PS_F_* */
	uint8_t  n;            /* 1 Hz reads that went into the window */
};
_Static_assert(sizeof(struct pm_agg) == 16, "pm_agg must be 16 B");

/* Payload of a PLOG_F_GAP record: aggregates lost upstream (ring overrun). */
struct pm_gap {
	uint32_t mono_s;       /* when the store noticed the loss */
	uint16_t boot;
	uint16_t rsvd0;
	uint32_t lost;         /* aggregates dropped since the previous gap record */
	uint16_t rsvd1;
	uint8_t  flags;        /* PS_F_*: same offset as pm_agg.flags */
	uint8_t  rsvd2;
};
_Static_assert(sizeof(struct pm_gap) == 16, "pm_gap must be 16 B");
_Static_assert(offsetof(struct pm_gap, flags) == offsetof(struct pm_agg, flags),
	       "flags must sit at the same offset in both payloads");

/* pm_event.kind */
#define PM_EV_BUTTON  1u           /* "I watered it" press on GPIO27 (debounced, rate-limited) */
#define PM_EV_BOOT    2u           /* store: first start after a new kernel boot */

/* pm_event.detail for PM_EV_BOOT */
#define PM_BOOT_CLEAN 0x01u        /* the previous run shut down cleanly (no SEQ_GAP) */

/*
 * Payload of a PLOG_F_EVENT record. BUTTON: the sampler pushes it into the
 * ring as soon as the edge arrives (not at the next 10 s window), so it
 * reaches the analyzer through the log like everything else (ruling 3).
 * BOOT: the store appends it itself on a new boot, after any SEQ_GAP skip.
 */
struct pm_event {
	uint64_t ts_ns;        /* CLOCK_MONOTONIC ns: GPIO line-event timestamp (eval #7 start), or store start for BOOT */
	uint16_t boot;
	uint8_t  kind;         /* PM_EV_* */
	uint8_t  detail;       /* kind-specific: PM_BOOT_* for BOOT, 0 for BUTTON */
	uint16_t rsvd1;
	uint8_t  flags;        /* PS_F_*: same offset as pm_agg.flags */
	uint8_t  rsvd2;
};
_Static_assert(sizeof(struct pm_event) == 16, "pm_event must be 16 B");
_Static_assert(offsetof(struct pm_event, flags) == offsetof(struct pm_agg, flags),
	       "flags must sit at the same offset in every payload");

#define PLOG_REC_SIZE   32u
#define PLOG_MAGIC      0x504Cu    /* "PL" */

/* plog_rec.flags: payload kind, at most one set (none = pm_agg) */
#define PLOG_F_GAP      0x0001u    /* payload is pm_gap */
#define PLOG_F_EVENT    0x0002u    /* payload is pm_event */

/*
 * One record, both in the shm ring and on disk. The sampler fills flags and
 * the payload and leaves crc/magic/seq zero; the store stamps them on append.
 */
struct plog_rec {
	uint32_t crc;          /* crc32_ieee over bytes 4..31 */
	uint16_t magic;        /* PLOG_MAGIC */
	uint16_t flags;        /* PLOG_F_* */
	uint64_t seq;
	union {
		struct pm_agg agg;
		struct pm_gap gap;
		struct pm_event ev;
	};
};
_Static_assert(sizeof(struct plog_rec) == PLOG_REC_SIZE, "plog_rec must be 32 B");

#endif /* PLANTMON_UAPI_H */
