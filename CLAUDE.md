# plant-senser: team rules

<!-- TODO: one-line product description once the M1 memo is settled, e.g.
"Always-on monitor that tells <user> why their <plant/greenhouse> is struggling,
not just what the soil reading is." -->

## Project context
- User: TODO (named person/place from PROBLEM.md)
- Sensors: TODO (e.g., capacitive soil moisture via MCP3008/SPI + BME280/I2C)
- Menu mechanisms (Section 3.2): TODO (first guess, e.g., D storage + E multi-process)
- Target board: TODO (Pi 4 / Pi 5 / Zero 2 W)

## Commands
Planned targets; mark each as real once it exists.
- Build: `make`    Cross/deploy: `make deploy PI=pi@<host>`
- Tests: `make test`    Sanitizers: `make asan`    Valgrind: `make memcheck`
- Soak sanity: `make soakcheck` (1-hour miniature of the 48h run)
- A change is DONE only when build, test, and asan pass. Show the output.

## Hard constraints
- The PRODUCT makes no network calls except serving its own LAN interface.
  No LLM APIs, no cloud inference, no pretrained models. The intelligence
  in src/analysis/ is ours. This is a graded boundary.
- The device must work fully with the network cable unplugged.
- Every daemon must be supervisable: clean exit codes, no orphaned fds
  across restart, heartbeat within 60s of start.
- Every allocation checked; every syscall's error path handled and logged.
  The 48-hour soak is the test suite of last resort.
- Replayed or synthesized sensor data is labeled as such everywhere it
  appears (logs, reports, demo).
- NEVER weaken, skip, or delete a test to make the suite pass.

## Ownership
- Quinn Corey: capture pipeline, kernel-facing code (src/capture, src/drv)
- Larry Ornelas: storage layer, analysis engine (src/store, src/analysis)
<!-- Proposed split; confirm or swap before the M2 design doc. -->
- Session owner: each partner states "This is Quinn's session" or
  "This is Larry's session" at the start of every Claude Code session.
- Shared: supervisor, interface. The agent edits outside the current
  session owner's area only when told explicitly whose session this is.

## Style
- Systems core: C17, -Wall -Wextra -Werror, no VLAs.
  goto-cleanup for multi-resource functions.
- Python permitted only under tools/ and ui/. No graded mechanism may live there.
- Smallest diff that passes. Do not refactor unrelated code.

## Workflow
- Multi-file or algorithmic change: plan first, wait for approval.
- Hardware bugs: paste real evidence (dmesg, timing capture,
  /proc/interrupts). No fixes proposed from a verbal description.
- Commit only from a green state; message format "M<n>: <what>".
