/* ring_prod.h: the sampler's side of the shm ring lifecycle (see ring.h)
 *
 * ring_prod_open(name) follows ring.h exactly:
 *   create   O_CREAT|O_EXCL, ftruncate (zero-fills), capacity set, release fence,
 *            magic written LAST so a store attaching mid-setup sees 0 and retries
 *   reuse    right size, magic and capacity: mapped as is, so records the store
 *            hasn't consumed survive a sampler restart (eval #4)
 *   replace  anything else (an older build's ring): unlinked and created again.
 *            Size is checked before magic: touching past the end of a smaller
 *            shm object would be SIGBUS.
 * Pushing is ring_push() from ring.h, from T2 only (single producer). The
 * supervisor unlinks the ring after a clean full shutdown; tests unlink their own.
 */
#ifndef PLANTMON_RING_PROD_H
#define PLANTMON_RING_PROD_H

#include "ring.h"

enum ring_open_how { RING_CREATED, RING_REUSED, RING_REPLACED };

/* Maps the ring called name (e.g. RING_SHM_NAME); *how says which path ran.
 * NULL with errno set on failure. */
struct pm_ring *ring_prod_open(const char *name, enum ring_open_how *how);

/* munmap; 0 or -errno. */
int ring_prod_close(struct pm_ring *r);

#endif /* PLANTMON_RING_PROD_H */
