#!/bin/bash
# Eval #4 hand run [SYNTH + FAKE]: real supervisor + store + sampler -S + plant-ui -n,
# kill -9 / SIGSTOP each child, every stderr line stamped with wall ms.
set -u
P=/s/bach/c/under/C836989378/CS-370-repo-plant-senser/plantmon
B=$P/build/bin; W=$P/ui/web
D=$(dirname "$0")/trial4
rm -rf "$D"; mkdir -p "$D/log"; cd "$D" || exit 1
sqlite3 -bail plants.db < $P/data/schema.sql > /dev/null
sqlite3 -bail plants.db < $P/data/species_seed.sql
sqlite3 -bail plants.db "INSERT INTO plant(name, species_id, channel)
  VALUES ('My pot', (SELECT id FROM species WHERE name='pothos'), 0);
  INSERT INTO calibration(channel, raw_dry, raw_wet) VALUES (0, 20000, 10000);"

stamp() { while IFS= read -r l; do printf '%s %s\n' "$(date +%T.%3N)" "$l"; done; }
note()  { echo "$(date +%T.%3N) ### $*" >> run.log; }

$B/fake_analyzer fa.sock water_soon+synth sleep:100000 ok+synth sleep:100000 ok+synth sleep:100000 ok+synth sleep:100000 > fa.log 2>&1 &
FA=$!
sleep 0.5
$B/plant-supervisor -W -r /ev4-ring \
  -c "plant-store $B/plant-store -d log -q /ev4-q -r /ev4-ring" \
  -c "plant-sampler $B/plant-sampler -S -c plants.db -r /ev4-ring" \
  -c "plant-ui $B/plant-ui -n -s fa.sock -l 127.0.0.1 -p 18080 -w $W" \
  2> >(stamp >> run.log) &
SUP=$!
sleep 25
child() { pgrep -P $SUP -f "$1" | head -1; }

for name in plant-store plant-sampler plant-ui; do
  pid=$(child "$B/$name"); note "kill -9 $name pid=$pid"; kill -9 "$pid"; sleep 20
done
pid=$(child "$B/plant-sampler"); note "kill -STOP plant-sampler pid=$pid"; kill -STOP "$pid"; sleep 20
pid=$(child "$B/plant-store");   note "kill -STOP plant-store pid=$pid";   kill -STOP "$pid"; sleep 20

note "kill -TERM supervisor"; kill -TERM $SUP; wait $SUP; note "supervisor exit=$?"
kill $FA 2>/dev/null; wait $FA 2>/dev/null
rm -f /dev/mqueue/ev4-q
$B/plog_count log > plog_count.txt 2>&1
