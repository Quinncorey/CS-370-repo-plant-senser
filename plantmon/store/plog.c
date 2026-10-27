/* plog.c: append-only, CRC-checked, segmented sensor log (mechanism D) */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "crc32.h"
#include "plog.h"

#define BATCH_MAX     256u  /* records per write() */
#define READ_RECS     128u  /* records per pread() when scanning */
#define SEG_NAME_LEN  25u   /* "seg-" + 16 hex + ".plog" */

struct plog {
	pthread_mutex_t mu;
	int dirfd;
	int fd;              /* active segment */
	uint64_t seg_first;  /* first seq of active segment */
	uint64_t seg_off;    /* bytes of valid records in active segment */
	uint64_t next_seq;
	size_t seg_bytes;
	struct plog_rec buf[BATCH_MAX];
};

struct plog_iter {
	int dirfd;
	uint64_t *firsts;
	size_t nseg;
	size_t idx;          /* current segment index */
	int fd;              /* -1: not opened yet */
	uint64_t pos;        /* record index within current segment */
	struct plog_rec buf[READ_RECS];
	size_t bn, bi;       /* buffered records, next to return */
};

static void warn_errno(const char *what, const char *name)
{
	int e = errno;

	fprintf(stderr, "plog: %s %s: %s\n", what, name ? name : "", strerror(e));
	errno = e;
}

static void seg_name(char out[SEG_NAME_LEN + 1], uint64_t first)
{
	snprintf(out, SEG_NAME_LEN + 1, "seg-%016" PRIx64 ".plog", first);
}

