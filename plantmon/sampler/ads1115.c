/* ads1115.c: see ads1115.h */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <time.h>

#include "ads1115.h"
#include "i2c.h"

static int64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Signals are blocked in every thread, so nanosleep can't be cut short by EINTR;
 * a short sleep would only cost one extra poll anyway. */
static void sleep_us(long us)
{
	struct timespec ts = { 0, us * 1000L };

	nanosleep(&ts, NULL);
}

int ads1115_read(int fd, unsigned ain, int16_t *raw)
{
	uint16_t cfg;
	uint8_t b[2];
	int64_t deadline;
	int rc;

	if (ain > 3)
		return -EINVAL;
	cfg = ads1115_cfg(ain);
	b[0] = (uint8_t)(cfg >> 8);
	b[1] = (uint8_t)cfg;
	if ((rc = i2c_write_reg(fd, ADS1115_ADDR, ADS1115_REG_CONFIG, b, 2)) < 0)
		return rc;
	deadline = now_us() + ADS1115_DEADLINE_US;
	sleep_us(ADS1115_CONV_US);
	for (;;) {
		if ((rc = i2c_read_reg(fd, ADS1115_ADDR, ADS1115_REG_CONFIG, b, 2)) < 0)
			return rc;
		if (b[0] & (ADS1115_OS >> 8))
			break;
		if (now_us() >= deadline)
			return -ETIMEDOUT;
		sleep_us(ADS1115_POLL_US);
	}
	if ((rc = i2c_read_reg(fd, ADS1115_ADDR, ADS1115_REG_CONV, b, 2)) < 0)
		return rc;
	*raw = (int16_t)((uint16_t)b[0] << 8 | b[1]);
	return 0;
}
