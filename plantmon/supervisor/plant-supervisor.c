/* plant-supervisor.c: fork/exec the 4 daemons, watch pids and heartbeats, restart after 5 s silence, pet watchdog every 10 s
 *
 * PLAN (not implemented yet). Owner: Larry (plan drafted in Quinn's session, at Quinn's
 * request). Menu mechanism E (multi-process with supervision), backed by the hardware
 * watchdog (bcm2835_wdt).
 *
 * Children, in start order (each one's consumer must be ready before it starts):
 *   plant-store     makes the log ready before the analyzer rebuilds from it
 *   plant-sampler   creates the shm ring (the store attaches; it retries until it exists)
 *   plant-analyzer  needs the mq + log
 *   plant-ui        needs the analyzer socket
 *
 * Starting one child:
 *   socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC) -> keep one end, the child gets
 *   the other. In the child after fork: clear CLOEXEC on its end only, setenv
 *   PLANTMON_HB_FD=<n>, reset signal mask/handlers, execv. The parent closes the child's
 *   end at once. Every other fd the supervisor owns is CLOEXEC, so nothing leaks into a
 *   child or survives a restart (CLAUDE.md: no orphaned fds).
 *
 * Main loop: one poll() over all heartbeat fds + a signalfd (SIGCHLD, SIGTERM, SIGINT),
 * timeout 1 s.
 *   heartbeat   read struct hb_msg; check HB_MAGIC and pid == the child's pid; record
 *               the last-beat time (CLOCK_MONOTONIC, never wall time: there's no RTC).
 *   silent 5 s  SIGTERM, wait up to 2 s, then SIGKILL; reap; restart.
 *               RESTART <name> reason=heartbeat
 *   SIGCHLD     waitpid(WNOHANG) loop; log the exit status or signal; restart.
 *               RESTART <name> reason=exit status=N | reason=signal sig=N
 *   no beat within 60 s of start counts as a failure (CLAUDE.md heartbeat rule).
 *   backoff     restarts of the same child: 0, 1, 2, 4, 8, 16 s, then capped at 30 s;
 *               reset after 5 min of good health, so a crash loop doesn't spin the CPU.
 *               The 0 s first restart keeps eval #4 (restart within 6 s).
 *   give up     10 failures of one child within 10 min -> log GIVE_UP <name>, then one
 *               attempt every 10 min (never abandoned: the device runs unattended). The
 *               other children keep running; the UI already shows a fault when the
 *               analyzer goes silent or data goes stale. No reboot for child failures:
 *               a reboot loop adds SD writes and fixes nothing. The hardware watchdog
 *               only fires if the supervisor itself hangs.
 *
 * Watchdog: open /dev/watchdog, set a 15 s timeout (WDIOC_SETTIMEOUT), write every 10 s
 * from the main loop only. If the loop itself hangs, the petting stops and the board
 * resets. That covers the "supervisor hangs" row in DESIGN.md. Log the reset reason on
 * boot if WDIOC_GETBOOTSTATUS reports one.
 *
 * Shutdown (SIGTERM from systemd): SIGTERM the children in reverse start order (ui first,
 * store last so it can flush), wait up to 5 s each, SIGKILL any left, reap all, write 'V'
 * to the watchdog and close it (magic close, so a clean stop doesn't reboot the board),
 * exit 0.
 * Exit codes: 0 clean, 1 startup failure (can't open the watchdog, can't exec a child).
 *
 * DECIDED (2026-10-24, Quinn's session; Larry confirms in review): backoff and give-up
 * as above. Hardware watchdog only; systemd WatchdogSec/sd_notify is not used.
 *
 * TODO decide:
 *  - binary paths and flags (plantmon.conf) and passing -S/replay mode through to children
 *  - off-Pi testing: run with no /dev/watchdog (-W flag?) so tests and asan runs work
 *
 * Done when: kill -9 each child (and SIGSTOP each child to test hangs) gives the right
 * RESTART line within 5 s; ls /proc/<pid>/fd shows no fd growth over 100 restarts;
 * SIGTERM exits 0 with no orphans; on the Pi, SIGSTOP of the supervisor resets the board
 * within 15 s.
 */
