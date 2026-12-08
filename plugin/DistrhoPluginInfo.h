#pragma once
// DPF build configuration for the AETHERHAMMER instrument.

#define DISTRHO_PLUGIN_BRAND   "AETHERHAMMER"
#define DISTRHO_PLUGIN_NAME    "AETHERHAMMER"
#define DISTRHO_PLUGIN_URI     "https://github.com/p-schulz/aetherhammer"
#define DISTRHO_PLUGIN_CLAP_ID "io.github.p-schulz.aetherhammer"

#define DISTRHO_PLUGIN_BRAND_ID  Aeth
#define DISTRHO_PLUGIN_UNIQUE_ID AeHm

#define DISTRHO_PLUGIN_HAS_UI          0
#define DISTRHO_PLUGIN_IS_RT_SAFE      1
#define DISTRHO_PLUGIN_IS_SYNTH        1
#define DISTRHO_PLUGIN_NUM_INPUTS      0
#define DISTRHO_PLUGIN_NUM_OUTPUTS     2
#define DISTRHO_PLUGIN_WANT_MIDI_INPUT 1
#define DISTRHO_PLUGIN_WANT_PROGRAMS   1
#define DISTRHO_PLUGIN_WANT_STATE      1
#define DISTRHO_PLUGIN_WANT_FULL_STATE 1
#define DISTRHO_PLUGIN_WANT_LATENCY    0

#define DISTRHO_PLUGIN_LV2_CATEGORY    "lv2:InstrumentPlugin"
#define DISTRHO_PLUGIN_VST3_CATEGORIES "Instrument|Piano|Stereo"
#define DISTRHO_PLUGIN_CLAP_FEATURES   "instrument", "piano", "stereo"
