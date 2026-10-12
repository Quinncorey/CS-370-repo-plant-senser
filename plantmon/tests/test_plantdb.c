/* test_plantdb.c: schema, seed, constraints, and the plantdb wrapper
 *
 * usage: test_plantdb [data_dir]   (default "data", i.e. run from plantmon/)
 */
#define _POSIX_C_SOURCE 200809L

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "plantdb.h"

static char schema[PATH_MAX], seed[PATH_MAX];

static int count(sqlite3 *db, const char *sql)
{
	sqlite3_stmt *st;
	int n = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
		return -1;
	if (sqlite3_step(st) == SQLITE_ROW)
		n = sqlite3_column_int(st, 0);
	sqlite3_finalize(st);
	return n;
}

static int exec_ok(sqlite3 *db, const char *sql)
{
	return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static int test_schema_and_wrapper(void)
{
	sqlite3 *db;
	struct plant_profile *p = NULL;
	size_t n = 0;
	int64_t id = 0;

	REQUIRE(sqlite3_open(":memory:", &db) == SQLITE_OK);
	REQUIRE(plantdb_exec_file(db, schema) == 0);
	REQUIRE(plantdb_exec_file(db, seed) == 0);
	CHECK(count(db, "SELECT count(*) FROM species;") == 10);
	CHECK(plantdb_exec_file(db, seed) == 0);  /* re-seeding is idempotent */
	CHECK(count(db, "SELECT count(*) FROM species;") == 10);
	CHECK(count(db, "PRAGMA user_version;") == PLANTDB_SCHEMA_VERSION);
	CHECK(count(db, "PRAGMA foreign_keys;") == 1);

	CHECK(plantdb_add_plant(db, "Fernando", "fern", "kitchen", 0, &id) == 0 && id > 0);
	CHECK(plantdb_add_plant(db, "Spike", "succulent", NULL, -1, NULL) == 0);
	CHECK(plantdb_add_plant(db, "Mystery", "triffid", NULL, 3, NULL) == -1);   /* unknown species */
	CHECK(plantdb_add_plant(db, "Twin", "fern", NULL, 0, NULL) == -1);         /* channel taken */
	CHECK(plantdb_set_calibration(db, 0, 30000, 12000) == 0);
	CHECK(plantdb_set_calibration(db, 0, 31000, 12000) == 0);                  /* upsert */
	CHECK(plantdb_set_calibration(db, 1, 500, 500) == -1);                     /* dry == wet */

	CHECK(plantdb_load_profiles(db, &p, &n) == 0);
	CHECK(n == 2);
	if (n == 2) {
		CHECK(strcmp(p[0].name, "Fernando") == 0 && strcmp(p[0].species, "fern") == 0);
		CHECK(p[0].channel == 0 && p[0].calibrated && p[0].raw_dry == 31000);
		CHECK(p[0].moisture_min_pct == 50 && p[0].moisture_max_pct == 85);
		CHECK(plantdb_moisture_pct(&p[0], 21500) == 50.0);
		CHECK(plantdb_moisture_pct(&p[0], 40000) == 0.0);    /* clamped */
		CHECK(plantdb_moisture_pct(&p[0], 1000) == 100.0);
		CHECK(p[1].channel == -1 && !p[1].calibrated);
	}
	free(p);

	/* Inactive plants are not loaded. */
	CHECK(exec_ok(db, "UPDATE plant SET active = 0 WHERE name = 'Spike';"));
	CHECK(plantdb_load_profiles(db, &p, &n) == 0 && n == 1);
	free(p);

	/* Constraints reject bad rows. */
	CHECK(!exec_ok(db, "INSERT INTO species (name, moisture_min_pct, moisture_max_pct, temp_min_c,"
			   " temp_max_c, humidity_min_pct, humidity_max_pct) VALUES ('bad', 60, 40, 10, 30, 20, 80);"));
	CHECK(!exec_ok(db, "INSERT INTO species (name, moisture_min_pct, moisture_max_pct, temp_min_c,"
			   " temp_max_c, humidity_min_pct, humidity_max_pct) VALUES ('bad', 10, 140, 10, 30, 20, 80);"));
	CHECK(!exec_ok(db, "INSERT INTO plant (name, species_id) VALUES ('orphan', 999);"));
	CHECK(!exec_ok(db, "INSERT INTO plant (name, species_id) VALUES ('', 1);"));
	CHECK(!exec_ok(db, "DELETE FROM species WHERE name = 'fern';"));  /* still referenced */
	CHECK(count(db, "SELECT count(*) FROM pragma_foreign_key_check;") == 0);

	sqlite3_close(db);
	return 0;
}

static int test_open_file(void)
{
	const char *tmp = getenv("TMPDIR");
	char path[PATH_MAX];
	sqlite3 *db;
	int fd;

	snprintf(path, sizeof(path), "%s/plantdbtest.XXXXXX", tmp ? tmp : "/tmp");
	fd = mkstemp(path);
	REQUIRE(fd >= 0);
	close(fd);

	/* Empty file: wrong schema version, refused. */
	CHECK(plantdb_open(path, 1) == NULL);

	REQUIRE(sqlite3_open(path, &db) == SQLITE_OK);
	CHECK(plantdb_exec_file(db, schema) == 0 && plantdb_exec_file(db, seed) == 0);
	sqlite3_close(db);

	db = plantdb_open(path, 1);
	CHECK(db != NULL);
	if (db) {
		CHECK(plantdb_set_calibration(db, 0, 1, 2) == -1);  /* read-only */
		plantdb_close(db);
	}
	db = plantdb_open(path, 0);
	CHECK(db != NULL);
	if (db) {
		CHECK(plantdb_add_plant(db, "Rosie", "rose", "garden", 2, NULL) == 0);
		plantdb_close(db);
	}
	CHECK(plantdb_open("/nonexistent/plants.db", 1) == NULL);

	unlink(path);
	strcat(path, "-wal");
	unlink(path);
	path[strlen(path) - 4] = '\0';
	strcat(path, "-shm");
	unlink(path);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "data";

	snprintf(schema, sizeof(schema), "%.4000s/schema.sql", dir);
	snprintf(seed, sizeof(seed), "%.4000s/species_seed.sql", dir);
	test_schema_and_wrapper();
	test_open_file();
	CHECK_DONE("test_plantdb");
}
