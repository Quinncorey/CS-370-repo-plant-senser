/* test_d1.c: the D1 screen-text parser and line assembler (pico/d1.c), off the Pico
 *
 * usage: test_d1
 * Good lines (full widths, empty fields, '\r'), non-D1 lines (ignored, not counted),
 * every way a D1 line can be bad (field count, width, control bytes, length), and
 * d1_feed with byte-at-a-time chunking, over-long lines and a bad line between two
 * good ones (the last good frame must survive).
 */
#include <string.h>

#include "check.h"
#include "d1.h"

static int good_lines(void)
{
	struct d1_frame f;
	/* A full-width line: big 10, rows 21 each = 3 + 10 + 5 * (1 + 21) = 123 chars. */
	const char *full = "D1|WATER SOON|123456789012345678901|123456789012345678901"
	                   "|123456789012345678901|123456789012345678901|123456789012345678901";

	REQUIRE(strlen(full) == 123);
	CHECK(d1_parse(full, &f) == 1);
	CHECK(strcmp(f.row[0], "WATER SOON") == 0);
	CHECK(strcmp(f.row[5], "123456789012345678901") == 0);

	CHECK(d1_parse("D1|OK|Basil|Water in ~2 d|Soil 46% -0.4/h|22.4C 41%RH|12s ago", &f) == 1);
	CHECK(strcmp(f.row[0], "OK") == 0);
	CHECK(strcmp(f.row[1], "Basil") == 0);
	CHECK(strcmp(f.row[4], "22.4C 41%RH") == 0);
	CHECK(strcmp(f.row[5], "12s ago") == 0);

	CHECK(d1_parse("D1||||||", &f) == 1);  /* six empty fields */
	for (int i = 0; i < D1_ROWS; i++)
		CHECK(f.row[i][0] == '\0');

	CHECK(d1_parse("D1|NO DATA|a|b|c|d|e\r", &f) == 1);  /* '\r' stripped */
	CHECK(strcmp(f.row[5], "e") == 0);
	CHECK(d1_parse("D1|[SYNTH]|~{}|!@#$%^&*()_+|<>?/\\|'\"`|", &f) == 1);  /* punctuation */
	return 0;
}

static int not_d1(void)
{
	struct d1_frame f;

	memset(&f, 'x', sizeof(f));
	CHECK(d1_parse("", &f) == 0);
	CHECK(d1_parse("PM1 seq=812 soil=3207 t=2241 rh=4105", &f) == 0);  /* tty echo */
	CHECK(d1_parse("# comment", &f) == 0);
	CHECK(d1_parse("D1", &f) == 0);
	CHECK(d1_parse("d1|OK|a|b|c|d|e", &f) == 0);
	CHECK(f.row[0][0] == 'x');  /* untouched */
	return 0;
}

static int bad_lines(void)
{
	struct d1_frame f;
	char line[300];

	memset(&f, 'x', sizeof(f));
	CHECK(d1_parse("D1|", &f) == -1);                       /* 1 field */
	CHECK(d1_parse("D1|OK|a|b|c|d", &f) == -1);             /* 5 fields */
	CHECK(d1_parse("D1|OK|a|b|c|d|e|f", &f) == -1);         /* 7 fields */
	CHECK(d1_parse("D1|OK|a|b|c|d|e|", &f) == -1);          /* trailing '|' */
	CHECK(d1_parse("D1|WATER SOON!|a|b|c|d|e", &f) == -1);  /* big 11 chars */
	CHECK(d1_parse("D1|OK|1234567890123456789012|b|c|d|e", &f) == -1);  /* row 22 */
	CHECK(d1_parse("D1|OK|a\tb|b|c|d|e", &f) == -1);        /* control byte */
	CHECK(d1_parse("D1|OK|a\x7f|b|c|d|e", &f) == -1);       /* DEL */
	CHECK(d1_parse("D1|OK|caf\xc3\xa9|b|c|d|e", &f) == -1); /* UTF-8 */
	CHECK(d1_parse("D1|OK|a|b|c|d|e\r\r", &f) == -1);       /* only one '\r' */
	/* Over D1_LINE_MAX - 1 chars: rejected on length before the fields. */
	memcpy(line, "D1|", 3);
	memset(line + 3, '|', D1_LINE_MAX - 3);
	line[D1_LINE_MAX] = '\0';
	CHECK(d1_parse(line, &f) == -1);
	CHECK(f.row[0][0] == 'x');  /* untouched by every bad line */
	return 0;
}

static int feed(void)
{
	struct d1_rx rx;
	const char *two = "# banner\nD1|OK|a|b|c|d|e\nPM1 seq=1 soil=1 t=- rh=-\r\n"
	                  "D1|BAD|a\nD1|NOW|p|q|r|s|t\r\n";
	char big[400];

	/* Whole buffer at once: two good, one bad, two ignored. */
	d1_rx_reset(&rx);
	CHECK(d1_feed(&rx, two, strlen(two)) == 2);
	CHECK(rx.good == 2 && rx.bad == 1);
	CHECK(strcmp(rx.frame.row[0], "NOW") == 0 && strcmp(rx.frame.row[5], "t") == 0);

	/* One byte at a time: same result. */
	d1_rx_reset(&rx);
	for (size_t i = 0; i < strlen(two); i++)
		d1_feed(&rx, two + i, 1);
	CHECK(rx.good == 2 && rx.bad == 1);
	CHECK(strcmp(rx.frame.row[0], "NOW") == 0);

	/* A bad line after a good one keeps the good frame. */
	d1_rx_reset(&rx);
	CHECK(d1_feed(&rx, "D1|OK|a|b|c|d|e\n", 16) == 1);
	CHECK(d1_feed(&rx, "D1|OK|a|b\n", 10) == 0);
	CHECK(rx.bad == 1 && strcmp(rx.frame.row[0], "OK") == 0 && strcmp(rx.frame.row[5], "e") == 0);

	/* An over-long line is skipped to its '\n' and counted once; the next line works. */
	d1_rx_reset(&rx);
	memset(big, 'A', sizeof(big));
	memcpy(big, "D1|", 3);
	big[sizeof(big) - 1] = '\n';
	CHECK(d1_feed(&rx, big, sizeof(big)) == 0);
	CHECK(rx.bad == 1 && rx.len == 0 && !rx.skipping);
	CHECK(d1_feed(&rx, "D1|OK|a|b|c|d|e\n", 16) == 1);

	/* A partial line waits for its '\n'. */
	d1_rx_reset(&rx);
	CHECK(d1_feed(&rx, "D1|OK|a|b|c|d|e", 15) == 0);
	CHECK(rx.good == 0 && rx.len == 15);
	CHECK(d1_feed(&rx, "\n", 1) == 1);
	return 0;
}

int main(void)
{
	good_lines();
	not_d1();
	bad_lines();
	feed();
	CHECK_DONE("test_d1");
}