static int parse_seg_name(const char *name, uint64_t *first)
{
	if (strlen(name) != SEG_NAME_LEN || strncmp(name, "seg-", 4) != 0 ||
	    strcmp(name + 20, ".plog") != 0)
		return -1;
	for (int i = 4; i < 20; i++)
		if (!isxdigit((unsigned char)name[i]))
			return -1;
	*first = strtoull(name + 4, NULL, 16);
	return 0;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/* Sorted list of segment first-seqs in dirfd. Caller frees *out. */
static int list_segments(int dirfd, uint64_t **out, size_t *n)
{
	DIR *d = NULL;
	struct dirent *de;
	uint64_t *v = NULL, first;
	size_t cap = 0, cnt = 0;
	int dfd, ret = -1;

	dfd = dup(dirfd);
	if (dfd < 0) {
		warn_errno("dup", NULL);
		return -1;
	}
	d = fdopendir(dfd);
	if (!d) {
		warn_errno("fdopendir", NULL);
		close(dfd);
		return -1;
	}
	rewinddir(d);
	for (;;) {
		errno = 0;
		de = readdir(d);
		if (!de) {
			if (errno) {
				warn_errno("readdir", NULL);
				goto out;
			}
			break;
		}
		if (parse_seg_name(de->d_name, &first) != 0)
			continue;
		if (cnt == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			uint64_t *nv = realloc(v, ncap * sizeof(*v));

			if (!nv) {
				warn_errno("realloc", NULL);
				goto out;
			}
			v = nv;
			cap = ncap;
		}
		v[cnt++] = first;
	}
	if (cnt)
		qsort(v, cnt, sizeof(*v), cmp_u64);
	*out = v;
	*n = cnt;
	v = NULL;
	ret = 0;
out:
	free(v);
	closedir(d);
	return ret;
}

static void rec_seal(struct plog_rec *r)
{
	r->crc = crc32_ieee((const uint8_t *)r + 4, PLOG_REC_SIZE - 4);
}

static int rec_valid(const struct plog_rec *r, uint64_t want_seq)
{
	return r->magic == PLOG_MAGIC && r->seq == want_seq &&
	       r->crc == crc32_ieee((const uint8_t *)r + 4, PLOG_REC_SIZE - 4);
}

static int pwrite_all(int fd, const void *buf, size_t len, off_t off)
{
	const uint8_t *p = buf;

	while (len) {
		ssize_t w = pwrite(fd, p, len, off);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += w;
		len -= (size_t)w;
		off += w;
	}
	return 0;
}

/* Reads up to max records at record index pos. Returns bytes read (may end in a partial record), or -1. */
static ssize_t pread_recs(int fd, struct plog_rec *buf, size_t max, uint64_t pos)
{
	uint8_t *p = (uint8_t *)buf;
	size_t want = max * PLOG_REC_SIZE, got = 0;
	off_t off = (off_t)(pos * PLOG_REC_SIZE);

	while (got < want) {
		ssize_t r = pread(fd, p + got, want - got, off + (off_t)got);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			break;
		got += (size_t)r;
	}
	return (ssize_t)got;
}

/* Counts the leading valid records of a segment. Returns bytes of valid prefix, or -1. */
static int64_t scan_valid(int fd, uint64_t first)
{
	struct plog_rec buf[READ_RECS];
	uint64_t pos = 0;

	for (;;) {
		ssize_t got = pread_recs(fd, buf, READ_RECS, pos);
		size_t full;

		if (got < 0)
			return -1;
		full = (size_t)got / PLOG_REC_SIZE;
		for (size_t i = 0; i < full; i++, pos++)
			if (!rec_valid(&buf[i], first + pos))
				return (int64_t)(pos * PLOG_REC_SIZE);
		if (full < READ_RECS)
			return (int64_t)(pos * PLOG_REC_SIZE);
	}
}

/* Creates and durably links a new empty segment. Returns fd or -1. */
static int seg_create(int dirfd, uint64_t first)
{
	char name[SEG_NAME_LEN + 1];
	int fd;

	seg_name(name, first);
	fd = openat(dirfd, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0) {
		warn_errno("create", name);
		return -1;
	}
	if (fsync(dirfd) != 0) {
		warn_errno("fsync dir after create", name);
		close(fd);
		if (unlinkat(dirfd, name, 0) != 0)
			warn_errno("unlink", name);
		return -1;
	}
	return fd;
}

struct plog *plog_open(const char *dir, size_t seg_bytes, struct plog_recovery *rep)
{
	struct plog *log;
	uint64_t *firsts = NULL;
	size_t nseg = 0;
	char name[SEG_NAME_LEN + 1];
	struct stat st;
	int64_t valid;

	log = calloc(1, sizeof(*log));
	if (!log) {
		warn_errno("calloc", NULL);
		return NULL;
	}
	log->dirfd = -1;
	log->fd = -1;
	log->seg_bytes = seg_bytes ? seg_bytes : PLOG_SEG_BYTES;
	if (pthread_mutex_init(&log->mu, NULL) != 0) {
		fprintf(stderr, "plog: pthread_mutex_init failed\n");
		free(log);
		return NULL;
	}
	if (rep)
		memset(rep, 0, sizeof(*rep));

	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		warn_errno("mkdir", dir);
		goto fail;
	}
	log->dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (log->dirfd < 0) {
		warn_errno("open dir", dir);
		goto fail;
	}
	if (list_segments(log->dirfd, &firsts, &nseg) != 0)
		goto fail;

	if (nseg == 0) {
		log->fd = seg_create(log->dirfd, 0);
		if (log->fd < 0)
			goto fail;
		log->seg_first = 0;
		log->seg_off = 0;
	} else {
		log->seg_first = firsts[nseg - 1];
		seg_name(name, log->seg_first);
		log->fd = openat(log->dirfd, name, O_RDWR | O_CLOEXEC);
		if (log->fd < 0) {
			warn_errno("open", name);
			goto fail;
		}
		if (fstat(log->fd, &st) != 0) {
			warn_errno("fstat", name);
			goto fail;
		}
		valid = scan_valid(log->fd, log->seg_first);
		if (valid < 0) {
			warn_errno("read", name);
			goto fail;
		}
		if ((uint64_t)valid < (uint64_t)st.st_size) {
			if (ftruncate(log->fd, (off_t)valid) != 0) {
				warn_errno("ftruncate", name);
				goto fail;
			}
			if (fdatasync(log->fd) != 0) {
				warn_errno("fdatasync", name);
				goto fail;
			}
			fprintf(stderr, "plog: recovery: %s truncated %" PRIu64 " -> %" PRId64 " bytes\n",
				name, (uint64_t)st.st_size, valid);
			if (rep)
				rep->truncated_bytes = (uint64_t)st.st_size - (uint64_t)valid;
		}
		log->seg_off = (uint64_t)valid;
	}
	log->next_seq = log->seg_first + log->seg_off / PLOG_REC_SIZE;
	if (rep) {
		rep->next_seq = log->next_seq;
		rep->segments = nseg ? nseg : 1;
	}
	free(firsts);
	return log;

fail:
	free(firsts);
	if (log->fd >= 0)
		close(log->fd);
	if (log->dirfd >= 0)
		close(log->dirfd);
	pthread_mutex_destroy(&log->mu);
	free(log);
	return NULL;
}

