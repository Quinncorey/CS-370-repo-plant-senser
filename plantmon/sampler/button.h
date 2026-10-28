/* button.h: "I watered it" button on GPIO27 through the GPIO v2 chardev
 *
 * button_open() requests one line: input, pull-up, both edges, default event
 * clock (CLOCK_MONOTONIC, the same clock as pm_event.ts_ns), and no kernel
 * debounce, so timestamp_ns is the true first edge (eval #7). Wiring assumed:
 * button between GPIO27 and GND, so a press is a falling edge. Confirm on the board.
 *
 * Debounce and the rate limit are a pure filter over edge timestamps:
 *   falling edge after >= BUTTON_QUIET_NS with no edge at all -> press
 *   falling edge sooner than that after any edge             -> reason=bounce
 *   BUTTON_MAX_PER_DAY presses already in the last 24 h       -> reason=rate
 * Rising edges are never presses, but they still count as the line moving; that
 * is what keeps release bounce from looking like a second press. The filter
 * only decides; T1 logs (and collapses one press's bounces into one line).
 * The per-day count is in memory, so a sampler restart resets it.
 */
#ifndef PLANTMON_BUTTON_H
#define PLANTMON_BUTTON_H

#include <stddef.h>
#include <stdint.h>

#define BUTTON_GPIO_LINE    27u
#define BUTTON_QUIET_NS     (50ull * 1000000)          /* 50 ms */
#define BUTTON_MAX_PER_DAY  10u
#define BUTTON_DAY_NS       (86400ull * 1000000000)
#define BUTTON_READ_MAX     16u                        /* kernel's default queue per line */

struct button_edge {
	uint64_t ts_ns;       /* kernel CLOCK_MONOTONIC timestamp of the edge */
	uint32_t line_seqno;  /* kernel's per-line event count, for loss detection */
	int      falling;     /* 1: falling (press side), 0: rising */
};

enum button_verdict {
	BUTTON_NONE,    /* rising edge: nothing to do */
	BUTTON_PRESS,   /* accepted press */
	BUTTON_BOUNCE,  /* BUTTON_IGNORED reason=bounce */
	BUTTON_RATE,    /* BUTTON_IGNORED reason=rate */
};

struct button_filter {
	int      seen;                         /* any edge yet */
	uint64_t last_edge_ns;
	uint32_t last_seqno;
	uint64_t lost;                         /* events the kernel queue dropped */
	uint64_t recent[BUTTON_MAX_PER_DAY];   /* accepted presses, circular */
	unsigned n, next;                      /* fill count; next slot = oldest when full */
};

/* Line fd for `line` on chip (e.g. /dev/gpiochip0), or -errno. */
int button_open(const char *chip, unsigned line);

/* Reads up to max (<= BUTTON_READ_MAX) edges. Count, or -errno
 * (-EIO for a partial event). Call only when poll() says readable. */
int button_read(int fd, struct button_edge *out, size_t max);

/* Pure: classify one edge and update the filter. Zero-initialize f before first use. */
enum button_verdict button_filter_edge(struct button_filter *f, const struct button_edge *e);

#endif /* PLANTMON_BUTTON_H */
