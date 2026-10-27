/* bme280.c: see bme280.h */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <time.h>

#include "bme280.h"
#include "i2c.h"

static int64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Signals are blocked in every thread, so nanosleep can't be cut short by EINTR. */
static void sleep_us(long us)
{
	struct timespec ts = { 0, us * 1000L };

	nanosleep(&ts, NULL);
}

void bme280_parse_calib(const uint8_t tp[BME280_CALIB_TP_LEN],
			const uint8_t h[BME280_CALIB_H_LEN], struct bme280_calib *cal)
{
	cal->t1 = (uint16_t)(tp[1] << 8 | tp[0]);
	cal->t2 = (int16_t)(tp[3] << 8 | tp[2]);
	cal->t3 = (int16_t)(tp[5] << 8 | tp[4]);
	cal->h1 = tp[25];
	cal->h2 = (int16_t)(h[1] << 8 | h[0]);
	cal->h3 = h[2];
	/* 12-bit signed: sign-extend the high byte, then * 16 (no << on a negative). */
	cal->h4 = (int16_t)((int8_t)h[3] * 16 | (h[4] & 0x0F));
	cal->h5 = (int16_t)((int8_t)h[5] * 16 | (h[4] >> 4));
	cal->h6 = (int8_t)h[6];
}

static int write1(int fd, uint8_t reg, uint8_t v)
{
	return i2c_write_reg(fd, BME280_ADDR, reg, &v, 1);
}

int bme280_probe(int fd, struct bme280_calib *cal, uint8_t *id)
{
	uint8_t tp[BME280_CALIB_TP_LEN], h[BME280_CALIB_H_LEN], v;
	int64_t deadline;
	int rc;

	if ((rc = i2c_read_reg(fd, BME280_ADDR, BME280_REG_ID, &v, 1)) < 0)
		return rc;
	*id = v;
	if (v != BME280_CHIP_ID)
		return -ENODEV;
	if ((rc = write1(fd, BME280_REG_RESET, BME280_RESET_CMD)) < 0)
		return rc;

	/* After reset the chip copies its calibration from NVM; wait for im_update to clear. */
	deadline = now_us() + BME280_NVM_DEADLINE_US;
	sleep_us(BME280_RESET_WAIT_US);
	for (;;) {
		if ((rc = i2c_read_reg(fd, BME280_ADDR, BME280_REG_STATUS, &v, 1)) < 0)
			return rc;
		if (!(v & BME280_STATUS_IM_UPDATE))
			break;
		if (now_us() >= deadline)
			return -ETIMEDOUT;
		sleep_us(1000);
	}

	if ((rc = i2c_read_reg(fd, BME280_ADDR, BME280_REG_CALIB_TP, tp, sizeof(tp))) < 0 ||
	    (rc = i2c_read_reg(fd, BME280_ADDR, BME280_REG_CALIB_H, h, sizeof(h))) < 0)
		return rc;
	bme280_parse_calib(tp, h, cal);

	/* ctrl_hum only takes effect on the next ctrl_meas write, so it goes first. */
	if ((rc = write1(fd, BME280_REG_CTRL_HUM, BME280_OSRS_H_X1)) < 0)
		return rc;
	return write1(fd, BME280_REG_CTRL_MEAS, BME280_CTRL_MEAS_SLEEP);
}

/* Bosch datasheet integer compensation, with t_fine passed instead of global and
 * every << on a possibly negative value written as a multiply (UB in C17). */
int32_t bme280_comp_temp(const struct bme280_calib *cal, int32_t adc_t, int32_t *t_fine)
{
	int32_t d = (adc_t >> 4) - (int32_t)cal->t1;
	int32_t v1 = (((adc_t >> 3) - (int32_t)cal->t1 * 2) * (int32_t)cal->t2) >> 11;
	int32_t v2 = (((d * d) >> 12) * (int32_t)cal->t3) >> 14;

	*t_fine = v1 + v2;
	return (*t_fine * 5 + 128) >> 8;
}

uint32_t bme280_comp_hum(const struct bme280_calib *cal, int32_t adc_h, int32_t t_fine)
{
	int32_t v = t_fine - 76800;

	v = ((((adc_h * 16384) - ((int32_t)cal->h4 * 1048576) - ((int32_t)cal->h5 * v)) + 16384) >> 15) *
	    (((((((v * (int32_t)cal->h6) >> 10) * (((v * (int32_t)cal->h3) >> 11) + 32768)) >> 10) +
	       2097152) * (int32_t)cal->h2 + 8192) >> 14);
	v = v - (((((v >> 15) * (v >> 15)) >> 7) * (int32_t)cal->h1) >> 4);
	v = v < 0 ? 0 : v;
	v = v > 419430400 ? 419430400 : v;
	return (uint32_t)(v >> 12);
}

int bme280_convert(const struct bme280_calib *cal, const uint8_t raw[BME280_DATA_LEN],
		   struct bme280_reading *out)
{
	int32_t adc_t = (int32_t)raw[0] << 12 | (int32_t)raw[1] << 4 | raw[2] >> 4;
	int32_t adc_h = (int32_t)raw[3] << 8 | raw[4];
	int32_t t_fine, temp;
	uint32_t q;

	if (adc_t == BME280_SKIPPED_T || adc_h == BME280_SKIPPED_H)
		return -ERANGE;
	temp = bme280_comp_temp(cal, adc_t, &t_fine);
	if (temp < BME280_TEMP_MIN || temp > BME280_TEMP_MAX)
		return -ERANGE;
	q = bme280_comp_hum(cal, adc_h, t_fine);
	out->temp = (int16_t)temp;
	out->rh = (uint16_t)((q * 100 + 512) >> 10);  /* Q22.10 %RH -> 0.01 %RH, rounded */
	return 0;
}

int bme280_trigger(int fd)
{
	return write1(fd, BME280_REG_CTRL_MEAS, BME280_CTRL_MEAS_FORCED);
}

int bme280_fetch(int fd, const struct bme280_calib *cal, struct bme280_reading *out)
{
	uint8_t raw[BME280_DATA_LEN];
	int rc = i2c_read_reg(fd, BME280_ADDR, BME280_REG_DATA, raw, sizeof(raw));

	return rc < 0 ? rc : bme280_convert(cal, raw, out);
}
