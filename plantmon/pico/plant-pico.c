/* plant-pico.c: Pico 2 W sensor front end for plant-sampler -U
 *
 * Owner: Larry. Started from Larry's bring-up program (~/pico/sensor_test/sensor_test.c
 * on the Pi 5, which printed "T=40.05 C  P=841.47 hPa  RH=17.8 %  | Soil raw=3211"),
 * changed 2026-12-04 so plant-sampler can read it: same pins, same BME280 code, same
 * 16-sample soil average; new output, timing and first-read discard.
 *
 * Wiring (unchanged): BME280 on I2C0, SDA GP4, SCL GP5, 100 kHz, 0x76 or 0x77.
 *                     Capacitive soil probe on ADC0 (GP26), 12-bit.
 *
 * Out: USB serial (the Pi sees /dev/ttyACM0), one line per second (format: pico.h on
 * the Pi side, which is the contract):
 *   PM1 seq=<u32> soil=<0..4095> t=<0.01 C> rh=<0.01 %RH>
 *   PM1 seq=813 soil=3205 t=- rh=-        BME280 missing or reading out of range
 * Integers only, so the Pi parses no floats. Anything else we print starts with '#'
 * and the Pi skips it. Each line goes out in one printf so it can't be split by
 * another message. Pressure is computed by the chip but not sent (not logged: CLAUDE.md).
 *
 * Timing: an absolute 1 s schedule (sleep_until), so the line rate doesn't drift by the
 * ~15 ms each measurement takes. The Pi's 1 Hz tick is a separate clock; the Pi only
 * uses lines it hasn't used before, so the two don't need to line up.
 *
 * Hangs: every I2C transfer has a timeout (I2C_TIMEOUT_US), so a stuck bus or a
 * BME280 holding SCL low costs one "t=- rh=-" line, not the whole loop. As a last
 * resort the hardware watchdog (WDT_MS) reboots the Pico if a pass of the loop ever
 * stops: the Pi only sees silence (PICO_LOST) and can't reset the Pico itself;
 * reopening the tty doesn't. After a watchdog reboot the first line out is
 * "# WATCHDOG reboot", and the Pi logs PICO_LOST then PICO_RECOVERED.
 *
 * No WiFi: CMakeLists links pico_stdlib + hardware_i2c + hardware_adc +
 * hardware_watchdog only, never pico_cyw43_arch, so the radio is never started
 * (CLAUDE.md: no network calls).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "hardware/adc.h"
#include "hardware/i2c.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

#define I2C_PORT   i2c0
#define SDA_PIN    4
#define SCL_PIN    5
#define SOIL_PIN   26
#define SOIL_ADC   0       /* GP26 = ADC0 */
#define SOIL_AVG   16      /* reads averaged per line */
#define PERIOD_MS  1000
#define I2C_TIMEOUT_US  20000  /* per transfer; the longest (26 B at 100 kHz) takes ~3 ms */
#define WDT_MS     5000    /* > one loop pass (~1 s + 500 ms USB write timeout + I2C timeouts) */

/* The Pi rejects a whole line with a value outside these (pico.h), which would
 * lose the soil reading too, so out-of-range air readings are sent as "-". */
#define TEMP_MIN_C  (-40.0)
#define TEMP_MAX_C  85.0

static uint8_t addr;
static uint16_t T1, P1;
static int16_t T2, T3, P2, P3, P4, P5, P6, P7, P8, P9, H2, H4, H5;
static uint8_t H1, H3;
static int8_t H6;
static bool ok = false, has_hum = false;

static int rd(uint8_t reg, uint8_t *buf, size_t n)
{
	if (i2c_write_timeout_us(I2C_PORT, addr, &reg, 1, true, I2C_TIMEOUT_US) != 1)
		return -1;
	return i2c_read_timeout_us(I2C_PORT, addr, buf, n, false, I2C_TIMEOUT_US) == (int)n ? 0 : -1;
}

static int wr(uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };

	return i2c_write_timeout_us(I2C_PORT, addr, b, 2, false, I2C_TIMEOUT_US) == 2 ? 0 : -1;
}

/* Finds the chip at 0x76 or 0x77 and reads its trim constants. (Larry's code.) */
static bool bme_init(void)
{
	const uint8_t cand[2] = { 0x76, 0x77 };

	for (int i = 0; i < 2; i++) {
		uint8_t id;

		addr = cand[i];
		if (rd(0xD0, &id, 1) != 0)
			continue;
		if (id == 0x60) {
			has_hum = true;
		} else if (id == 0x58) {
			has_hum = false;
		} else {
			printf("# chip at 0x%02X ID=0x%02X (unexpected - bad contact?)\n", addr, id);
			continue;
		}
		printf("# FOUND chip at 0x%02X ID=0x%02X %s\n", addr, id,
		       has_hum ? "(BME280 OK)" : "(BMP280 - no humidity)");
		uint8_t c[26];
		if (rd(0x88, c, 26) != 0)
			return false;
#define U16(i) (uint16_t)(c[i] | (c[(i) + 1] << 8))
#define S16(i) (int16_t)(c[i] | (c[(i) + 1] << 8))
		T1 = U16(0); T2 = S16(2); T3 = S16(4);
		P1 = U16(6); P2 = S16(8); P3 = S16(10); P4 = S16(12); P5 = S16(14);
		P6 = S16(16); P7 = S16(18); P8 = S16(20); P9 = S16(22);
		H1 = c[25];
		if (has_hum) {
			uint8_t h[7];

			if (rd(0xE1, h, 7) != 0)
				return false;
			H2 = (int16_t)(h[0] | (h[1] << 8));
			H3 = h[2];
			H4 = (int16_t)(((int8_t)h[3] * 16) | (h[4] & 0x0F));
			H5 = (int16_t)(((int8_t)h[5] * 16) | (h[4] >> 4));
			H6 = (int8_t)h[6];
		}
		return true;
	}
	return false;
}

