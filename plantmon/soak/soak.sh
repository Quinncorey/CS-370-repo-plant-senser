#!/bin/bash
# soak.sh: records the 48 h soak (or the 1 h soakcheck) into one run directory.
#
# The system under test is the installed plantmon.service, running as deployed.
# This script only watches it; it never starts, stops or changes the daemons.
#
# usage: soak.sh preflight [-d DUR] [-l LOGDIR] [-b BACKUP] [-u UNIT]
#                                        GO/NO-GO checklist; exit 0 only on GO
#        soak.sh start  [-f] [-d DUR] [-o OUTDIR] [-l LOGDIR] [-b BACKUP] [-u UNIT | -L LOGFILE]
#        soak.sh run    [same options]   same as start, but in the foreground;
#                                        exits 0 only if the verdict is PASS
#        soak.sh note TEXT               timestamp something done by hand (faults.log + journal)
#        soak.sh status                  elapsed time, last health row, last backup
#        soak.sh stop                    end early; still writes the CSVs and the tarball
#        soak.sh resume                  restart the recorder by hand (the unit does it
#                                        by itself after a reboot)
#        soak.sh backup                  copy the run to the backup place now
#   -d  duration: seconds, or with an m/h suffix (default 48h)
#   -o  run directory (default $STATE/soak-<YYYY-MM-DD-HHMM>)
#   -l  plog directory (default $STATE/log)
#   -b  backup place, copied to every hour and at the end: a directory on ANOTHER
#       disk (e.g. a USB stick mounted at /mnt/soakusb) or an rsync target
#       (user@laptop:soak-backup). Strongly recommended for the real soak.
#   -u  systemd unit to follow (default plantmon)
#   -f  start even if the preflight says NO-GO (its output is kept in preflight.txt)
#   -L  off-Pi dry runs only: follow this stderr file instead of a unit. Every line
#       must already start with a timestamp (pipe the daemons through a stamp loop).
# env: STATE (default /var/lib/plantmon), BIN (dir holding plog_count/plog_dump;
#      default ../build/bin next to this script, then $PATH), BACKUP_EVERY (s, 3600),
#      HEALTH_EVERY (s, 60), STALE_S (s, 60), QUALITY_MAX_PCT (1), STUCK_S (s, 7200),
#      BACKUP_SAME_DISK_OK (1 = allow a backup on the log's own disk; off-Pi tests only)
#
# start and run (not -L) first run the preflight: root, tools, the unit up for 5 min
# with no fault lines, the Pico device present, fresh and valid real readings, clock
# synced, sleep masked, persistent journal, backup on another disk and in fstab, free
# space, under-voltage, heat. Any FAIL refuses the start unless -f.
#
# Alerts, checked every HEALTH_EVERY s while recording: no new record for STALE_S,
# the unit not active, a failed backup, < 500 MB free, CPU >= 80 C, throttling, new
# daemon fault lines (RESTART, DAEMON_FATAL and DAEMON_FAULTS below), new kernel
# storage errors, under-voltage, Pico USB disconnects or overheating. Each one is a
# "### ALERT" line in faults.log, a syslog warning and a `wall` message to logged-in
# terminals; "### ALERT-CLEARED" when a condition ends. `status` lists the active ones.
#
# The verdict also checks the data itself (readings.csv): invalid soil/BME280
# windows, windows with < 10 reads and temperature/humidity out of range must each
# stay <= QUALITY_MAX_PCT % of readings; SYNTH/REPLAY rows fail a real soak; a value
# unchanged for STUCK_S warns (stuck sensor?). Daemon GIVE_UP / storage faults /
# LOG_CORRUPT_SEGMENT (DAEMON_FATAL) and kernel storage/memory errors fail; sensor faults,
# under-voltage, Pico USB disconnects and overheating warn (expected around a fault).
#
# start uses plantmon-soak.service when it is installed (scripts/install.sh): systemd
# restarts the recorder if it dies and starts it again after a reboot, and the run
# picks up where it was (faults.log gets a "resumed" line). A shutdown only PAUSES
# the run; only `soak.sh stop` or the end of the duration finishes it. Without the
# unit, start falls back to setsid + nohup (survives logout, not a reboot).
#
# Time since start: every line the recorder writes ends in " (26h 3m)" (journal.log,
# pidstat.log, faults.log, backup.log), and health.csv / readings.csv end in two
# columns, elapsed_s and since_start ("26h 3m"). Lines keep their own wall-clock
# stamp too; journal-full.log is journalctl's output untouched.
#
# Run directory (everything raw except readings.csv, plog_count.txt, verdict.txt):
#   meta.txt        what ran: host, kernel, git commit, unit file, start/end times
#   journal.log     daemon lines as they happen (journalctl -f -o short-iso-precise)
#   journal-full.log  at the end, the unit's journal for the whole window, all boots
#   clock-history.log  CLOCK_SYNCED/UNSYNCED lines from before the soak (offsets of old boots)
#   pidstat.log     pidstat -u -r -h every 10 s for every plant-* process (eval #9)
#   health.csv      every 60 s: plog bytes, free disk, CPU temp, throttling, load, restarts
#   faults.log      soak.sh note lines, ALERT lines, and recorder pauses/resumes
#   alerts.active   the alerts that are on right now (rewritten every minute)
#   preflight.txt   the preflight checklist as it was at the start
#   kernel.log      kernel messages as they happen (journalctl _TRANSPORT=kernel -f)
#   kernel-full.log  at the end, kernel messages for the whole window, all boots
#   backup.log      one line per backup: time, OK/FAIL, where
#   plog/           copy of the plog at the end (the raw records, CRC-checked)
#   readings.csv    plog_dump: one row per record from the soak's first seq, wall time
#   plog_dump.txt   plog_dump's summary (rows, jumps, gaps, wall span)
#   plog_count.txt  plog_count over the whole copied log (eval #2)
#   verdict.txt     PASS/FAIL per check
# At the end the directory is also packed into <run dir>.tar.gz next to it.
set -u
export LC_ALL=C

STATE=${STATE:-/var/lib/plantmon}
CUR=$STATE/soak.current          # symlink to the active run directory
HERE=$(cd "$(dirname "$0")" && pwd)
SELF=$HERE/$(basename "$0")
NOTE_TAG=plantmon-soak
SOAK_UNIT=plantmon-soak.service
BACKUP_EVERY=${BACKUP_EVERY:-3600}
HEALTH_EVERY=${HEALTH_EVERY:-60}
STALE_S=${STALE_S:-60}
QUALITY_MAX_PCT=${QUALITY_MAX_PCT:-1}
STUCK_S=${STUCK_S:-7200}

