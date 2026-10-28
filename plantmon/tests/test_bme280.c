/* test_bme280.c: calibration parsing, probe, compensation and reads against fake_i2c */
#include <errno.h>
#include <limits.h>
#include <string.h>

#include "bme280.h"
#include "check.h"
#include "fake_i2c.h"

/* T1 27504, T2 26435, T3 -1000 (the datasheet's worked example);
 * H1 75, H2 362, H3 0, H4 313, H5 50, H6 30 (typical values). */
static const uint8_t calib_tp[BME280_CALIB_TP_LEN] = {
	0x70, 0x6B, 0x43, 0x67, 0x18, 0xFC, [25] = 0x4B,
};
static const uint8_t calib_h[BME280_CALIB_H_LEN] = { 0x6A, 0x01, 0x00, 0x13, 0x29, 0x03, 0x1E };

static void load_chip(uint8_t id)
{
	fake_i2c_reset();
	fake_i2c.bme_regs[BME280_REG_ID] = id;
	memcpy(fake_i2c.bme_regs + BME280_REG_CALIB_TP, calib_tp, sizeof(calib_tp));
	memcpy(fake_i2c.bme_regs + BME280_REG_CALIB_H, calib_h, sizeof(calib_h));
}

/* Datasheet floating-point reference, for the sweep below. */
static double ref_temp(const struct bme280_calib *c, int32_t adc_t, double *t_fine)
{
	double v1 = (adc_t / 16384.0 - c->t1 / 1024.0) * c->t2;
	double x = adc_t / 131072.0 - c->t1 / 8192.0;
	double v2 = x * x * c->t3;

	*t_fine = (int32_t)(v1 + v2);
	return (v1 + v2) / 5120.0;
}

static double ref_hum(const struct bme280_calib *c, int32_t adc_h, double t_fine)
{
	double v = t_fine - 76800.0;

	v = (adc_h - (c->h4 * 64.0 + c->h5 / 16384.0 * v)) *
	    (c->h2 / 65536.0 * (1.0 + c->h6 / 67108864.0 * v * (1.0 + c->h3 / 67108864.0 * v)));
	v = v * (1.0 - c->h1 * v / 524288.0);
	return v > 100.0 ? 100.0 : v < 0.0 ? 0.0 : v;
}

static void raw_bytes(uint8_t raw[BME280_DATA_LEN], int32_t adc_t, int32_t adc_h)
{
	raw[0] = (uint8_t)(adc_t >> 12);
	raw[1] = (uint8_t)(adc_t >> 4);
	raw[2] = (uint8_t)(adc_t << 4);
	raw[3] = (uint8_t)(adc_h >> 8);
	raw[4] = (uint8_t)adc_h;
}

static double worse(double worst, double d)
{
	d = d < 0 ? -d : d;
	return d > worst ? d : worst;
}

