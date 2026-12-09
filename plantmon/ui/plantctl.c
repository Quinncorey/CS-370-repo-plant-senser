/* plantctl.c: one-shot status from the analyzer, and which plant is on the probe
 *
 * usage: plantctl [-s socket]                          one status line
 *        plantctl [-d db] plants                       list plants and species
 *        plantctl [-d db] [-s socket] [-n] use NAME [SPECIES]
 *   -s  analyzer socket (default PM_UDS_PATH)    -d  plants.db (default DEFAULT_DB)
 *   -n  use: change plants.db only; don't signal the analyzer
 *
 * Status: connects (which subscribes), reads the first push, prints one line, closes:
 *   FAKE plant (Boston fern): soil 41.0%, drying 1.2%/h, 23.5 C, 40% RH,
 *   ~30 h to threshold, WATER_SOON (too dry) [SYNTH]
 * Wording and the strict message check come from status_text.c, shared with plant-ui.
 * Waits at most PLANTCTL_WAIT_MS for the first push (analyzer accepted but silent).
 *
 * plants: every plant ('*' = the one on the probe, which the analyzer uses) and every
 * species. use: moves the probe to NAME in one transaction (plantdb_use_plant): NAME
 * is created with SPECIES if new; SPECIES on an existing plant changes its species.
 * Then SIGHUP to every process named plant-analyzer (it reloads plants.db) and waits
 * up to PLANTCTL_WAIT_MS for a push that names NAME, and prints it. plantctl is the
 * only writer of plants.db (schema.sql). It can't restart the drying fit: after
 * moving the probe to another pot, press the button (GPIO27).
 * Exit: 0 ok, 1 usage or refused (nothing changed), 2 analyzer unreachable, silent,
 * a bad reply, a database error, or (use) the analyzer didn't take the change.
 */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "plantdb.h"
#include "status_text.h"

#define PLANTCTL_WAIT_MS 5000
#define DEFAULT_DB       "/var/lib/plantmon/plants.db"
#define ANALYZER_COMM    "plant-analyzer"   /* /proc/<pid>/comm (15 chars max) */

static int usage(void)
{
	fprintf(stderr, "usage: plantctl [-s socket]\n"
	        "       plantctl [-d db] plants\n"
	        "       plantctl [-d db] [-s socket] [-n] use NAME [SPECIES]\n");
	return 1;
}

/* Reads the first push into *st. 0, or -1 with the reason on stderr (unless quiet).
 * path must fit sun_path (main checks). */
