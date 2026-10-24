-- schema.sql: plants.db table definitions
--
-- plants.db holds configuration only: species profiles, which plant sits on
-- which sensor channel, and per-channel moisture calibration. Sensor history
-- does NOT live here; it lives in the custom append-only log (store/plog.c).
--
-- Writer: plantctl (single writer). Reader: plant-analyzer (read-only, at
-- start and on SIGHUP). Moisture values are percent of the calibrated
-- dry..wet range (0 = raw_dry, 100 = raw_wet).

PRAGMA user_version = 1;
PRAGMA foreign_keys = ON;
PRAGMA journal_mode = WAL;

CREATE TABLE IF NOT EXISTS species (
	id               INTEGER PRIMARY KEY,
	name             TEXT    NOT NULL UNIQUE CHECK (length(name) BETWEEN 1 AND 63),
	moisture_min_pct REAL    NOT NULL CHECK (moisture_min_pct BETWEEN 0 AND 100),  -- water at/below this
	moisture_max_pct REAL    NOT NULL CHECK (moisture_max_pct BETWEEN 0 AND 100),  -- overwatered above this
	temp_min_c       REAL    NOT NULL,
	temp_max_c       REAL    NOT NULL,
	humidity_min_pct REAL    NOT NULL CHECK (humidity_min_pct BETWEEN 0 AND 100),
	humidity_max_pct REAL    NOT NULL CHECK (humidity_max_pct BETWEEN 0 AND 100),
	notes            TEXT,
	CHECK (moisture_min_pct < moisture_max_pct),
	CHECK (temp_min_c < temp_max_c),
	CHECK (humidity_min_pct < humidity_max_pct)
);

CREATE TABLE IF NOT EXISTS plant (
	id         INTEGER PRIMARY KEY,
	name       TEXT    NOT NULL CHECK (length(name) BETWEEN 1 AND 63),
	species_id INTEGER NOT NULL REFERENCES species(id) ON DELETE RESTRICT,
	location   TEXT,
	channel    INTEGER UNIQUE CHECK (channel BETWEEN 0 AND 65535),  -- ADS1115 input (AIN0-3); NULL = no sensor
	active     INTEGER NOT NULL DEFAULT 1 CHECK (active IN (0, 1)),
	added_at   INTEGER NOT NULL DEFAULT (strftime('%s', 'now'))     -- unix seconds
);

-- Separate from plant so a probe can move between pots and keep its calibration.
CREATE TABLE IF NOT EXISTS calibration (
	channel       INTEGER PRIMARY KEY CHECK (channel BETWEEN 0 AND 65535),
	raw_dry       INTEGER NOT NULL,  -- raw ADC reading in dry air / dry soil
	raw_wet       INTEGER NOT NULL,  -- raw ADC reading in water / saturated soil
	calibrated_at INTEGER NOT NULL DEFAULT (strftime('%s', 'now')),
	CHECK (raw_dry <> raw_wet)       -- capacitive probes read lower when wet, so either order is allowed
);