int main(void)
{
	struct bme280_calib cal;
	struct bme280_reading rd = { 0, 0 };
	uint8_t neg_h[BME280_CALIB_H_LEN] = { 0, 0, 0, 0xFF, 0x0E, 0x80, 0xE2 };
	uint8_t raw[BME280_DATA_LEN];
	uint8_t id = 0;
	int32_t t_fine;
	double ref_tf, worst_t = 0, worst_h = 0;

	/* Parsing: little-endian words, signed T2/T3, packed H4/H5. */
	bme280_parse_calib(calib_tp, calib_h, &cal);
	CHECK(cal.t1 == 27504 && cal.t2 == 26435 && cal.t3 == -1000);
	CHECK(cal.h1 == 75 && cal.h2 == 362 && cal.h3 == 0);
	CHECK(cal.h4 == 313 && cal.h5 == 50 && cal.h6 == 30);

	/* Negative 12-bit H4/H5 and negative H6 keep their sign. */
	bme280_parse_calib(calib_tp, neg_h, &cal);
	CHECK(cal.h4 == -2 && cal.h5 == -2048 && cal.h6 == -30);

	/* Probe: reset, NVM busy for 2 status reads, then configured in the right order. */
	load_chip(BME280_CHIP_ID);
	fake_i2c.bme_busy_reads = 2;
	memset(&cal, 0, sizeof(cal));
	CHECK(bme280_probe(100, &cal, &id) == 0);
	CHECK(id == BME280_CHIP_ID);
	CHECK(fake_i2c.bme_resets == 1 && fake_i2c.bme_busy_left == 0);
	CHECK(cal.t1 == 27504 && cal.h4 == 313);
	CHECK(fake_i2c.bme_regs[BME280_REG_CTRL_HUM] == BME280_OSRS_H_X1);
	CHECK(fake_i2c.bme_regs[BME280_REG_CTRL_MEAS] == BME280_CTRL_MEAS_SLEEP);

	/* Wrong chip (a BMP280): -ENODEV, ID reported, chip left alone. */
	load_chip(0x58);
	CHECK(bme280_probe(100, &cal, &id) == -ENODEV);
	CHECK(id == 0x58 && fake_i2c.bme_resets == 0);

	/* NVM copy never finishes: -ETIMEDOUT, nothing configured. */
	load_chip(BME280_CHIP_ID);
	fake_i2c.bme_busy_reads = UINT_MAX;
	CHECK(bme280_probe(100, &cal, &id) == -ETIMEDOUT);
	CHECK(fake_i2c.bme_regs[BME280_REG_CTRL_MEAS] == 0);

	/* NACK: bus errno unchanged. */
	load_chip(BME280_CHIP_ID);
	fake_i2c.nack_addr = BME280_ADDR;
	fake_i2c.nack_errno = EREMOTEIO;
	CHECK(bme280_probe(100, &cal, &id) == -EREMOTEIO);

	bme280_parse_calib(calib_tp, calib_h, &cal);

	/* Datasheet worked example: adc_T 519888 -> t_fine 128422, 25.08 C. */
	CHECK(bme280_comp_temp(&cal, 519888, &t_fine) == 2508);
	CHECK(t_fine == 128422);

	/* Integer vs floating point across the sensor's range. */
	for (int32_t at = 300000; at <= 700000; at += 997) {
		worst_t = worse(worst_t, ref_temp(&cal, at, &ref_tf) * 100 -
					 bme280_comp_temp(&cal, at, &t_fine));
		for (int32_t ah = 10000; ah <= 60000; ah += 1013)
			worst_h = worse(worst_h, bme280_comp_hum(&cal, ah, t_fine) / 1024.0 -
						 ref_hum(&cal, ah, ref_tf));
	}
	CHECK(worst_t <= 1.0);   /* within one 0.01 C step */
	CHECK(worst_h <= 0.02);  /* %RH */
	CHECK(bme280_comp_hum(&cal, 0, 128422) == 0);
	CHECK(bme280_comp_hum(&cal, 65535, 128422) == 100 * 1024);

	/* convert: units, rounding, skipped markers, rated range. */
	raw_bytes(raw, 519888, 30000);
	CHECK(bme280_convert(&cal, raw, &rd) == 0);
	CHECK(rd.temp == 2508 && rd.rh == 5500);          /* 56317 / 1024 = 54.997 % */
	rd.temp = 1;
	raw_bytes(raw, BME280_SKIPPED_T, 30000);
	CHECK(bme280_convert(&cal, raw, &rd) == -ERANGE && rd.temp == 1);
	raw_bytes(raw, 519888, BME280_SKIPPED_H);
	CHECK(bme280_convert(&cal, raw, &rd) == -ERANGE);
	raw_bytes(raw, 200000, 30000);                     /* -76.31 C */
	CHECK(bme280_convert(&cal, raw, &rd) == -ERANGE);
	raw_bytes(raw, 800000, 30000);                     /* 111.95 C */
	CHECK(bme280_convert(&cal, raw, &rd) == -ERANGE);

	/* trigger + fetch through the fake. */
	load_chip(BME280_CHIP_ID);
	CHECK(bme280_trigger(100) == 0);
	CHECK(fake_i2c.bme_regs[BME280_REG_CTRL_MEAS] == BME280_CTRL_MEAS_FORCED);
	raw_bytes(fake_i2c.bme_regs + BME280_REG_DATA, 519888, 30000);
	CHECK(bme280_fetch(100, &cal, &rd) == 0 && rd.temp == 2508 && rd.rh == 5500);
	fake_i2c.nack_addr = BME280_ADDR;
	fake_i2c.nack_errno = EREMOTEIO;
	CHECK(bme280_fetch(100, &cal, &rd) == -EREMOTEIO);
	CHECK(bme280_trigger(100) == -EREMOTEIO);

	CHECK_DONE("test_bme280");
}
