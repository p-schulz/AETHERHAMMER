#include "aether/Params.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace aether {

namespace {
// symbol, name, unit, min, max, def, steps, rebuild, implemented
const ParamInfo kInfo[kNumParams] = {
    {"vel_curve",    "Velocity Curve",  "",     0.3f,  3.0f,   1.0f,  0, false, true },
    {"mech_latency", "Mech Latency",    "",     0.0f,  1.0f,   0.0f,  0, false, true },
    {"half_pedal",   "Half Pedal",      "",     0.05f, 1.0f,   0.35f, 0, false, true },
    {"inton_bass",   "Inton Bass",      "",    -1.0f,  1.0f,   0.0f,  0, true,  true },
    {"inton_mid",    "Inton Mid",       "",    -1.0f,  1.0f,   0.0f,  0, true,  true },
    {"inton_treble", "Inton Treble",    "",    -1.0f,  1.0f,   0.0f,  0, true,  true },
    {"strike_point", "Strike Point",    "x",    0.7f,  1.3f,   1.0f,  0, true,  true },
    {"chorus_width", "Chorus Width",    "x",    0.0f,  4.0f,   1.0f,  0, true,  true },
    {"stretch",      "Stretch",         "",     0.0f,  1.0f,   1.0f,  0, true,  true },
    {"string_length","String Length",   "x",    0.7f,  1.3f,   1.0f,  0, true,  true },
    {"duplex",       "Duplex",          "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"symp_res",     "Sympathetic",     "",     0.0f,  1.0f,   1.0f,  0, false, true },
    {"damperless",   "Damperless From", "key", 60.0f, 89.0f,  70.0f, 30, false, true },
    {"noise_key",    "Noise Key",       "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"noise_hammer", "Noise Hammer",    "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"noise_damper", "Noise Damper",    "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"noise_pedal",  "Noise Pedal",     "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"lid",          "Lid",             "",     0.0f,  2.0f,   2.0f,  3, false, false},
    {"board_level",  "Soundboard",      "x",    0.0f,  2.0f,   1.0f,  0, false, true },
    {"mic_preset",   "Mic Preset",      "",     0.0f,  3.0f,   0.0f,  4, false, false},
    {"mic_distance", "Mic Distance",    "m",    0.2f,  10.0f,  1.0f,  0, false, false},
    {"stereo_width", "Stereo Width",    "",     0.0f,  1.0f,   0.7f,  0, false, true },
    {"room_size",    "Room Size",       "",     0.0f,  1.0f,   0.5f,  0, false, false},
    {"reverb_time",  "Reverb Time",     "s",    0.2f,  6.0f,   1.8f,  0, false, false},
    {"room_on",      "Room",            "",     0.0f,  1.0f,   1.0f,  2, false, false},
    {"quality",      "Quality",         "",     0.0f,  2.0f,   1.0f,  3, true,  true },
    {"output_gain",  "Output Gain",     "dB", -24.0f, 12.0f,   0.0f,  0, false, true },
    {"tuning_a4",    "Tuning A4",       "Hz", 430.0f,450.0f, 440.0f,  0, true,  true },
};
} // namespace

const ParamInfo& paramInfo(ParamId id) {
    const int i = std::clamp(static_cast<int>(id), 0, kNumParams - 1);
    return kInfo[i];
}

int paramIndexFromSymbol(const char* symbol) {
    for (int i = 0; i < kNumParams; ++i)
        if (std::strcmp(kInfo[i].symbol, symbol) == 0) return i;
    return -1;
}

float clampParam(ParamId id, float v) {
    const ParamInfo& p = paramInfo(id);
    if (!std::isfinite(v)) v = p.def;
    v = std::clamp(v, p.min, p.max);
    if (p.steps > 1) v = std::round(v);
    return v;
}

} // namespace aether
