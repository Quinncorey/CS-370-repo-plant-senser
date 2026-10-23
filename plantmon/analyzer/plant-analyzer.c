/* plant-analyzer.c: T1 mq ingest, T2 FSM + slope model, T3 UDS server + relay control, SIGHUP reload
 *
 * PLAN (not implemented yet). Owner: Larry (plan drafted in Quinn's session, at Quinn's
 * request). This is "the intelligence": all of it is ours. No LLM/cloud calls, no
 * pretrained models, no network (graded boundary in CLAUDE.md).
 *
 * In:  10 s summaries from plant-sampler over the POSIX mqueue (proto.h)
 *      species/plant profiles from plants.db (plantdb_load_profiles, store/plantdb.h)
 *      the store's log on startup (plog_iter_open/next, store/plog.h), read-only
 * Out: status replies over UDS /run/plantmon/analyzer.sock (proto.h proposal)
 *      optional relay GPIO (pump)
 *
 * Startup: load profiles, then rebuild each plant's 24 h window from the log so a
 * restart doesn't reset the forecast. Log MODEL_RELOADED records=N. If the log can't be
 * read, start empty in NOT_READY (do not fail: the store owns the log, not us).
 *
 *  T1  mq ingest: mq_receive (timed, so stop is noticed), check the message, convert raw
 *      moisture to percent with plantdb_moisture_pct(), append to that plant's window
 *      (fixed-size array, ~8640 slots = 24 h at 10 s; no allocation per message).
 *      Protected by one mutex shared with T2/T3.
 *  T2  model + state machine, once per summary (or every 10 s):
 *      slope   least-squares fit of moisture% vs time over the last W hours, giving the
 *              drying rate (% per hour, negative while drying).
 *      forecast time to threshold = (current - species.moisture_min_pct) / -rate,
 *              only when the rate is negative and the fit has enough points; otherwise
 *              "no forecast".
 *      fusion  temp/humidity scale the forecast: hotter/drier air dries the soil
 *              faster. Start simple (forecast from the slope alone, flag ENV_WARNING when
 *              temp or humidity is outside the species range) and measure before adding
 *              a correction factor.
 *      watering detection: a jump up of more than X% in one window means "watered".
 *              Restart the slope fit from that point (old points would bend the fit).
 *      states (as proposed in proto.h): NOT_READY, OK, WATER_SOON (forecast < N h),
 *              WATER_NOW (<= moisture_min_pct), OVERWATERED (> moisture_max_pct),
 *              ENV_WARNING, SENSOR_FAULT (summary marked invalid, or no data for > 30 s).
 *      Every state change logs STATE plant=<id> from=... to=... reason=...
 *  T3  UDS server: SOCK_SEQPACKET, one request -> one reply, poll() on the listener and
 *      clients, check magic/version, answer STATUS from a copy taken under the mutex.
 *      Selector 0 = the plant needing the most attention (priority order in proto.h).
 *      Relay (if kept): on only for WATER_NOW and at most 30 s, forced off by a timer
 *      (RELAY_TIMEOUT). If moisture hasn't risen 10 min later: WATERING_NO_EFFECT.
 *  T4  heartbeat: hb_beat() every HB_PERIOD_S while T1 and T2 are making progress.
 *      EPIPE -> clean shutdown.
 *
 * SIGHUP: reload plants.db into new profile arrays, swap them in under the mutex.
 * On failure keep the old ones: PROFILE_LOAD_FAILED using=previous|default.
 * Flags: OR the PS_F_* flags of every sample used into the reply (synthesized data stays
 * labeled through to the UI).
 *
 * Shutdown: relay off FIRST, then stop threads, unlink and close the socket, mq_close,
 * free the windows, hb_close. Exit codes: 0 clean, 1 startup failure, 2 runtime failure.
 *
 * TODO decide (Larry + Quinn):
 *  - slope window W (6 h? 12 h?) and minimum points for a forecast
 *  - "soon" N hours: plantmon.conf (proposal: the analyzer decides, the UI only obeys)
 *  - watering jump threshold X%; relay in scope or not
 *  - how to measure forecast accuracy for the report (predicted vs actual time to dry)
 *
 * Done when: replay a recorded or synthesized drying curve and the forecast lands within
 * an error bound we choose; the state follows the curve; plantctl shows it; SIGHUP and
 * kill -9 + restart both keep the forecast; asan/valgrind clean.
 */