# Log words (grep -E). Daemon words are the daemons' own logmsg tokens.
# FATAL: records lost or the log damaged. STORAGE_FAULT/STORAGE_HOLD_FULL are the
# store's own lines; STORE_FAULT is the analyzer's echo of them.
DAEMON_FATAL='GIVE_UP|STORE_FAULT|STORAGE_FAULT|STORAGE_HOLD_FULL|LOG_CORRUPT_SEGMENT'
# Faults: warn, and expected around a deliberate unplug. By daemon:
#   sampler    SENSOR_FAULT PICO_LOST PICO_GAP PICO_RESTART PICO_BAD_LINES ADC_TIMEOUT
#              I2C_BUS_STUCK TICK_MISSED T2_BEHIND RING_FULL BUTTON_EVENTS_LOST
#              CALIBRATION_MISSING
#   store      SEQ_GAP (records skipped after an unclean stop)
#   analyzer   LOG_UNREADABLE MQ_BAD
#   ui         ANALYZER_SILENT ANALYZER_UNREACHABLE
#   supervisor BAD_BEAT STOP_TIMEOUT
DAEMON_FAULTS='SENSOR_FAULT PICO_LOST PICO_GAP PICO_RESTART PICO_BAD_LINES ADC_TIMEOUT I2C_BUS_STUCK TICK_MISSED T2_BEHIND RING_FULL BUTTON_EVENTS_LOST CALIBRATION_MISSING SEQ_GAP LOG_UNREADABLE MQ_BAD ANALYZER_SILENT ANALYZER_UNREACHABLE BAD_BEAT STOP_TIMEOUT'
KERNEL_FATAL='I/O error|EXT4-fs error|mmc[0-9]+:.*(error|timed? ?out)|Out of memory|oom-kill|Kernel panic|Oops'
KERNEL_UV='[Uu]nder-?voltage'
KERNEL_USB='USB disconnect'
KERNEL_HOT='temperature above threshold|[Tt]hrottling|over-?temperature|critical temperature'

die()  { echo "soak.sh: $*" >&2; exit 1; }
warn() { echo "soak.sh: warning: $*" >&2; }
now_iso() { date +%Y-%m-%dT%H:%M:%S.%3N%z; }

# "26h 3m" for $1 seconds (negative counts down).
el_fmt() {
	local s=$1 sign=""
	[ "$s" -lt 0 ] && { sign=-; s=$(( -s )); }
	printf '%s%dh %dm' "$sign" $(( s / 3600 )) $(( s % 3600 / 60 ))
}
since() { el_fmt $(( $(date +%s) - START )); }   # START from the run's config

# The sampler's -U device in $1's ExecStart (empty if none).
unit_pico_dev() {
	systemctl show -p ExecStart --value "$1" 2>/dev/null |
		sed -n 's/.*plant-sampler[^;]* -U \([^ ";]*\).*/\1/p' | head -1
}
# The USB port ("3-1") a tty such as /dev/ttyACM0 hangs off, as the kernel names it in
# "usb 3-1: USB disconnect"; empty if unknown. Soak 2026-12-06: all 4 disconnects
# were a wireless keyboard receiver on usb 1-1, and each one alerted as "the Pico?".
usb_port_of() {
	local dev p
	[ -n "$1" ] && [ -e "$1" ] || return 0
	dev=$(readlink -f "$1") || return 0
	p=$(readlink -f "/sys/class/tty/${dev##*/}/device" 2>/dev/null) || return 0
	p=${p%/*}            # .../usb3/3-1/3-1:1.0 -> .../usb3/3-1
	p=${p##*/}
	[[ $p =~ ^[0-9]+-[0-9.]+$ ]] && echo "$p"
	return 0
}
# Kernel-log regex for disconnects of the Pico when its port is known, else of anything.
usb_regex() { if [ -n "${PICO_PORT:-}" ]; then echo "usb ${PICO_PORT//./\\.}: $KERNEL_USB"; else echo "$KERNEL_USB"; fi; }

# Filter: appends " (<time since START>)" to each line as it arrives. Blank lines,
# pidstat's "# Time ..." headers and its "Linux ..." banner pass through as they are.
add_elapsed() {
	local l n e
	while IFS= read -r l; do
		case $l in
		''|'#'*|Linux*) printf '%s\n' "$l" ;;
		*) printf -v n '%(%s)T' -1
		   e=$(el_fmt $(( n - START )))
		   printf '%s (%s)\n' "$l" "$e" ;;
		esac
	done
}

# Line-buffered stdout, so each line is stamped when it happens, not when a 4 KB
# pipe buffer fills (pidstat and journalctl buffer fully into a pipe).
linebuf() {
	if command -v stdbuf >/dev/null; then stdbuf -oL "$@"; else "$@"; fi
}

find_bin() {  # $1 = tool name
	local d
	for d in ${BIN:-} "$HERE/../build/bin"; do
		[ -x "$d/$1" ] && { echo "$d/$1"; return 0; }
	done
	command -v "$1" 2>/dev/null || return 1
}

parse_dur() {  # 172800 | 2880m | 48h -> seconds
	case $1 in
	*h) echo $(( ${1%h} * 3600 )) ;;
	*m) echo $(( ${1%m} * 60 )) ;;
	*[!0-9]*|'') return 1 ;;
	*) echo "$1" ;;
	esac
}

cur_dir() {
	[ -L "$CUR" ] || die "no soak recorded yet ($CUR missing)"
	readlink -f "$CUR"
}

recorder_alive() {  # $1 = run dir
	local p
	[ -f "$1/recorder.pid" ] || return 1
	p=$(cat "$1/recorder.pid")
	kill -0 "$p" 2>/dev/null && grep -q soak "/proc/$p/cmdline" 2>/dev/null
}

have_unit() { systemctl cat "$SOAK_UNIT" >/dev/null 2>&1; }

# ---------------------------------------------------------------- preflight
PF_FAIL=0
PF_WARN=0
pf() {  # OK|WARN|FAIL message [fix]
	printf '  [%-4s] %s\n' "$1" "$2"
	[ -n "${3:-}" ] && printf '         fix: %s\n' "$3"
	case $1 in
	FAIL) PF_FAIL=$(( PF_FAIL + 1 )) ;;
	WARN) PF_WARN=$(( PF_WARN + 1 )) ;;
	esac
	return 0
}

