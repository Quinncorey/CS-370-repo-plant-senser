/* plantdb.h: thin wrapper over plants.db (species, plants, calibration) */
#ifndef PLANTMON_PLANTDB_H
#define PLANTMON_PLANTDB_H

#include <stddef.h>
#include <stdint.h>

#include <sqlite3.h>

#define PLANTDB_SCHEMA_VERSION 1

/* One active plant joined with its species and its probe's calibration. */
struct plant_profile {
	int64_t plant_id;
	char name[64];
	char species[64];
	int channel;            /* -1: no sensor assigned */
	double moisture_min_pct, moisture_max_pct;
	double temp_min_c, temp_max_c;
	double humidity_min_pct, humidity_max_pct;
	int calibrated;         /* raw_dry/raw_wet valid */
	int32_t raw_dry, raw_wet;
};

/* Opens an existing db (never creates it) and checks the schema version. */
sqlite3 *plantdb_open(const char *path, int readonly);
/* Runs every statement in an .sql file (schema/seed loading, tests). */
int plantdb_exec_file(sqlite3 *db, const char *path);
/* Active plants, ordered by id. Caller frees *out. */
int plantdb_load_profiles(sqlite3 *db, struct plant_profile **out, size_t *n);
/* channel < 0: no sensor. Fails if the species name is unknown. */
int plantdb_add_plant(sqlite3 *db, const char *name, const char *species,
		      const char *location, int channel, int64_t *id_out);
int plantdb_set_calibration(sqlite3 *db, int channel, int32_t raw_dry, int32_t raw_wet);
void plantdb_close(sqlite3 *db);

/* One plant row for listing, active or not. */
struct plant_row {
	int64_t id;
	char name[64];
	char species[64];
	int channel;            /* -1: no sensor */
	int active;
};

/* Every plant, ordered by id. Caller frees *out. 0, or -1. */
int plantdb_list_plants(sqlite3 *db, struct plant_row **out, size_t *n);
/* Every species name, ordered by name. Caller frees *out. 0, or -1. */
int plantdb_list_species(sqlite3 *db, char (**out)[64], size_t *n);

/* plantdb_use_plant results besides 0 (done) and -1 (database error). */
#define PLANTDB_USE_BAD_NAME        (-2)  /* empty, or over 63 bytes */
#define PLANTDB_USE_UNKNOWN_SPECIES (-3)
#define PLANTDB_USE_NEED_SPECIES    (-4)  /* no plant by that name, and no species given */
#define PLANTDB_USE_AMBIGUOUS       (-5)  /* two or more plants by that name */

/* Puts the device's one probe on the plant called name, in one transaction (plantctl
 * use). An existing plant is made active and, if species is given, gets that species;
 * a new one is created with species (required). The probe keeps its channel (the one
 * a plant holds now, else 0), so its calibration row stays with it, and every other
 * plant's channel is cleared: the analyzer's pick, the first active plant with a
 * channel, is then this plant. Any refusal or error changes nothing.
 * 0 with *created (1: new plant) and *channel, or -1 / PLANTDB_USE_*. */
int plantdb_use_plant(sqlite3 *db, const char *name, const char *species,
		      int *created, int *channel);

/* Raw probe reading -> percent of calibrated dry..wet range, clamped to [0, 100]. */
static inline double plantdb_moisture_pct(const struct plant_profile *p, int32_t raw)
{
	double pct = 100.0 * (double)(raw - p->raw_dry) / (double)(p->raw_wet - p->raw_dry);

	return pct < 0 ? 0 : pct > 100 ? 100 : pct;
}

#endif /* PLANTMON_PLANTDB_H */
