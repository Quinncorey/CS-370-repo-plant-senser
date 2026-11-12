# plant-senser: reflection

Skeleton drafted 2026-11-10 in Quinn's session. The sections marked
"Facts" are taken from the repository (commits, to_do.txt, DESIGN.md,
EVALUATION.md, PROMPTLOG.md). Each partner's own section is written by that
partner, in their own words; nothing there is written by Claude.

## 1. What we set out to build, and what exists
Facts (as of 2026-11-10; update before submission):
- Goal (PROBLEM.md): a per-pot device that forecasts when the soil will hit
  its plant's threshold, from soil moisture plus how fast the air is drying it.
- Built and tested on the lab machine with synthesized data: plant-store
  (mechanism D), plant-sampler, plant-supervisor (mechanism E), plant-ui with
  the LED, plantctl. make test / make asan: 23/23.
- Not built: plant-analyzer (the forecast), make install / deploy / soakcheck,
  plantmon.conf contents, replay mode.
- Not run on the Raspberry Pi: anything. The 48 h soak and the evaluation
  targets in EVALUATION.md are pending.
- [Update at submission: what changed after this date.]

## 2. What changed since the M2 design, and why
Facts: the rulings of 2026-10-24 (to_do.txt, "Where the M2 doc contradicts
itself"; DESIGN.md changelog):
1. Custom kernel module cut; only mechanisms D and E are claimed.
   Why: too complex for the time left; a custom module on a Pi 5 we hadn't
   brought up yet was more risk than we could finish and test before M4.
2. Data path follows the diagram: sampler -> ring -> store -> queue ->
   analyzer, so the analyzer only sees records already on disk.
3. Ring records became 32 B 10 s aggregates, 64 slots (not 1024 x 16 B).
4. Interface: dashboard + plantctl + LED (the M1 small screen became stretch).
5. Ownership: claim-on-start instead of a fixed split.
   Why: we didn't know each other's experience or availability well enough
   to split the work up front, so each partner takes a subsystem when they
   start working on it.
6. Storage text rewritten to the plog as built (CRC32 + sequence numbers,
   fsync once a minute, truncate at the first bad record).
Also: target board fixed as the Pi 5 (2026-10-24); the relay made optional.
What we think of these changes now: [both]

## 3. How we used Claude Code
Facts:
- Rules we set for it (CLAUDE.md): plan first and wait for approval on any
  multi-file change; code shown in small chunks before it is written; the
  partner commits, never Claude; no fixes for hardware bugs without real
  evidence; no network or AI calls in the product.
- Episodes are in PROMPTLOG.md (5 so far), including plans revised during
  coding and one plan where Claude was wrong (2026-10-28: its plan called the
  store's exit-on-EAGAIN a bug "against proto.h", when it was Quinn's own
  ruling from 2026-10-24; Claude hadn't checked the log and reversed a ruling
  without saying so).
- Hostile reviews of our own to-do list and project state (2026-10-28,
  2026-11-10).
- Transcripts: transcripts/quinn (M1-M5), transcripts/larry (M1-M3).
What worked, what didn't, and where we overruled it: [each partner, below]

## 4. What we haven't proven
Facts (EVALUATION.md): every target is either "Not yet run" or has only
lab-machine evidence on synthesized or fake data. Specifically unproven:
real sensor accuracy and calibration, real power cuts on the microSD, the
watchdog reset on the Pi 5, button-to-dashboard latency, the forecast itself.
[Update after the soak.]

## 5. Quinn
[Quinn writes this. Prompts, delete when done:
- What you built and the hardest bug or decision in it.
- One thing Claude got wrong that you caught, and how you caught it.
- What you'd do differently on the team side (the M1 memo named
  coordination as the biggest risk).
- What you learned about systems programming that you didn't know in
  September.]

## 6. Larry
[Larry writes this. Same prompts.]

## 7. If we did it again
[Both, together: two or three concrete changes.]