# Prints the checklist; returns 0 on GO (no FAIL). Needs PLOG_COUNT/PLOG_DUMP set.
preflight_checks() {  # unit logdir backup dur_s
	local unit=$1 logdir=$2 backup=$3 dur=$4 n x age seg last row flags pico port free mnt
	PF_FAIL=0 PF_WARN=0
	n=$(date +%s)
	echo "preflight $(now_iso): unit=$unit log=$logdir backup=${backup:-none} duration=$(el_fmt "$dur")"

	# tools and permissions
	if [ "$(id -u)" = 0 ]; then pf OK "running as root"
	else pf FAIL "not running as root (needs the journal, the unit, $STATE)" "sudo plantmon-soak ..."; fi
	if [ -n "${PLOG_COUNT:-}" ] && [ -n "${PLOG_DUMP:-}" ]; then pf OK "plog_count and plog_dump found"
	else pf FAIL "plog_count / plog_dump not found" "make && sudo scripts/install.sh"; fi
	if command -v pidstat >/dev/null; then pf OK "pidstat installed"
	else pf FAIL "pidstat missing: no CPU/RSS record (eval #9)" "sudo apt install sysstat"; fi
	command -v stdbuf >/dev/null || pf WARN "stdbuf missing: log lines get their time since start late" "sudo apt install coreutils"
	if have_unit; then pf OK "$SOAK_UNIT installed (restarts the recorder, resumes after reboot)"
	else pf WARN "$SOAK_UNIT not installed: a reboot stops the recording" "sudo scripts/install.sh"; fi
	if [ -d /var/log/journal ]; then pf OK "journal is persistent (journal-full.log can cover reboots)"
	else pf WARN "journal is not persistent: a reboot loses the earlier boot's journal" \
		"sudo mkdir -p /var/log/journal && sudo systemctl restart systemd-journald"; fi

	# the system under test
	if systemctl is-active --quiet "$unit"; then
		x=$(systemctl show -p ActiveEnterTimestampMonotonic --value "$unit" 2>/dev/null)
		age=$(awk -v m="${x:-0}" '{ printf "%d", $1 - m / 1000000 }' /proc/uptime)
		if [ "$age" -ge 300 ]; then pf OK "$unit active for $(el_fmt "$age")"
		else pf WARN "$unit started only $age s ago" "let it run 5 minutes, then run the preflight again"; fi
	else
		pf FAIL "$unit is not active" "sudo systemctl restart $unit; journalctl -u $unit -n 50"
	fi
	x=$(journalctl -u "$unit" --since "@$(( n - 600 ))" -o cat --no-pager 2>/dev/null |
		grep -E "RESTART |$DAEMON_FATAL|${DAEMON_FAULTS// /|}")
	if [ -z "$x" ]; then pf OK "no fault lines from the daemons in the last 10 min"
	else pf FAIL "$(grep -c . <<<"$x") fault line(s) in the last 10 min, newest: $(tail -1 <<<"$x" | cut -c1-120)" \
		"journalctl -u $unit --since -10min"; fi
	pico=$(unit_pico_dev "$unit")
	port=$(usb_port_of "$pico")
	if [ -n "$pico" ]; then
		if [ -e "$pico" ]; then pf OK "the sampler reads the Pico on $pico${port:+ (usb $port)}"
		else pf FAIL "the sampler has -U $pico, but that device doesn't exist" "check the Pico's USB cable; ls -l /dev/serial/by-id/"; fi
	else
		pf WARN "the sampler has no -U: it reads I2C on the Pi, but the sensors are on the Pico" "note-for-quinn-service.txt"
	fi
	if pgrep -x plant-analyzer >/dev/null; then pf OK "plant-analyzer running"
	else pf WARN "plant-analyzer not running: no forecast during the soak" "note-for-quinn-service.txt"; fi
	seg=$(ls -t "$logdir"/seg-*.plog 2>/dev/null | head -1)
	if [ -z "$seg" ]; then
		pf FAIL "no log segment in $logdir" "journalctl -u $unit -n 50"
	else
		age=$(( n - $(stat -c %Y "$seg") ))
		if [ "$age" -le 30 ]; then pf OK "log written $age s ago"
		else pf FAIL "log last written $age s ago (one record every 10 s expected)" "journalctl -u $unit -n 50"; fi
	fi
	last=""
	[ -n "${PLOG_COUNT:-}" ] && last=$("$PLOG_COUNT" "$logdir" 2>/dev/null | sed -n 's/.* last_seq=\([0-9]*\).*/\1/p')
	row=""
	[ -n "$last" ] && [ -n "${PLOG_DUMP:-}" ] &&
		row=$("$PLOG_DUMP" -f $(( last > 6 ? last - 6 : 0 )) "$logdir" 2>/dev/null | awk -F, '$5 == "agg"' | tail -1)
	if [ -z "$row" ]; then
		pf FAIL "no reading in the log yet" "journalctl -u $unit -n 50"
	else
		flags=$(cut -d, -f12 <<<"$row")
		case $flags in
		*synth*|*replay*) pf FAIL "the newest reading is SYNTH/REPLAY data ($flags)" "the unit must run the sampler without -S / -R" ;;
		*invalid*) pf FAIL "the newest reading is invalid ($flags)" "check the probe/BME280 on the Pico; journalctl -u $unit -n 50" ;;
		*) pf OK "newest reading valid: soil $(cut -d, -f6 <<<"$row") %, $(cut -d, -f8 <<<"$row") C, $(cut -d, -f9 <<<"$row") % RH" ;;
		esac
	fi

	# time and sleep
	if [ "$(timedatectl show -p NTPSynchronized --value 2>/dev/null)" = yes ]; then pf OK "clock synced"
	else pf FAIL "clock not synced: readings would have no wall time" "connect the network; sudo systemctl restart systemd-timesyncd; timedatectl"; fi
	if [ "$(systemctl is-enabled sleep.target 2>/dev/null)" = masked ]; then pf OK "sleep disabled (sleep.target masked)"
	else pf FAIL "sleep not disabled" "sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target"; fi

	# storage
	if [ -z "$backup" ]; then
		pf WARN "no backup place (-b): the only copy will be on this SD card" "README step 8: mount a USB stick, add -b /mnt/soakusb"
	else
		case $backup in
		*:*)
			if command -v rsync >/dev/null; then pf WARN "remote backup $backup: root must reach it without a password" "test: sudo rsync -a /etc/hostname $backup/"
			else pf FAIL "remote backup needs rsync" "sudo apt install rsync"; fi ;;
		*)
			if [ ! -d "$backup" ] || [ ! -w "$backup" ]; then
				pf FAIL "backup dir $backup missing or not writable" "sudo mount /mnt/soakusb"
			elif [ "$(stat -c %d "$backup")" = "$(stat -c %d "$logdir")" ]; then
				pf FAIL "backup $backup is on the same disk as the log (stick not mounted?)" "sudo mount /mnt/soakusb; df -h $backup"
			else
				free=$(df -Pk "$backup" | awk 'NR == 2 { print $4 }')
				if [ "${free:-0}" -ge 204800 ]; then pf OK "backup on another disk, $(( free / 1024 )) MB free"
				else pf FAIL "backup disk has only $(( ${free:-0} / 1024 )) MB free (200 MB needed)"; fi
				mnt=$(findmnt -n -o TARGET --target "$backup" 2>/dev/null)
				if findmnt --fstab -n "$mnt" >/dev/null 2>&1; then pf OK "backup disk $mnt is in /etc/fstab (remounts after a reboot)"
				else pf WARN "backup disk ${mnt:-?} is not in /etc/fstab: after a reboot the backups fail" "README step 8 (the fstab line)"; fi
			fi ;;
		esac
	fi
	free=$(df -Pk "$STATE" 2>/dev/null | awk 'NR == 2 { print $4 }')
	if [ "${free:-0}" -ge 1048576 ]; then pf OK "$(( free / 1024 )) MB free for $STATE"
	elif [ "${free:-0}" -ge 204800 ]; then pf WARN "only $(( free / 1024 )) MB free for $STATE"
	else pf FAIL "only $(( ${free:-0} / 1024 )) MB free for $STATE (a 48 h run needs about 50 MB, plus margin)"; fi

	# power and heat
	x=$(journalctl -k -b -o cat --no-pager 2>/dev/null | grep -Ec "$KERNEL_UV")
	if [ "${x:-0}" = 0 ]; then pf OK "no under-voltage warnings since boot"
	else pf WARN "$x under-voltage warning(s) since boot" "use the official 27 W USB-C supply"; fi
	if command -v vcgencmd >/dev/null; then
		x=$(vcgencmd get_throttled 2>/dev/null | cut -d= -f2)
		if [ "$x" = 0x0 ]; then pf OK "never throttled since boot (get_throttled=0x0)"
		else pf WARN "get_throttled=$x: under-voltage or heat since boot" "power supply / cooling"; fi
	fi
	x=$(awk '{ printf "%d", $1 / 1000 }' /sys/class/thermal/thermal_zone0/temp 2>/dev/null)
	if [ -n "$x" ]; then
		if [ "$x" -lt 70 ]; then pf OK "CPU at $x C"
		else pf WARN "CPU at $x C" "fan or heatsink: the soak runs 48 h"; fi
	fi

	if [ -L "$CUR" ] && [ ! -e "$CUR/done" ] && recorder_alive "$(readlink -f "$CUR")"; then
		pf FAIL "a soak is already recording: $(readlink -f "$CUR")" "plantmon-soak status / stop"
	fi
	echo "preflight: $PF_FAIL FAIL, $PF_WARN WARN -> $([ "$PF_FAIL" = 0 ] && echo GO || echo NO-GO)"
	[ "$PF_FAIL" = 0 ]
}

