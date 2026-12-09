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
 *
 * OLED (added 2026-12-09): a 0.96" SSD1306 on I2C1, its own bus (SDA GP6 pin 9,
 * SCL GP7 pin 10, 400 kHz, 0x3C; ssd1306.h). The Pi's plant-ui writes one D1 line a
 * second down the same USB tty (format: d1.h); while waiting out each 1 s period the
 * loop reads those bytes and the next pass draws the newest frame. No D1 line for
 * D1_STALE_MS (or none since boot): the Pico shows its own raw readings and
 * "NO PI DATA" instead, so a running Pico never shows a stale forecast. A missing or
 * failed display costs nothing else: every OLED transfer has a timeout, PM1 lines go
 * out first, and the display is re-probed every OLED_RETRY_MS. Burn-in: low contrast,
 * and the picture moves 0..3 px sideways, one step a minute. Status lines for the
 * display ("# OLED OK", "# OLED LOST", "# D1 bad lines total=N") start with '#', so
 * the Pi's sampler skips them.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "d1.h"
#include "hardware/adc.h"
#include "hardware/i2c.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"
#include "ssd1306.h"

#define I2C_PORT   i2c0
#define SDA_PIN    4
#define SCL_PIN    5
#define SOIL_PIN   26
#define SOIL_ADC   0       /* GP26 = ADC0 */
#define SOIL_AVG   16      /* reads averaged per line */
#define PERIOD_MS  1000
#define I2C_TIMEOUT_US  20000  /* per transfer; the longest (26 B at 100 kHz) takes ~3 ms */
#define WDT_MS     5000    /* > one loop pass (~1 s + 500 ms USB write timeout + I2C timeouts) */

#define OLED_I2C       i2c1
#define OLED_SDA_PIN   6
#define OLED_SCL_PIN   7
#define OLED_ADDR      0x3C
#define OLED_RETRY_MS  10000   /* re-probe a missing or failed display */
#define D1_STALE_MS    180000  /* no D1 line this long: show the Pico's own readings */
#define SHIFT_MS       60000   /* burn-in: move the picture 1 px this often (0..3 px) */
#define BAD_REPORT_MS  60000   /* "# D1 bad lines" at most this often */
#define POLL_MS        10      /* read the Pi's bytes this often while waiting */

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

static struct d1_rx d1rx;          /* bytes from the Pi, and the newest D1 frame */
static bool have_d1 = false;       /* a good D1 line since boot */
static uint32_t last_d1_ms;        /* when it arrived (ms since boot) */
static uint32_t bad_reported, bad_report_ms;
static bool oled_ok = false, oled_missing_said = false;
static uint32_t oled_retry_ms;     /* next probe while !oled_ok; 0 = right away */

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

static uint32_t now_ms(void)
{
	return to_ms_since_boot(get_absolute_time());
}

/* Reads whatever the Pi has sent, without waiting. Capped per call so a flood of
 * bytes can't hold up the loop. */
static void serial_poll(void)
{
	for (int i = 0; i < 2 * D1_LINE_MAX; i++) {
		int c = getchar_timeout_us(0);
		char ch;

		if (c < 0)  /* PICO_ERROR_TIMEOUT: nothing waiting */
			return;
		ch = (char)c;
		if (d1_feed(&d1rx, &ch, 1) > 0) {
			have_d1 = true;
			last_d1_ms = now_ms();
		}
	}
}

/* Sleeps until next, reading the Pi's bytes every POLL_MS meanwhile. */
static void wait_polling(absolute_time_t next)
{
	while (!time_reached(next)) {
		absolute_time_t step = make_timeout_time_ms(POLL_MS);

		serial_poll();
		sleep_until(absolute_time_diff_us(step, next) < 0 ? next : step);
	}
}

/* Draws f (row[0] double size on pages 0-1, rows 1..5 on pages 3..7). Probes the
 * display first if it isn't up; never blocks for long (every transfer has a timeout). */
