/* plantmon_uapi.h: 16 B sample record and ioctls (shared by kernel and user space) */
#ifndef PLANTMON_UAPI_H
#define PLANTMON_UAPI_H

#include <linux/types.h>

/* ps_sample.kind */
#define PS_MOISTURE  1u   /* value: raw ADC count (calibrated per channel in plants.db) */
#define PS_TEMP      2u   /* value: milli-degrees C */
#define PS_HUMIDITY  3u   /* value: milli-percent RH */

/* ps_sample.flags: copied unchanged by every downstream layer */
#define PS_F_SYNTH          0x01u  /* generated, not measured */
#define PS_F_REPLAY         0x02u  /* replayed from a recording */
#define PS_F_TIME_UNSYNCED  0x04u  /* wall clock not synchronized (no RTC/NTP) */

struct ps_sample {
	__u64 ts_ns;    /* CLOCK_REALTIME at capture */
	__u16 channel;  /* sensor channel -> plant.channel in plants.db */
	__u8  kind;     /* PS_MOISTURE / PS_TEMP / PS_HUMIDITY */
	__u8  flags;    /* PS_F_* */
	__s32 value;
};

_Static_assert(sizeof(struct ps_sample) == 16, "ps_sample must be 16 B");

/* ioctls: TODO (kernel side, defined with the char driver) */

#endif /* PLANTMON_UAPI_H */
