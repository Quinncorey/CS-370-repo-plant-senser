/* test_ring_prod.c: create / reuse / replace on a private shm name, and ring-full */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "check.h"
#include "ring_prod.h"

static char name[64];

static void push_n(struct pm_ring *r, uint32_t first, uint32_t n)
{
	struct plog_rec rec = { 0 };

	for (uint32_t i = 0; i < n; i++) {
		rec.agg.mono_s = first + i;
		CHECK(ring_push(r, &rec) == 0);
	}
}

int main(void)
{
	struct plog_rec out[RING_CAPACITY];
	struct plog_rec rec = { 0 };
	enum ring_open_how how;
	struct pm_ring *r;
	int fd;

	snprintf(name, sizeof(name), "/plantmon-ring-test-%ld", (long)getpid());
	shm_unlink(name);

	/* Create: fresh ring, magic and capacity set, indices zero. */
	REQUIRE((r = ring_prod_open(name, &how)) != NULL);
	CHECK(how == RING_CREATED && r->magic == RING_MAGIC && r->capacity == RING_CAPACITY);
	CHECK(atomic_load(&r->head) == 0 && atomic_load(&r->tail) == 0);
	push_n(r, 1, 3);
	CHECK(ring_prod_close(r) == 0);

	/* Reuse: a restart keeps the 3 unconsumed records, in order. */
	REQUIRE((r = ring_prod_open(name, &how)) != NULL);
	CHECK(how == RING_REUSED && atomic_load(&r->head) == 3);
	CHECK(ring_pop_batch(r, out, RING_CAPACITY) == 3);
	CHECK(out[0].agg.mono_s == 1 && out[1].agg.mono_s == 2 && out[2].agg.mono_s == 3);

	/* Full: capacity records fit, the next is dropped and counted. */
	push_n(r, 100, RING_CAPACITY);
	CHECK(ring_push(r, &rec) == -1);
	CHECK(atomic_load(&r->overruns) == 1);

	/* Replace: a bad magic (e.g. an older build) gets a fresh ring. */
	r->magic = 0;
	CHECK(ring_prod_close(r) == 0);
	REQUIRE((r = ring_prod_open(name, &how)) != NULL);
	CHECK(how == RING_REPLACED && r->magic == RING_MAGIC);
	CHECK(atomic_load(&r->head) == 0 && atomic_load(&r->overruns) == 0);
	CHECK(ring_prod_close(r) == 0);

	/* Replace: a smaller object (old 16 B-slot layout) is replaced, not read (no SIGBUS). */
	REQUIRE((fd = shm_open(name, O_RDWR, 0)) >= 0);
	CHECK(ftruncate(fd, 100) == 0);
	close(fd);
	REQUIRE((r = ring_prod_open(name, &how)) != NULL);
	CHECK(how == RING_REPLACED && r->magic == RING_MAGIC);
	CHECK(ring_prod_close(r) == 0);

	/* Bad name: the error comes back, nothing is created. */
	CHECK(ring_prod_open("bad/name", &how) == NULL && errno == EINVAL);

	CHECK(shm_unlink(name) == 0);
	CHECK_DONE("test_ring_prod");
}
