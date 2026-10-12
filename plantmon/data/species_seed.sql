-- species_seed.sql: species profiles (moisture and temperature thresholds)
--
-- Starting values, hand-chosen from general houseplant/garden care guidance
-- ("let dry out" vs "keep evenly moist", typical indoor temperature and
-- humidity ranges). They are NOT measured and must be tuned against our own
-- calibrated sensors. Covers both candidate users: houseplants (Kiara) and
-- garden plants (Larry's parents).
--
-- moisture_*: percent of calibrated dry..wet range.

INSERT OR IGNORE INTO species
	(name, moisture_min_pct, moisture_max_pct, temp_min_c, temp_max_c, humidity_min_pct, humidity_max_pct, notes)
VALUES
	('succulent',    10, 40, 10, 32, 10, 50, 'let soil dry out fully between waterings'),
	('cactus',        5, 30,  7, 35,  5, 40, 'very drought tolerant; overwatering is the main risk'),
	('fern',         50, 85, 15, 27, 50, 90, 'keep evenly moist; dislikes dry air'),
	('pothos',       30, 70, 15, 30, 30, 70, 'water when top layer dries'),
	('snake plant',  15, 45, 13, 32, 20, 60, 'drought tolerant; prone to root rot'),
	('monstera',     35, 70, 18, 30, 40, 80, 'likes moderate moisture and humidity'),
	('peace lily',   45, 80, 16, 30, 40, 80, 'droops visibly when dry'),
	('rose',         40, 75,  5, 32, 30, 70, 'outdoor; deep, regular watering'),
	('jalapeno',     40, 75, 15, 35, 30, 70, 'outdoor; uneven watering hurts fruiting'),
	('basil',        45, 80, 15, 32, 40, 80, 'wilts quickly when dry');
