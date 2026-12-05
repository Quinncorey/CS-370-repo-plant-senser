#!/bin/sh
# install.sh: copies everything into place (README step 6). Run as root from any
# directory, after `make` and `make test`:  sudo scripts/install.sh
#
# Installs the daemons, the web page, plantmon.service + tmpfiles, plants.db (only if
# missing) and the soak recorder. It never starts, stops or enables plantmon: it
# prints what to run next. Safe to rerun after every rebuild.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
STATE=${STATE:-/var/lib/plantmon}
BIN_DIR=${BIN_DIR:-/usr/local/bin}
SHARE=${SHARE:-/usr/local/share/plantmon}
UNIT_DIR=${UNIT_DIR:-/etc/systemd/system}
TMPFILES_DIR=${TMPFILES_DIR:-/etc/tmpfiles.d}
BUILD=$HERE/build/bin

die() { echo "install.sh: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run as root: sudo $0"

# --- daemons (all five, or nothing: a half-installed set restart-loops) ---
DAEMONS="plant-supervisor plant-store plant-sampler plant-analyzer plant-ui plantctl"
for b in $DAEMONS; do
	[ -x "$BUILD/$b" ] || die "$BUILD/$b not built: run make (and make test) first"
done
install -d -m 0755 "$BIN_DIR"
for b in $DAEMONS; do
	install -m 0755 "$BUILD/$b" "$BIN_DIR/$b"
done
echo "install.sh: daemons -> $BIN_DIR ($DAEMONS)"

# --- dashboard files (plant-ui's default -w) ---
install -d -m 0755 "$SHARE/web"
install -m 0644 "$HERE"/ui/web/* "$SHARE/web/"

# --- what was installed: soak.sh writes this into meta.txt (git from root sees
# the user's checkout as "dubious ownership" without safe.directory) ---
rev=$(git -c safe.directory='*' -C "$HERE" rev-parse HEAD 2>/dev/null) || rev=unknown
dirty=""
[ "$rev" != unknown ] && git -c safe.directory='*' -C "$HERE" status --porcelain 2>/dev/null |
	grep -q . && dirty=" (uncommitted changes)"
echo "$rev$dirty installed $(date +%Y-%m-%dT%H:%M:%S%z) from $HERE" > "$SHARE/build-info"
echo "install.sh: build $rev$dirty"

# --- storage (plants.db + sensor log dir) ---
install -d -m 0755 "$STATE" "$STATE/log"
if [ ! -e "$STATE/plants.db" ]; then
	# Never overwrite an existing db: it holds the user's plants and calibration.
	sqlite3 -bail "$STATE/plants.db" < "$HERE/data/schema.sql" > /dev/null  # silence "wal"
	sqlite3 -bail "$STATE/plants.db" < "$HERE/data/species_seed.sql"
	echo "install.sh: created $STATE/plants.db (add your plant + Pico calibration: README step 4)"
fi

# --- systemd: plantmon.service + /run/plantmon ---
# A hand-edited unit (e.g. the Pico's /dev/serial/by-id path) is kept as .bak.
install -d -m 0755 "$UNIT_DIR"
if [ -e "$UNIT_DIR/plantmon.service" ] &&
   ! cmp -s "$HERE/systemd/plantmon.service" "$UNIT_DIR/plantmon.service"; then
	cp -p "$UNIT_DIR/plantmon.service" "$UNIT_DIR/plantmon.service.bak"
	echo "install.sh: the installed plantmon.service differed from the repo; old one kept as plantmon.service.bak" >&2
fi
install -m 0644 "$HERE/systemd/plantmon.service" "$UNIT_DIR/plantmon.service"
install -d -m 0755 "$TMPFILES_DIR"
install -m 0644 "$HERE/systemd/plantmon.tmpfiles.conf" "$TMPFILES_DIR/plantmon.conf"
systemd-tmpfiles --create "$TMPFILES_DIR/plantmon.conf"

# --- soak recording (soak/soak.sh; README "48 h soak") ---
# plog_count and plog_dump come from `make`; soak.sh finds them on $PATH once installed.
install -m 0755 "$HERE/soak/soak.sh" "$BIN_DIR/plantmon-soak"
# The recorder's own unit: installed, NOT enabled (plantmon-soak start enables it).
install -m 0644 "$HERE/soak/plantmon-soak.service" "$UNIT_DIR/plantmon-soak.service"
for t in plog_count plog_dump; do
	if [ -x "$BUILD/$t" ]; then
		install -m 0755 "$BUILD/$t" "$BIN_DIR/$t"
	else
		echo "install.sh: $t not built (run make first); plantmon-soak needs it" >&2
	fi
done
systemctl daemon-reload

# --- checks that would make plantmon restart-loop or run without the Pico ---
wd=$(systemctl show -p RuntimeWatchdogUSec --value 2>/dev/null || true)
case $wd in
''|0|infinity|0s) ;;
*) echo "install.sh: WARNING: systemd holds /dev/watchdog (RuntimeWatchdogUSec=$wd);" \
	"the supervisor can't open it. Set RuntimeWatchdogSec=0 in /etc/systemd/system.conf" >&2 ;;
esac
grep -q 'plant-sampler[^"]* -U ' "$UNIT_DIR/plantmon.service" ||
	echo "install.sh: WARNING: plantmon.service has no sampler -U: it won't read the Pico" >&2
grep -q '^ *-c "plant-analyzer' "$UNIT_DIR/plantmon.service" ||
	echo "install.sh: WARNING: plantmon.service doesn't start plant-analyzer" >&2

echo "install.sh: done. Next:"
if systemctl is-active --quiet plantmon 2>/dev/null; then
	echo "  sudo systemctl restart plantmon        # runs the new binaries and unit"
else
	echo "  sudo systemctl enable --now plantmon"
fi
echo "  journalctl -u plantmon -f"
