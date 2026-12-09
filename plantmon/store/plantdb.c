/* plantdb.c: thin wrapper over plants.db (species, plants, calibration) */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plantdb.h"

static void db_warn(sqlite3 *db, const char *what)
{
	fprintf(stderr, "plantdb: %s: %s\n", what, db ? sqlite3_errmsg(db) : "out of memory");
}

sqlite3 *plantdb_open(const char *path, int readonly)
{
	sqlite3 *db = NULL;
	sqlite3_stmt *st = NULL;
	int flags = readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;

	if (sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK) {
		db_warn(db, path);
		goto fail;
	}
	if (sqlite3_busy_timeout(db, 2000) != SQLITE_OK ||
	    sqlite3_exec(db, "PRAGMA foreign_keys = ON;", NULL, NULL, NULL) != SQLITE_OK) {
		db_warn(db, "configure connection");
		goto fail;
	}
	if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) != SQLITE_OK ||
	    sqlite3_step(st) != SQLITE_ROW) {
		db_warn(db, "read user_version");
		goto fail;
	}
	if (sqlite3_column_int(st, 0) != PLANTDB_SCHEMA_VERSION) {
		fprintf(stderr, "plantdb: %s: schema version %d, want %d\n",
			path, sqlite3_column_int(st, 0), PLANTDB_SCHEMA_VERSION);
		goto fail;
	}
	sqlite3_finalize(st);
	return db;
fail:
	sqlite3_finalize(st);
	sqlite3_close(db);
	return NULL;
}

int plantdb_exec_file(sqlite3 *db, const char *path)
{
	FILE *f = NULL;
	char *sql = NULL, *err = NULL;
	long len;
	int ret = -1;

	f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "plantdb: open %s: %s\n", path, strerror(errno));
		goto out;
	}
	if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
		fprintf(stderr, "plantdb: size %s: %s\n", path, strerror(errno));
		goto out;
	}
	sql = malloc((size_t)len + 1);
	if (!sql) {
		fprintf(stderr, "plantdb: malloc: %s\n", strerror(errno));
		goto out;
	}
	if (fread(sql, 1, (size_t)len, f) != (size_t)len) {
		fprintf(stderr, "plantdb: read %s failed\n", path);
		goto out;
	}
	sql[len] = '\0';
	if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
		fprintf(stderr, "plantdb: %s: %s\n", path, err ? err : "exec failed");
		goto out;
	}
	ret = 0;
out:
	sqlite3_free(err);
	free(sql);
	if (f)
		fclose(f);
	return ret;
}

static void copy_text(char *dst, size_t cap, const unsigned char *src)
{
	snprintf(dst, cap, "%s", src ? (const char *)src : "");
}

int plantdb_load_profiles(sqlite3 *db, struct plant_profile **out, size_t *n)
{
	static const char sql[] =
		"SELECT p.id, p.name, s.name, p.channel,"
		"       s.moisture_min_pct, s.moisture_max_pct, s.temp_min_c, s.temp_max_c,"
		"       s.humidity_min_pct, s.humidity_max_pct, c.raw_dry, c.raw_wet"
		"  FROM plant p JOIN species s ON s.id = p.species_id"
		"  LEFT JOIN calibration c ON c.channel = p.channel"
		" WHERE p.active = 1 ORDER BY p.id;";
	sqlite3_stmt *st = NULL;
	struct plant_profile *v = NULL;
	size_t cnt = 0, cap = 0;
	int rc, ret = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare load_profiles");
		goto out;
	}
	while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
		struct plant_profile *p;

		if (cnt == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			struct plant_profile *nv = realloc(v, ncap * sizeof(*v));

			if (!nv) {
				fprintf(stderr, "plantdb: realloc: %s\n", strerror(errno));
				goto out;
			}
			v = nv;
			cap = ncap;
		}
		p = &v[cnt++];
		memset(p, 0, sizeof(*p));
		p->plant_id = sqlite3_column_int64(st, 0);
		copy_text(p->name, sizeof(p->name), sqlite3_column_text(st, 1));
		copy_text(p->species, sizeof(p->species), sqlite3_column_text(st, 2));
		p->channel = sqlite3_column_type(st, 3) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 3);
		p->moisture_min_pct = sqlite3_column_double(st, 4);
		p->moisture_max_pct = sqlite3_column_double(st, 5);
		p->temp_min_c = sqlite3_column_double(st, 6);
		p->temp_max_c = sqlite3_column_double(st, 7);
		p->humidity_min_pct = sqlite3_column_double(st, 8);
		p->humidity_max_pct = sqlite3_column_double(st, 9);
		p->calibrated = sqlite3_column_type(st, 10) != SQLITE_NULL;
		p->raw_dry = sqlite3_column_int(st, 10);
		p->raw_wet = sqlite3_column_int(st, 11);
	}
	if (rc != SQLITE_DONE) {
		db_warn(db, "step load_profiles");
		goto out;
	}
	*out = v;
	*n = cnt;
	v = NULL;
	ret = 0;