static void screen_show(const struct d1_frame *f)
{
	uint32_t now = now_ms();
	int xo = (int)((now / SHIFT_MS) % 4);

	if (!oled_ok) {
		if ((int32_t)(now - oled_retry_ms) < 0)
			return;
		oled_ok = ssd1306_init(OLED_I2C, OLED_ADDR);
		if (!oled_ok) {
			oled_retry_ms = now + OLED_RETRY_MS;
			if (!oled_missing_said)
				printf("# OLED not found on I2C1 (SDA GP6, SCL GP7) at 0x%02X\n", OLED_ADDR);
			oled_missing_said = true;
			return;
		}
		printf("# OLED OK at 0x%02X\n", OLED_ADDR);
		oled_missing_said = false;
	}
	ssd1306_clear();
	ssd1306_text(0, xo, f->row[0], 2);
	for (int i = 1; i < D1_ROWS; i++)
		ssd1306_text(2 + i, xo, f->row[i], 1);
	if (!ssd1306_flush()) {
		printf("# OLED LOST\n");
		oled_ok = false;
		oled_retry_ms = now + OLED_RETRY_MS;
	}
}

/* Once a pass, after the PM1 line: the Pi's newest frame, or the Pico's own readings
 * when the Pi has sent nothing for D1_STALE_MS. temp_c / rh_pct NULL = not valid. */
static void screen_update(unsigned soil, const double *temp_c, const double *rh_pct)
{
	uint32_t now = now_ms();
	struct d1_frame own;

	if (d1rx.bad != bad_reported && (int32_t)(now - bad_report_ms) >= 0) {
		printf("# D1 bad lines total=%lu\n", (unsigned long)d1rx.bad);
		bad_reported = d1rx.bad;
		bad_report_ms = now + BAD_REPORT_MS;
	}
	if (have_d1 && now - last_d1_ms < D1_STALE_MS) {
		screen_show(&d1rx.frame);
		return;
	}
	memset(&own, 0, sizeof(own));
	snprintf(own.row[0], sizeof(own.row[0]), "NO PI DATA");
	snprintf(own.row[1], sizeof(own.row[1]), "Pico readings only");
	snprintf(own.row[2], sizeof(own.row[2]), "Soil raw %u", soil);
	if (temp_c && rh_pct)
		snprintf(own.row[3], sizeof(own.row[3]), "%.1fC %.0f%%RH", *temp_c, *rh_pct);
	else if (temp_c)
		snprintf(own.row[3], sizeof(own.row[3]), "%.1fC", *temp_c);
	else
		snprintf(own.row[3], sizeof(own.row[3]), "Air -- BME280");
	if (have_d1)
		snprintf(own.row[5], sizeof(own.row[5]), "Pi silent %lu min",
		         (unsigned long)((now - last_d1_ms) / 60000));
	else
		snprintf(own.row[5], sizeof(own.row[5]), "Waiting for the Pi");
	screen_show(&own);
}

int main(void)
{
	uint32_t seq = 0;
	bool wdt_reboot = watchdog_caused_reboot();
	struct d1_frame boot;

	/* pause_on_debug: a debugger halt doesn't reboot the board. */
	watchdog_enable(WDT_MS, true);
	stdio_init_all();

	/* The display first, so it says what the Pico is waiting for. */
	d1_rx_reset(&d1rx);
	i2c_init(OLED_I2C, 400 * 1000);
	gpio_set_function(OLED_SDA_PIN, GPIO_FUNC_I2C);
	gpio_set_function(OLED_SCL_PIN, GPIO_FUNC_I2C);
	gpio_pull_up(OLED_SDA_PIN);
	gpio_pull_up(OLED_SCL_PIN);
	memset(&boot, 0, sizeof(boot));
	snprintf(boot.row[0], sizeof(boot.row[0]), "STARTING");
	snprintf(boot.row[1], sizeof(boot.row[1]), "Waiting for the Pi");
	snprintf(boot.row[2], sizeof(boot.row[2]), "to open the USB port");
	screen_show(&boot);  /* "not found" can't be printed yet; it is said again later */
	oled_missing_said = false;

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
		unsigned soil;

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
		soil = soil_read();
		printf("PM1 seq=%lu soil=%u t=%s rh=%s\n", (unsigned long)++seq, soil, tbuf, rhbuf);
		/* After the PM1 line, so a slow or failing display never delays the data. */
		screen_update(soil, have_t ? &temp : NULL, have_rh ? &rh : NULL);

		wait_polling(next);
		next = delayed_by_ms(next, PERIOD_MS);
	}
}
