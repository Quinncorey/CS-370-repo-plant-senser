/* proto.h: mq summary (8 B, store -> analyzer) and UDS status push (analyzer -> UI) */
#ifndef PLANTMON_PROTO_H
#define PLANTMON_PROTO_H

#include <stdint.h>

/*
 * MQ SUMMARY: a doorbell, not data.
 * After each successful plog_append the store sends one pm_mq_summary. The
 * analyzer then reads the new records from the log itself (plog_iter_*) from
 * its own 64-bit cursor, the same code path as its startup rebuild, so the
 * live view and the rebuild agree (ruling 3). A lost or dropped doorbell is
 * harmless: the next one catches the analyzer up.
 *
 * Store and analyzer both mq_open with O_CREAT and these attributes, so start
 * order doesn't matter. The store sends with O_NONBLOCK; EAGAIN (analyzer
 * down, queue full) drops the doorbell and counts it. The supervisor unlinks
 * the queue after a clean full shutdown. Depth 8 x 8 B fits the kernel
 * defaults (fs.mqueue.msg_max = 10), so no sysctl override is needed.
 */
#define PM_MQ_NAME     "/Plant_Queue_1"
#define PM_MQ_DEPTH    8
#define PM_MQ_VERSION  1u

/* pm_mq_summary.store_status */
#define PM_STORE_F_IO_FAULT  0x01u  /* EIO: records held in memory, not on disk yet */

struct pm_mq_summary {
	uint32_t next_seq_lo;   /* low 32 bits of the store's next_seq after the append */
	uint16_t appended;      /* records written by that append */
	uint8_t  store_status;  /* PM_STORE_F_* */
	uint8_t  version;       /* PM_MQ_VERSION */
};
_Static_assert(sizeof(struct pm_mq_summary) == 8, "pm_mq_summary must be 8 B");
#define PM_MQ_MSGSIZE  sizeof(struct pm_mq_summary)

/*
 * UDS STATUS PUSH: analyzer -> plant-ui / plantctl (decided 2026-10-24).
 * SOCK_SEQPACKET at PM_UDS_PATH (/run/plantmon from plantmon.tmpfiles.conf).
 *   - Connecting is subscribing. The UI never writes.
 *   - On accept the analyzer pushes a SNAPSHOT at once, then a PERIODIC push after
 *     each 1/min model pass and an EVENT push on every state change or button
 *     press (the press may leave the state unchanged; eval #7 times it).
 *   - At most PM_UDS_MAX_CLIENTS; extra connects are closed. Sends are MSG_DONTWAIT;
 *     a client whose send fails (EAGAIN or anything else) is dropped and must
 *     reconnect. The analyzer never blocks on a client.
 *   - plantctl reads the first push and closes. plant-ui stays connected; after
 *     PM_UDS_SILENT_S without a push it shows FAULT and reconnects with backoff.
 * Units match the record (pm_agg): 0.01 % of range, 0.01 C, 0.01 % RH.
 * One plant (M2 doc). Names are in the message, so the UI never opens plants.db.
 *
 * STATES (LED patterns ruled 2026-10-24; plant-ui drives GPIO17)
 *   NOT_READY      not enough data to forecast                50 ms blip every 2 s
 *   OK             in range, threshold well away              50 ms blip every 10 s
 *   WATER_SOON     forecast under "soon" N h (plantmon.conf)  1 s on / 1 s off
 *   WATER_NOW      at/below species.moisture_min_pct          solid on
 *   OVERWATERED    above species.moisture_max_pct             double blip every 3 s
 *   ENV_WARNING    temp/humidity outside species range        double blip every 3 s
 *   SENSOR_FAULT   probe fault, storage fault, or data stale  5 Hz fast blink
 *   (UI side: analyzer silent > PM_UDS_SILENT_S also shows the 5 Hz blink.)
 *   SYNTH/REPLAY in flags adds three quick blips every 30 s on top.
 */
#define PM_UDS_PATH         "/run/plantmon/analyzer.sock"
#define PM_UDS_MAX_CLIENTS  4
#define PM_UDS_SILENT_S     150   /* 2.5 missed 1/min pushes */

#define PM_STATUS_MAGIC     0x504d5354u  /* "PMST" */
#define PM_STATUS_VERSION   1u
#define PM_NAME_LEN         64           /* 63 chars + NUL (schema limit) */
#define PM_TTT_NONE         UINT32_MAX   /* time_to_threshold_s: no forecast */

/* pm_status.kind */
enum pm_push_kind {
	PM_PUSH_SNAPSHOT = 1,  /* first push after connect */
	PM_PUSH_PERIODIC = 2,  /* after each 1/min model pass */
	PM_PUSH_EVENT    = 3,  /* state changed */
};

/* pm_status.state */
enum pm_state {
	PM_ST_NOT_READY    = 0,
	PM_ST_OK           = 1,
	PM_ST_WATER_SOON   = 2,
	PM_ST_WATER_NOW    = 3,
	PM_ST_OVERWATERED  = 4,
	PM_ST_ENV_WARNING  = 5,
	PM_ST_SENSOR_FAULT = 6,
};

/* pm_status.reason: why the state is what it is */
enum pm_reason {
	PM_RS_NONE     = 0,
	PM_RS_TOO_DRY  = 1,
	PM_RS_TOO_WET  = 2,
	PM_RS_TEMP     = 3,
	PM_RS_HUMIDITY = 4,
	PM_RS_PROBE    = 5,  /* soil probe invalid (range|flat|uncalibrated) */
	PM_RS_BME      = 6,  /* BME280 invalid */
	PM_RS_STORAGE  = 7,  /* store reported PM_STORE_F_IO_FAULT */
	PM_RS_STALE    = 8,  /* no new aggregate for too long */
};

/* pm_status.sensors_ok */
#define PM_SENS_SOIL   0x01u
#define PM_SENS_BME    0x02u

/* pm_status.faults */
#define PM_FAULT_STORAGE  0x01u

struct pm_status {
	uint32_t magic;                 /* PM_STATUS_MAGIC */
	uint16_t version;               /* PM_STATUS_VERSION */
	uint8_t  kind;                  /* enum pm_push_kind */
	uint8_t  state;                 /* enum pm_state */
	uint8_t  reason;                /* enum pm_reason */
	uint8_t  sensors_ok;            /* PM_SENS_* */
	uint8_t  faults;                /* PM_FAULT_* */
	uint8_t  flags;                 /* PS_F_* OR'd from the aggregates used */
	uint16_t soil;                  /* 0.01 % of range, latest aggregate */
	int16_t  temp;                  /* 0.01 C */
	uint16_t rh;                    /* 0.01 % RH */
	uint16_t rsvd;
	int32_t  drying_rate;           /* 0.01 % of range per hour, negative while drying */
	uint32_t time_to_threshold_s;   /* PM_TTT_NONE: no forecast */
	uint32_t data_age_s;            /* since the newest aggregate, analyzer's clock */
	char     plant_name[PM_NAME_LEN];
	char     species[PM_NAME_LEN];
};
_Static_assert(sizeof(struct pm_status) == 160, "pm_status must be 160 B");

#endif /* PLANTMON_PROTO_H */