# ---------------------------------------------------------------- alerts
# Used inside health_loop only (its own subshell, so these arrays are its own).
declare -A ALERT_ON=() ALERT_CNT=()
ALERT_DIR=""
alert_line() {  # tag message
	local m="$1 $2 ($(since))"
	echo "$(now_iso) ### $m" >> "$ALERT_DIR/faults.log"
	logger -p daemon.warning -t "$NOTE_TAG" "$m" 2>/dev/null
	command -v wall >/dev/null && echo "plantmon soak: $m" | wall 2>/dev/null
	return 0
}
alert_state() {  # key 0|1 message: raises when it turns on, clears when it turns off
	if [ "$2" = 1 ]; then
		[ -n "${ALERT_ON[$1]:-}" ] || { ALERT_ON[$1]=$3; alert_line ALERT "$3"; }
	elif [ -n "${ALERT_ON[$1]:-}" ]; then
		alert_line ALERT-CLEARED "${ALERT_ON[$1]}"
		unset "ALERT_ON[$1]"
	fi
}
alert_count() {  # key file regex message [baseline]: raises when more lines match than last time
	local n old=${ALERT_CNT[$1]:-0}
	[ -f "$2" ] || return 0
	n=$(grep -Ec -- "$3" "$2" 2>/dev/null)
	n=${n:-0}
	if [ "$n" -gt "$old" ] && [ "${5:-}" != baseline ]; then
		alert_line ALERT "$4: $(( n - old )) new ($n in total); newest: $(grep -E -- "$3" "$2" | tail -1 | sed 's/ ([0-9-]*h [0-9]*m)$//' | cut -c1-160)"
	fi
	ALERT_CNT[$1]=$n
}

