#!/bin/bash
# Mechanism E comparison: what systemd Restart= alone does on kill -9 and SIGSTOP.
# Our side is measured by tests/test_supervisor (see EVALUATION.md #4).
# Off-Pi (systemd --user on the lab machine); the child is a stand-in, not a daemon.
# Usage (from plantmon/): eval/2026-12-04-mechE/run.sh   (~6.5 min). Output: out.txt
set -eu
cd "$(dirname "$0")"
U=plantmon-mechE-$$
N=5; WATCH=60
show() { systemctl --user show -p "$1" --value "$U"; }
now_ms() { date +%s%3N; }
cleanup() {
	systemctl --user kill -s CONT "$U" 2>/dev/null || true
	systemctl --user stop "$U" 2>/dev/null || true
	systemctl --user reset-failed "$U" 2>/dev/null || true
}
trap cleanup EXIT

{
echo "mechanism E comparison [off-Pi] [stand-in child: sleep infinity]"
echo "date $(date -Is)  host $(hostname)  $(systemctl --version | head -1)"
echo "unit: Restart=on-failure RestartSec=2s (as systemd/plantmon.service)"
systemd-run --user --unit "$U" -p Restart=on-failure -p RestartSec=2s \
	-p StartLimitIntervalSec=0 sleep infinity
sleep 1
echo; echo "kill -9: ms until systemd has a new MainPID"
for i in $(seq $N); do
	old=$(show MainPID); t0=$(now_ms); kill -KILL "$old"
	while :; do
		new=$(show MainPID)
		[ "$new" != "$old" ] && [ "$new" != 0 ] && break
		[ $(( $(now_ms) - t0 )) -gt 30000 ] && { new=TIMEOUT; break; }
		sleep 0.05
	done
	echo "  kill $i: old=$old new=$new restart_ms=$(( $(now_ms) - t0 ))"
	sleep 10
done
echo; echo "SIGSTOP: watched ${WATCH} s each; did systemd restart it?"
for i in $(seq $N); do
	pid=$(show MainPID); r0=$(show NRestarts); kill -STOP "$pid"
	sleep $WATCH
	state=$(awk '{print $3}' /proc/$pid/stat 2>/dev/null || echo GONE)
	echo "  stop $i: pid=$pid after ${WATCH}s: MainPID=$(show MainPID)" \
	     "NRestarts=$r0->$(show NRestarts) ActiveState=$(show ActiveState) proc_state=$state"
	kill -CONT "$pid" 2>/dev/null || true
done
} 2>&1 | tee out.txt
