/* crashsim.c: SIGKILL a writer at random moments, then check recovery invariants (SYNTH data)
 *
 * usage: crashsim [iterations]   (default 1000)
 *
 * Each iteration forks a child that opens the log (running recovery) and
 * appends batches as fast as it can, syncing now and then. The parent kills
 * it after a random 0-3 ms, then reopens the log and checks:
 *   - recovery succeeds,
 *   - next_seq never goes backwards (SIGKILL keeps the page cache),
 *   - every record from the last verified point on is valid, consecutive,
 *     and carries value == (int32_t)seq.
 * A full plog_fsck() runs at the end. This covers process crashes only;
 * page-cache loss needs real power pulls on the Pi.
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "plog.h"

#define SEG_BYTES (64u * 1024u)  /* small, so kills also land during rolls */

static void child(const char *dir, unsigned seed)
{
	struct ps_sample s[64];
	struct plog *log;

	srand(seed);
	if (!freopen("/dev/null", "w", stderr))
		_exit(2);
	log = plog_open(dir, SEG_BYTES, NULL);
	if (!log)
		_exit(3);
	for (unsigned iter = 0;; iter++) {
		uint64_t seq = plog_next_seq(log);
		size_t n = 1 + (size_t)rand() % 64;

		for (size_t i = 0; i < n; i++)
			s[i] = (struct ps_sample){
				.ts_ns = seq + i, .channel = 1, .kind = PS_MOISTURE,
				.flags = PS_F_SYNTH, .value = (int32_t)(seq + i),
			};
		if (plog_append(log, s, n, 0) != 0)
			_exit(4);
		if (iter % 16 == 0 && plog_sync(log) != 0)
			_exit(5);
	}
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

/* Verifies records [from, end). Returns the seq after the last one, or UINT64_MAX on violation. */
static uint64_t verify_from(const char *dir, uint64_t from)
{
	struct plog_iter *it = plog_iter_open(dir, from);
	struct plog_rec r;
	uint64_t want = from;
	int rc;

	if (!it)
		return UINT64_MAX;
	while ((rc = plog_iter_next(it, &r)) == 1) {
		if (r.seq != want || r.s.value != (int32_t)r.seq || !(r.s.flags & PS_F_SYNTH)) {
			fprintf(stderr, "crashsim: bad record seq %" PRIu64 " (want %" PRIu64 ")\n", r.seq, want);
			rc = -1;
			break;
		}
		want++;
	}
	plog_iter_close(it);
	return rc < 0 ? UINT64_MAX : want;
}

int main(int argc, char **argv)
{
	unsigned iters = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 1000;
	const char *tmp = getenv("TMPDIR");
	char base[1024], dir[1100];
	uint64_t verified = 0, prev_next = 0, truncations = 0;
	unsigned violations = 0;
	struct plog_fsck fk;
	int saved_err, devnull;

	snprintf(base, sizeof(base), "%s/crashsim.XXXXXX", tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(dir, sizeof(dir), "%s/log", base);
	srand((unsigned)time(NULL));
	saved_err = dup(STDERR_FILENO);
	devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (saved_err < 0 || devnull < 0) {
		perror("dup/open /dev/null");
		return 1;
	}

	for (unsigned i = 0; i < iters; i++) {
		struct timespec ts = { 0, (long)(rand() % 3000) * 1000L };
		struct plog_recovery rep;
		struct plog *log;
		int status;
		pid_t pid = fork();

		if (pid < 0) {
			perror("fork");
			return 1;
		}
		if (pid == 0)
			child(dir, (unsigned)rand());
		nanosleep(&ts, NULL);
		if (kill(pid, SIGKILL) != 0)
			perror("kill");
		if (waitpid(pid, &status, 0) < 0) {
			perror("waitpid");
			return 1;
		}
		if (!WIFSIGNALED(status)) {
			fprintf(stderr, "crashsim: child exited on its own (status %d)\n", status);
			violations++;
		}

		/* Recovery, as plant-store would run it at startup (its per-kill log line silenced). */
		fflush(stderr);
		if (dup2(devnull, STDERR_FILENO) < 0) {
			perror("dup2");
			return 1;
		}
		log = plog_open(dir, SEG_BYTES, &rep);
		fflush(stderr);
		if (dup2(saved_err, STDERR_FILENO) < 0)
			return 1;
		if (!log) {
			fprintf(stderr, "crashsim: iteration %u: recovery failed\n", i);
			violations++;
			break;
		}
		if (rep.truncated_bytes)
			truncations++;
		if (plog_close(log) != 0)
			violations++;
		if (rep.next_seq < prev_next) {
			fprintf(stderr, "crashsim: next_seq went back %" PRIu64 " -> %" PRIu64 "\n",
				prev_next, rep.next_seq);
			violations++;
		}
		prev_next = rep.next_seq;
		verified = verify_from(dir, verified);
		if (verified == UINT64_MAX || verified != rep.next_seq) {
			fprintf(stderr, "crashsim: iteration %u: verify failed\n", i);
			violations++;
			break;
		}
	}

	if (plog_fsck(dir, &fk) != 0 || fk.corrupt_segments || fk.records != prev_next) {
		fprintf(stderr, "crashsim: fsck failed: %" PRIu64 " records, %zu corrupt segments\n",
			fk.records, fk.corrupt_segments);
		violations++;
	}
	printf("crashsim (SYNTH): %u kills, %" PRIu64 " records, %" PRIu64 " torn tails truncated, %u violations\n",
	       iters, prev_next, truncations, violations);
	close(devnull);
	close(saved_err);
	rm_dir(dir);
	rmdir(base);
	return violations ? 1 : 0;
}
