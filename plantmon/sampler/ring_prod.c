/* ring_prod.c: see ring_prod.h */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ring_prod.h"

static struct pm_ring *map_fd(int fd)
{
	void *p = mmap(NULL, sizeof(struct pm_ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

	return p == MAP_FAILED ? NULL : p;
}

/* The mapping outlives the fd (shm_open sets FD_CLOEXEC itself); a failed close of
 * it loses nothing, so it doesn't fail the open. */
static struct pm_ring *create(const char *name)
{
	struct pm_ring *r = NULL;
	int err, fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);

	if (fd < 0)
		return NULL;
	if (ftruncate(fd, sizeof(*r)) != 0 || !(r = map_fd(fd))) {
		err = errno;
		close(fd);
		shm_unlink(name);
		errno = err;
		return NULL;
	}
	close(fd);
	r->capacity = RING_CAPACITY;  /* head, tail, overruns, slots: zeroed by ftruncate */
	atomic_thread_fence(memory_order_release);
	r->magic = RING_MAGIC;        /* last: a store attaching mid-setup sees 0 */
	return r;
}

struct pm_ring *ring_prod_open(const char *name, enum ring_open_how *how)
{
	struct pm_ring *r = NULL;
	struct stat sb;
	int fd = shm_open(name, O_RDWR, 0);

	if (fd < 0) {
		if (errno != ENOENT)
			return NULL;
		*how = RING_CREATED;
		return create(name);
	}
	if (fstat(fd, &sb) == 0 && sb.st_size == (off_t)sizeof(*r))
		r = map_fd(fd);
	close(fd);
	if (r && r->magic == RING_MAGIC && r->capacity == RING_CAPACITY) {
		*how = RING_REUSED;
		return r;
	}
	if (r)
		munmap(r, sizeof(*r));
	if (shm_unlink(name) != 0 && errno != ENOENT)
		return NULL;
	*how = RING_REPLACED;
	return create(name);
}

int ring_prod_close(struct pm_ring *r)
{
	return munmap(r, sizeof(*r)) != 0 ? -errno : 0;
}
