#!/bin/bash
# Mechanism D comparison: plog (bench_plog) vs SQLite (bench_sqlite), same records,
# same rate, same disk. SYNTH data, off-Pi unless run on the Pi's microSD.
# Usage (from plantmon/): eval/2026-12-04-mechD/run.sh [secs_per_policy]   default 600
# bench_sqlite is compiled here, not by make (the Makefile is Larry's; Quinn's OK
# 2026-12-04 to keep it out). Output: out.txt next to this script.
set -eu
SECS=${1:-600}
cd "$(dirname "$0")/../.."
OUT=eval/2026-12-04-mechD/out.txt
B=build/bin
BENCH_DIR=${BENCH_DIR:-/tmp/$USER-mechD}   # local disk; NOT an NFS home directory
mkdir -p "$BENCH_DIR"

make "$B/bench_plog"
cc -O2 -g -std=c17 -Wall -Wextra -Werror -Wvla -Iinclude -Istore \
   tests/bench_sqlite.c -lsqlite3 -o "$B/bench_sqlite"

{
  echo "mechanism D comparison [SYNTH data] [off-Pi unless the host says pi]"
  echo "date $(date -Is)  HEAD $(git rev-parse --short HEAD)  host $(hostname)  $(uname -m)"
  echo "disk: $(df -T "$BENCH_DIR" | tail -1 | awk '{print $1, $2}')"
  echo
  TMPDIR=$BENCH_DIR "$B/bench_plog"   -t "$SECS" -r 24
  echo
  TMPDIR=$BENCH_DIR "$B/bench_sqlite" -t "$SECS" -r 24
  echo
  TMPDIR=$BENCH_DIR "$B/bench_plog"   -K
  echo
  TMPDIR=$BENCH_DIR "$B/bench_sqlite" -K
} 2>&1 | tee "$OUT"
rmdir "$BENCH_DIR" 2>/dev/null || true