# ---------------------------------------------------------------- data quality
# PASS/FAIL/WARN/NOTE lines about the readings and the logs of a finished run.
quality() {  # $1 = run dir
	local d=$1 q jl kl n w any=0
	. "$d/config"
	pct() { awk -v n="$1" -v a="$2" 'BEGIN { printf "%.2f", a ? 100 * n / a : 0 }'; }
	chk() {  # label count total
		if awk -v n="$2" -v a="$3" -v m="$QUALITY_MAX_PCT" 'BEGIN { exit !(a && 100 * n / a <= m) }'; then
			echo "PASS $1: $2 of $3 readings ($(pct "$2" "$3") %, limit $QUALITY_MAX_PCT %)"
		else
			echo "FAIL $1: $2 of $3 readings ($(pct "$2" "$3") %, limit $QUALITY_MAX_PCT %)"
		fi
	}
	# aggs, soil invalid, bme invalid, short windows, out of range, synth/replay,
	# longest run of an unchanged soil value / unchanged temp+RH (seconds, same boot)
	q=$(awk -F, '
		NR == 1 || $5 != "agg" { next }
		{ a++; f = $12 }
		f ~ /soil_invalid/ { si++ }
		f ~ /bme_invalid/ { bi++ }
		$10 + 0 < 10 { sh++ }
		f !~ /bme_invalid/ && ($8 + 0 < -10 || $8 + 0 > 60 || $9 + 0 > 100) { rg++ }
		f ~ /synth|replay/ { fk++ }
		{
			if (f !~ /soil_invalid/ && $2 == pb && $6 == ps) sr += $3 - pm; else sr = 0
			if (f !~ /bme_invalid/ && $2 == pb && $8 == pt && $9 == ph) br += $3 - pm; else br = 0
			if (sr > msr) msr = sr
			if (br > mbr) mbr = br
			pb = $2; ps = $6; pt = $8; ph = $9; pm = $3
		}
		END { printf "%d %d %d %d %d %d %d %d\n", a, si, bi, sh, rg, fk, msr, mbr }' "$d/readings.csv")
	set -- $q
	chk "soil probe invalid (flat, out of calibrated range or missing)" "$2" "$1"
	chk "BME280 invalid (missing)" "$3" "$1"
	chk "windows with fewer than 10 reads" "$4" "$1"
	chk "temperature/humidity outside -10..60 C / 0..100 %" "$5" "$1"
	if [ "$6" -gt 0 ]; then
		if [ -n "$UNIT" ]; then echo "FAIL $6 SYNTH/REPLAY readings in a real soak"
		else echo "NOTE $6 SYNTH/REPLAY readings (dry run): not real sensor data"; fi
	fi
	if [ "$7" -ge "$STUCK_S" ]; then echo "WARN soil value unchanged for $(el_fmt "$7") (stuck probe?)"
	else echo "PASS soil value never unchanged for $(el_fmt "$STUCK_S") (longest $(el_fmt "$7"))"; fi
	if [ "$8" -ge "$STUCK_S" ]; then echo "WARN temperature and humidity unchanged for $(el_fmt "$8") (stuck BME280?)"
	else echo "PASS temperature/humidity never unchanged for $(el_fmt "$STUCK_S") (longest $(el_fmt "$8"))"; fi

	jl=$d/journal.log
	[ -n "$UNIT" ] && [ -s "$d/journal-full.log" ] && jl=$d/journal-full.log
	n=$(grep -Ec "$DAEMON_FATAL" "$jl")
	if [ "$n" = 0 ]; then echo "PASS no ${DAEMON_FATAL//|/ / } lines"
	else echo "FAIL $n ${DAEMON_FATAL//|/ / } line(s), first: $(grep -Em1 "$DAEMON_FATAL" "$jl" | cut -c1-160)"; fi
	for w in $DAEMON_FAULTS; do
		n=$(grep -c " $w" "$jl")
		[ "$n" -gt 0 ] && { echo "WARN $n $w line(s) (expected around a deliberate unplug: see faults.log)"; any=1; }
	done
	[ "$any" = 0 ] && echo "PASS no sensor or daemon fault lines ($DAEMON_FAULTS)"

	kl=$d/kernel-full.log
	[ -s "$kl" ] || kl=$d/kernel.log
	if [ ! -f "$kl" ]; then
		echo "NOTE kernel log not recorded (dry run without a unit)"
		return 0
	fi
	n=$(grep -Ec "$KERNEL_FATAL" "$kl")
	if [ "$n" = 0 ]; then echo "PASS no kernel storage/memory errors"
	else echo "FAIL $n kernel storage/memory error line(s), first: $(grep -Em1 "$KERNEL_FATAL" "$kl" | cut -c1-160)"; fi
	n=$(grep -Ec "$KERNEL_UV" "$kl")
	if [ "$n" = 0 ]; then echo "PASS no under-voltage"
	else echo "WARN $n under-voltage line(s): the power supply sagged (readings and SD writes at risk)"; fi
	n=$(grep -Ec "$(usb_regex)" "$kl")
	if [ -n "${PICO_PORT:-}" ]; then
		if [ "$n" = 0 ]; then echo "PASS no Pico USB disconnects (usb $PICO_PORT)"
		else echo "WARN $n Pico USB disconnect(s) on usb $PICO_PORT (expected if it was unplugged on purpose)"; fi
		w=$(( $(grep -Ec "$KERNEL_USB" "$kl") - n ))
		[ "$w" -gt 0 ] && echo "NOTE $w USB disconnect(s) of other devices (not the Pico's port)"
	elif [ "$n" = 0 ]; then echo "PASS no USB disconnects"
	else echo "WARN $n USB disconnect(s) (the Pico? expected if it was unplugged on purpose)"; fi
	n=$(grep -Ec "$KERNEL_HOT" "$kl")
	if [ "$n" = 0 ]; then echo "PASS no overheating or throttling messages"
	else echo "WARN $n overheating/throttling line(s)"; fi
}

# ---------------------------------------------------------------- setup
prepare() {
	local dur=172800 out="" logdir="$STATE/log" unit=plantmon logfile="" backup="" opt cnt start_seq t
	local force=0 pf_out="" pf_rc=0 rev pico_port
	OPTIND=1
	while getopts "fd:o:l:b:u:L:" opt; do
		case $opt in
		f) force=1 ;;
		d) dur=$(parse_dur "$OPTARG") || die "bad duration: $OPTARG" ;;
		o) out=$OPTARG ;;
		l) logdir=$OPTARG ;;
		b) backup=$OPTARG ;;
		u) unit=$OPTARG ;;
		L) logfile=$OPTARG; unit="" ;;
		*) die "see the usage at the top of $SELF" ;;
		esac
	done
	[ "$dur" -gt 0 ] || die "duration must be > 0"
	[ -z "$out" ] && out=$STATE/soak-$(date +%Y-%m-%d-%H%M)
	[ -e "$out" ] && die "$out already exists"
	if [ -L "$CUR" ] && [ ! -e "$CUR/done" ] && recorder_alive "$(readlink -f "$CUR")"; then
		die "a soak is already recording: $(readlink -f "$CUR")"
	fi

	PLOG_COUNT=$(find_bin plog_count) || die "plog_count not found (make, or set BIN)"
	PLOG_DUMP=$(find_bin plog_dump) || die "plog_dump not found (make, or set BIN)"
	[ -d "$logdir" ] || die "plog directory $logdir missing"
	logdir=$(cd "$logdir" && pwd)  # absolute: resume runs from another directory
	if [ -n "$unit" ]; then
		pf_out=$(preflight_checks "$unit" "$logdir" "$backup" "$dur")
		pf_rc=$?
		echo "$pf_out"
		if [ "$pf_rc" != 0 ]; then
			[ "$force" = 1 ] || die "preflight says NO-GO: fix the FAIL lines above (or -f to start anyway)"
			warn "preflight NO-GO, starting anyway (-f)"
		fi
	fi
	if [ -n "$unit" ]; then
		systemctl is-active --quiet "$unit" || die "$unit is not active (systemctl status $unit)"
		journalctl -u "$unit" -n 0 >/dev/null 2>&1 || die "can't read the journal of $unit (run as root)"
	else
		[ -r "$logfile" ] || die "can't read $logfile"
	fi
	command -v pidstat >/dev/null || warn "pidstat missing (apt install sysstat): no pidstat.log"
	if [ "$(timedatectl show -p NTPSynchronized --value 2>/dev/null)" != yes ]; then
		warn "clock not NTP-synced: records get the unsynced flag and may have no wall time"
	fi
	if command -v systemctl >/dev/null &&
	   [ "$(systemctl is-enabled sleep.target 2>/dev/null)" != masked ]; then
		warn "sleep.target is not masked; to rule out suspend: sudo systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target"
	fi
	if [ -n "$backup" ]; then
		case $backup in
		*:*)  command -v rsync >/dev/null || die "-b $backup needs rsync" ;;
		*)    [ -d "$backup" ] && [ -w "$backup" ] || die "backup dir $backup missing or not writable (is the stick mounted?)"
		      backup=$(cd "$backup" && pwd)
		      [ "$(stat -c %d "$backup")" = "$(stat -c %d "$logdir")" ] &&
			      warn "backup $backup is on the same disk as the log: it won't survive a dead SD card" ;;
		esac
	else
		warn "no -b backup place: the only copy of the soak will be on this disk"
	fi

	mkdir -p "$out" || die "can't create $out"
	out=$(cd "$out" && pwd)

	# First seq of the soak = the next one the store will write.
	cnt=$("$PLOG_COUNT" "$logdir" 2>&1 | grep '^records=')
	if [ -z "$cnt" ] || [ "$(sed 's/^records=\([0-9]*\).*/\1/' <<<"$cnt")" = 0 ]; then
		start_seq=0
	else
		start_seq=$(( $(sed 's/.* last_seq=\([0-9]*\).*/\1/' <<<"$cnt") + 1 ))
	fi

	# The Pico's USB port, so only its disconnects alert ("" = alert on any disconnect).
	pico_port=""
	[ -n "$unit" ] && pico_port=$(usb_port_of "$(unit_pico_dev "$unit")")

	t=$(date +%s)
	{
		printf 'START=%q\nEND=%q\nDUR=%q\nLOGDIR=%q\nUNIT=%q\nLOGFILE=%q\nSTART_SEQ=%q\n' \
			"$t" "$(( t + dur ))" "$dur" "$logdir" "$unit" "$logfile" "$start_seq"
		printf 'PLOG_COUNT=%q\nPLOG_DUMP=%q\nBACKUP=%q\nPICO_PORT=%q\n' "$PLOG_COUNT" "$PLOG_DUMP" "$backup" "$pico_port"
	} > "$out/config"

	{
		echo "plantmon soak: $out"
		echo "start: $(now_iso) (epoch $t)   planned duration: ${dur} s   end: $(date -d "@$(( t + dur ))" +%Y-%m-%dT%H:%M:%S%z)"
		echo "backup: ${backup:-none}"
		echo "host: $(hostname)   $(uname -a)"
		[ -r /proc/device-tree/model ] && echo "board: $(tr -d '\0' < /proc/device-tree/model)"
		command -v vcgencmd >/dev/null && vcgencmd version 2>&1 | sed 's/^/firmware: /'
		# Which code ran: the checkout this script is in (make soak), else what
		# scripts/install.sh recorded (plantmon-soak in /usr/local/bin). Root sees a
		# user's checkout as "dubious ownership" unless safe.directory allows it.
		if rev=$(git -c safe.directory='*' -C "$HERE" rev-parse HEAD 2>/dev/null); then
			echo "git: $rev" \
			     "$(git -c safe.directory='*' -C "$HERE" status --porcelain 2>/dev/null | grep -q . && echo '(uncommitted changes)')"
		elif [ -r "$HERE/../share/plantmon/build-info" ]; then
			echo "git (from install): $(cat "$HERE/../share/plantmon/build-info")"
		else
			echo "git: unknown"
		fi
		echo "plog dir: $logdir   soak starts at seq $start_seq"
		echo "plog_count at start: $cnt"
		echo "sleep.target: $(systemctl is-enabled sleep.target 2>/dev/null)"
		echo "--- timedatectl"
		timedatectl 2>&1
		if [ -n "$unit" ]; then
			echo "--- systemctl cat $unit"
			systemctl cat "$unit" 2>&1
			echo "--- systemctl status $unit"
			systemctl status --no-pager "$unit" 2>&1
		else
			echo "--- following $logfile (dry run, no systemd unit)"
		fi
		echo "--- processes"
		ps -eo pid,ppid,lstart,args | grep '[p]lant-'
	} > "$out/meta.txt" 2>&1

	# Wall-time offsets of boots that started before the soak.
	if [ -n "$unit" ]; then
		journalctl -u "$unit" -o short-iso-precise --no-pager 2>/dev/null |
			grep -E 'CLOCK_(UN)?SYNCED|plant-store: BOOT ' > "$out/clock-history.log"
	else
		: > "$out/clock-history.log"
	fi
	echo "epoch,iso,plog_bytes,disk_free_kb,cpu_temp_c,throttled,load1,restarts,service,elapsed_s,since_start" > "$out/health.csv"
	: > "$out/faults.log"
	: > "$out/backup.log"
	if [ -n "$pf_out" ]; then
		{ echo "$pf_out"; [ "$pf_rc" != 0 ] && echo "started anyway with -f"; } > "$out/preflight.txt"
	fi
	ln -sfn "$out" "$CUR"
	RUN_DIR=$out
}

