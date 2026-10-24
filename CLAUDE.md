# plant-senser: team rules
 
<!-- TODO: one-line product description once the M1 memo is settled, e.g.
"Always-on monitor that tells <user> why their <plant/greenhouse> is struggling,
not just what the soil reading is." -->
 
## Project context
- User: TODO (memos name different users: Larry's parents, Quinn's friend Kiara; settle one)
- Sensors: soil moisture + temperature/humidity, fused into one time-to-threshold
  forecast per species. Exact parts/buses: TODO
- Menu mechanisms (Section 3.2): D storage + E multi-process, and only those.
  Ruled 2026-10-24: no custom kernel module, so A (char driver), B (threaded IRQ)
  and F (shm ring as a graded mechanism) are cut. The sampler uses stock i2c-dev
  (ioctl I2C_RDWR on /dev/i2c-1) and the GPIO chardev; ADS1115 ALERT/RDY is not wired.
- Target board: TODO (Pi 4 / Pi 5 / Zero 2 W)
## Architecture (all source lives under plantmon/)
i2c-dev + GPIO chardev -> sampler/plant-sampler.c -> (shm ring: 32 B 10 s aggregates,
64 slots) -> store/plant-store.c -> (mqueue, 8 B summary after each append)
-> analyzer/plant-analyzer.c -> (UDS push) -> ui/plant-ui.c (dashboard :8080 LAN-only + LED),
ui/plantctl.c
supervisor/plant-supervisor.c forks the 4 daemons (sampler, store, analyzer, ui).
Shared wire formats: include/plantmon_uapi.h, ring.h, proto.h. Schema: data/schema.sql.
 
## Commands
Planned targets; mark each as real once it exists. Run from plantmon/.
- Build: `make`    Install: `make install`    Deploy: `make deploy PI=pi@<host>`
- Tests: `make test`    Sanitizers: `make asan`    Valgrind: `make memcheck`
- Soak sanity: `make soakcheck` (1-hour miniature of the 48h run)
- A change is DONE only when build, test, and asan pass. Show the output.
## Hard constraints
- The PRODUCT makes no network calls except serving its own LAN interface.
  No LLM APIs, no cloud inference, no pretrained models. The intelligence
  in plantmon/analyzer/ is ours. This is a graded boundary.
- The device must work fully with the network cable unplugged.
- Every daemon must be supervisable: clean exit codes, no orphaned fds
  across restart, heartbeat within 60s of start (shared helper: include/heartbeat.[ch]).
- Every allocation checked; every syscall's error path handled and logged.
  The 48-hour soak is the test suite of last resort.
- Replayed or synthesized sensor data is labeled as such everywhere it
  appears (logs, reports, demo).
- NEVER weaken, skip, or delete a test to make the suite pass.
## Ownership
Ownership = first authorship and answerability at the defense, not exclusivity.
Both partners must be able to explain every subsystem.

**Claim-on-start** (ruled 2026-10-24, both partners). Nobody owns a subsystem until
they start it. To take one: add it under your name below, commit
"M<n>: claim <subsystem>", then start work. The claimer is the default expert.

**Quinn Corey**: (no claims yet)
**Larry Ornelas**: (no claims yet)

**Unclaimed subsystems**
- capture: plantmon/sampler/
- storage (mechanism D): plantmon/store/, plantmon/include/crc32.[ch]
- ring: plantmon/include/ring.h
- data: plantmon/data/ (schema.sql, species_seed.sql)
- analysis: plantmon/analyzer/, plantmon/include/proto.h
- supervision (mechanism E): plantmon/supervisor/, plantmon/systemd/
- interface: plantmon/ui/ (plant-ui.c incl. LED, plantctl.c, web/*)
- plumbing: plantmon/include/heartbeat.[ch], plantmon/include/plantmon_uapi.h,
  plantmon/config/plantmon.conf, plantmon/system/90-plantmon-mqueue.conf,
  plantmon/Makefile, plantmon/scripts/install.sh
- to remove (module cut, one commit both agree): plantmon/kernel/,
  plantmon/system/99-plantsense.rules, plantmon/system/plantsense.conf
**Cross-boundary contracts.** Changing any of these needs the other partner's
review in the same PR: plantmon_uapi.h, ring.h, proto.h, schema.sql.
 
**Session rules**
- Each partner states "This is Quinn's session" or "This is Larry's session"
  at the start of every Claude Code session.
- The agent edits outside the current session owner's claims only when told
  explicitly, and says so in the commit message.
- Review across the boundary: each partner reviews the other's work and logs
  at least one episode in PROMPTLOG.md.
## Style
- Systems core: C17, -Wall -Wextra -Werror, no VLAs.
  goto-cleanup for multi-resource functions.
- The interface layer (plantmon/ui/) may use any language, but no graded
  mechanism may live there.
- Smallest diff that passes. Do not refactor unrelated code.
## Workflow
- Multi-file or algorithmic change: plan first, wait for approval.
- Hardware bugs: paste real evidence (dmesg, timing capture,
  /proc/interrupts). No fixes proposed from a verbal description.
- Commit only from a green state; message format "M<n>: <what>".
- Ask for explicit permission before creating any git branch. Do not open PRs.
 
 
