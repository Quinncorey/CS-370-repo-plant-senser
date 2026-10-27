/* ads1115.h: polled single-shot reads of the ADS1115 ADC (soil probe)
 *
 * ALERT/RDY is not wired, so a read starts one conversion, waits one conversion
 * time, then polls the OS bit of the config register until it reads 1 (done) or
 * ADS1115_DEADLINE_US passes. Bus errors come back as -errno, untouched. The
 * retry-once and the ADC_TIMEOUT / ADC_RECOVERED log lines live in T1, which
 * knows the tick and the timeout streak.
 */
#ifndef PLANTMON_ADS1115_H
#define PLANTMON_ADS1115_H

#include <stdint.h>

#define ADS1115_ADDR         0x48u
#define ADS1115_REG_CONV     0x00u
#define ADS1115_REG_CONFIG   0x01u
#define ADS1115_SOIL_AIN     0u        /* EK1940 input: assumed AIN0, confirm on the board */

/* Config register fields */
#define ADS1115_OS           0x8000u   /* write 1: start a conversion; reads 1 when done */
#define ADS1115_MUX_SINGLE(ain) ((0x4u + (ain)) << 12)  /* AINx vs GND */
#define ADS1115_PGA_4V096    0x0200u   /* ±4.096 V full scale, covers a 3.3 V probe */
#define ADS1115_MODE_SINGLE  0x0100u
#define ADS1115_DR_128SPS    0x0080u
#define ADS1115_COMP_OFF     0x0003u   /* COMP_QUE = 11: comparator disabled */

#define ADS1115_UV_PER_LSB   125       /* 4.096 V / 32768 */
#define ADS1115_CONV_US      7813      /* one conversion at 128 SPS */
#define ADS1115_POLL_US      1000
#define ADS1115_DEADLINE_US  20000     /* ~2.5 conversions, far under the 1 s tick */

/* Config word that starts one single-shot conversion of AINx (0..3) vs GND. */
static inline uint16_t ads1115_cfg(unsigned ain)
{
	return (uint16_t)(ADS1115_OS | ADS1115_MUX_SINGLE(ain) | ADS1115_PGA_4V096 |
			  ADS1115_MODE_SINGLE | ADS1115_DR_128SPS | ADS1115_COMP_OFF);
}

/* Raw conversion -> microvolts at ±4.096 V. */
static inline int32_t ads1115_to_uv(int16_t raw)
{
	return (int32_t)raw * ADS1115_UV_PER_LSB;
}

/* One conversion of AINx. 0 with *raw set; -ETIMEDOUT if not done by the deadline
 * (*raw untouched); -EINVAL for ain > 3; else -errno from the bus. */
int ads1115_read(int fd, unsigned ain, int16_t *raw);

#endif /* PLANTMON_ADS1115_H */
