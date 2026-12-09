/* d1.c: D1 screen-text lines (format: d1.h). Pure: no I/O, no clock, no SDK. */
#include "d1.h"

#include <string.h>

int d1_parse(const char *line, struct d1_frame *out)
{
	struct d1_frame f;
	size_t n = strlen(line), len = 0;
	int row = 0;

	if (n > 0 && line[n - 1] == '\r')
		n--;
	if (n < 3 || memcmp(line, "D1|", 3) != 0)
		return 0;
	if (n > D1_LINE_MAX - 1)
		return -1;
	memset(&f, 0, sizeof(f));
	for (size_t i = 3; i <= n; i++) {
		char c = i < n ? line[i] : '|';  /* the end of the line closes the last field */

		if (c == '|') {
			row++;
			len = 0;
			if (row > D1_ROWS)
				return -1;
			continue;
		}
		if (c < 0x20 || c > 0x7E || row >= D1_ROWS)
			return -1;
		if (len >= (row == 0 ? (size_t)D1_BIG_MAX : (size_t)D1_ROW_MAX))
			return -1;
		f.row[row][len++] = c;
	}
	if (row != D1_ROWS)
		return -1;
	*out = f;
	return 1;
}

void d1_rx_reset(struct d1_rx *rx)
{
	memset(rx, 0, sizeof(*rx));
}

unsigned d1_feed(struct d1_rx *rx, const char *data, size_t n)
{
	unsigned found = 0;

	for (size_t i = 0; i < n; i++) {
		char c = data[i];

		if (c == '\n') {
			if (rx->skipping) {
				rx->bad++;
			} else {
				int rc;

				rx->buf[rx->len] = '\0';
				rc = d1_parse(rx->buf, &rx->frame);
				if (rc == 1) {
					rx->good++;
					found++;
				} else if (rc < 0) {
					rx->bad++;
				}
			}
			rx->len = 0;
			rx->skipping = 0;
			continue;
		}
		if (rx->skipping)
			continue;
		if (rx->len >= sizeof(rx->buf) - 1) {  /* no room left for the NUL */
			rx->skipping = 1;
			continue;
		}
		rx->buf[rx->len++] = c;
	}
	return found;
}
