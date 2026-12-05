# plant-senser: team rules
 
Always-on monitor that tells a plant owner when a pot will need water, and why, from
the soil reading plus how fast the air is drying it, not from a fixed calendar.
 
## Project context
- User: anyone keeping plants alive without checking them daily. Example users (both
  M1 memos): Quinn's friend Kiara (20+ houseplants) and Larry's parents (flowers and
  peppers). One device watches one pot (M2 doc).
- Sensors: soil moisture + temperature/humidity, fused into one time-to-threshold
  forecast per species. Exact parts/buses (confirmed in the M2 doc):
  - Soil: Gikfun EK1940 capacitive probe -> ADS1115 ADC, I2C 0x48, polled single-shot
  - Air: BME280, I2C 0x76 (chip ID 0x60), temp + humidity (pressure not logged)
  - Bus: /dev/i2c-1 at 100 kHz, stock kernel driver
  - GPIO: button GPIO27 (input, edge events), LED GPIO17, relay GPIO22 (optional)
  - Watchdog: /dev/watchdog, 15 s timeout. Storage: microSD, ext4
- Menu mechanisms (Section 3.2): D storage + E multi-process, and only those.
  Ruled 2026-10-24: no custom kernel module, so A (char driver), B (threaded IRQ)
  and F (shm ring as a graded mechanism) are cut. The sampler uses stock i2c-dev
  (ioctl I2C_RDWR on /dev/i2c-1) and the GPIO chardev; ADS1115 ALERT/RDY is not wired.
- Target board: Raspberry Pi 5 (decided 2026-10-24). The M2 doc names Pi 4-era
  drivers (i2c-bcm2835, bcm2835_wdt); the Pi 5 routes I2C and GPIO through RP1, so
  confirm the real driver names from dmesg on the board before quoting them anywhere.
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

**Quinn Corey**
- storage (mechanism D): plantmon/store/, plantmon/include/crc32.[ch],
  plantmon/data/ (schema.sql, species_seed.sql), plantmon/system/90-plantmon-mqueue.conf
- capture: plantmon/sampler/
- supervision (mechanism E): plantmon/supervisor/, plantmon/systemd/
- interface: plantmon/ui/ (plant-ui.c incl. LED, plantctl.c, web/*)
- shared code and contracts: plantmon/include/ring.h, plantmon/include/heartbeat.[ch],
  plantmon/include/plantmon_uapi.h, plantmon/include/proto.h
- tests and evidence: plantmon/tests/, plantmon/eval/

**Larry Ornelas**
- analysis: plantmon/analyzer/
- plumbing: plantmon/config/plantmon.conf, plantmon/Makefile,
  plantmon/scripts/install.sh
- soak recording: plantmon/soak/ (soak.sh, plantmon-soak.service, plog_dump)
- Pico firmware: plantmon/pico/ (plant-pico.c, CMakeLists.txt, README.md)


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
- Commit or push only after the session owner says yes to that specific commit, shown
  with its message and green output. A plan step, "full speed ahead", "apply and run
  the tests", or a green build is not a yes.
- The agent edits CLAUDE.md only with explicit permission for that edit, shown first.
- Quizzes, when asked for: a mix of short open-ended and multiple choice. No code is
  written in the quiz turn.
 
 
