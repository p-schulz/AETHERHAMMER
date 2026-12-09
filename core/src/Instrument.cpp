#include "aether/Instrument.h"

#include <cmath>
#include <initializer_list>
#include <utility>

namespace aether {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Piecewise interpolation over key index. log=true interpolates log(value).
double interp(std::initializer_list<std::pair<int, double>> pts, int key, bool logInterp = true) {
    auto it = pts.begin();
    auto prev = *it;
    if (key <= prev.first) return prev.second;
    for (++it; it != pts.end(); ++it) {
        auto cur = *it;
        if (key <= cur.first) {
            const double t = double(key - prev.first) / double(cur.first - prev.first);
            if (logInterp) return std::exp(std::log(prev.second) + t * (std::log(cur.second) - std::log(prev.second)));
            return prev.second + t * (cur.second - prev.second);
        }
        prev = cur;
    }
    return prev.second;
}

} // namespace

double equalTemperedHz(int key, double a4Hz) {
    return a4Hz * std::pow(2.0, (key - 48) / 12.0); // key 48 = A4 (MIDI 69)
}

InstrumentDesc makeConcertGrand() {
    InstrumentDesc d;
    for (int k = 0; k < kNumKeys; ++k) {
        KeySpec& s = d.keys[k];
        s.midiNote = kFirstMidiNote + k;
        // 8 single, 18 double, 62 triple choirs = 230 strings.
        s.numStrings = k < 8 ? 1 : (k < 26 ? 2 : 3);
        s.wound = k < 26;

        // Speaking lengths (m); treble scales ~1.9 per octave, bass foreshortened.
        s.length = interp({{0, 1.98}, {3, 1.93}, {15, 1.58}, {27, 1.12}, {39, 0.66},
                           {51, 0.355}, {63, 0.19}, {75, 0.10}, {87, 0.052}}, k);

        if (s.wound) {
            s.coreDiameter  = interp({{0, 1.60e-3}, {25, 1.20e-3}}, k);
            s.tensionTarget = interp({{0, 1500.0}, {25, 900.0}}, k);
        } else {
            s.coreDiameter = interp({{26, 1.10e-3}, {39, 1.025e-3}, {51, 0.95e-3},
                                     {63, 0.90e-3}, {75, 0.85e-3}, {87, 0.80e-3}}, k);
        }

        s.strikeRatio = interp({{0, 0.125}, {39, 0.122}, {63, 0.095}, {87, 0.06}}, k);

        s.hammer.mass       = interp({{0, 0.0105}, {39, 0.0076}, {63, 0.0060}, {87, 0.0035}}, k);
        s.hammer.forceAt1mm = interp({{0, 12.0}, {39, 35.0}, {63, 90.0}, {87, 400.0}}, k);
        s.hammer.p          = interp({{0, 2.4}, {39, 2.8}, {87, 3.2}}, k, false);
        s.hammer.eps        = 0.8;
        s.hammer.tau0       = interp({{0, 2.0e-5}, {87, 5.0e-6}}, k);

        s.t60Fund = interp({{0, 25.0}, {27, 20.0}, {39, 15.0}, {51, 12.0}, {63, 6.0},
                            {75, 3.0}, {87, 1.5}}, k);
        s.t60At4k = 1.2;
        s.bridgeImpedance = interp({{0, 2000.0}, {39, 3500.0}, {87, 8000.0}}, k);

        s.zone = k < 26 ? 0 : (k < 48 ? 1 : (k < 68 ? 2 : 3));
        s.hasDamper = true; // the damperless region is a runtime parameter
        s.damperT60 = interp({{0, 1.0}, {39, 0.3}, {69, 0.15}, {87, 0.15}}, k);
        // knock: none in the bass and middle (the key bed covers it), full
        // from C5 up, where the reference's knock below f0 is 10-16 dB above
        // what the strings and the key bed give
        s.boardKnock = interp({{0, 0.0}, {39, 0.0}, {51, 0.4}, {87, 0.4}}, k, false);
        s.unisonCents = 0.6;
        // Rear duplex from the upper tenor up. Segments are tuned roughly to
        // the twelfth in the tenor and to the double octave in the treble,
        // with a deterministic per-key scatter of a few cents.
        if (k >= 30) {
            const double ratio = interp({{30, 3.0}, {55, 3.5}, {70, 4.0}, {87, 4.0}}, k, false);
            const double scatter = std::sin(12.9898 * k) * 0.012; // +-20 cent, fixed
            s.duplexRatio = ratio * (1.0 + scatter);
            s.duplexT60 = interp({{30, 0.8}, {87, 0.3}}, k);
        }
    }
    return d;
}

StringPhysics deriveString(const KeySpec& k, double f0, double lengthScale) {
    StringPhysics p{};
    p.f0 = f0;
    p.length = k.length * lengthScale;
    const double dc = k.coreDiameter;
    if (k.wound) {
        // Winding mass fixed by the design tension at the nominal pitch and length.
        const double fNom = equalTemperedHz(k.midiNote - kFirstMidiNote, 440.0);
        const double cNom = 2.0 * k.length * fNom;
        p.mu = k.tensionTarget / (cNom * cNom);
    } else {
        p.mu = k.rhoSteel * kPi * dc * dc * 0.25;
    }
    const double c = 2.0 * p.length * f0;
    p.tension = p.mu * c * c;
    p.Z = std::sqrt(p.tension * p.mu);
    // Bending stiffness comes from the steel core only.
    p.B = kPi * kPi * kPi * k.youngsModulus * dc * dc * dc * dc / (64.0 * p.tension * p.length * p.length);
    return p;
}

} // namespace aether
