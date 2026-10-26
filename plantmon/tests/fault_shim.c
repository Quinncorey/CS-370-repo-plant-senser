/* fault_shim.c: test-only failure injection for plant-store-fault (SYNTH tests only)
 *
 * Linked with -Wl,--wrap=pwrite,--wrap=fdatasync, so plog's calls land here.
 * Each call reads $PLOG_FAULT_FILE (unset, missing or empty = pass through):
 *   "<op> <ERR> [count]"   op: pwrite | fdatasync   ERR: EIO | ENOSPC | EROFS
 * Without count every call fails until the test empties the file. With count,
 * that many calls fail and the file is rewritten with what's left (empty at 0),
 * so the test can see the injection was used.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

ssize_t __real_pwrite(int fd, const void *buf, size_t len, off_t off);
int __real_fdatasync(int fd);
ssize_t __wrap_pwrite(int fd, const void *buf, size_t len, off_t off);
int __wrap_fdatasync(int fd);

static int err_code(const char *s)
{
	return !strcmp(s, "EIO") ? EIO : !strcmp(s, "ENOSPC") ? ENOSPC :
	       !strcmp(s, "EROFS") ? EROFS : 0;
}

/* Errno to inject for op, or 0 to pass through. Control-file mistakes are printed, not ignored. */
static int should_fail(const char *op)
{
	const char *path = getenv("PLOG_FAULT_FILE");
	char line[64], fop[16], ferr[16];
	int fd, n, cnt = -1, e;
	ssize_t r;

	if (!path)
		return 0;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (errno != ENOENT)
			fprintf(stderr, "fault_shim: open %s: %s\n", path, strerror(errno));
		return 0;
	}
	r = read(fd, line, sizeof(line) - 1);
	if (r < 0)
		fprintf(stderr, "fault_shim: read %s: %s\n", path, strerror(errno));
	close(fd);
	if (r <= 0)
		return 0;
	line[r] = '\0';
	n = sscanf(line, "%15s %15s %d", fop, ferr, &cnt);
	if (n < 2 || !(e = err_code(ferr))) {
		fprintf(stderr, "fault_shim: bad control line \"%s\"\n", line);
		return 0;
	}
	if (strcmp(fop, op) != 0 || (n == 3 && cnt <= 0))
		return 0;
	if (n == 3) {
		fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
		if (fd < 0 || (cnt > 1 && dprintf(fd, "%s %s %d\n", fop, ferr, cnt - 1) < 0))
			fprintf(stderr, "fault_shim: rewrite %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
	}
	return e;
}

ssize_t __wrap_pwrite(int fd, const void *buf, size_t len, off_t off)
{
	int e = should_fail("pwrite");

	if (e) {
		errno = e;
		return -1;
	}
	return __real_pwrite(fd, buf, len, off);
}

int __wrap_fdatasync(int fd)
{
	int e = should_fail("fdatasync");

	if (e) {
		errno = e;
		return -1;
	}
	return __real_fdatasync(fd);
}
