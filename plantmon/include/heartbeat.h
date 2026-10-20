/* heartbeat.h: 1 Hz heartbeat helper used by all 4 daemons
 *
 * The supervisor creates one socketpair(AF_UNIX, SOCK_SEQPACKET) per child,
 * keeps one end, and passes the other at exec time as PLANTMON_HB_FD=<n>.
 * The child sends one struct hb_msg per beat. A child that stops beating is
 * restarted by the supervisor.
 *
 * Sends never block (MSG_DONTWAIT) and never raise SIGPIPE (MSG_NOSIGNAL):
 * a full queue drops the beat, and a closed peer returns EPIPE, so the
 * daemon can shut down cleanly instead of running on as an orphan.
 *
 * State is process-wide (one fd, one counter). Call hb_init() once from the
 * main thread before starting other threads; hb_beat() may then be called
 * from a single thread of the daemon's choice.
 */
#ifndef PLANTMON_HEARTBEAT_H
#define PLANTMON_HEARTBEAT_H

#include <stdint.h>

#define HB_ENV       "PLANTMON_HB_FD"
#define HB_PERIOD_S  1u
#define HB_MAGIC     0x48425431u  /* "HBT1" */

struct hb_msg {
	uint32_t magic;  /* HB_MAGIC */
	uint32_t pid;    /* sender's getpid() */
	uint64_t seq;    /* 0 for the first beat after hb_init(), +1 each beat */
};
_Static_assert(sizeof(struct hb_msg) == 16, "hb_msg must be 16 B");

/*
 * Reads HB_ENV, checks that it names an open SOCK_SEQPACKET socket, sets
 * FD_CLOEXEC on it, removes HB_ENV from the environment, and sends beat 0.
 * Returns 1: enabled. 0: HB_ENV unset (standalone run, hb_beat is a no-op).
 * -1: HB_ENV malformed or not a usable socket, or beat 0 failed (errno set).
 */
int hb_init(void);

/*
 * 0: beat sent, or dropped because the queue is full, or heartbeat disabled.
 * -1 with errno == EPIPE: the supervisor is gone; the caller should shut down.
 * -1 with any other errno: unexpected send failure.
 */
int hb_beat(void);

/* Closes the heartbeat fd (if any). Safe to call more than once.
 * 0, or -1 if close() failed (errno set); the fd is forgotten either way. */
int hb_close(void);

#endif /* PLANTMON_HEARTBEAT_H */
