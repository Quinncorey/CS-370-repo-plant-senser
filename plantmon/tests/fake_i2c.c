/* fake_i2c.c: see fake_i2c.h */
#include <errno.h>
#include <string.h>

#include "ads1115.h"
#include "bme280.h"
#include "fake_i2c.h"
#include "i2c.h"

struct fake_i2c fake_i2c;

void fake_i2c_reset(void)
{
	memset(&fake_i2c, 0, sizeof(fake_i2c));
}

int i2c_open(const char *dev)
{
	(void)dev;
	return 100;
}

int i2c_close(int fd)
{
	(void)fd;
	return 0;
}

int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t n)
{
	(void)fd;
	if (fake_i2c.nack_addr && addr == fake_i2c.nack_addr)
		return -fake_i2c.nack_errno;
	if (addr == BME280_ADDR && n == 1) {
		if (reg == BME280_REG_RESET && buf[0] == BME280_RESET_CMD) {
			fake_i2c.bme_resets++;
			fake_i2c.bme_busy_left = fake_i2c.bme_busy_reads;
		} else {
			fake_i2c.bme_regs[reg] = buf[0];
		}
		return 0;
	}
	if (addr == ADS1115_ADDR && reg == ADS1115_REG_CONFIG && n == 2) {
		fake_i2c.ads_last_cfg = (uint16_t)(buf[0] << 8 | buf[1]);
		if (fake_i2c.ads_last_cfg & ADS1115_OS) {
			fake_i2c.ads_starts++;
			fake_i2c.ads_polls = 0;
		}
		return 0;
	}
	return -EIO;
}

int i2c_read_reg(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, size_t n)
{
	uint16_t v;

	(void)fd;
	if (fake_i2c.nack_addr && addr == fake_i2c.nack_addr)
		return -fake_i2c.nack_errno;
	if (addr == BME280_ADDR) {
		if ((size_t)reg + n > sizeof(fake_i2c.bme_regs))
			return -EIO;
		memcpy(buf, fake_i2c.bme_regs + reg, n);
		if (reg == BME280_REG_STATUS && fake_i2c.bme_busy_left) {
			buf[0] |= BME280_STATUS_IM_UPDATE;
			fake_i2c.bme_busy_left--;
		}
		return 0;
	}
	if (addr != ADS1115_ADDR || n != 2)
		return -EIO;
	if (reg == ADS1115_REG_CONFIG) {
		v = fake_i2c.ads_last_cfg & (uint16_t)~ADS1115_OS;
		if (fake_i2c.ads_polls++ >= fake_i2c.ads_ready_after)
			v |= ADS1115_OS;
	} else if (reg == ADS1115_REG_CONV) {
		v = (uint16_t)fake_i2c.ads_conv;
	} else {
		return -EIO;
	}
	buf[0] = (uint8_t)(v >> 8);
	buf[1] = (uint8_t)v;
	return 0;
}
