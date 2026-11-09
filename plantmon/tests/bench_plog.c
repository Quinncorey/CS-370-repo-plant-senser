/* bench_plog.c: fsync-interval sweep for the mechanism D write-up (SYNTH data)
 *
 * usage: bench_plog [-t secs_per_policy] [-r records_per_s] [-d dir] [-D blockdev] [-K]
 *   defaults: -t 60 -r 24 (8 plants x 3 readings/s) -d $TMPDIR/benchplog
 *   -D mmcblk0  also report device sectors written (device-wide, so keep the Pi idle)
 *   -K          instead of the sweep: bytes on disk for one day at 0.1 Hz (KB/day)
 *
 * Appends one batch per second (as plant-store does) and syncs per policy:
 * every record, every batch, every 10 s, every 60 s. For each it reports
 * fsync latency (p50/p99/max), the most records ever appended but unsynced
 * (= worst-case loss on power cut), and sectors written per hour.
 * Run it on the Pi's SD card for real numbers; anything else is a dry run.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "plog.h"

struct policy {
	const char *name;
	unsigned sync_every_s;  /* 0 = after every record */
};

static uint64_t mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/* Sectors written for /sys/block/<dev>/stat (7th field), or -1. */
static int64_t sectors_written(const char *dev)
{
	char path[PATH_MAX];
	unsigned long long f[7];
	FILE *fp;
	int n;

	if (!dev)
		return -1;
	snprintf(path, sizeof(path), "/sys/block/%.200s/stat", dev);
	fp = fopen(path, "r");
	if (!fp) {
		perror(path);
		return -1;
	}
	n = fscanf(fp, "%llu %llu %llu %llu %llu %llu %llu", &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6]);
	fclose(fp);
	return n == 7 ? (int64_t)f[6] : -1;
}

