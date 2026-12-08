#pragma once
// Macro parameters exposed to the host (Phosphor "Page X").
// IDs are stable: never reorder, only append.
#include <cstdint>

namespace aether {

enum class ParamId : uint32_t {
    VelocityCurve = 0, MechLatency, HalfPedalRange,
    IntonationBass, IntonationMid, IntonationTreble, StrikePoint,
    ChorusWidth, Stretch, StringLength, Duplex, SympResonance, DamperlessFrom,
    NoiseKey, NoiseHammer, NoiseDamper, NoisePedal,
    Lid, BoardLevel,
    MicPreset, MicDistance, StereoWidth,
    RoomSize, ReverbTime, RoomOn,
    Quality, OutputGain, TuningA4,
    Count
};
constexpr int kNumParams = static_cast<int>(ParamId::Count);

struct ParamInfo {
    const char* symbol;   // stable identifier (state, LV2 symbol)
    const char* name;     // <= 16 characters for Phosphor
    const char* unit;
    float min, max, def;
    int   steps;          // 0 = continuous, otherwise number of discrete values
    bool  rebuild;        // change requires a coefficient rebuild (off the audio thread)
    bool  implemented;    // false: reserved for a later milestone, no audible effect yet
};

const ParamInfo& paramInfo(ParamId id);
inline const ParamInfo& paramInfo(int i) { return paramInfo(static_cast<ParamId>(i)); }
int  paramIndexFromSymbol(const char* symbol); // -1 if unknown
float clampParam(ParamId id, float v);

} // namespace aether