static int first_push(const char *path, struct pm_status *st, int quiet)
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
		if (!quiet)
			fprintf(stderr, "plantctl: socket: %s\n", strerror(errno));
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		if (!quiet)
			fprintf(stderr, "plantctl: analyzer unreachable at %s: %s\n", path, strerror(errno));
		goto out;
	}
	p = (struct pollfd){ .fd = fd, .events = POLLIN };
	n = poll(&p, 1, PLANTCTL_WAIT_MS);
	if (n < 0) {
		if (!quiet)
			fprintf(stderr, "plantctl: poll: %s\n", strerror(errno));
		goto out;
	}
	if (n == 0) {
		if (!quiet)
			fprintf(stderr, "plantctl: analyzer sent nothing in %d s\n", PLANTCTL_WAIT_MS / 1000);
		goto out;
	}
	n = recv(fd, buf, sizeof(buf), 0);
	if (n < 0) {
		if (!quiet)
			fprintf(stderr, "plantctl: recv: %s\n", strerror(errno));
		goto out;
	}
	if (n == 0) {
		if (!quiet)
			fprintf(stderr, "plantctl: analyzer closed without sending a status\n");
		goto out;
	}
	bad = pm_status_check(buf, (size_t)n);
	if (bad) {
		if (!quiet)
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

/* One status line on stdout. 0, or 2. */
static int print_status(const struct pm_status *st)
{
	char line[PM_LINE_MAX];

	if (pm_status_line(st, line, sizeof(line)) < 0) {
		fprintf(stderr, "plantctl: status line too long\n");
		return 2;
	}
	if (puts(line) == EOF || fflush(stdout) == EOF) {
		fprintf(stderr, "plantctl: write: %s\n", strerror(errno));
		return 2;
	}
	return 0;
}

static const char *sudo_hint(void)
{
	return geteuid() == 0 ? "" : " (run it with sudo?)";
}

/* plantctl plants. 0, or 2. */
static int cmd_plants(const char *db_path)
{
	struct plant_row *p = NULL;
	char (*sp)[64] = NULL;
	size_t np = 0, ns = 0;
	sqlite3 *db = plantdb_open(db_path, 1);
	int ret = 2, on = -1;

	if (!db) {
		fprintf(stderr, "plantctl: cannot open %s%s\n", db_path, sudo_hint());
		return 2;
	}
	if (plantdb_list_plants(db, &p, &np) != 0 || plantdb_list_species(db, &sp, &ns) != 0)
		goto out;
	/* The analyzer's pick: the first active plant (by id) with a channel. */
	for (size_t i = 0; i < np && on < 0; i++)
		if (p[i].active && p[i].channel >= 0)
			on = (int)i;
	if (np == 0)
		printf("no plants yet: plantctl use NAME SPECIES\n");
	for (size_t i = 0; i < np; i++)
		printf("%c %-24s %-16s%s%s\n", (int)i == on ? '*' : ' ', p[i].name, p[i].species,
		       (int)i == on ? " (on the probe)" : "", p[i].active ? "" : " (inactive)");
	printf("species:");
	for (size_t i = 0; i < ns; i++)
		printf("%s %s", i ? "," : "", sp[i]);
	printf("\n");
	ret = fflush(stdout) == EOF ? 2 : 0;
out:
	free(p);
	free(sp);
	plantdb_close(db);
	return ret;
}

/* SIGHUP to every process named plant-analyzer. How many got it, or -errno. */
static int hup_analyzers(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int sent = 0, err = 0;

	if (!d)
		return -errno;
	while ((e = readdir(d)) != NULL) {
		char path[300], comm[32];
		FILE *f;
		long pid;
		char *end;

		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		pid = strtol(e->d_name, &end, 10);
		if (*end || pid <= 0 || pid == (long)getpid())
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		f = fopen(path, "re");
		if (!f)
			continue;   /* gone already, or not ours to read */
		if (fgets(comm, sizeof(comm), f) && strcmp(comm, ANALYZER_COMM "\n") == 0) {
			if (kill((pid_t)pid, SIGHUP) == 0)
				sent++;
			else
				err = errno;
		}
		fclose(f);
	}
	closedir(d);
	return sent ? sent : err ? -err : 0;
}

static int names(const struct pm_status *st, const char *name)
{
	size_t n = strlen(name);

	return strnlen(st->plant_name, PM_NAME_LEN) == n && memcmp(st->plant_name, name, n) == 0;
}

/* plantctl use NAME [SPECIES]. 0, 1, or 2 (see the exit codes above). */
static int cmd_use(const char *db_path, const char *sock_path, int no_reload,
		   const char *name, const char *species)
{
	struct timespec nap = { 0, 200 * 1000000L };
	struct pm_status st;
	sqlite3 *db = plantdb_open(db_path, 0);
	int created = 0, channel = 0, rc, hup;

	if (!db) {
		fprintf(stderr, "plantctl: cannot open %s for writing%s\n", db_path, sudo_hint());
		return 2;
	}
	rc = plantdb_use_plant(db, name, species, &created, &channel);
	plantdb_close(db);
	switch (rc) {
	case 0:
		break;
	case PLANTDB_USE_BAD_NAME:
		fprintf(stderr, "plantctl: a plant name is 1 to 63 bytes\n");
		return 1;
	case PLANTDB_USE_UNKNOWN_SPECIES:
		fprintf(stderr, "plantctl: no species '%s' (plantctl plants lists them)\n", species);
		return 1;
	case PLANTDB_USE_NEED_SPECIES:
		fprintf(stderr, "plantctl: no plant '%s' yet: give its species too "
		        "(plantctl use '%s' SPECIES)\n", name, name);
		return 1;
	case PLANTDB_USE_AMBIGUOUS:
		fprintf(stderr, "plantctl: more than one plant is called '%s'; rename one first\n", name);
		return 1;
	default:
		fprintf(stderr, "plantctl: %s not changed (database error above)%s\n", db_path,
		        sudo_hint());
		return 2;
	}
	printf("%s%s is on the probe now (channel %d)\n", created ? "added: " : "", name, channel);
	if (fflush(stdout) == EOF)
		return 2;
	if (no_reload) {
		printf("not reloading the analyzer (-n): it uses the change on its next start\n");
		return fflush(stdout) == EOF ? 2 : 0;
	}
	hup = hup_analyzers();
	if (hup <= 0) {
		fprintf(stderr, "plantctl: plants.db changed, but no %s was signalled: %s; it "
		        "uses the change on its next start\n", ANALYZER_COMM,
		        hup == 0 ? "none running" : strerror(-hup));
		return 2;
	}
	/* The reload is asynchronous: ask until a status names the new plant. */
	for (int i = 0; i < PLANTCTL_WAIT_MS / 200; i++) {
		if (first_push(sock_path, &st, 1) == 0 && names(&st, name)) {
			rc = print_status(&st);
			if (rc == 0) {
				printf("moved the probe to another pot? press the button (it starts a new "
				       "drying fit; a forecast needs ~3 h)\n");
				rc = fflush(stdout) == EOF ? 2 : 0;
			}
			return rc;
		}
		nanosleep(&nap, NULL);
	}
	fprintf(stderr, "plantctl: the analyzer was signalled but still doesn't name '%s' after "
	        "%d s (journalctl -u plantmon | grep PROFILE)\n", name, PLANTCTL_WAIT_MS / 1000);
	return 2;
}

int main(int argc, char **argv)
{
	const char *path = PM_UDS_PATH, *db_path = DEFAULT_DB;
	struct sockaddr_un probe;
	struct pm_status st;
	int opt, no_reload = 0, rc;

	while ((opt = getopt(argc, argv, "s:d:n")) != -1) {
		switch (opt) {
		case 's':
			path = optarg;
			break;
		case 'd':
			db_path = optarg;
			break;
		case 'n':
			no_reload = 1;
			break;
		default:
			return usage();
		}
	}
	if (strlen(path) >= sizeof(probe.sun_path)) {
		fprintf(stderr, "plantctl: socket path too long (max %zu bytes)\n",
		        sizeof(probe.sun_path) - 1);
		return 1;
	}
	if (optind < argc && strcmp(argv[optind], "plants") == 0) {
		if (argc - optind != 1)
			return usage();
		return cmd_plants(db_path);
	}
	if (optind < argc && strcmp(argv[optind], "use") == 0) {
		if (argc - optind != 2 && argc - optind != 3)
			return usage();
		return cmd_use(db_path, path, no_reload, argv[optind + 1],
		               argc - optind == 3 ? argv[optind + 2] : NULL);
	}
	if (optind != argc)
		return usage();
	if (first_push(path, &st, 0) != 0)
		return 2;
	rc = print_status(&st);
	return rc;
}