# ---------------------------------------------------------------- backup
# Copies the run directory, the live plog (the raw data, which the run directory
# only gets at the end) and, once it exists, the tarball. Never deletes anything
# at the destination.
backup_now() {  # $1 = run dir
	local d=$1 name rc=0
	. "$d/config"
	[ -n "$BACKUP" ] || return 0
	name=$(basename "$d")
	# An unmounted stick leaves an empty mount-point directory on the SD card: copying
	# there "succeeds" but protects nothing. Refuse and log FAIL (raises the alert).
	case $BACKUP in
	*:*) ;;
	*)
		if [ ! -d "$BACKUP" ]; then
			echo "$(now_iso) FAIL $BACKUP is missing ($(since))" >> "$d/backup.log"
			return 1
		fi
		if [ "${BACKUP_SAME_DISK_OK:-0}" != 1 ] &&
		   [ "$(stat -c %d "$BACKUP")" = "$(stat -c %d "$LOGDIR")" ]; then
			echo "$(now_iso) FAIL $BACKUP is on the log disk: stick not mounted? ($(since))" >> "$d/backup.log"
			return 1
		fi ;;
	esac
	if command -v rsync >/dev/null; then
		rsync -a "$d" "$BACKUP/" || rc=$?
		rsync -a "$LOGDIR/" "$BACKUP/$name-plog-live/" || rc=$?
		[ -f "$d.tar.gz" ] && { rsync -a "$d.tar.gz" "$BACKUP/" || rc=$?; }
	else
		cp -a "$d" "$BACKUP/" || rc=$?
		mkdir -p "$BACKUP/$name-plog-live" && cp -a "$LOGDIR/." "$BACKUP/$name-plog-live/" || rc=$?
		[ -f "$d.tar.gz" ] && { cp -a "$d.tar.gz" "$BACKUP/" || rc=$?; }
	fi
	[ -d "$BACKUP" ] && sync -f "$BACKUP" 2>/dev/null  # a USB stick may be pulled right after
	if [ "$rc" = 0 ]; then
		echo "$(now_iso) OK $BACKUP ($(since))" >> "$d/backup.log"
	else
		echo "$(now_iso) FAIL rc=$rc $BACKUP ($(since))" >> "$d/backup.log"
	fi
	return "$rc"
}

backup_loop() {  # $1 = run dir
	while :; do
		sleep "$BACKUP_EVERY"
		backup_now "$1"
	done
}

# ---------------------------------------------------------------- recording
health_loop() {  # $1 = run dir, $2 = resume; one row (and the alert checks) a minute
	local d=$1 t temp thr svc restarts seg age free first=${2:-}
	ALERT_DIR=$d
	while :; do
		t=$(date +%s)
		temp=""
		[ -r /sys/class/thermal/thermal_zone0/temp ] &&
			temp=$(awk '{ printf "%.1f", $1 / 1000 }' /sys/class/thermal/thermal_zone0/temp)
		thr=""
		command -v vcgencmd >/dev/null && thr=$(vcgencmd get_throttled 2>/dev/null | cut -d= -f2)
		svc=n/a
		[ -n "$UNIT" ] && svc=$(systemctl is-active "$UNIT" 2>/dev/null)
		restarts=$(grep -c 'plant-supervisor: RESTART ' "$d/journal.log" 2>/dev/null)
		printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$t" "$(date -d "@$t" +%Y-%m-%dT%H:%M:%S%z)" \
			"$(du -sb "$LOGDIR" 2>/dev/null | cut -f1)" \
			"$(df -Pk "$LOGDIR" 2>/dev/null | awk 'NR == 2 { print $4 }')" \
			"$temp" "$thr" "$(cut -d' ' -f1 /proc/loadavg)" "${restarts:-0}" "$svc" \
			"$(( t - START ))" "$(el_fmt $(( t - START )))" >> "$d/health.csv"

		# alerts
		seg=$(ls -t "$LOGDIR"/seg-*.plog 2>/dev/null | head -1)
		age=$(( t - $( [ -n "$seg" ] && stat -c %Y "$seg" || echo 0 ) ))
		alert_state no_data "$([ "$age" -gt "$STALE_S" ] && echo 1 || echo 0)" \
			"no new record for $age s (one every 10 s expected)"
		[ -n "$UNIT" ] && alert_state service "$([ "$svc" != active ] && echo 1 || echo 0)" "$UNIT is $svc"
		alert_state backup "$(tail -1 "$d/backup.log" 2>/dev/null | grep -q ' FAIL ' && echo 1 || echo 0)" \
			"backup failed: $(tail -1 "$d/backup.log" 2>/dev/null | sed 's/ ([0-9-]*h [0-9]*m)$//' | cut -c1-120)"
		free=$(df -Pk "$LOGDIR" 2>/dev/null | awk 'NR == 2 { print $4 }')
		alert_state disk "$([ "${free:-0}" -lt 512000 ] && echo 1 || echo 0)" "only $(( ${free:-0} / 1024 )) MB free on the log disk"
		alert_state hot "$([ -n "$temp" ] && [ "${temp%.*}" -ge 80 ] && echo 1 || echo 0)" "CPU at $temp C"
		alert_state throttled "$([ -n "$thr" ] && [ "$thr" != 0x0 ] && echo 1 || echo 0)" "get_throttled=$thr (under-voltage or heat)"
		# after a resume, the first pass only counts what is already there
		alert_count fatal "$d/journal.log" "$DAEMON_FATAL" "daemon GIVE_UP / storage fault" $first
		alert_count faults "$d/journal.log" "RESTART |${DAEMON_FAULTS// /|}" "daemon fault line(s)" $first
		alert_count k_fatal "$d/kernel.log" "$KERNEL_FATAL" "kernel storage/memory error" $first
		alert_count k_uv "$d/kernel.log" "$KERNEL_UV" "under-voltage" $first
		if [ -n "${PICO_PORT:-}" ]; then
			alert_count k_usb "$d/kernel.log" "$(usb_regex)" "Pico USB disconnect (usb $PICO_PORT)" $first
		else
			alert_count k_usb "$d/kernel.log" "$KERNEL_USB" "USB disconnect (the Pico?)" $first
		fi
		alert_count k_hot "$d/kernel.log" "$KERNEL_HOT" "overheating/throttling" $first
		first=""
		printf '%s\n' "${ALERT_ON[@]}" | grep . > "$d/alerts.active"
		sleep "$HEALTH_EVERY"
	done
}

