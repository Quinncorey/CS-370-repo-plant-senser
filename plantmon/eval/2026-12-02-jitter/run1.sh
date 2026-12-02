#!/bin/bash
# Eval #1 off-Pi [SYNTH]: sampler tick intervals, idle vs all cores loaded.
# plant-store + plant-sampler -S -v (ring on, store draining), 600 s each phase.
# The sampler prints t=<CLOCK_MONOTONIC s.ms> tick=N on stdout for every tick.
set -u
P=/s/bach/c/under/C836989378/CS-370-repo-plant-senser/plantmon
B=$P/build/bin
DUR=${DUR:-600}
cd "$(dirname "$0")" || exit 1
rm -f plants.db
sqlite3 -bail plants.db < $P/data/schema.sql > /dev/null
sqlite3 -bail plants.db < $P/data/species_seed.sql
sqlite3 -bail plants.db "INSERT INTO plant(name, species_id, channel)
  VALUES ('My pot', (SELECT id FROM species WHERE name='pothos'), 0);
  INSERT INTO calibration(channel, raw_dry, raw_wet) VALUES (0, 20000, 10000);"

phase() {  # $1 = idle | loaded
  rm -rf log-$1; mkdir -p log-$1
  $B/plant-store -d log-$1 -q /ev1-q -r /ev1-ring 2> store-$1.err &
  local st=$!
  $B/plant-sampler -S -v -c plants.db -r /ev1-ring > ticks-$1.txt 2> sampler-$1.err &
  local sa=$!
  sleep "$DUR"
  kill -TERM $sa; wait $sa; echo "sampler-$1 exit=$?" >> phases.txt
  kill -TERM $st; wait $st; echo "store-$1 exit=$?" >> phases.txt
  rm -f /dev/mqueue/ev1-q /dev/shm/ev1-ring
}

: > phases.txt
echo "idle start $(date +%T) load: $(cut -d' ' -f1-3 /proc/loadavg)" >> phases.txt
phase idle
N=$(nproc); HOGS=()
for ((i = 0; i < N; i++)); do yes > /dev/null & HOGS+=($!); done
sleep 5
echo "loaded start $(date +%T) hogs=$N load: $(cut -d' ' -f1-3 /proc/loadavg)" >> phases.txt
phase loaded
echo "loaded end load: $(cut -d' ' -f1-3 /proc/loadavg)" >> phases.txt
kill "${HOGS[@]}"; wait "${HOGS[@]}" 2>/dev/null
echo "done $(date +%T)" >> phases.txt