/* Seals the active segment and starts a new one at next_seq. Called with mu held. */
static int roll(struct plog *log)
{
	int nfd;

	if (fdatasync(log->fd) != 0) {
		warn_errno("fdatasync before roll", NULL);
		return -1;
	}
	nfd = seg_create(log->dirfd, log->next_seq);
	if (nfd < 0)
		return -1;  /* keep appending to the old segment; retry next time */
	if (close(log->fd) != 0)
		warn_errno("close sealed segment", NULL);
	log->fd = nfd;
	log->seg_first = log->next_seq;
	log->seg_off = 0;
	return 0;
}

int plog_append(struct plog *log, const struct plog_rec *recs, size_t n)
{
	int ret = 0, err = 0;

	pthread_mutex_lock(&log->mu);
	while (n) {
		size_t k = n < BATCH_MAX ? n : BATCH_MAX;
		size_t len = k * PLOG_REC_SIZE;

		if (log->seg_off >= log->seg_bytes && roll(log) != 0 &&
		    log->seg_off >= 2 * (uint64_t)log->seg_bytes) {
			err = errno;
			ret = -1;  /* roll keeps failing; refuse to grow without bound */
			break;
		}
		for (size_t i = 0; i < k; i++) {
			struct plog_rec *r = &log->buf[i];

			*r = recs[i];
			r->magic = PLOG_MAGIC;
			r->seq = log->next_seq + i;
			rec_seal(r);
		}
		if (pwrite_all(log->fd, log->buf, len, (off_t)log->seg_off) != 0) {
			err = errno;
			warn_errno("pwrite", NULL);
			/* Drop any partial record so the next append stays aligned. */
			if (ftruncate(log->fd, (off_t)log->seg_off) != 0)
				warn_errno("ftruncate after failed write", NULL);
			ret = -1;
			break;
		}
		log->seg_off += len;
		log->next_seq += k;
		recs += k;
		n -= k;
	}
	pthread_mutex_unlock(&log->mu);
	if (ret)
		errno = err;  /* the caller tells ENOSPC from EIO */
	return ret;
}

int plog_sync(struct plog *log)
{
	int ret = 0;

	pthread_mutex_lock(&log->mu);
	if (fdatasync(log->fd) != 0) {
		warn_errno("fdatasync", NULL);
		ret = -1;
	}
	pthread_mutex_unlock(&log->mu);
	return ret;
}