kill_tree() {  # $1 = pid; the parent first, so a loop can't start a new child
	local c kids
	kids=$(pgrep -P "$1" 2>/dev/null)
	kill -TERM "$1" 2>/dev/null
	for c in $kids; do
		kill_tree "$c"
	done
}

# $1 = run dir. $2 = suspend: a signal pauses the run (the unit: a shutdown must not
# end the soak) instead of finishing it (foreground run: Ctrl-C ends it early).
record() {
	local d=$1 on_signal=${2:-finish} pids=() since="" from=+1 sig=0 resumed=
	. "$d/config"
	echo $$ > "$d/recorder.pid"
	trap 'sig=1' TERM INT HUP

	if [ -e "$d/started" ]; then
		echo "$(now_iso) ### recorder resumed (boot_id $(cat /proc/sys/kernel/random/boot_id)) ($(since))" >> "$d/faults.log"
		since="--since=now"   # the downtime's lines come back in journal-full.log
		from=0                # -L: don't copy the file's old lines a second time
		resumed=baseline      # alerts: don't raise again for lines from before
	else
		touch "$d/started"
		since="--since=@$START"
	fi
	if [ -n "$UNIT" ]; then
		( linebuf journalctl -u "$UNIT" -f -o short-iso-precise --no-pager $since 2>&1 |
			add_elapsed >> "$d/journal.log" ) &
	else
		( linebuf tail -n "$from" -F "$LOGFILE" 2>/dev/null | add_elapsed >> "$d/journal.log" ) &
	fi
	pids+=($!)
	if command -v pidstat >/dev/null; then
		# -C matches the command name, so restarted daemons (new pids) are picked up too.
		# -p ALL: also list processes that were idle in the interval (pidstat hides
		# those by default, and the sampler is idle most of the time).
		( S_TIME_FORMAT=ISO linebuf pidstat -u -r -h -p ALL -C 'plant-' 10 2>&1 |
			add_elapsed >> "$d/pidstat.log" ) &
		pids+=($!)
	fi
	if [ -n "$UNIT" ]; then
		# Kernel messages: under-voltage, SD card errors, USB (Pico) disconnects, heat.
		# _TRANSPORT=kernel rather than -k, which would mean this boot only.
		( linebuf journalctl _TRANSPORT=kernel -f -o short-iso-precise --no-pager $since 2>&1 |
			add_elapsed >> "$d/kernel.log" ) &
		pids+=($!)
	fi
	health_loop "$d" $resumed &
	pids+=($!)
	if [ -n "$BACKUP" ]; then
		backup_loop "$d" &
		pids+=($!)
	fi
	echo "${pids[*]}" > "$d/pids"

	while [ "$(date +%s)" -lt "$END" ] && [ ! -e "$d/stop" ] && [ "$sig" = 0 ]; do
		sleep 5
	done
	for p in "${pids[@]}"; do
		kill_tree "$p"
	done
	wait 2>/dev/null

	if [ "$sig" = 1 ] && [ ! -e "$d/stop" ]; then
		if [ "$on_signal" = suspend ]; then
			echo "$(now_iso) ### recorder paused by a signal (shutdown?); resumes at next start ($(since))" >> "$d/faults.log"
			backup_now "$d"
			exit 0
		fi
		touch "$d/stop"   # foreground Ctrl-C: end early, but still write everything
	fi
	finish "$d"
}

# ---------------------------------------------------------------- end of run
finish() {  # $1 = run dir; writes the CSVs, the verdict and the tarball
	local d=$1 end rc_dump expect aggs restarts verdict n
	. "$d/config"
	end=$(date +%s)

	if [ -n "$UNIT" ]; then
		journalctl -u "$UNIT" -o short-iso-precise --no-pager --since "@$START" --until "@$end" \
			> "$d/journal-full.log" 2>&1
		journalctl _TRANSPORT=kernel -o short-iso-precise --no-pager --since "@$START" --until "@$end" \
			> "$d/kernel-full.log" 2>&1
	fi
	rm -rf "$d/plog"
	cp -a "$LOGDIR" "$d/plog"
	"$PLOG_COUNT" "$d/plog" > "$d/plog_count.txt" 2>&1
	cat "$d/clock-history.log" "$d/journal.log" ${UNIT:+"$d/journal-full.log"} > "$d/.clock"
	"$PLOG_DUMP" -f "$START_SEQ" -t "$START" -j "$d/.clock" "$d/plog" > "$d/readings.csv" 2> "$d/plog_dump.txt"
	rc_dump=$?
	rm -f "$d/.clock"

	aggs=$(sed -n 's/.* aggs=\([0-9]*\).*/\1/p' "$d/plog_dump.txt" | tail -1)
	expect=$(( (end - START) / 10 ))
	restarts=$(grep -c 'plant-supervisor: RESTART ' "$d/journal.log")
	{
		echo "elapsed_s=$(( end - START )) ($(el_fmt $(( end - START )))) planned_s=$DUR stopped_early=$([ -e "$d/stop" ] && echo yes || echo no)"
		if [ "$rc_dump" = 0 ]; then echo "PASS no seq jumps, gap records or bad records (plog_dump exit 0)"
		else echo "FAIL plog_dump exit $rc_dump: $(tail -1 "$d/plog_dump.txt")"; fi
		if [ "$restarts" = 0 ]; then echo "PASS no RESTART lines"
		else echo "FAIL $restarts RESTART line(s) (expected after a deliberate kill or power pull: see faults.log)"; fi
		if [ "${aggs:-0}" -ge $(( expect * 99 / 100 )) ]; then echo "PASS aggregates ${aggs:-0} >= 99 % of $expect"
		else echo "FAIL aggregates ${aggs:-0} < 99 % of $expect expected"; fi
		quality "$d"
		n=$(grep -c '### ALERT ' "$d/faults.log")
		[ "$n" -gt 0 ] && echo "NOTE $n alert(s) raised during the run (faults.log)"
		if grep -q 'recorder paused' "$d/faults.log"; then
			echo "NOTE the recorder was paused at least once (faults.log); journal-full.log covers the pause"
		fi
	} > "$d/verdict.txt"
	if grep -q '^FAIL' "$d/verdict.txt"; then verdict=FAIL; else verdict=PASS; fi
	echo "VERDICT $verdict" >> "$d/verdict.txt"
	echo "end: $(now_iso) (epoch $end, $(el_fmt $(( end - START ))) after the start)   verdict: $verdict" >> "$d/meta.txt"
	touch "$d/done"
	tar czf "$d.tar.gz" -C "$(dirname "$d")" "$(basename "$d")" ||
		echo "tar failed" >> "$d/verdict.txt"
	sync
	backup_now "$d" || echo "final backup FAILED: copy $d.tar.gz by hand" >> "$d/verdict.txt"
	# The run is over: don't start the recorder again at the next boot.
	have_unit && systemctl disable "$SOAK_UNIT" >/dev/null 2>&1
	[ "$verdict" = PASS ]
}

