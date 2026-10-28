/* fake_i2c.h: test-only stand-in for sampler/i2c.c (linked instead of i2c.o)
 *
 * Models the ADS1115's config/conversion registers and a per-address NACK.
 * Any access it doesn't model returns -EIO, so a test never passes by accident.
 * The BME280 is a 256-byte register file: reads auto-increment, writes are one
 * byte (the chip's write protocol is reg/value pairs, and we only ever send one).
 */
#ifndef PLANTMON_FAKE_I2C_H
#define PLANTMON_FAKE_I2C_H

#include <stdint.h>

struct fake_i2c {
	uint8_t  nack_addr;        /* every transfer to this address fails; 0 = none */
	int      nack_errno;       /* errno for it, e.g. ENXIO */
	unsigned ads_ready_after;  /* config reads with OS=0 before OS=1; UINT_MAX = never */
	int16_t  ads_conv;         /* conversion register contents */
	uint16_t ads_last_cfg;     /* last config word written */
	unsigned ads_starts;       /* conversions started (writes with OS=1) */
	unsigned ads_polls;        /* config reads since the last start */
	uint8_t  bme_regs[256];    /* BME280 register file; tests preload ID and calibration */
	unsigned bme_resets;       /* 0xB6 written to 0xE0 */
	unsigned bme_busy_reads;   /* status reads that still show im_update after a reset */
	unsigned bme_busy_left;
};

extern struct fake_i2c fake_i2c;

void fake_i2c_reset(void);

#endif /* PLANTMON_FAKE_I2C_H */
