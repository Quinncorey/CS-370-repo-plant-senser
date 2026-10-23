# plant-senser: team rules
 
<!-- TODO: one-line product description once the M1 memo is settled, e.g.
"Always-on monitor that tells <user> why their <plant/greenhouse> is struggling,
not just what the soil reading is." -->
 
## Project context
- User: TODO (memos name different users: Larry's parents, Quinn's friend Kiara; settle one)
- Sensors: soil moisture + temperature/humidity, fused into one time-to-threshold
  forecast per species. Exact parts/buses: TODO
- Menu mechanisms (Section 3.2): D storage + E multi-process (committed in memos).
  The scaffold also contains A (char driver), B (threaded IRQ), F (shm ring);
  keep them only if we measure them.
- Target board: TODO (Pi 4 / Pi 5 / Zero 2 W)
## Architecture (all source lives under plantmon/)
kernel/plantsense.c -> sampler/plant-sampler.c -> (shm ring) -> store/plant-store.c
sampler -> (mqueue) -> analyzer/plant-analyzer.c -> (UDS) -> ui/plant-ui.c, ui/plantctl.c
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
Both partners must be able to explain everything in their own columns.
 
**Quinn Corey** 
**Larry Ornelas**
**Shared, one default expert each** (both must be able to explain it)
- plantmon/include/heartbeat.[ch]: Larry drafts (supervisor consumes it)
- plantmon/config/plantmon.conf, plantmon/system/90-plantmon-mqueue.conf: Larry drafts
- plantmon/Makefile, plantmon/scripts/install.sh: Larry drafts, Quinn reviews
 (mechanisms D, E): storage, analysis, supervision
- plantmon/store/, plantmon/include/crc32.[ch]
- plantmon/data/ (schema.sql, species_seed.sql)
- plantmon/analyzer/, plantmon/include/proto.h
- plantmon/supervisor/
- plantmon/systemd/ (plantmon.service, plantmon.tmpfiles.conf)
(mechanisms A, B, F): kernel and capture side, plus the interface
- plantmon/kernel/ (plantsense.c, Makefile, plantsense-overlay.dts)
- plantmon/include/plantmon_uapi.h, plantmon/include/ring.h
- plantmon/sampler/
- plantmon/system/99-plantsense.rules, plantmon/system/plantsense.conf
- plantmon/ui/ (plant-ui.c, plantctl.c, web/*)
**Cross-boundary contracts.** Changing any of these needs the other partner's
review in the same PR: plantmon_uapi.h, ring.h, proto.h, schema.sql.
 
**Session rules**
- Each partner states "This is Quinn's session" or "This is Larry's session"
  at the start of every Claude Code session.
- The agent edits outside the current session owner's area only when told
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
## other
- let add a rule you need explicit permishion to make git branches please as it has been causeing issues with git and you making PR's has been more of a pain then helpful
# other
- let add a rule you need explicit permishion to make git branches please as it has been causeing issues with git and you making PR's has been more of a pain then helpful
 
 
