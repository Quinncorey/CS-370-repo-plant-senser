/* plantctl.c: one-shot status from the analyzer (proto.h push stream)
 *
 * usage: plantctl [-s <socket>]     (default PM_UDS_PATH)
 * Connects (which subscribes), reads the first push, prints one line and closes:
 *   FAKE plant (Boston fern): soil 41.0%, drying 1.2%/h, 23.5 C, 40% RH,
 *   ~30 h to threshold, WATER_SOON (too dry) [SYNTH]
 * Wording and the strict message check come from status_text.c, shared with plant-ui.
 * Waits at most PLANTCTL_WAIT_MS for the first push (analyzer accepted but silent).
 * Exit: 0 ok, 1 usage, 2 analyzer unreachable, silent, or a bad reply (why on stderr).
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "status_text.h"

#define PLANTCTL_WAIT_MS 5000

static int usage(void)
{
	fprintf(stderr, "usage: plantctl [-s socket]\n");
	return 1;
}

/* Reads the first push into *st. 0, or -1 with the reason on stderr.
 * path must fit sun_path (main checks). */
static int first_push(const char *path, struct pm_status *st)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	unsigned char buf[sizeof(*st) + 1];   /* +1: an oversized message reads as 161 B */
	struct pollfd p;
	const char *bad;
	ssize_t n;
	int fd, rc = -1;

	strcpy(addr.sun_path, path);
	fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		fprintf(stderr, "plantctl: socket: %s\n", strerror(errno));
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		fprintf(stderr, "plantctl: analyzer unreachable at %s: %s\n", path, strerror(errno));
		goto out;
	}
	p = (struct pollfd){ .fd = fd, .events = POLLIN };
	n = poll(&p, 1, PLANTCTL_WAIT_MS);
	if (n < 0) {
		fprintf(stderr, "plantctl: poll: %s\n", strerror(errno));
		goto out;
	}
	if (n == 0) {
		fprintf(stderr, "plantctl: analyzer sent nothing in %d s\n", PLANTCTL_WAIT_MS / 1000);
		goto out;
	}
	n = recv(fd, buf, sizeof(buf), 0);
	if (n < 0) {
		fprintf(stderr, "plantctl: recv: %s\n", strerror(errno));
		goto out;
	}
	if (n == 0) {
		fprintf(stderr, "plantctl: analyzer closed without sending a status\n");
		goto out;
	}
	bad = pm_status_check(buf, (size_t)n);
	if (bad) {
		fprintf(stderr, "plantctl: bad reply from analyzer: %s (%zd B)\n", bad, n);
		goto out;
	}
	memcpy(st, buf, sizeof(*st));
	rc = 0;
out:
	if (close(fd) != 0)
		fprintf(stderr, "plantctl: close: %s\n", strerror(errno));
	return rc;
}

int main(int argc, char **argv)
{
	const char *path = PM_UDS_PATH;
	struct sockaddr_un probe;
	char line[PM_LINE_MAX];
	struct pm_status st;
	int opt;

	while ((opt = getopt(argc, argv, "s:")) != -1) {
		if (opt != 's')
			return usage();
		path = optarg;
	}
	if (optind != argc)
		return usage();
	if (strlen(path) >= sizeof(probe.sun_path)) {
		fprintf(stderr, "plantctl: socket path too long (max %zu bytes)\n",
		        sizeof(probe.sun_path) - 1);
		return 1;
	}
	if (first_push(path, &st) != 0)
		return 2;
	if (pm_status_line(&st, line, sizeof(line)) < 0) {
		fprintf(stderr, "plantctl: status line too long\n");
		return 2;
	}
	if (puts(line) == EOF || fflush(stdout) == EOF) {
		fprintf(stderr, "plantctl: write: %s\n", strerror(errno));
		return 2;
	}
	return 0;
}