launch() {  # starts or resumes the recorder for the current run
	if have_unit; then
		systemctl enable "$SOAK_UNIT" >/dev/null 2>&1 || die "systemctl enable $SOAK_UNIT failed"
		systemctl restart "$SOAK_UNIT" || die "systemctl restart $SOAK_UNIT failed"
		echo "soak.sh: recorder running as $SOAK_UNIT (restarts on failure, resumes after a reboot)"
	else
		warn "$SOAK_UNIT not installed (scripts/install.sh): the recorder survives logout but NOT a reboot"
		setsid nohup "$SELF" _record "$1" >> "$1/recorder.err" 2>&1 < /dev/null &
	fi
}

# ---------------------------------------------------------------- commands
cmd=${1:-start}
[ $# -gt 0 ] && shift
case $cmd in
preflight)
	logdir=$STATE/log unit=plantmon backup="" dur=172800
	OPTIND=1
	while getopts "d:l:b:u:" opt; do
		case $opt in
		d) dur=$(parse_dur "$OPTARG") || die "bad duration: $OPTARG" ;;
		l) logdir=$OPTARG ;;
		b) backup=$OPTARG ;;
		u) unit=$OPTARG ;;
		*) die "usage: soak.sh preflight [-d DUR] [-l LOGDIR] [-b BACKUP] [-u UNIT]" ;;
		esac
	done
	PLOG_COUNT=$(find_bin plog_count) || PLOG_COUNT=""
	PLOG_DUMP=$(find_bin plog_dump) || PLOG_DUMP=""
	preflight_checks "$unit" "$logdir" "$backup" "$dur"
	;;
_quality)   # re-check a run dir's data (testing): soak.sh _quality <run dir>
	quality "$1"
	;;
start)
	prepare "$@"
	launch "$RUN_DIR"
	echo "soak.sh: recording into $RUN_DIR"
	echo "  ends: $(sed -n 's/.*  end: //p' "$RUN_DIR/meta.txt")"
	echo "  status: soak.sh status   fault: soak.sh note \"...\"   end early: soak.sh stop"
	;;
run)
	prepare "$@"
	echo "soak.sh: recording into $RUN_DIR (foreground)"
	record "$RUN_DIR" finish
	rc=$?
	cat "$RUN_DIR/verdict.txt"
	exit $rc
	;;
_record)    # no unit: started by launch
	record "$1" finish
	;;
_service)   # ExecStart of plantmon-soak.service
	[ -L "$CUR" ] || { echo "no current soak; nothing to record"; exit 0; }
	d=$(readlink -f "$CUR")
	[ -e "$d/done" ] && { echo "$d is finished; nothing to record"; exit 0; }
	recorder_alive "$d" && [ "$(cat "$d/recorder.pid")" != $$ ] &&
		die "another recorder is running for $d"
	record "$d" suspend
	;;
resume)
	d=$(cur_dir)
	[ -e "$d/done" ] && die "$d is already finished"
	recorder_alive "$d" && die "the recorder for $d is still running"
	launch "$d"
	echo "soak.sh: resumed $d"
	;;
backup)
	d=$(cur_dir)
	backup_now "$d" && tail -1 "$d/backup.log" || { tail -1 "$d/backup.log"; exit 1; }
	;;
note)
	[ $# -gt 0 ] || die "usage: soak.sh note TEXT"
	d=$(cur_dir)
	. "$d/config"
	echo "$(now_iso) ### $* ($(since))" >> "$d/faults.log"
	logger -t "$NOTE_TAG" "### $* ($(since))" 2>/dev/null || true
	tail -1 "$d/faults.log"
	;;
status)
	d=$(cur_dir)
	. "$d/config"
	n=$(date +%s)
	echo "run dir: $d"
	if [ -e "$d/done" ]; then
		echo "finished"; cat "$d/verdict.txt"; exit 0
	fi
	echo "recorder: $(recorder_alive "$d" && echo running || echo 'NOT RUNNING (soak.sh resume)')" \
	     "$(have_unit && echo "($SOAK_UNIT: $(systemctl is-active "$SOAK_UNIT"))")"
	echo "elapsed: $(el_fmt $(( n - START )))   left: $(el_fmt $(( END - n )))"
	last=$(tail -1 "$d/health.csv")
	case $last in
	epoch*) echo "no health row yet" ;;
	*) echo "last health row ($(( n - ${last%%,*} )) s ago): $last" ;;
	esac
	echo "restarts so far: $(grep -c 'plant-supervisor: RESTART ' "$d/journal.log" 2>/dev/null)"
	if [ -s "$d/alerts.active" ]; then
		echo "ALERTS ACTIVE:"; sed 's/^/  ! /' "$d/alerts.active"
	else
		echo "alerts active: none ($(grep -c '### ALERT ' "$d/faults.log") raised so far)"
	fi
	echo "last backup: $(tail -1 "$d/backup.log" 2>/dev/null || true)${BACKUP:+ (every $BACKUP_EVERY s to $BACKUP)}"
	echo "files:"; du -sh "$d"/*.log "$d"/*.csv 2>/dev/null | sed 's/^/  /'
	[ -s "$d/faults.log" ] && { echo "faults:"; sed 's/^/  /' "$d/faults.log"; }
	;;
stop)
	d=$(cur_dir)
	[ -e "$d/done" ] && die "$d is already finished"
	touch "$d/stop"
	if ! recorder_alive "$d"; then
		echo "soak.sh: recorder not running; finishing here"
		finish "$d"; cat "$d/verdict.txt"; exit
	fi
	for _ in $(seq 180); do
		[ -e "$d/done" ] && [ -e "$d.tar.gz" ] && ! recorder_alive "$d" && break
		sleep 1
	done
	[ -e "$d/done" ] && cat "$d/verdict.txt" || die "recorder did not finish within 180 s"
	;;
*)
	die "unknown command '$cmd' (preflight | start | run | note | status | stop | resume | backup)"
	;;
esac
