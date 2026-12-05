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

# --- soak recording (soak/soak.sh; README "48 h soak") ---
# plog_count and plog_dump come from `make`; soak.sh finds them on $PATH once installed.
BIN_DIR=${BIN_DIR:-/usr/local/bin}
install -d -m 0755 "$BIN_DIR"
install -m 0755 "$HERE/soak/soak.sh" "$BIN_DIR/plantmon-soak"
# The recorder's own unit: installed, NOT enabled (plantmon-soak start enables it).
install -m 0644 "$HERE/soak/plantmon-soak.service" /etc/systemd/system/plantmon-soak.service
systemctl daemon-reload
for t in plog_count plog_dump; do
	if [ -x "$HERE/build/bin/$t" ]; then
		install -m 0755 "$HERE/build/bin/$t" "$BIN_DIR/$t"
	else
		echo "install.sh: $t not built (run make first); plantmon-soak needs it" >&2
	fi
done
