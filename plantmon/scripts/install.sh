#!/bin/sh
# install.sh: copies everything into place
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
STATE=${STATE:-/var/lib/plantmon}

# --- storage (plants.db + sensor log dir) ---
install -d -m 0755 "$STATE" "$STATE/log"
if [ ! -e "$STATE/plants.db" ]; then
	# Never overwrite an existing db: it holds the user's plants and calibration.
	sqlite3 -bail "$STATE/plants.db" < "$HERE/data/schema.sql" > /dev/null  # silence "wal"
	sqlite3 -bail "$STATE/plants.db" < "$HERE/data/species_seed.sql"
	echo "install.sh: created $STATE/plants.db"
fi
