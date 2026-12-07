#!/bin/bash
# 1 h full-pipeline run, REAL analyzer, SYNTH sampler, off-Pi (damascus).
# Usage: run.sh <seconds>   (run from this directory; socket paths stay short)
set -u
DUR=${1:-3600}
P=/s/bach/c/under/C836989378/CS-370-repo-plant-senser/plantmon
B=$P/build/bin; W=$P/ui/web
cd "$(dirname "$0")"
rm -rf log plants.db *.out *.log an.sock; mkdir -p log
sqlite3 -bail plants.db < $P/data/schema.sql > /dev/null
sqlite3 -bail plants.db < $P/data/species_seed.sql
sqlite3 -bail plants.db "
  INSERT INTO plant(name, species_id, channel)
    VALUES ('My pot', (SELECT id FROM species WHERE name='pothos'), 0);
  INSERT INTO calibration(channel, raw_dry, raw_wet) VALUES (0, 20000, 10000);"

echo "HEAD $(git -C $P rev-parse --short HEAD)  start $(date -Is)  dur ${DUR}s" > meta.out

$B/plant-supervisor -W -r /r1-ring \
  -c "plant-store $B/plant-store -d log -q /r1-q -r /r1-ring" \
  -c "plant-sampler $B/plant-sampler -S -c plants.db -r /r1-ring" \
  -c "plant-analyzer $B/plant-analyzer -d log -q /r1-q -s an.sock -c plants.db" \
  -c "plant-ui $B/plant-ui -n -s an.sock -l 127.0.0.1 -p 8090 -w $W" \
  2> run.log &
SUP=$!
echo "supervisor pid $SUP" >> meta.out
sleep 5

# SSE client: stamp each data line with CLOCK_MONOTONIC (same clock as BUTTON_PRESS ts_ns)
python3 -I -u -c '
import sys, time, urllib.request
r = urllib.request.urlopen("http://127.0.0.1:8090/events")
for raw in r:
    line = raw.decode(errors="replace").rstrip("\n")
    if line.startswith("data:"):
        print(time.monotonic_ns(), line[5:].strip(), flush=True)
' > sse.out 2> sse.err &
SSE=$!

KIDS=$(pgrep -P $SUP | paste -sd,)
echo "children $KIDS" >> meta.out
pidstat -u -r -h -p $SUP,$KIDS 10 $((DUR / 10)) > pidstat.out &
PS=$!

end=$(( $(date +%s) + DUR - 5 ))
while [ "$(date +%s)" -lt "$end" ]; do
  t=$(date +%s)
  for pid in $SUP ${KIDS//,/ }; do
    name=$(cat /proc/$pid/comm 2>/dev/null || echo GONE)
    fds=$(ls /proc/$pid/fd 2>/dev/null | wc -l)
    rss=$(awk '/VmRSS/ {print $2}' /proc/$pid/status 2>/dev/null)
    echo "$t $pid $name fds=$fds rss_kb=$rss"
  done >> sample.out
  if curl -s -m 5 http://127.0.0.1:8090/status.json > /dev/null; then
    echo "$t ok" >> status.out; else echo "$t FAIL" >> status.out; fi
  sleep 60
done

kill -TERM $SUP; wait $SUP; echo "supervisor exit $?" >> meta.out
kill $SSE $PS 2>/dev/null; wait
$B/plog_count log > plog_count.out 2>&1
rm -f /dev/mqueue/r1-q
echo "end $(date -Is)" >> meta.out