int plog_retain(struct plog *log, uint64_t max_bytes, uint64_t max_age_s)
{
	uint64_t *firsts = NULL, *sizes = NULL, total = 0;
	time_t *mtimes = NULL;
	size_t nseg = 0, deleted = 0;
	char name[SEG_NAME_LEN + 1];
	struct stat st;
	time_t now = time(NULL);
	int ret = -1;

	pthread_mutex_lock(&log->mu);
	if (list_segments(log->dirfd, &firsts, &nseg) != 0)
		goto out;
	if (nseg == 0) {
		ret = 0;
		goto out;
	}
	sizes = calloc(nseg, sizeof(*sizes));
	mtimes = calloc(nseg, sizeof(*mtimes));
	if (!sizes || !mtimes) {
		warn_errno("calloc", NULL);
		goto out;
	}
	for (size_t i = 0; i < nseg; i++) {
		seg_name(name, firsts[i]);
		if (fstatat(log->dirfd, name, &st, 0) != 0) {
			warn_errno("fstatat", name);
			goto out;
		}
		sizes[i] = (uint64_t)st.st_size;
		mtimes[i] = st.st_mtime;
		total += sizes[i];
	}
	/* Oldest first; never the active segment; stop at the first keeper. */
	for (size_t i = 0; i < nseg && firsts[i] != log->seg_first; i++) {
		int over = max_bytes && total > max_bytes;
		int old = max_age_s && now - mtimes[i] > (time_t)max_age_s;

		if (!over && !old)
			break;
		seg_name(name, firsts[i]);
		if (unlinkat(log->dirfd, name, 0) != 0) {
			warn_errno("unlink", name);
			goto out;
		}
		total -= sizes[i];
		deleted++;
	}
	if (deleted && fsync(log->dirfd) != 0) {
		warn_errno("fsync dir after retain", NULL);
		goto out;
	}
	ret = 0;
out:
	pthread_mutex_unlock(&log->mu);
	free(firsts);
	free(sizes);
	free(mtimes);
	return ret;
}

int plog_drop_oldest(struct plog *log, uint64_t *first)
{
	uint64_t *firsts = NULL;
	size_t nseg = 0;
	char name[SEG_NAME_LEN + 1];
	int ret = -1;

	pthread_mutex_lock(&log->mu);
	if (list_segments(log->dirfd, &firsts, &nseg) != 0)
		goto out;
	if (nseg == 0 || firsts[0] == log->seg_first) {
		ret = 1;  /* only the active segment is left */
		goto out;
	}
	seg_name(name, firsts[0]);
	if (unlinkat(log->dirfd, name, 0) != 0) {
		warn_errno("unlink", name);
		goto out;
	}
	*first = firsts[0];
	/* Not durable until the dir is synced; treat that as a fault, not a rotation. */
	if (fsync(log->dirfd) != 0) {
		warn_errno("fsync dir after drop", name);
		goto out;
	}
	ret = 0;
out:
	pthread_mutex_unlock(&log->mu);
	free(firsts);
	return ret;
}

int plog_skip_to(struct plog *log, uint64_t seq)
{
	char name[SEG_NAME_LEN + 1];
	uint64_t old_next, old_first;
	int empty, ret = -1, err = 0;

	pthread_mutex_lock(&log->mu);
	if (seq < log->next_seq) {
		err = EINVAL;
		goto out;
	}
	ret = 0;
	if (seq == log->next_seq)
		goto out;
	old_next = log->next_seq;
	old_first = log->seg_first;
	empty = log->seg_off == 0;
	log->next_seq = seq;
	if (roll(log) != 0) {
		err = errno;
		log->next_seq = old_next;  /* still appending to the old segment */
		ret = -1;
		goto out;
	}
	/* Readers step over an empty sealed segment, so failing here is only untidy. */
	if (empty) {
		seg_name(name, old_first);
		if (unlinkat(log->dirfd, name, 0) != 0)
			warn_errno("unlink empty segment", name);
		else if (fsync(log->dirfd) != 0)
			warn_errno("fsync dir after unlink", name);
	}
out:
	pthread_mutex_unlock(&log->mu);
	if (ret)
		errno = err;
	return ret;
}

uint64_t plog_next_seq(struct plog *log)
{
	uint64_t v;

	pthread_mutex_lock(&log->mu);
	v = log->next_seq;
	pthread_mutex_unlock(&log->mu);
	return v;
}

int plog_close(struct plog *log)
{
	int ret = 0;

	if (!log)
		return 0;
	if (fdatasync(log->fd) != 0) {
		warn_errno("fdatasync on close", NULL);
		ret = -1;
	}
	if (close(log->fd) != 0) {
		warn_errno("close segment", NULL);
		ret = -1;
	}
	if (close(log->dirfd) != 0) {
		warn_errno("close dir", NULL);
		ret = -1;
	}
	pthread_mutex_destroy(&log->mu);
	free(log);
	return ret;
}

