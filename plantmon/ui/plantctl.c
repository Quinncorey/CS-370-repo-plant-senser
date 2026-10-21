/* plantctl.c: one-shot CLI
 *
 * PLAN: connect to the analyzer socket (-s <path>), ask for status once, print
 *   "soil 41%, 23.5C, 40%RH, ~30 h to threshold, WATER_SOON [SYNTH]"
 * Exit: 0 ok, 1 usage, 2 analyzer unreachable or bad reply.
 * This is also where synthesized data gets its visible [SYNTH] label for the light.
 */
