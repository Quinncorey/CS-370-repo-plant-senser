/* i2c.c: see i2c.h */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include "i2c.h"

int i2c_open(const char *dev)
{
	int fd = open(dev, O_RDWR | O_CLOEXEC);

	return fd < 0 ? -errno : fd;
}

/* One I2C_RDWR; the kernel returns the number of messages done. Every struct the
 * ioctl sees is memset first, padding included, so nothing uninitialised is sent. */
static int xfer(int fd, struct i2c_msg *msgs, unsigned n)
{
	struct i2c_rdwr_ioctl_data data;
	int r;

	memset(&data, 0, sizeof(data));
	data.msgs = msgs;
	data.nmsgs = n;
	r = ioctl(fd, I2C_RDWR, &data);
	if (r < 0)
		return -errno;
	return (unsigned)r == n ? 0 : -EIO;
}

int i2c_write_reg(int fd, uint8_t addr, uint8_t reg, const uint8_t *buf, size_t n)
{
	uint8_t out[1 + I2C_MAX_XFER];
	struct i2c_msg msg;

	if (n > I2C_MAX_XFER || (n > 0 && !buf))
		return -EINVAL;
	out[0] = reg;
	if (n > 0)
		memcpy(out + 1, buf, n);
	memset(&msg, 0, sizeof(msg));
	msg.addr = addr;
	msg.len = (uint16_t)(1 + n);
	msg.buf = out;
	return xfer(fd, &msg, 1);
}

int i2c_read_reg(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, size_t n)
{
	struct i2c_msg msgs[2];

	if (n == 0 || n > I2C_MAX_XFER || !buf)
		return -EINVAL;
	memset(msgs, 0, sizeof(msgs));
	msgs[0].addr = addr;
	msgs[0].len = 1;
	msgs[0].buf = &reg;
	msgs[1].addr = addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = (uint16_t)n;
	msgs[1].buf = buf;
	return xfer(fd, msgs, 2);
}

int i2c_close(int fd)
{
	return close(fd) < 0 ? -errno : 0;
}