/* One forced measurement. true with *temp_c (and *rh_pct if has_hum), false if the
 * chip stopped answering (ok is cleared so the next second re-probes). */
static bool bme_read(double *temp_c, double *rh_pct)
{
	uint8_t d[8];

	if (wr(0xF2, 0x01) || wr(0xF4, 0x25)) {  /* humidity x1, then temp/press x1 + forced */
		ok = false;
		return false;
	}
	sleep_ms(15);
	if (rd(0xF7, d, 8) != 0) {
		ok = false;
		return false;
	}
	int32_t aT = (d[3] << 12) | (d[4] << 4) | (d[5] >> 4);
	int32_t aH = (d[6] << 8) | d[7];

	/* Bosch's double-precision compensation (datasheet 8.1), as in Larry's code. */
	double v1 = (aT / 16384.0 - T1 / 1024.0) * T2;
	double v2 = (aT / 131072.0 - T1 / 8192.0) * (aT / 131072.0 - T1 / 8192.0) * T3;
	double t_fine = v1 + v2;

	*temp_c = t_fine / 5120.0;
	if (has_hum) {
		double h = t_fine - 76800.0;

		h = (aH - (H4 * 64.0 + H5 / 16384.0 * h)) *
		    (H2 / 65536.0 * (1.0 + H6 / 67108864.0 * h * (1.0 + H3 / 67108864.0 * h)));
		h = h * (1.0 - H1 * h / 524288.0);
		if (h > 100)
			h = 100;
		if (h < 0)
			h = 0;
		*rh_pct = h;
	}
	return true;
}

/* x * 100, rounded half away from zero (no libm). */
static long centi(double x)
{
	return (long)(x >= 0 ? x * 100.0 + 0.5 : x * 100.0 - 0.5);
}

static uint16_t soil_read(void)
{
	uint32_t sum = 0;

	for (int i = 0; i < SOIL_AVG; i++)
		sum += adc_read();
	return (uint16_t)(sum / SOIL_AVG);
}

int main(void)
{
	uint32_t seq = 0;
	bool wdt_reboot = watchdog_caused_reboot();

	/* pause_on_debug: a debugger halt doesn't reboot the board. */
	watchdog_enable(WDT_MS, true);
	stdio_init_all();
	while (!stdio_usb_connected()) {  /* wait for the Pi to open /dev/ttyACM0 */
		watchdog_update();  /* waiting for the Pi is not a hang */
		sleep_ms(100);
	}
	sleep_ms(500);
	printf("\n# plant-pico: PM1 lines at 1 Hz (seq soil t rh)\n");
	if (wdt_reboot)
		printf("# WATCHDOG reboot\n");

	i2c_init(I2C_PORT, 100 * 1000);
	gpio_set_function(SDA_PIN, GPIO_FUNC_I2C);
	gpio_set_function(SCL_PIN, GPIO_FUNC_I2C);
	gpio_pull_up(SDA_PIN);
	gpio_pull_up(SCL_PIN);

	adc_init();
	adc_gpio_init(SOIL_PIN);
	adc_select_input(SOIL_ADC);
	/* Larry's 2026-12-04 run: the first reading after power-up was 2347, the
	 * rest ~3200. Throw one away so the ADC has settled. */
	(void)soil_read();

	absolute_time_t next = make_timeout_time_ms(PERIOD_MS);

	for (;;) {
		double temp = 0, rh = 0;
		bool have_t = false, have_rh = false;
		char tbuf[16] = "-", rhbuf[16] = "-";

		watchdog_update();
		if (!ok)
			ok = bme_init();
		if (ok) {
			if (bme_read(&temp, &rh)) {
				have_t = temp >= TEMP_MIN_C && temp <= TEMP_MAX_C;
				have_rh = have_t && has_hum;
			} else {
				printf("# BME280 LOST\n");
			}
		}
		if (have_t)
			snprintf(tbuf, sizeof(tbuf), "%ld", centi(temp));
		if (have_rh)
			snprintf(rhbuf, sizeof(rhbuf), "%ld", centi(rh));
		printf("PM1 seq=%lu soil=%u t=%s rh=%s\n", (unsigned long)++seq,
		       (unsigned)soil_read(), tbuf, rhbuf);

		sleep_until(next);
		next = delayed_by_ms(next, PERIOD_MS);
	}
}