/* ---- read side ---- */

static int iter_open_seg(struct plog_iter *it)
{
	char name[SEG_NAME_LEN + 1];

	while (it->idx < it->nseg) {
		seg_name(name, it->firsts[it->idx]);
		it->fd = openat(it->dirfd, name, O_RDONLY | O_CLOEXEC);
		if (it->fd >= 0)
			return 0;
		if (errno != ENOENT) {
			warn_errno("open", name);
			it->idx++;  /* skip it so callers that keep going make progress */
			it->pos = 0;
			return -1;
		}
		/* Deleted by retention since we listed it; move on. */
		it->idx++;
		it->pos = 0;
	}
	return 0;
}

static void iter_next_seg(struct plog_iter *it)
{
	if (it->fd >= 0 && close(it->fd) != 0)
		warn_errno("close", NULL);
	it->fd = -1;
	it->idx++;
	it->pos = 0;
	it->bn = it->bi = 0;
}

struct plog_iter *plog_iter_open(const char *dir, uint64_t from_seq)
{
	struct plog_iter *it = calloc(1, sizeof(*it));

	if (!it) {
		warn_errno("calloc", NULL);
		return NULL;
	}
	it->fd = -1;
	it->dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (it->dirfd < 0) {
		warn_errno("open dir", dir);
		goto fail;
	}
	if (list_segments(it->dirfd, &it->firsts, &it->nseg) != 0)
		goto fail;
	/* Last segment whose first seq <= from_seq. */
	for (size_t i = 0; i < it->nseg && it->firsts[i] <= from_seq; i++)
		it->idx = i;
	if (it->nseg && from_seq > it->firsts[it->idx])
		it->pos = from_seq - it->firsts[it->idx];
	return it;
fail:
	if (it->dirfd >= 0)
		close(it->dirfd);
	free(it);
	return NULL;
}

int plog_iter_next(struct plog_iter *it, struct plog_rec *out)
{
	for (;;) {
		int last;

		if (it->fd < 0) {
			if (iter_open_seg(it) != 0)
				return -1;
			if (it->idx >= it->nseg)
				return 0;
		}
		last = it->idx == it->nseg - 1;
		if (it->bi == it->bn) {
			ssize_t got = pread_recs(it->fd, it->buf, READ_RECS, it->pos);

			if (got < 0) {
				warn_errno("pread", NULL);
				iter_next_seg(it);
				return -1;
			}
			it->bn = (size_t)got / PLOG_REC_SIZE;
			it->bi = 0;
			if (it->bn == 0) {
				if (last)
					return 0;  /* live tail: caller may poll again later */
				if (got % PLOG_REC_SIZE) {
					iter_next_seg(it);
					return -1;  /* partial record in a sealed segment */
				}
				iter_next_seg(it);
				continue;
			}
		}
		if (!rec_valid(&it->buf[it->bi], it->firsts[it->idx] + it->pos)) {
			if (last) {
				it->bn = it->bi = 0;  /* re-read later; writer may be mid-write */
				return 0;
			}
			iter_next_seg(it);
			return -1;
		}
		*out = it->buf[it->bi++];
		it->pos++;
		return 1;
	}
}

void plog_iter_close(struct plog_iter *it)
{
	if (!it)
		return;
	if (it->fd >= 0 && close(it->fd) != 0)
		warn_errno("close", NULL);
	if (close(it->dirfd) != 0)
		warn_errno("close dir", NULL);
	free(it->firsts);
	free(it);
}

int plog_fsck(const char *dir, struct plog_fsck *rep)
{
	struct plog_iter *it = plog_iter_open(dir, 0);
	struct plog_rec r;
	int rc;

	memset(rep, 0, sizeof(*rep));
	if (!it)
		return -1;
	while ((rc = plog_iter_next(it, &r)) != 0) {
		if (rc > 0)
			rep->records++;
		else
			rep->corrupt_segments++;
	}
	plog_iter_close(it);
	return 0;
}
