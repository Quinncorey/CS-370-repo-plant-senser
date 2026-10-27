/* bme280.h: BME280 temperature + humidity over I2C (pressure is not used)
 *
 * bme280_probe() checks the chip ID, soft-resets the chip, waits for it to copy
 * its calibration from NVM, reads the calibration, and leaves it in sleep mode
 * with temperature x1, humidity x1, pressure skipped. A reading is one forced
 * measurement: bme280_trigger() on one tick, bme280_fetch() on the next. Bus
 * errors come back as -errno, untouched; T1 maps -ENODEV to SENSOR_FAULT bme280
 * reason=id, -ERANGE to reason=range, and other errors to reason=nack.
 */
#ifndef PLANTMON_BME280_H
#define PLANTMON_BME280_H

#include <stdint.h>

#define BME280_ADDR              0x76u
#define BME280_CHIP_ID           0x60u   /* 0x58 would be a BMP280: no humidity */

#define BME280_REG_CALIB_TP      0x88u   /* T1..T3, P1..P9, unused, H1 */
#define BME280_CALIB_TP_LEN      26u
#define BME280_REG_ID            0xD0u
#define BME280_REG_RESET         0xE0u
#define BME280_RESET_CMD         0xB6u
#define BME280_REG_CALIB_H       0xE1u   /* H2..H6 */
#define BME280_CALIB_H_LEN       7u
#define BME280_REG_CTRL_HUM      0xF2u
#define BME280_REG_STATUS        0xF3u
#define BME280_REG_CTRL_MEAS     0xF4u

#define BME280_STATUS_IM_UPDATE  0x01u   /* NVM calibration still being copied */
#define BME280_OSRS_H_X1         0x01u
#define BME280_CTRL_MEAS_SLEEP   0x20u   /* osrs_t x1, osrs_p skipped, sleep mode */

#define BME280_RESET_WAIT_US     2000    /* datasheet start-up time */
#define BME280_NVM_DEADLINE_US   10000

#define BME280_REG_DATA          0xFAu   /* temp msb, lsb, xlsb, hum msb, lsb */
#define BME280_DATA_LEN          5u
#define BME280_CTRL_MEAS_FORCED  0x21u   /* osrs_t x1, osrs_p skipped, one forced measurement */
#define BME280_SKIPPED_T         0x80000 /* raw value of a measurement that didn't run */
#define BME280_SKIPPED_H         0x8000
#define BME280_TEMP_MIN          (-4000) /* 0.01 C: the chip's rated range */
#define BME280_TEMP_MAX          8500

/* Compensation coefficients we use (temperature and humidity only). */
struct bme280_calib {
	uint16_t t1;
	int16_t  t2, t3;
	uint8_t  h1;
	int16_t  h2;
	uint8_t  h3;
	int16_t  h4, h5;   /* 12-bit signed, packed across 0xE4..0xE6 */
	int8_t   h6;
};

/* Pure: raw calibration blocks (0x88.., 0xE1..) -> coefficients. */
void bme280_parse_calib(const uint8_t tp[BME280_CALIB_TP_LEN],
			const uint8_t h[BME280_CALIB_H_LEN], struct bme280_calib *cal);

/* 0 with *cal filled and the chip in sleep mode. *id gets the chip ID if it was
 * read. -ENODEV: wrong chip ID. -ETIMEDOUT: NVM copy never finished. Else -errno. */
int bme280_probe(int fd, struct bme280_calib *cal, uint8_t *id);

/* One reading, in pm_agg's units. */
struct bme280_reading {
	int16_t  temp;   /* 0.01 C */
	uint16_t rh;     /* 0.01 %RH */
};

/* Bosch integer compensation. temp: 0.01 C, sets *t_fine for the humidity step.
 * hum: %RH in Q22.10 (value / 1024), clamped to 0..100 %. */
int32_t  bme280_comp_temp(const struct bme280_calib *cal, int32_t adc_t, int32_t *t_fine);
uint32_t bme280_comp_hum(const struct bme280_calib *cal, int32_t adc_h, int32_t t_fine);

/* Pure: 5 data bytes from 0xFA -> reading. -ERANGE: skipped measurement or
 * temperature outside the rated range (*out untouched). */
int bme280_convert(const struct bme280_calib *cal, const uint8_t raw[BME280_DATA_LEN],
		   struct bme280_reading *out);

/* Starts one forced measurement. 0 or -errno. */
int bme280_trigger(int fd);

/* Reads the last measurement (call >= ~10 ms after bme280_trigger; T1 waits a tick).
 * 0, -ERANGE as for bme280_convert, or -errno from the bus. */
int bme280_fetch(int fd, const struct bme280_calib *cal, struct bme280_reading *out);

#endif /* PLANTMON_BME280_H */