out:
	free(v);
	sqlite3_finalize(st);
	return ret;
}

int plantdb_add_plant(sqlite3 *db, const char *name, const char *species,
		      const char *location, int channel, int64_t *id_out)
{
	static const char sql[] =
		"INSERT INTO plant (name, species_id, location, channel)"
		" SELECT ?1, id, ?2, ?3 FROM species WHERE name = ?4;";
	sqlite3_stmt *st = NULL;
	int ret = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare add_plant");
		goto out;
	}
	if (sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC) != SQLITE_OK ||
	    (location ? sqlite3_bind_text(st, 2, location, -1, SQLITE_STATIC)
		      : sqlite3_bind_null(st, 2)) != SQLITE_OK ||
	    (channel >= 0 ? sqlite3_bind_int(st, 3, channel)
			  : sqlite3_bind_null(st, 3)) != SQLITE_OK ||
	    sqlite3_bind_text(st, 4, species, -1, SQLITE_STATIC) != SQLITE_OK) {
		db_warn(db, "bind add_plant");
		goto out;
	}
	if (sqlite3_step(st) != SQLITE_DONE) {
		db_warn(db, "insert plant");
		goto out;
	}
	if (sqlite3_changes(db) != 1) {
		fprintf(stderr, "plantdb: unknown species '%s'\n", species);
		goto out;
	}
	if (id_out)
		*id_out = sqlite3_last_insert_rowid(db);
	ret = 0;
out:
	sqlite3_finalize(st);
	return ret;
}

int plantdb_set_calibration(sqlite3 *db, int channel, int32_t raw_dry, int32_t raw_wet)
{
	static const char sql[] =
		"INSERT INTO calibration (channel, raw_dry, raw_wet) VALUES (?1, ?2, ?3)"
		" ON CONFLICT(channel) DO UPDATE SET raw_dry = excluded.raw_dry,"
		" raw_wet = excluded.raw_wet, calibrated_at = strftime('%s', 'now');";
	sqlite3_stmt *st = NULL;
	int ret = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare set_calibration");
		goto out;
	}
	if (sqlite3_bind_int(st, 1, channel) != SQLITE_OK ||
	    sqlite3_bind_int(st, 2, raw_dry) != SQLITE_OK ||
	    sqlite3_bind_int(st, 3, raw_wet) != SQLITE_OK) {
		db_warn(db, "bind set_calibration");
		goto out;
	}
	if (sqlite3_step(st) != SQLITE_DONE) {
		db_warn(db, "upsert calibration");
		goto out;
	}
	ret = 0;
out:
	sqlite3_finalize(st);
	return ret;
}

void plantdb_close(sqlite3 *db)
{
	if (db && sqlite3_close(db) != SQLITE_OK)
		db_warn(db, "close");
}

int plantdb_list_plants(sqlite3 *db, struct plant_row **out, size_t *n)
{
	static const char sql[] =
		"SELECT p.id, p.name, s.name, p.channel, p.active"
		"  FROM plant p JOIN species s ON s.id = p.species_id ORDER BY p.id;";
	sqlite3_stmt *st = NULL;
	struct plant_row *v = NULL;
	size_t cnt = 0, cap = 0;
	int rc, ret = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare list_plants");
		goto out;
	}
	while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
		struct plant_row *r;

		if (cnt == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			struct plant_row *nv = realloc(v, ncap * sizeof(*v));

			if (!nv) {
				fprintf(stderr, "plantdb: realloc: %s\n", strerror(errno));
				goto out;
			}
			v = nv;
			cap = ncap;
		}
		r = &v[cnt++];
		memset(r, 0, sizeof(*r));
		r->id = sqlite3_column_int64(st, 0);
		copy_text(r->name, sizeof(r->name), sqlite3_column_text(st, 1));
		copy_text(r->species, sizeof(r->species), sqlite3_column_text(st, 2));
		r->channel = sqlite3_column_type(st, 3) == SQLITE_NULL ? -1 : sqlite3_column_int(st, 3);
		r->active = sqlite3_column_int(st, 4);
	}
	if (rc != SQLITE_DONE) {
		db_warn(db, "step list_plants");
		goto out;
	}
	*out = v;
	*n = cnt;
	v = NULL;
	ret = 0;
out:
	free(v);
	sqlite3_finalize(st);
	return ret;
}

