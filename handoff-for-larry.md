# Handoff for Larry
From Quinn, 2026-11-19. Everything you need to pick up your part, in order.

> Status 2026-12-07: kept as a record. Sections 1-5 are done (analyzer A1-A6 merged
> 2026-12-02; Larry took the plumbing and soak recording; the proto.h decisions are
> answered in note-for-larry-proto.txt; reviews logged both ways in PROMPTLOG.md; the
> Pi 5 boots and the sensors are on a Pico 2 W, README). The 2026-12-09 deadline in
> section 6 no longer applies. What's left for Larry is in to_do.txt: "Larry (needs
> doing by Larry)", the ON-PI CHECKLIST, the PROMPTLOG modified-diff episode and
> REFLECTION-larry.md.
Nothing in your area (analyzer/, proto.h) has been edited; these are pointers.

## Where the project is
- Done off-Pi, `make test` + `make asan` green 26/26: plant-store, plant-sampler
  (`-S` synthesized, `-R` replay), plant-supervisor, plant-ui (dashboard + LED), plantctl.
- 1 h full pipeline under the real supervisor ran clean on 2026-11-19, with
  tests/fake_analyzer in the analyzer's place (FAKE + SYNTH data): README 5c.
- **Missing: plant-analyzer.** analyzer/plant-analyzer.c is the plan only. It's not
  in the Makefile and is commented out of systemd/plantmon.service.
- **Nothing has run on the Pi.** Your checklist: to_do.txt "ON-PI CHECKLIST FOR LARRY".

## 1. The analyzer, step by step
Before you start: claim it (CLAUDE.md "Unclaimed subsystems" -> your name, commit
"M5: claim analysis"). Each step below can be built and checked without the Pi.

**proto.h wins over the plan comment.** Three things in the plant-analyzer.c
header changed after it was written (ruling 3):
- input is the store's 8 B mq *doorbell*; read the records from the log yourself
  with plog_iter_* from your own cursor (not 10 s summaries from the sampler)
- records already hold soil as 0.01 % of range (no plantdb_moisture_pct)
- UDS is subscribe + push: SNAPSHOT on accept, PERIODIC per model pass, EVENT on
  state change (not request/reply)

| Step | What | Use | Check off-Pi |
|---|---|---|---|
| A1 | skeleton: flags, heartbeat, clean exit | heartbeat.h: hb_init(), hb_beat() at 1 Hz, EPIPE -> exit 0 | add it to the README step 5 supervisor command: BEAT0 < 60 s, SIGTERM -> `EXIT clean` |
| A2 | rebuild from the log, then follow the doorbell | store/plog.h plog_iter_open/next (-1 = skip, keep going); mq_open(PM_MQ_NAME, O_CREAT, depth 8, 8 B), timed receive so stop is noticed; take `-d logdir -q name` like plant-store | the store's `MQ_FULL` lines stop; after kill -9 + restart, `MODEL_RELOADED records=N` matches `plog_count log` |
| A3 | model + states, once a minute | numbers decided in the plan header (W 12 h, 3 h + 80 % valid, N 24 h, +10-point jump); skip PS_F_SOIL_INVALID; no watering call on a probe fault; PM_EV_BUTTON resets the fit; STATE log lines | replay README 5b's rec.csv at `-x 600`: the forecast lands inside the error bound you pick, the state follows the curve |
| A4 | UDS push | proto.h pm_status (160 B), PM_UDS_MAX_CLIENTS 4, MSG_DONTWAIT and drop on failure, OR the PS_F_* flags; take `-s path` for tests | `plantctl -s <sock>` and plant-ui against it; tests/fake_analyzer.c shows exactly what plant-ui already handles |
| A5 | SIGHUP reload, restart keeps the forecast | store/plantdb.h plantdb_load_profiles | PROFILE_LOAD_FAILED on a broken db, old profile kept |
| A6 | tests + Makefile (all, TESTS, asan, memcheck) | | `make test asan memcheck` green |

Suggestion, your call: keep the model a pure function in its own file
(analyzer/model.[ch]) so it can be unit-tested on made-up curves without sockets.
When A4 works, tell me and I'll uncomment the analyzer line in the systemd unit
(supervision is mine).

## 2. Decisions only you can make
All three are written up in to_do.txt "FOR LARRY" (proto.h detail in
note-for-larry-proto.txt). The UI follows whatever you pick.
1. Replay `mono_s`: recording time (today) or push time? `TODO(Larry)` in
   sampler/plant-sampler.c replayer().
2. eval #7 needs an EVENT push on a button press; proto.h only promises one on a
   state change.
3. Should a SNAPSHOT on reconnect clear the UI's "analyzer silent"? A hung model
   pass with a live socket would look recovered every 150 s.
Also open from the plan: relay in or out; how to measure forecast accuracy.

## 3. Plumbing
to_do.txt says "L drafts, Q reviews" for the Makefile install/deploy/soakcheck,
install.sh and plantmon.conf. I started it on 11-07 and stopped so I wouldn't take
it from you. Do you want it, or can I take it?

## 4. Reviews (course requirement)
Review three PROMPTLOG.md episodes from my sessions (lines 1, 27, 88) and log one
of your own reviewing my work. I'll review your analyzer.

## 5. The Pi
What's wrong with the board? Even a dmesg paste helps. Once it boots,
the on-Pi checklist in to_do.txt is ordered.

## 6. Timeline
If I don't hear back by **2026-12-09**, I'll claim the analyzer (and the plumbing) so
we have a working product to submit. You would still review it, and we both have
to explain every subsystem at the defense.
