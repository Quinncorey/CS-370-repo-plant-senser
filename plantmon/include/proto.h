/* proto.h: mq message (8 B) and UDS message formats */

/*
 * PROPOSAL (Quinn, for Larry's review): UDS status push, analyzer -> UI.
 * Planning comments only; nothing below is code yet. proto.h is a cross-boundary
 * contract, so Larry accepts or changes this before any struct is written.
 * The mq summary (store -> analyzer, 8 B, ruling 3) is a separate item.
 *
 * Transport: SOCK_SEQPACKET (like heartbeat.h) at /run/plantmon/analyzer.sock
 * (/run/plantmon is created by systemd/plantmon.tmpfiles.conf).
 * Units follow the record (plantmon_uapi.h pm_agg): 0.01 % of range, 0.01 C, 0.01 % RH.
 *
 * SUBSCRIBE / PUSH (M2 doc: push stream, 1/min + events, ~200 B/msg)
 *   - Connecting is subscribing. No request message; the UI never writes.
 *   - On accept the analyzer pushes one snapshot at once, so a fresh client (or
 *     plantctl) needn't wait up to a minute.
 *   - Then: one push per minute (after each model pass), plus one immediately on
 *     every state change.
 *   - Clients: plant-ui (stays connected) and plantctl (reads the first push,
 *     closes). Small fixed client table (e.g. 4); extra connects are closed.
 *   - The analyzer never blocks on a client: sends are MSG_DONTWAIT, and a client
 *     whose send fails (EAGAIN or anything else) is dropped and must reconnect.
 *   - UI side: no push for 150 s (2.5 missed 1/min pushes) -> show FAULT,
 *     reconnect with backoff (ruled 2026-10-24).
 *
 * PUSH MESSAGE (analyzer -> UI), one plant (M2 doc: one plant, one probe)
 *   field               units                         why
 *   magic + version     fixed tag, version 1          reject garbage; add fields later
 *                                                     without silent mismatch
 *   kind                SNAPSHOT / PERIODIC / EVENT   UI can log what triggered the push
 *   plant name          up to 63 chars + NUL          UI never opens plants.db
 *   species name        up to 63 chars + NUL          e.g. "Boston fern"
 *   state               see STATES below              drives the LED and dashboard
 *   reason              too dry / too wet / temp /    the state alone can't say why
 *                       humidity / probe / bme /
 *                       storage
 *   soil moisture       0.01 % of calibrated range    current (latest aggregate)
 *   temperature         0.01 C                        current
 *   humidity            0.01 % RH                     current
 *   time to threshold   seconds; special value =      the project's main output;
 *                       "no forecast"                 "none" after watering / too little data
 *   drying rate         0.01 % of range per hour,     dashboard, demo, debugging the model
 *                       signed
 *   data age            seconds since newest          analyzer alive but upstream dead
 *                       aggregate (analyzer's clock)  -> UI shows fault
 *   sensors ok          bit per sensor: soil, BME280  degrade when one sensor fails
 *   faults              bit: storage fault            store EIO reaches the UI honestly
 *                                                     (source: mq summary, separate item)
 *   flags               PS_F_SYNTH / PS_F_REPLAY /    meets the synthesized-data labeling
 *                       PS_F_TIME_UNSYNCED, OR'd      rule; LED adds the SYNTH/REPLAY blips
 *                       from the aggregates used
 *   Size: 2 x 64 B names + ~40 B of fields, about 170-200 B (fits the doc's budget).
 *
 * STATES (LED patterns ruled 2026-10-24; plant-ui drives GPIO17)
 *   state          meaning                                    LED
 *   NOT_READY      just booted, not enough data to forecast   50 ms blip every 2 s
 *   OK             in range, threshold well away              50 ms blip every 10 s
 *   WATER_SOON     forecast under N hours (plantmon.conf)     1 s on / 1 s off
 *   WATER_NOW      at/below species.moisture_min_pct          solid on
 *   OVERWATERED    above species.moisture_max_pct             double blip every 3 s
 *   ENV_WARNING    temp/humidity outside species range        double blip every 3 s
 *   SENSOR_FAULT   probe fault, storage fault, or data stale  5 Hz fast blink
 *   (UI-side: analyzer silent > 150 s also shows the 5 Hz fault blink.)
 *
 * DECIDED (2026-10-24, Quinn + Larry)
 *   1. "Soon" is the analyzer's call: N hours in plantmon.conf. The UI only obeys
 *      the state, which keeps intelligence out of ui/ (CLAUDE.md).
 *   2. LED patterns: the ruled table above.
 *   3. One plant (M2 doc). The plant selector and "plants needing attention" are gone.
 *   4. Fixed-size names in the message (63 + NUL each), so the UI never opens plants.db.
 *   5. Units match the record: 0.01 % / 0.01 C / 0.01 % RH (was milli-units), so
 *      the analyzer passes readings through without conversion.
 */
