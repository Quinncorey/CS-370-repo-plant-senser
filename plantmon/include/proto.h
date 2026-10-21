/* proto.h: mq message (8 B) and UDS message formats */

/*
 * PROPOSAL (Quinn, for Larry's review): UDS status messages, analyzer <-> UI.
 * Planning comments only; nothing below is code yet. proto.h is Larry's file
 * and a cross-boundary contract, so Larry accepts or changes this before any
 * struct is written. The mq message (sampler -> analyzer) is untouched and
 * stays Larry's call.
 *
 * Transport: SOCK_SEQPACKET (like heartbeat.h) at /run/plantmon/analyzer.sock
 * (/run/plantmon is created by systemd/plantmon.tmpfiles.conf).
 * Units follow plantmon_uapi.h: milli-degrees C, milli-percent.
 *
 * REQUEST (UI -> analyzer)
 *   field            meaning                                  why
 *   magic            fixed tag, like HB_MAGIC                 reject stray/garbage messages
 *   version          starts at 1                              add fields later without silent mismatch
 *   op               only STATUS for now                      history etc. can come later
 *   plant selector   plant.id from plants.db, or              one LED needs one answer
 *                    0 = "plant that most needs attention"    even with 20+ plants
 *
 * REPLY (analyzer -> UI)
 *   field               units                         why
 *   magic + version     as in request                 same checks
 *   result code         OK / NO_SUCH_PLANT /          plantctl prints a clear error
 *                       NOT_READY / BAD_REQUEST
 *   plant id            plant.id                      identifies the plant
 *   plant name          up to 63 chars + NUL          schema limit; for plantctl and screen
 *   species name        up to 63 chars + NUL          e.g. "Boston fern"
 *   state               see STATES below              this is what drives the LED
 *   reason              too dry / too wet / temp /    the state alone can't say why
 *                       humidity
 *   soil moisture       milli-percent of calibrated   current reading
 *                       dry..wet range
 *   temperature         milli-degrees C (PS_TEMP)     current reading
 *   humidity            milli-percent RH              current reading
 *   time to threshold   seconds; special value =      the project's main output;
 *                       "no forecast"                 "none" after watering / too little data
 *   drying rate         milli-percent per hour,       screen, demo, debugging the model
 *                       signed
 *   data age            seconds since newest sample   analyzer alive but sampler dead
 *                       used (analyzer's own clock)   -> UI shows fault
 *   sensors ok          bit per sensor: moisture,     degrade when one sensor fails
 *                       temperature, humidity         (Larry's memo)
 *   flags               PS_F_SYNTH / PS_F_REPLAY /    ps_sample flags are "copied unchanged
 *                       PS_F_TIME_UNSYNCED, OR'd      by every downstream layer"; meets the
 *                       from the samples used         synthesized-data labeling rule
 *   plants needing      count; selector 0 only        plantctl: "3 plants need water"
 *   attention
 *
 * STATES
 *   state          meaning                                    suggested LED
 *   NOT_READY      just booted, not enough data to forecast   DECIDE: fault pattern or its own?
 *   OK             in range, threshold well away              blip every 10 s
 *   WATER_SOON     forecast under N hours (plantmon.conf)     1 s on / 1 s off
 *   WATER_NOW      at/below species.moisture_min_pct          solid on
 *   OVERWATERED    above species.moisture_max_pct             DECIDE
 *   ENV_WARNING    temp/humidity outside species range        DECIDE (maybe OK blip + plantctl)
 *   SENSOR_FAULT   sensor missing or data stale               5 Hz fast blink
 *
 *   Selector 0 picks by priority:
 *   SENSOR_FAULT > WATER_NOW > OVERWATERED > WATER_SOON > ENV_WARNING > OK > NOT_READY
 *
 * TO DECIDE (Quinn + Larry)
 *   1. Who decides "soon"? Proposal: the analyzer, N hours in plantmon.conf; the
 *      UI only obeys the state (keeps intelligence out of ui/, per CLAUDE.md).
 *   2. LED patterns for NOT_READY, OVERWATERED, ENV_WARNING. One LED has few
 *      distinct patterns; folding into fault/OK is fine if plantctl explains.
 *   3. One plant or many? Ties to "User: TODO" in CLAUDE.md. Selector 0 works
 *      for both, so this doesn't block.
 *   4. Fixed-size names in the reply (~200 B total) or ids only? Proposal: names,
 *      so the UI never opens plants.db.
 *   5. Keep milli-units like plantmon_uapi.h? Proposal: yes.
 */
