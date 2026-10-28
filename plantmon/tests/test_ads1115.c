/* test_ads1115.c: config word, decoding, and the polled read against fake_i2c */
#include <errno.h>
#include <limits.h>

#include "ads1115.h"
#include "check.h"
#include "fake_i2c.h"

int main(void)
{
	int16_t raw = 0;

	/* AIN0 vs GND, ±4.096 V, single-shot, 128 SPS, comparator off */
	CHECK(ads1115_cfg(0) == 0xC383);
	CHECK(ads1115_cfg(3) == 0xF383);

	/* 125 uV per LSB, sign kept */
	CHECK(ads1115_to_uv(0) == 0);
	CHECK(ads1115_to_uv(8000) == 1000000);
	CHECK(ads1115_to_uv(32767) == 4095875);
	CHECK(ads1115_to_uv(-1) == -125);

	/* Normal read: done on the 3rd poll; one conversion started with the right word. */
	fake_i2c_reset();
	fake_i2c.ads_ready_after = 2;
	fake_i2c.ads_conv = 17000;
	CHECK(ads1115_read(100, ADS1115_SOIL_AIN, &raw) == 0);
	CHECK(raw == 17000);
	CHECK(fake_i2c.ads_starts == 1);
	CHECK(fake_i2c.ads_last_cfg == 0xC383);
	CHECK(fake_i2c.ads_polls == 3);

	/* A negative reading survives the big-endian byte swap. */
	fake_i2c_reset();
	fake_i2c.ads_conv = -42;
	CHECK(ads1115_read(100, 0, &raw) == 0 && raw == -42);

	/* Never done: -ETIMEDOUT after polling more than once; raw untouched. */
	fake_i2c_reset();
	fake_i2c.ads_ready_after = UINT_MAX;
	raw = 7;
	CHECK(ads1115_read(100, 0, &raw) == -ETIMEDOUT);
	CHECK(raw == 7);
	CHECK(fake_i2c.ads_polls > 1);

	/* NACK: the bus errno comes back unchanged, and no conversion is started. */
	fake_i2c_reset();
	fake_i2c.nack_addr = ADS1115_ADDR;
	fake_i2c.nack_errno = ENXIO;
	CHECK(ads1115_read(100, 0, &raw) == -ENXIO);
	CHECK(fake_i2c.ads_starts == 0);

	CHECK(ads1115_read(100, 4, &raw) == -EINVAL);
	CHECK_DONE("test_ads1115");
}
