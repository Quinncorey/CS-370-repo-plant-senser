# plant-senser: reflection (Quinn Corey)

One page, written by Quinn in Quinn's own words; nothing in "My reflection" is
written by Claude. Larry's page is REFLECTION-larry.md. Split from the shared
REFLECTION.md on 2026-12-02 (Quinn's session).

## My reflection
[Quinn writes this. Prompts, delete when done:
- i built most of the back end work and the hardest bug to find was a huge issue with the sampler -> ring -> store -> queue ->
   analyzer chain were I didn't feel it was working right and then the watchdog to make it work right. 
- claude kept trying to make me rewrite the whole crash loop restart cought on october 28th and the reasion as due tp the lead to claude to not reveiwing the base or the rules so i had to force it to comple to the rule
- I would have kept us better on track as the devission of labor and 2 weeks of no work early on bit us later for the reason of having to work on the final week and miss 1 point at the point 2. 
- What you learned about systems programming that you didn't know in
  September.
- 1) the 
- 2) 
- 3)


---

## Notes to write from (facts from the repo; delete before submission)

What exists (as of 2026-12-02; update at submission):
- Goal (PROBLEM.md): a per-pot device that forecasts when the soil will hit
  its plant's threshold, from soil moisture plus how fast the air is drying it.
- Built and tested on the lab machine with synthesized data: plant-store
  (mechanism D), plant-sampler (incl. replay mode -R), plant-supervisor
  (mechanism E), plant-ui with the LED, plantctl. make test / make asan: 26/26
  (2026-11-19). 1 h pipeline run under the supervisor passed [FAKE + SYNTH].
- Not built yet: plant-analyzer (Larry, due 2026-12-09), make install /
  deploy / soakcheck, plantmon.conf contents.
- The Pi 5 works with both sensors (Larry, 2026-12-02). Our daemons have not
  run on it yet; the 48 h soak and the EVALUATION.md targets are pending.

What changed since the M2 design, and why (rulings of 2026-10-24; DESIGN.md
changelog):
1. Custom kernel module cut; only mechanisms D and E are claimed. Why: a
   custom module on a Pi 5 we hadn't brought up was more risk than we could
   finish and test before M4.
2. Data path follows the diagram: sampler -> ring -> store -> queue ->
   analyzer, so the analyzer only sees records already on disk.
3. Ring records became 32 B 10 s aggregates, 64 slots (not 1024 x 16 B).
4. Interface: dashboard + plantctl + LED (the M1 small screen became stretch).
5. Ownership: claim-on-start instead of a fixed split. Why: we didn't know
   each other's experience or availability well enough to split up front.
6. Storage text rewritten to the plog as built (CRC32 + sequence numbers,
   fsync once a minute, truncate at the first bad record).
Also: target board fixed as the Pi 5; the relay made optional.

How we used Claude Code:
- Rules (CLAUDE.md): plan first and wait for approval on multi-file changes;
  code in small chunks before it is written; the partner commits, never
  Claude; no hardware fixes without real evidence; no network or AI calls in
  the product.
- PROMPTLOG.md (7 Quinn episodes), incl. one where Claude was wrong
  (2026-10-28: its plan called the store's exit-on-EAGAIN a bug "against
  proto.h" when it was Quinn's own 2026-10-24 ruling; it reversed a ruling
  without checking the log or saying so).
- Hostile reviews of our own to-do list and project state (2026-10-28,
  2026-11-10).

What we haven't proven (EVALUATION.md; update after the soak): real sensor
accuracy and calibration, real power cuts on the microSD, the watchdog reset
on the Pi 5, button-to-dashboard latency, the forecast itself.
