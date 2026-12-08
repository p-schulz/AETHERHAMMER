#include "aether/Noise.h"

#include <algorithm>
#include <cmath>

namespace aether {

namespace {
constexpr double kPi = 3.14159265358979323846;
}

ActionNoise::Res ActionNoise::makeRes(double f, double q) const {
    // y = b x + a1 y1 + a2 y2, unity gain at the peak
    const double r = std::exp(-kPi * f / (q * fs_));
    const double th = 2 * kPi * f / fs_;
    Res s;
    s.a1 = float(2 * r * std::cos(th));
    s.a2 = float(-r * r);
    s.b = float((1 - r) * 2 * std::sin(th));
    return s;
}

void ActionNoise::prepare(double fs) {
    fs_ = fs;
    // Frequencies are typical of grand actions (key bed, back check, pedal
    // lyre); to be replaced by values fitted to recordings during calibration.
    const double kb[kMaxModes][3] = {{190, 8, 1.0}, {450, 10, 0.7}, {1100, 12, 0.4}};
    const double bc[kMaxModes][3] = {{310, 5, 1.0}, {760, 7, 0.6}, {1800, 8, 0.25}};
    const double pt[kMaxModes][3] = {{70, 4, 1.0}, {140, 5, 0.7}, {260, 6, 0.4}};
    for (int i = 0; i < kMaxModes; ++i) {
        keybed_[i] = makeRes(kb[i][0], kb[i][1]);
        keybedW_[i] = float(kb[i][2]);
        back_[i] = makeRes(bc[i][0], bc[i][1]);
        backW_[i] = float(bc[i][2]);
        thump_[i] = makeRes(pt[i][0], pt[i][1]);
        thumpW_[i] = float(pt[i][2]);
    }
    fingerBp_ = makeRes(2500, 1.2);
    rumbleLpA_ = float(std::exp(-2 * kPi * 110.0 / fs));
    auto ms = [&](double t) { return std::max(1, int(t * 1e-3 * fs)); };
    lenFinger_ = ms(8);
    lenKeybed_ = ms(150);
    lenBack_ = ms(80);
    lenThump_ = ms(250);
    lenRumble_ = ms(350);
    pulseKeybed_ = ms(1.2);
    pulseBack_ = ms(2.0);
    pulseThump_ = ms(3.0);
    reset(1);
}

void ActionNoise::reset(uint64_t seed) {
    rng_ = Rng(seed);
    for (auto& v : v_) v = Voice{};
}

void ActionNoise::trigger(Type t, float amp, int delaySamples) {
    if (!(amp > 0)) return;
    // Take a free voice, or steal the one closest to its end.
    int best = 0, bestLeft = 1 << 30;
    for (int i = 0; i < kMaxVoices; ++i) {
        if (!v_[i].active) { best = i; bestLeft = -1; break; }
        const int left = v_[i].len - v_[i].t;
        if (left < bestLeft) { bestLeft = left; best = i; }
    }
    Voice& v = v_[best];
    v = Voice{};
    v.active = true;
    v.type = t;
    v.delay = delaySamples;
    v.amp = amp;
    switch (t) {
    case Type::Finger: v.len = lenFinger_; break;
    case Type::Keybed: v.len = lenKeybed_; break;
    case Type::BackCheck: v.len = lenBack_; break;
    case Type::PedalThump: v.len = lenThump_; break;
    case Type::PedalRumble: v.len = lenRumble_; break;
    }
}

void ActionNoise::process(int n, float* caseDirect, float* caseExcite, float* boardForce) {
    for (int s = 0; s < n; ++s) caseDirect[s] = caseExcite[s] = boardForce[s] = 0.0f;
    const float invFs = float(1.0 / fs_);
    for (Voice& v : v_) {
        if (!v.active) continue;
        for (int s = 0; s < n; ++s) {
            if (v.delay > 0) { --v.delay; continue; }
            if (v.t >= v.len) { v.active = false; break; }
            const float t = float(v.t) * invFs;
            switch (v.type) {
            case Type::Finger: {
                const float env = t < 5e-4f ? t / 5e-4f : std::exp(-(t - 5e-4f) / 2e-3f);
                const float x = v.amp * env * white();
                const float y = fingerBp_.b * x + fingerBp_.a1 * v.f1 + fingerBp_.a2 * v.f2;
                v.f2 = v.f1;
                v.f1 = y;
                caseDirect[s] += y;
                break;
            }
            case Type::Keybed:
            case Type::BackCheck:
            case Type::PedalThump: {
                const Res* r = v.type == Type::Keybed ? keybed_ : (v.type == Type::BackCheck ? back_ : thump_);
                const float* w = v.type == Type::Keybed ? keybedW_ : (v.type == Type::BackCheck ? backW_ : thumpW_);
                const int pulse = v.type == Type::Keybed ? pulseKeybed_ : (v.type == Type::BackCheck ? pulseBack_ : pulseThump_);
                const float x = v.t < pulse ? v.amp * std::sin(float(kPi) * float(v.t) / float(pulse)) : 0.0f;
                float y = 0;
                for (int i = 0; i < kMaxModes; ++i) {
                    const float yi = r[i].b * x + r[i].a1 * v.y1[i] + r[i].a2 * v.y2[i];
                    v.y2[i] = v.y1[i];
                    v.y1[i] = yi;
                    y += w[i] * yi;
                }
                caseDirect[s] += y;
                if (v.type != Type::BackCheck) caseExcite[s] += x;
                break;
            }
            case Type::PedalRumble: {
                const float env = (t < 0.01f ? t / 0.01f : std::exp(-(t - 0.01f) / 0.12f));
                const float x = v.amp * env * white();
                v.f1 = x + rumbleLpA_ * (v.f1 - x);
                v.f2 = v.f1 + rumbleLpA_ * (v.f2 - v.f1);
                boardForce[s] += v.f2;
                break;
            }
            }
            ++v.t;
        }
    }
}

} // namespace aether
