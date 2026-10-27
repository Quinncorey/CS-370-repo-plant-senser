/* i2c.h: thin ioctl(I2C_RDWR) wrapper for the sampler's two devices (ADS1115, BME280)
 *
 * Every bus syscall in the sampler goes through here. Calls return 0 (or an fd)
 * or -errno exactly as the kernel reported it, and never log: the caller knows
 * which device failed and which log line applies (ADC_TIMEOUT, SENSOR_FAULT bme280,
 * I2C_BUS_STUCK). Which errno a NACK or a stuck bus produces depends on the bus
 * driver; confirm on the Pi 5 before keying any decision on a specific value.
 *
 * Tests link a fake implementation of this header in place of i2c.o.
 */
#ifndef PLANTMON_I2C_H
#define PLANTMON_I2C_H

#include <stddef.h>
#include <stdint.h>

#define I2C_DEFAULT_DEV  "/dev/i2c-1"
#define I2C_MAX_XFER     32u  /* largest transfer: BME280 calibration 0x88..0xA1, 26 B */

/* Opens dev O_RDWR|O_CLOEXEC. Returns the fd, or -errno. */
int i2c_open(const char *dev);

/* Writes reg, then buf[0..n), as one message to addr. 0, or -errno
 * (-EINVAL if n > I2C_MAX_XFER). */
int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t n);

/* Writes reg, repeated start, reads n bytes into buf: one I2C_RDWR. 0, or -errno
 * (-EINVAL if n is 0 or > I2C_MAX_XFER). */
int i2c_read_reg(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, size_t n);

/* 0, or -errno; the fd is gone either way (Linux close() never needs a retry). */
int i2c_close(int fd);

#endif /* PLANTMON_I2C_H */