static void rm_dir(const char *dir)
{
	char p[PATH_MAX];
	DIR *d = opendir(dir);
	struct dirent *de;

	if (!d)
		return;
	while ((de = readdir(d)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
			snprintf(p, sizeof(p), "%.2000s/%.255s", dir, de->d_name);
			unlink(p);
		}
	closedir(d);
	rmdir(dir);
}

static int run(const struct policy *pol, const char *dir, unsigned secs, unsigned rate, const char *dev)
{
	struct plog_rec *batch = calloc(rate, sizeof(*batch));
	uint64_t *lat = calloc((size_t)secs * rate + 1, sizeof(*lat));
	size_t nlat = 0;
	uint64_t at_risk = 0, max_risk = 0, written = 0, t0;
	int64_t s0, s1;
	struct timespec next;
	struct plog *log;
	int ret = -1;

	if (!batch || !lat) {
		perror("calloc");
		goto out;
	}
	rm_dir(dir);
	log = plog_open(dir, 0, NULL);
	if (!log)
		goto out;
	s0 = sectors_written(dev);
	t0 = mono_us();
	clock_gettime(CLOCK_MONOTONIC, &next);

	for (unsigned sec = 1; sec <= secs; sec++) {
		for (unsigned i = 0; i < rate; i++)
			batch[i] = (struct plog_rec){ .agg = {
				.mono_s = (uint32_t)(written + i), .soil = 5000, .n = 10,
				.flags = PS_F_SYNTH,
			} };
		if (pol->sync_every_s == 0) {
			for (unsigned i = 0; i < rate; i++) {
				uint64_t a;

				if (plog_append(log, &batch[i], 1) != 0)
					goto close;
				a = mono_us();
				if (plog_sync(log) != 0)
					goto close;
				lat[nlat++] = mono_us() - a;
			}
			max_risk = max_risk > 1 ? max_risk : 1;
		} else {
			if (plog_append(log, batch, rate) != 0)
				goto close;
			at_risk += rate;
			if (at_risk > max_risk)
				max_risk = at_risk;
			if (sec % pol->sync_every_s == 0) {
				uint64_t a = mono_us();

				if (plog_sync(log) != 0)
					goto close;
				lat[nlat++] = mono_us() - a;
				at_risk = 0;
			}
		}
		written += rate;
		next.tv_sec += 1;
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
	}
	ret = 0;
close:
	if (plog_close(log) != 0)
		ret = -1;
	s1 = sectors_written(dev);
	if (ret == 0) {
		double el = (double)(mono_us() - t0) / 1e6;

		qsort(lat, nlat, sizeof(*lat), cmp_u64);
		printf("%-12s %8" PRIu64 " %7zu %9" PRIu64 " %9" PRIu64 " %9" PRIu64 " %8" PRIu64 " (%5.1f s)",
		       pol->name, written, nlat,
		       nlat ? lat[nlat / 2] : 0, nlat ? lat[nlat * 99 / 100] : 0, nlat ? lat[nlat - 1] : 0,
		       max_risk, (double)max_risk / rate);
		if (s0 >= 0 && s1 >= 0)
			printf(" %12.0f", (double)(s1 - s0) * 3600.0 / el);
		putchar('\n');
	}
	rm_dir(dir);
out:
	free(batch);
	free(lat);
	return ret;
}

/* -K: one synthetic day at the real rate (one 32 B aggregate per 10 s), written
 * without sleeping, synced once per 60 s of data like plant-store, then the
 * bytes on disk compared with the 276 KB/day estimate (8640 x 32 B). */
static int size_day(const char *dir)
{
	enum { PER_DAY = 86400 / 10, PER_SYNC = 6 };
	char p[PATH_MAX];
	uint64_t bytes = 0;
	size_t files = 0;
	struct plog *log;
	struct dirent *de;
	struct stat st;
	DIR *d;
	int ret = -1;

	rm_dir(dir);
	log = plog_open(dir, 0, NULL);
	if (!log)
		return -1;
	for (uint32_t i = 0; i < PER_DAY; i++) {
		struct plog_rec r = { .agg = { .mono_s = i * 10, .soil = 5000, .n = 10,
					       .flags = PS_F_SYNTH } };

		if (plog_append(log, &r, 1) != 0 ||
		    ((i + 1) % PER_SYNC == 0 && plog_sync(log) != 0)) {
			fprintf(stderr, "bench_plog: write failed at record %" PRIu32 "\n", i);
			goto close;
		}
	}
	ret = 0;
close:
	if (plog_close(log) != 0)
		ret = -1;
	if (ret != 0)
		goto out;
	d = opendir(dir);
	if (!d) {
		perror(dir);
		ret = -1;
		goto out;
	}
	while ((de = readdir(d))) {
		snprintf(p, sizeof(p), "%.2000s/%.255s", dir, de->d_name);
		if (stat(p, &st) != 0) {
			perror(p);
			ret = -1;
			break;
		}
		if (S_ISREG(st.st_mode)) {
			bytes += (uint64_t)st.st_size;
			files++;
		}
	}
	closedir(d);
	if (ret == 0)
		printf("bench_plog -K (SYNTH data): %d records = one day at 0.1 Hz\n"
		       "on disk: %" PRIu64 " B in %zu file(s) = %.1f KB/day; estimate 276480 B"
		       " (276.5 KB/day), %+.2f%%\n",
		       PER_DAY, bytes, files, bytes / 1000.0, (bytes - 276480.0) / 2764.80);
out:
	rm_dir(dir);
	return ret;
}

int main(int argc, char **argv)
{
	static const struct policy pols[] = {
		{ "per-record", 0 }, { "per-batch", 1 }, { "10 s", 10 }, { "60 s", 60 },
	};
	const char *tmp = getenv("TMPDIR"), *dev = NULL;
	char dir[PATH_MAX];
	unsigned secs = 60, rate = 24;
	int opt, kday = 0;

	snprintf(dir, sizeof(dir), "%.2000s/benchplog", tmp ? tmp : "/tmp");
	while ((opt = getopt(argc, argv, "t:r:d:D:K")) != -1) {
		switch (opt) {
		case 't': secs = (unsigned)strtoul(optarg, NULL, 10); break;
		case 'r': rate = (unsigned)strtoul(optarg, NULL, 10); break;
		case 'd': snprintf(dir, sizeof(dir), "%.2000s", optarg); break;
		case 'D': dev = optarg; break;
		case 'K': kday = 1; break;
		default:
			fprintf(stderr, "usage: %s [-t secs] [-r records_per_s] [-d dir] [-D blockdev] [-K]\n", argv[0]);
			return 1;
		}
	}
	if (kday)
		return size_day(dir) ? 1 : 0;
	if (secs == 0 || rate == 0 || secs > 86400 || rate > 100000) {
		fprintf(stderr, "bench_plog: need 1 <= secs <= 86400 and 1 <= rate <= 100000\n");
		return 1;
	}

	printf("bench_plog (SYNTH data): %u s per policy, %u records/s, dir %s\n", secs, rate, dir);
	printf("%-12s %8s %7s %9s %9s %9s %8s %9s%s\n", "policy", "records", "fsyncs",
	       "p50_us", "p99_us", "max_us", "at_risk", "", dev ? " sectors/hour" : "");
	for (size_t i = 0; i < sizeof(pols) / sizeof(pols[0]); i++)
		if (run(&pols[i], dir, secs, rate, dev) != 0) {
			fprintf(stderr, "bench_plog: policy %s failed\n", pols[i].name);
			return 1;
		}
	return 0;
}