int plantdb_list_species(sqlite3 *db, char (**out)[64], size_t *n)
{
	sqlite3_stmt *st = NULL;
	char (*v)[64] = NULL;
	size_t cnt = 0, cap = 0;
	int rc, ret = -1;

	if (sqlite3_prepare_v2(db, "SELECT name FROM species ORDER BY name;", -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare list_species");
		goto out;
	}
	while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
		if (cnt == cap) {
			size_t ncap = cap ? cap * 2 : 16;
			char (*nv)[64] = realloc(v, ncap * sizeof(*v));

			if (!nv) {
				fprintf(stderr, "plantdb: realloc: %s\n", strerror(errno));
				goto out;
			}
			v = nv;
			cap = ncap;
		}
		copy_text(v[cnt++], sizeof(v[0]), sqlite3_column_text(st, 0));
	}
	if (rc != SQLITE_DONE) {
		db_warn(db, "step list_species");
		goto out;
	}
	*out = v;
	*n = cnt;
	v = NULL;
	ret = 0;
out:
	free(v);
	sqlite3_finalize(st);
	return ret;
}

/* Runs sql with ?1 = text (NULL binds NULL), ?2 = a, ?3 = b; parameters past the
 * statement's last are skipped. With val: the first column of the first row (NULL
 * reads as -1). 1: a row, 0: no row / done, -1: error (logged). */
static int run(sqlite3 *db, const char *sql, const char *text, int64_t a, int64_t b,
	       int64_t *val)
{
	sqlite3_stmt *st = NULL;
	int np, rc, ret = -1;

	if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
		db_warn(db, "prepare use_plant");
		goto out;
	}
	np = sqlite3_bind_parameter_count(st);
	if ((np >= 1 && (text ? sqlite3_bind_text(st, 1, text, -1, SQLITE_STATIC)
			      : sqlite3_bind_null(st, 1)) != SQLITE_OK) ||
	    (np >= 2 && sqlite3_bind_int64(st, 2, a) != SQLITE_OK) ||
	    (np >= 3 && sqlite3_bind_int64(st, 3, b) != SQLITE_OK)) {
		db_warn(db, "bind use_plant");
		goto out;
	}
	rc = sqlite3_step(st);
	if (rc == SQLITE_ROW) {
		if (val)
			*val = sqlite3_column_type(st, 0) == SQLITE_NULL ? -1 : sqlite3_column_int64(st, 0);
		ret = 1;
	} else if (rc == SQLITE_DONE) {
		ret = 0;
	} else {
		db_warn(db, "step use_plant");
	}
out:
	sqlite3_finalize(st);
	return ret;
}

int plantdb_use_plant(sqlite3 *db, const char *name, const char *species,
		      int *created, int *channel)
{
	int64_t sid = -1, pid = -1, same = 0, ch = 0;
	size_t len = name ? strlen(name) : 0;
	int r, ret = -1;

	if (len < 1 || len > 63)
		return PLANTDB_USE_BAD_NAME;
	if (sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
		db_warn(db, "begin use_plant");
		return -1;
	}
	if (species) {
		r = run(db, "SELECT id FROM species WHERE name = ?1;", species, 0, 0, &sid);
		if (r <= 0) {
			ret = r < 0 ? -1 : PLANTDB_USE_UNKNOWN_SPECIES;
			goto rollback;
		}
	}
	if (run(db, "SELECT count(*) FROM plant WHERE name = ?1;", name, 0, 0, &same) != 1)
		goto rollback;
	if (same > 1) {
		ret = PLANTDB_USE_AMBIGUOUS;
		goto rollback;
	}
	if (same == 0 && !species) {
		ret = PLANTDB_USE_NEED_SPECIES;
		goto rollback;
	}
	if (same == 1 && run(db, "SELECT id FROM plant WHERE name = ?1;", name, 0, 0, &pid) != 1)
		goto rollback;
	/* The probe's channel: the one the analyzer would pick now, else 0. */
	r = run(db, "SELECT channel FROM plant WHERE channel IS NOT NULL"
		    " ORDER BY active DESC, id LIMIT 1;", NULL, 0, 0, &ch);
	if (r < 0)
		goto rollback;
	if (r == 0)
		ch = 0;
	/* One probe per device: clear every other plant's channel first (UNIQUE). */
	if (run(db, "UPDATE plant SET channel = NULL WHERE channel IS NOT NULL AND id <> ?2;",
		NULL, pid, 0, NULL) < 0)
		goto rollback;
	if (same == 1) {
		if (run(db, "UPDATE plant SET channel = ?3, active = 1 WHERE id = ?2;",
			NULL, pid, ch, NULL) < 0)
			goto rollback;
		if (species && run(db, "UPDATE plant SET species_id = ?3 WHERE id = ?2;",
				   NULL, pid, sid, NULL) < 0)
			goto rollback;
	} else if (run(db, "INSERT INTO plant (name, species_id, channel) VALUES (?1, ?2, ?3);",
		       name, sid, ch, NULL) < 0) {
		goto rollback;
	}
	if (sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
		db_warn(db, "commit use_plant");
		goto rollback;
	}
	if (created)
		*created = same == 0;
	if (channel)
		*channel = (int)ch;
	return 0;
rollback:
	if (sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL) != SQLITE_OK)
		db_warn(db, "rollback use_plant");
	return ret;
}
