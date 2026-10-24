/* plant-sampler.c: T1 reader/poll, T2 10 s aggregator, T3 heartbeat
 *
 * PLAN (not implemented yet). Owner: Quinn. Producer side of mechanism F (shm ring).
 *
 * usage (planned): plant-sampler [-D dev] [-S]
 *   -S  synthesize samples instead of reading /dev/plantsense (all flagged PS_F_SYNTH),
 *       same idea as plant-store -S, so the pipeline runs off-Pi and in tests.
 *
 * In:  /dev/plantsense, struct ps_sample (plantmon_uapi.h)
 * Out: every raw sample  -> shm ring "/plantmon-ring" (ring.h)  -> plant-store
 *      one summary / 10 s -> POSIX mqueue (proto.h, Larry's)    -> plant-analyzer
 *
 *  T1  reader: poll() on the device (1 s timeout so stop requests are noticed), read()
 *      in whole records, ring_push() each one. Why: the store must get every raw sample
 *      for the crash-consistent log. If the ring is full, ring_push drops and bumps
 *      overruns itself; the sampler only logs it (rate-limited). Detects timestamp gaps
 *      (> 2x the period) and logs SEQ_GAP from=... to=...
 *      Also hands each sample to T2 through a small mutex-protected per-channel buffer.
 *  T2  aggregator, every 10 s: per channel and kind, mean + min/max over the window, then
 *      a validity check before anything reaches the analyzer:
 *        stuck at an ADC rail, or outside the calibrated dry..wet span
 *        widened by 5 % of the span on each side                     -> reason=range
 *        min == max over 2 windows in a row (20 s; one could be luck) -> reason=flat
 *        no calibration row for the channel                           -> reason=uncalibrated
 *      An invalid soil reading is sent marked invalid (PS_F_SOIL_INVALID), not dropped,
 *      so the analyzer can say "probe fault"; the BME280 keeps logging.
 *      Log: SENSOR_FAULT soil reason=range|flat|uncalibrated value=... (uncalibrated once).
 *      Calibration (decided 2026-10-24): raw_dry/raw_wet come from the plants.db
 *      calibration table (plantdb_load_profiles), opened read-only at startup and re-read
 *      on SIGHUP. Not a config file: the M4 two-point calibration writes that table, and
 *      two sources could disagree. The sampler must have it because the record stores
 *      soil as 0.01 % of range.
 *      Why 10 s: smooths 1 Hz ADC noise and keeps mq traffic tiny.
 *  T3  heartbeat: hb_init() in main before threads start, hb_beat() every HB_PERIOD_S.
 *      Only beat while T1 has made progress in the last few seconds (like plant-store's
 *      HB_STALL_S), so a hung reader gets restarted. EPIPE -> clean shutdown, exit 0.
 *
 * Flags: PS_F_SYNTH / PS_F_REPLAY / PS_F_TIME_UNSYNCED copied unchanged into the ring and
 * OR'd into each summary, so synthesized data stays labeled everywhere (CLAUDE.md rule).
 *
 * Shutdown (SIGTERM/SIGINT or heartbeat EPIPE): set stop, join threads, munmap the ring,
 * mq_close, close the device and the hb fd. No fd survives to the next restart.
 * Exit codes (same as plant-store): 0 clean, 1 startup failure, 2 runtime I/O failure.
 *
 * TODO decide:
 *  - mq message layout (proto.h says "8 B" but nothing is defined; Larry's file).
 *  - who creates/sizes/unlinks the shm ring: sampler (producer) or store? Check what
 *    plant-store.c already does when it attaches.
 *  - mq name, depth and msgsize (system/90-plantmon-mqueue.conf, Larry drafts).
 *  - mq full (analyzer dead): drop the summary (mq_timedsend 0) and count it.
 *
 * Done when: runs under the supervisor with -S, the store logs its samples, the analyzer
 * gets one summary per 10 s, killing it gives RESTART plant-sampler with no lost records
 * (kfifo covers the gap), and make asan / valgrind show no leaks.
 */
