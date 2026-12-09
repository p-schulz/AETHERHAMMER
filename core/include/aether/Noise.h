#pragma once
// Mechanical (action) noises. They are excitations, not samples: each one is
// fed into the instrument (case/rim, soundboard or the string itself), so it
// is coloured by the instrument and picked up by the microphones like
// everything else. Deterministic: the noise generator is seeded at reset().
#include <cstdint>

#include "aether/Config.h"
#include "aether/Rng.h"

namespace aether {

class ActionNoise {
public:
    enum class Type : uint8_t {
        Finger,      // finger hits the key: short band-passed noise burst -> case
        Keybed,      // key hits the key bed: modal thump -> case
        BackCheck,   // hammer falls into the back check: dull thump -> case
        PedalThump,  // pedal released quickly / pedal mechanism: low thump -> case
        PedalRumble, // all dampers lift: low rumble -> soundboard
    };
    static constexpr int kMaxVoices = 32;
    static constexpr int kMaxModes = 3;

    void prepare(double fs);
    void reset(uint64_t seed);
    void trigger(Type t, float amp, int delaySamples);
    // Renders n samples. caseDirect: broadband radiation of the case,
    // caseExcite: drive of the case modes, boardForce: force (N) on the board.
    void process(int n, float* caseDirect, float* caseExcite, float* boardForce);
    float white() { return float(rng_.bipolar()); }

private:
    struct Res { float a1 = 0, a2 = 0, b = 0; };
    struct Voice {
        bool  active = false;
        Type  type = Type::Finger;
        int   delay = 0, t = 0, len = 0;
        float amp = 0;
        float y1[kMaxModes]{}, y2[kMaxModes]{};
        float f1 = 0, f2 = 0, f3 = 0; // filter states
    };
    Res makeRes(double f, double q) const;

    double fs_ = 48000;
    Rng rng_{1};
    Voice v_[kMaxVoices];
    // per-type resonators and weights
    Res keybed_[kMaxModes], back_[kMaxModes], thump_[kMaxModes];
    float keybedW_[kMaxModes]{}, backW_[kMaxModes]{}, thumpW_[kMaxModes]{};
    Res fingerBp_;
    float rumbleLpA_ = 0;
    int lenFinger_ = 1, lenKeybed_ = 1, lenBack_ = 1, lenThump_ = 1, lenRumble_ = 1;
    int pulseKeybed_ = 1, pulseBack_ = 1, pulseThump_ = 1;
};

} // namespace aether
