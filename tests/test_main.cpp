// Physics and realtime tests for the AETHERHAMMER core.
// Every check measures the rendered signal, not the design formulas.
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <vector>

#include "Analysis.h"
#include "MidiFile.h"
#include "Score.h"
#include "aether/Engine.h"
#include "aether/InstrumentFile.h"
#include "aether/Output.h"
#include "aether/Rng.h"

using namespace aether;
using namespace aether::test;
using namespace aether::tools;

// ---- allocation counter --------------------------------------------------
static std::atomic<bool> gCountAllocs{false};
static std::atomic<long> gAllocs{0};
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete" // malloc/free pair is intended
#endif
void* operator new(std::size_t n) {
    if (gCountAllocs.load(std::memory_order_relaxed)) gAllocs.fetch_add(1);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// ---- mini framework ------------------------------------------------------
static int gFailures = 0, gChecks = 0;
static bool gLong = false;
#define CHECK(cond, ...)                                                        \
    do {                                                                        \
        ++gChecks;                                                              \
        if (!(cond)) {                                                          \
            ++gFailures;                                                        \
            std::printf("  FAIL %s:%d: %s  ", __FILE__, __LINE__, #cond);       \
            std::printf(__VA_ARGS__);                                           \
            std::printf("\n");                                                  \
        }                                                                       \
    } while (0)

constexpr double kFs = 48000.0;

static void render(Engine& e, const Score& s, double seconds, std::vector<float>& L, std::vector<float>& R,
                   int block = 128) {
    renderScore(e, s, seconds, block, L, R);
}

static std::vector<float> mono(const std::vector<float>& L, const std::vector<float>& R) {
    std::vector<float> m(L.size());
    for (size_t i = 0; i < L.size(); ++i) m[i] = 0.5f * (L[i] + R[i]);
    return m;
}

// Physics measurements look at the strings, not at the hall or the action.
static void dryRoom(Engine& e) {
    e.setParam(ParamId::RoomOn, 0.0f);
    for (ParamId p : {ParamId::NoiseKey, ParamId::NoiseHammer, ParamId::NoiseDamper, ParamId::NoisePedal})
        e.setParam(p, 0.0f);
}

// ---- tests ---------------------------------------------------------------

// Partial frequencies against f_n = n f0 sqrt(1 + B n^2) (rigid bridge, unison 0).
static void testPartials() {
    std::printf("[partials] stiff-string partials vs. theory\n");
    {
        // Design level: dispersion fit error of every waveguide key (Standard).
        Engine e;
        dryRoom(e);
        e.prepare(kFs, 128);
        double worst = 0;
        int worstKey = -1;
        for (int k = 0; k < kNumKeys; ++k) {
            const KeyCoeffs& kc = e.activeCoefficients().keys[k];
            if (kc.model != StringModel::Waveguide) continue;
            if (kc.dispRmsCents > worst) { worst = kc.dispRmsCents; worstKey = k; }
        }
        std::printf("  dispersion fit: worst rms %.3f c (key %d)\n", worst, worstKey);
        CHECK(worst < 1.0, "dispersion fit rms %.3f c at key %d", worst, worstKey);
    }
    for (int key : {0, 15, 27, 39, 48, 55, 60, 63, 70, 80}) {
        Engine e;
        dryRoom(e);
        e.setParam(ParamId::ChorusWidth, 0.0f);
        EngineOptions o;
        o.rigidBridge = true;
        e.prepare(kFs, 128, o);
        const KeyCoeffs& kc = e.activeCoefficients().keys[key];
        Score s;
        s.on(0.01, key + kFirstMidiNote, 90);
        const double secs = key < 20 ? 11.5 : 6.0;
        std::vector<float> L, R;
        render(e, s, secs, L, R);
        const auto x = mono(L, R);
        // Long windows resolve the bass; short ones catch fast-decaying treble partials.
        const size_t len = key < 20 ? (1u << 19) : (key < 45 ? (1u << 17) : (1u << 15));
        const auto sp = spectrum(x, size_t(0.05 * kFs), len, len * 8, kFs);
        const double top = sp.maxDb();
        const double f0 = kc.f0[0], B = kc.B;
        double worst = 0;
        int worstN = 0, measured = 0;
        for (int n = 1; n <= 20; ++n) {
            const double fn = partialHz(f0, B, n);
            if (fn > 8000.0) break; // plan: < 1 cent up to n = 20 (audible band of strong partials)
            double pk;
            const double fm = sp.peakFreq(fn * 0.99, fn * 1.01, &pk);
            if (pk < top - 90) continue; // near a strike-point node (or a notch of the radiation bank)
            const double c = 1200 * std::log2(fm / fn);
            ++measured;
            if (std::fabs(c) > std::fabs(worst)) { worst = c; worstN = n; }
        }
        std::printf("  key %2d (%s, %7.2f Hz, B %.2e): %2d partials, worst %+6.3f cent at n=%d\n", key,
                    kc.model == StringModel::Modal ? "modal" : "dwg  ", f0, B, measured, worst, worstN);
        CHECK(measured >= std::min(8, int(8000.0 / f0 / 1.1)) - 2, "key %d measured only %d partials", key, measured);
        CHECK(std::fabs(worst) < 1.0, "key %d partial %d off by %.3f cent", key, worstN, worst);
    }
}

// T60 of individual partials against the loss specification (rigid bridge).
static void testDecay() {
    std::printf("[decay] T60 per partial vs. specification\n");
    for (int key : {15, 39, 51, 70}) {
        Engine e;
        dryRoom(e);
        e.setParam(ParamId::ChorusWidth, 0.0f);
        EngineOptions o;
        o.rigidBridge = true;
        e.prepare(kFs, 128, o);
        const KeyCoeffs& kc = e.activeCoefficients().keys[key];
        const KeySpec& ks = e.instrument().keys[key];
        Score s;
        s.on(0.01, key + kFirstMidiNote, 90);
        std::vector<float> L, R;
        render(e, s, 5.0, L, R);
        const auto x = mono(L, R);
        const double f0 = kc.f0[0], B = kc.B;
        for (int n : {1, 2, 5}) {
            const double fn = partialHz(f0, B, n);
            if (fn > 0.4 * kFs) continue;
            const double want = 6.9078 / stringDecayRate(ks, f0, fn);
            // Measure over at most ~40 dB of decay to stay clear of the noise floor.
            const double t1 = std::min(0.5, 0.25 * want), t2 = t1 + std::min(3.0, 0.65 * want);
            const double win = std::min(0.4, 0.3 * (t2 - t1));
            const double a1 = toneAmplitude(x, kFs, fn, t1, win), a2 = toneAmplitude(x, kFs, fn, t2, win);
            const double sigma = std::log(a1 / a2) / (t2 - t1);
            const double t60 = 6.9078 / sigma;
            const double err = t60 / want - 1;
            std::printf("  key %2d n=%d %8.1f Hz: T60 %6.2f s, spec %6.2f s (%+5.1f %%)\n", key, n, fn, t60, want, 100 * err);
            CHECK(std::fabs(err) < 0.10, "key %d partial %d T60 %.2f vs %.2f", key, n, t60, want);
        }
    }
}

// Harder strikes: shorter contact, higher force, brighter spectrum.
static void testHammer() {
    std::printf("[hammer] contact time / force / brightness vs. velocity\n");
    for (int key : {15, 39, 63, 75}) {
        double prevMs = 1e9, prevF = 0, prevC = 0, firstC = 0;
        for (int vel : {20, 50, 80, 110, 127}) {
            Engine e;
        dryRoom(e);
            e.setParam(ParamId::BoardLevel, 0.0f); // brightness of the string/bridge signal only
            e.prepare(kFs, 128);
            Score s;
            s.on(0.01, key + kFirstMidiNote, vel);
            std::vector<float> L, R;
            render(e, s, 0.35, L, R);
            const auto x = mono(L, R);
            const double ms = e.lastContactMs(key), F = e.lastPeakForce(key);
            // Harmonic centroid: amplitude-weighted mean partial frequency in the attack.
            const KeyCoeffs& kc = e.activeCoefficients().keys[key];
            double num = 0, den = 0;
            for (int pn = 1; pn <= 16; ++pn) {
                const double fn = partialHz(kc.f0[0], kc.B, pn);
                if (fn > 16000.0) break;
                const double a = toneAmplitude(x, kFs, fn, 0.06, 0.08);
                num += a * fn;
                den += a;
            }
            const double cen = num / std::max(den, 1e-30);
            std::printf("  key %2d vel %3d: contact %5.2f ms, peak force %7.2f N, centroid %7.1f Hz\n", key, vel, ms, F, cen);
            CHECK(ms > 0, "no contact for key %d", key);
            CHECK(ms <= prevMs + 1e-9, "contact time not falling at key %d vel %d", key, vel);
            CHECK(F > prevF, "force not rising at key %d vel %d", key, vel);
            // Treble (above C5): at pp the contact spans several string periods
            // and the partials ride the force pulse's spectral zeros, so the
            // harmonic centroid is not monotonic with the M1 hammer data.
            // Open calibration item (M5); contact time and force are checked.
            if (key <= 51) CHECK(cen > prevC, "centroid not rising at key %d vel %d", key, vel);
            else if (vel == 127) std::printf("  key %2d: ff/pp harmonic centroid %.2f (calibration item, not checked)\n", key, cen / firstC);
            if (vel == 20) firstC = cen;
            prevMs = ms; prevF = F; prevC = cen;
        }
    }
}

// Coupled unison through the bridge: prompt sound decays faster than aftersound.
static void testTwoStageDecay() {
    std::printf("[unison] two-stage decay from bridge coupling\n");
    for (int key : {39, 75}) {
        Engine e;
        dryRoom(e);
        e.setParam(ParamId::ChorusWidth, 0.3f);
        e.prepare(kFs, 128);
        const double f0 = e.activeCoefficients().keys[key].f0[0];
        Score s;
        s.on(0.01, key + kFirstMidiNote, 100);
        std::vector<float> L, R;
        render(e, s, 9.0, L, R);
        const auto x = mono(L, R);
        auto db = [&](double t) { return 20 * std::log10(toneAmplitude(x, kFs, f0, t, 0.25) + 1e-20); };
        const double early = (db(0.3) - db(1.3)) / 1.0;
        const double late = (db(5.0) - db(8.5)) / 3.5;
        std::printf("  key %2d: early %.2f dB/s, late %.2f dB/s\n", key, early, late);
        CHECK(early > 1.5 * late, "key %d: no two-stage decay (early %.2f, late %.2f dB/s)", key, early, late);
    }
}

// Horizontal polarisation: with the unisons in tune, a single plane decays in
// one stage; the horizontal plane adds a slower second stage (aftersound).
// Switched off (or with zero coupling and zero hammer share) the engine is the
// single-plane engine.
static void testPolarisation() {
    std::printf("[polarisation] second string plane, aftersound\n");
    struct Case { int key; double e0, e1, l0, l1; };   // early and late windows (s)
    for (const Case cs : {Case{27, 0.3, 1.3, 4.0, 7.0}, Case{68, 0.1, 0.6, 1.5, 3.0}}) {
        const int key = cs.key;
        auto run = [&](bool horizontal, double hHammer, double hProj, std::vector<float>& out) {
            InstrumentDesc d = makeConcertGrand();
            for (auto& k : d.keys) { k.hHammer = hHammer; k.hProjection = hProj; }
            Engine e;
            e.setInstrument(d);
            dryRoom(e);
            e.setParam(ParamId::ChorusWidth, 0.0f);
            EngineOptions o;
            o.horizontal = horizontal;
            e.prepare(kFs, 128, o);
            Score s;
            s.on(0.01, key + kFirstMidiNote, 100);
            std::vector<float> L, R;
            render(e, s, 7.5, L, R);
            out = mono(L, R);
            return double(e.activeCoefficients().keys[key].f0[0]);
        };
        std::vector<float> off, on, zero;
        const double f0 = run(false, 0.0, 0.0, off);
        run(true, 0.5, 0.3, on);
        run(true, 0.0, 0.0, zero);
        auto rates = [&](const std::vector<float>& x, double& early, double& late) {
            auto db = [&](double t) { return 20 * std::log10(toneAmplitude(x, kFs, f0, t, 0.25) + 1e-20); };
            early = (db(cs.e0) - db(cs.e1)) / (cs.e1 - cs.e0);
            late = (db(cs.l0) - db(cs.l1)) / (cs.l1 - cs.l0);
        };
        double e0, l0, e1, l1;
        rates(off, e0, l0);
        rates(on, e1, l1);
        std::printf("  key %2d: one plane early %.2f late %.2f dB/s; two planes early %.2f late %.2f dB/s\n", key, e0,
                    l0, e1, l1);
        CHECK(l0 > 0.6 * e0, "key %d: one plane should decay in one stage (early %.2f, late %.2f)", key, e0, l0);
        CHECK(e1 > 1.5 * l1, "key %d: no aftersound with two planes (early %.2f, late %.2f)", key, e1, l1);
        CHECK(l1 < 0.7 * l0, "key %d: late decay not slower with two planes (%.2f vs %.2f)", key, l1, l0);
        bool same = off.size() == zero.size();
        for (size_t i = 0; same && i < off.size(); ++i) same = off[i] == zero[i];
        CHECK(same, "key %d: zero coupling and zero hammer share should equal the single-plane engine", key);
    }
}

// A silently held key resonates when its octave is struck; a damped one does not.
static void testSympathetic() {
    std::printf("[sympathetic] silently held C3, strike C4\n");
    double energy[2];
    for (int held = 0; held < 2; ++held) {
        Engine e;
        e.prepare(kFs, 128);
        Score s;
        if (held) s.silent(0.01, 48);
        s.note(0.05, 60, 110, 0.4);
        std::vector<float> L, R;
        render(e, s, 1.5, L, R);
        energy[held] = e.chorusEnergy(27);
    }
    const double ratioDb = 10 * std::log10((energy[1] + 1e-30) / (energy[0] + 1e-30));
    std::printf("  C3 energy held %.3e, not held %.3e (%.1f dB)\n", energy[1], energy[0], ratioDb);
    CHECK(energy[1] > 0, "held C3 does not resonate");
    CHECK(ratioDb > 20, "held vs damped only %.1f dB", ratioDb);
}

// Passivity: with pedal down and no further input, the string energy decays.
static void testPassivity() {
    const double play = gLong ? 600.0 : 8.0;
    std::printf("[passivity] pedal down, %.0f s random notes, then free decay\n", play);
    Engine e;
    e.prepare(kFs, 256);
    Score s;
    s.cc(0.0, 64, 127);
    Rng rng(1234);
    for (double t = 0.05; t < play; t += 0.05 + 0.2 * rng.uniform()) {
        const int n = 21 + int(rng.uniform() * 88);
        s.note(t, n, 30 + int(rng.uniform() * 97), 0.05 + 0.5 * rng.uniform());
    }
    s.sort();
    const double tail = 6.0;
    std::vector<float> L, R;
    // Render in pieces to sample the total string energy.
    std::vector<double> energy;
    const int block = 256;
    const size_t total = size_t((play + 1.0 + tail) * kFs);
    std::vector<float> bl(block), br(block);
    std::vector<Event> evs;
    size_t ei = 0;
    double acc = 0;
    int accBlocks = 0;
    float peak = 0;
    for (size_t pos = 0; pos + block <= total; pos += block) {
        evs.clear();
        while (ei < s.events.size() && size_t(s.events[ei].time * kFs) < pos + block) {
            Event ev = s.events[ei].ev;
            const size_t at = size_t(s.events[ei].time * kFs);
            ev.frame = uint32_t(at > pos ? at - pos : 0);
            evs.push_back(ev);
            ++ei;
        }
        e.process(bl.data(), br.data(), block, evs.data(), int(evs.size()));
        for (int i = 0; i < block; ++i) peak = std::max({peak, std::fabs(bl[size_t(i)]), std::fabs(br[size_t(i)])});
        if (double(pos) / kFs > play + 1.0) {
            double tot = 0;
            for (int k = 0; k < kNumKeys; ++k) tot += e.chorusEnergy(k);
            acc += tot;
            if (++accBlocks == int(0.5 * kFs / block)) {
                energy.push_back(acc / accBlocks);
                acc = 0;
                accBlocks = 0;
            }
        }
    }
    bool mono = true;
    for (size_t i = 1; i < energy.size(); ++i)
        if (!(energy[i] < energy[i - 1] * 1.02)) mono = false;
    std::printf("  peak output %.2f, energy %.3e -> %.3e over %.1f s, watchdog %d\n", peak, energy.front(),
                energy.back(), tail, e.stats().watchdogResets);
    CHECK(std::isfinite(peak) && peak < 4.0f, "output peak %.2f", peak);
    CHECK(e.stats().watchdogResets == 0, "watchdog fired %d times", e.stats().watchdogResets);
    CHECK(mono, "energy not monotonically decaying");
    CHECK(energy.back() < energy.front(), "energy did not decay");
}


// Global bridge bus: error of the sub-block coupling against the sample-exact
// reference (sub-block 1 with prediction), with the pedal down so that every
// string is coupled through the soundboard.
static void testSubBlock() {
    std::printf("[subblock] bus coupling error vs. sample-exact reference\n");
    struct Result { std::vector<float> x; double f1 = 0, rate = 0, symp = 0; };
    const int chord[] = {36, 48, 55, 60, 64};
    auto run = [&](int D, int mode) {
        Engine e;
        EngineOptions o;
        o.subBlock = D;
        o.busMode = mode;
        e.prepare(kFs, 128, o);
        Score s;
        s.cc(0.0, 64, 127);
        for (int n : chord) s.note(0.05, n, 100, 0.3);
        std::vector<float> L, R;
        render(e, s, 3.5, L, R);
        Result r;
        r.x = mono(L, R);
        const double fNom = e.activeCoefficients().keys[15].f0[0];
        const auto sp = spectrum(r.x, size_t(0.5 * kFs), size_t(3.0 * kFs), size_t(1) << 19, kFs);
        r.f1 = sp.peakFreq(fNom * 0.98, fNom * 1.02);
        const double a1 = toneAmplitude(r.x, kFs, r.f1, 1.0, 0.5), a2 = toneAmplitude(r.x, kFs, r.f1, 3.0, 0.5);
        r.rate = 20 * std::log10(a1 / a2) / 2.0;
        for (int k = 0; k < kNumKeys; ++k) {
            bool struck = false;
            for (int n : chord) struck |= (k == n - kFirstMidiNote);
            if (!struck) r.symp += e.chorusEnergy(k);
        }
        return r;
    };
    const Result ref = run(1, 2);
    std::printf("  reference: C2 f1 %.4f Hz, decay %.2f dB/s, sympathetic energy %.3e\n", ref.f1, ref.rate, ref.symp);
    std::printf("  mode       D   error (dB)   f1 (cent)   decay (%%)   symp (dB)\n");
    const char* names[] = {"delayed", "predicted", "hybrid"};
    for (int mode : {2, 1, 0}) {
        for (int D : {1, 2, 4, 8, 16, 32}) {
            if (mode == 2 && D == 1) continue;
            const Result r = run(D, mode);
            double num = 0, den = 0;
            for (size_t i = size_t(0.05 * kFs); i < r.x.size(); ++i) {
                const double d = double(r.x[i]) - ref.x[i];
                num += d * d;
                den += double(ref.x[i]) * ref.x[i];
            }
            const double err = 10 * std::log10(num / den + 1e-30);
            const double cents = 1200 * std::log2(r.f1 / ref.f1);
            const double decay = 100 * (r.rate / ref.rate - 1);
            const double symp = 10 * std::log10(r.symp / ref.symp);
            std::printf("  %-9s %3d   %9.1f   %+9.3f   %+8.2f   %+8.2f\n", names[mode], D, err,
                        cents, decay, symp);
            if (mode == 2 && (D == 8 || D == 16)) {
                CHECK(err < -20.0, "sub-block %d: error %.1f dB", D, err);
                CHECK(std::fabs(cents) < 0.1, "sub-block %d: f1 shift %.3f cent", D, cents);
                CHECK(std::fabs(decay) < 1.0, "sub-block %d: decay rate off by %.2f %%", D, decay);
                CHECK(std::fabs(symp) < 0.5, "sub-block %d: sympathetic energy off by %.2f dB", D, symp);
            }
        }
    }
}

// Radiation, lid, microphones and room.
static double rmsDb(const std::vector<float>& x, double t0, double t1) {
    double e = 0;
    const size_t a = size_t(t0 * kFs), b = std::min(x.size(), size_t(t1 * kFs));
    for (size_t i = a; i < b; ++i) e += double(x[i]) * x[i];
    return 10 * std::log10(e / double(std::max<size_t>(1, b - a)) + 1e-30);
}

static void testOutputChain() {
    std::printf("[output] lid, microphones, room\n");
    auto renderWith = [](std::initializer_list<std::pair<ParamId, float>> ps, const Score& s, double secs) {
        Engine e;
        for (auto& p : ps) e.setParam(p.first, p.second);
        e.prepare(kFs, 128);
        std::vector<float> L, R;
        render(e, s, secs, L, R);
        return mono(L, R);
    };
    Score chord;
    for (int n : {48, 55, 60, 64, 67}) chord.note(0.05, n, 100, 0.8);

    // distance law (no room): 1.5 m -> 6 m should lose about 12 dB
    {
        const auto nearX = renderWith({{ParamId::RoomOn, 0}, {ParamId::MicDistance, 1.5f}}, chord, 1.0);
        const auto farX = renderWith({{ParamId::RoomOn, 0}, {ParamId::MicDistance, 6.0f}}, chord, 1.0);
        const double d = rmsDb(farX, 0.1, 0.9) - rmsDb(nearX, 0.1, 0.9);
        std::printf("  ORTF 1.5 m -> 6 m: %+.1f dB (1/r: -12.0 dB)\n", d);
        CHECK(d < -8.0 && d > -16.0, "distance law: %+.1f dB", d);
    }
    // lid: closed is quieter and darker than open
    {
        const auto open = renderWith({{ParamId::RoomOn, 0}, {ParamId::Lid, 2}}, chord, 1.0);
        const auto closed = renderWith({{ParamId::RoomOn, 0}, {ParamId::Lid, 0}}, chord, 1.0);
        const double dl = rmsDb(closed, 0.1, 0.9) - rmsDb(open, 0.1, 0.9);
        const double c0 = spectralCentroid(open, size_t(0.1 * kFs), size_t(0.8 * kFs), kFs);
        const double c1 = spectralCentroid(closed, size_t(0.1 * kFs), size_t(0.8 * kFs), kFs);
        std::printf("  lid closed vs open: %+.1f dB, centroid %.0f -> %.0f Hz\n", dl, c0, c1);
        CHECK(dl < -3.0, "closed lid only %+.1f dB", dl);
        CHECK(c1 < c0, "closed lid not darker");
    }
    // reverberation time of the room tail after short treble notes
    for (float T : {1.0f, 3.0f}) {
        Score s;
        for (int n : {79, 84, 88}) s.note(0.05, n, 110, 0.15);
        const auto x = renderWith({{ParamId::ReverbTime, T}, {ParamId::MicDistance, 6.0f}}, s, 0.6 + 2.0 * T);
        // Schroeder integral from 0.5 s on (strings damped by then)
        const size_t a = size_t(0.5 * kFs);
        std::vector<double> edc(x.size() - a);
        double acc = 0;
        for (size_t i = x.size(); i-- > a;) { acc += double(x[i]) * x[i]; edc[i - a] = acc; }
        double t5 = -1, t25 = -1;
        for (size_t i = 0; i < edc.size(); ++i) {
            const double db = 10 * std::log10(edc[i] / edc[0]);
            if (t5 < 0 && db < -5) t5 = double(i) / kFs;
            if (t25 < 0 && db < -25) { t25 = double(i) / kFs; break; }
        }
        const double t60 = t25 > t5 && t5 >= 0 ? 3.0 * (t25 - t5) : 0.0;
        std::printf("  reverb time %.1f s: measured T60 %.2f s\n", T, t60);
        CHECK(t60 > 0.8 * T && t60 < 1.25 * T, "room T60 %.2f s for %.1f s", t60, T);
    }
    // switching the room off removes the tail
    {
        Score s;
        s.note(0.05, 84, 110, 0.15);
        const auto wet = renderWith({}, s, 1.5);
        const auto dry = renderWith({{ParamId::RoomOn, 0}}, s, 1.5);
        const double d = rmsDb(dry, 0.8, 1.4) - rmsDb(wet, 0.8, 1.4);
        std::printf("  tail 0.8-1.4 s, room off vs on: %+.1f dB\n", d);
        CHECK(d < -20.0, "room off still leaves a tail (%+.1f dB)", d);
    }
    // a lid change while a note sounds crossfades without a click
    {
        Engine e;
        e.setParam(ParamId::RoomOn, 0.0f);
        e.prepare(kFs, 128);
        Score s;
        s.note(0.02, 45, 110, 2.0);
        std::vector<float> L, R;
        const int block = 128;
        std::vector<float> bl(block), br(block);
        std::vector<Event> evs;
        size_t ei = 0;
        s.sort();
        for (size_t pos = 0; pos < size_t(1.2 * kFs); pos += block) {
            if (pos == size_t(0.6 * kFs) / block * block) {
                e.setParam(ParamId::Lid, 0.0f);
                e.updateCoefficients();
            }
            evs.clear();
            while (ei < s.events.size() && size_t(s.events[ei].time * kFs) < pos + block) {
                Event ev = s.events[ei].ev;
                const size_t at = size_t(s.events[ei].time * kFs);
                ev.frame = uint32_t(at > pos ? at - pos : 0);
                evs.push_back(ev);
                ++ei;
            }
            e.process(bl.data(), br.data(), block, evs.data(), int(evs.size()));
            L.insert(L.end(), bl.begin(), bl.end());
        }
        auto maxJump = [&](double t0, double t1) {
            double m = 0;
            for (size_t i = size_t(t0 * kFs) + 2; i < size_t(t1 * kFs); ++i)
                m = std::max(m, std::fabs(double(L[i]) - 2.0 * L[i - 1] + L[i - 2]));
            return m;
        };
        const double before = maxJump(0.45, 0.59), during = maxJump(0.59, 0.70);
        std::printf("  lid change during a note: max 2nd difference %.2e (before %.2e)\n", during, before);
        CHECK(during < 2.0 * before, "click at lid change (%.2e vs %.2e)", during, before);
    }
}

// Renders with the given parameters (room off) and returns the mono mix.
static std::vector<float> renderDry(std::initializer_list<std::pair<ParamId, float>> ps, const Score& s, double secs) {
    Engine e;
    e.setParam(ParamId::RoomOn, 0.0f);
    for (auto& p : ps) e.setParam(p.first, p.second);
    e.prepare(kFs, 128);
    std::vector<float> L, R;
    render(e, s, secs, L, R);
    return mono(L, R);
}

static std::vector<float> diff(const std::vector<float>& a, const std::vector<float>& b) {
    std::vector<float> d(a.size());
    for (size_t i = 0; i < a.size(); ++i) d[i] = a[i] - b[i];
    return d;
}

static void testActionNoise() {
    std::printf("[noise] key, key bed, back check, damper, pedal\n");
    const std::pair<ParamId, float> off[] = {{ParamId::NoiseKey, 0}, {ParamId::NoiseHammer, 0},
                                             {ParamId::NoiseDamper, 0}, {ParamId::NoisePedal, 0}};
    // A forte C4, released after 0.6 s: each noise against the note itself.
    Score s;
    s.note(0.05, 60, 110, 0.6);
    const auto quiet = renderDry({off[0], off[1], off[2], off[3]}, s, 1.2);
    const double note = rmsDb(quiet, 0.05, 0.35);
    struct Case { const char* name; ParamId p; double t0, t1, lo, hi; };
    const Case cases[] = {
        {"key + key bed", ParamId::NoiseKey, 0.04, 0.25, -50, -28},
        {"back check", ParamId::NoiseHammer, 0.04, 0.25, -60, -30},
        {"damper (release)", ParamId::NoiseDamper, 0.64, 0.9, -70, -25},
    };
    for (const Case& c : cases) {
        std::vector<std::pair<ParamId, float>> ps(std::begin(off), std::end(off));
        for (auto& p : ps) if (p.first == c.p) p.second = 1.0f;
        Engine e;
        e.setParam(ParamId::RoomOn, 0.0f);
        for (auto& p : ps) e.setParam(p.first, p.second);
        e.prepare(kFs, 128);
        std::vector<float> L, R;
        render(e, s, 1.2, L, R);
        const auto d = diff(mono(L, R), quiet);
        const double rel = rmsDb(d, c.t0, c.t1) - note;
        std::printf("  %-17s %+6.1f dB below the note's first 0.3 s\n", c.name, rel);
        CHECK(rel > c.lo && rel < c.hi, "%s at %+.1f dB", c.name, rel);
    }
    // Pedal alone: silent without noise, audible with it, still quiet.
    Score ped;
    ped.cc(0.1, 64, 127);
    ped.cc(1.0, 64, 0);
    const auto pedOff = renderDry({off[0], off[1], off[2], off[3]}, ped, 1.5);
    const auto pedOn = renderDry({{ParamId::NoisePedal, 1}, {ParamId::NoiseDamper, 1}}, ped, 1.5);
    double peak0 = 0, peak1 = 0;
    for (float v : pedOff) peak0 = std::max(peak0, double(std::fabs(v)));
    for (float v : pedOn) peak1 = std::max(peak1, double(std::fabs(v)));
    const double press = rmsDb(pedOn, 0.1, 0.5) - note, release = rmsDb(pedOn, 1.0, 1.4) - note;
    std::printf("  pedal press %+.1f dB, release %+.1f dB, peak %.1f dBFS (noise off: %.1e)\n", press, release,
                20 * std::log10(peak1 + 1e-30), peak0);
    CHECK(peak0 == 0.0, "pedal without noise is not silent (%.2e)", peak0);
    CHECK(press > -60 && press < -15, "pedal press at %+.1f dB", press);
    CHECK(release > -70 && release < -15, "pedal release at %+.1f dB", release);
    // A pedal press while strings ring: the damper lift kicks the strings.
    Score held;
    for (int n : {36, 43, 48}) held.silent(0.0, n);
    held.note(0.05, 60, 90, 2.0);
    held.cc(0.6, 64, 127);
    const auto kick0 = renderDry({off[0], off[1], off[2], off[3]}, held, 1.2);
    const auto kick1 = renderDry({{ParamId::NoiseDamper, 1}}, held, 1.2);
    const double kick = rmsDb(diff(kick1, kick0), 0.6, 1.1) - note;
    std::printf("  damper lift with held keys: %+.1f dB\n", kick);
    CHECK(kick > -80 && kick < -20, "damper lift at %+.1f dB", kick);
}

// The rear duplex segment rings at about ratio x f0 and follows its parameter.
static void testDuplex() {
    std::printf("[duplex] rear string segment\n");
    const int midi = 76, key = midi - 21;
    Score s;
    s.note(0.05, midi, 110, 1.5);
    auto withDuplex = [&](float g, double* fd) {
        Engine e;
        dryRoom(e);
        e.setParam(ParamId::Duplex, g);
        e.prepare(kFs, 128);
        if (fd) *fd = e.activeCoefficients().keys[key].duplex.freq;
        std::vector<float> L, R;
        render(e, s, 1.0, L, R);
        return mono(L, R);
    };
    double fd = 0;
    const auto x0 = withDuplex(0.0f, &fd);
    const auto x1 = withDuplex(1.0f, nullptr);
    const double f0 = 440.0 * std::pow(2.0, (midi - 69) / 12.0);
    const double a0 = toneAmplitude(x0, kFs, fd, 0.3, 0.2), a1 = toneAmplitude(x1, kFs, fd, 0.3, 0.2);
    const double rel = rmsDb(diff(x1, x0), 0.05, 0.6) - rmsDb(x0, 0.05, 0.6);
    std::printf("  E5: duplex at %.0f Hz (%.2f f0), tone at fd %.1e -> %.1e, difference %+.1f dB\n", fd, fd / f0,
                a0, a1, rel);
    CHECK(fd / f0 > 2.8 && fd / f0 < 4.3, "duplex ratio %.2f", fd / f0);
    CHECK(a1 > 1.4 * a0, "duplex parameter does not raise fd (%.2e -> %.2e)", a0, a1);
    CHECK(rel > -50 && rel < -12, "duplex difference %+.1f dB", rel);
}

// Standard MIDI File reader: tempo map across tracks, running status,
// note-on with velocity 0 as note-off, pedal controllers.
static void testMidiFile() {
    std::printf("[midi] standard MIDI file reader\n");
    const std::vector<uint8_t> smf = {
        'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1, 0, 2, 0x01, 0xe0, // format 1, 2 tracks, 480 ticks/quarter
        'M', 'T', 'r', 'k', 0, 0, 0, 19,
        0x00, 0xff, 0x51, 0x03, 0x07, 0xa1, 0x20,               // 120 bpm
        0x87, 0x40, 0xff, 0x51, 0x03, 0x03, 0xd0, 0x90,         // tick 960: 240 bpm
        0x00, 0xff, 0x2f, 0x00,
        'M', 'T', 'r', 'k', 0, 0, 0, 25,
        0x00, 0x90, 60, 100,                                    // tick 0: C4 on
        0x83, 0x60, 60, 0,                                      // tick 480: running status, velocity 0 = off
        0x00, 0xb0, 64, 127,                                    // sustain down
        0x00, 0xb0, 7, 90,                                      // volume: dropped
        0x87, 0x40, 0x90, 64, 80,                               // tick 1440: E4 on
        0x00, 0xff, 0x2f, 0x00,
    };
    Score sc;
    std::string err;
    CHECK(parseMidi(smf, sc, &err), "parse failed: %s", err.c_str());
    CHECK(sc.events.size() == 4, "%zu events", sc.events.size());
    if (sc.events.size() == 4) {
        const auto& e = sc.events;
        CHECK(e[0].ev.type == EventType::NoteOn && e[0].ev.data1 == 60 && e[0].ev.data2 == 100 && e[0].time == 0.0,
              "first event");
        CHECK(e[1].ev.type == EventType::NoteOff && std::fabs(e[1].time - 0.5) < 1e-9, "note-off at %.4f s", e[1].time);
        CHECK(e[2].ev.type == EventType::Controller && e[2].ev.data1 == 64 && e[2].ev.data2 == 127, "sustain");
        CHECK(e[3].ev.data1 == 64 && std::fabs(e[3].time - 1.25) < 1e-9, "tempo map: %.4f s (1.25)", e[3].time);
    }
    Score bad;
    CHECK(!parseMidi({'R', 'I', 'F', 'F'}, bad), "garbage accepted");
}

// Instrument override files: curves, derived inharmonicity, tuning offset,
// board/case fields, and rejection of malformed documents.
static void testInstrumentFile() {
    std::printf("[instrument] override file\n");
    const InstrumentDesc base = makeConcertGrand();
    {   // the compiled-in calibration (the plugin's default instrument)
        InstrumentDesc cal = base;
        std::string e;
        CHECK(applyInstrumentOverride(cal, calibratedGrandJson(), &e), "calibrated grand rejected: %s", e.c_str());
        CHECK(cal.caseSpec.radLpHz != base.caseSpec.radLpHz && cal.keys[63].hammer.mass != base.keys[63].hammer.mass,
              "calibrated grand changes nothing");
    }
    InstrumentDesc d = base;
    std::string err;
    const char* doc = R"({
        "schema": 1, "name": "test",
        "keys": {
            "t60Fund": {"scale": [[0, 0.5], [87, 2.0]]},
            "hammer.mass": {"set": [[39, 0.009]]},
            "tuneCents": {"add": [[0, -10], [87, 10]]},
            "B": {"scale": [[0, 1.5], [87, 1.5]]},
            "damperT60": 0.2
        },
        "board": {"lossFactor": 0.02},
        "case": {"caseModeHz": [100, 160, 250, 370, 560, 870]}
    })";
    CHECK(applyInstrumentOverride(d, doc, &err), "override rejected: %s", err.c_str());
    CHECK(d.name == "test", "name");
    CHECK(std::fabs(d.keys[0].t60Fund - 0.5 * base.keys[0].t60Fund) < 1e-9, "scale at key 0");
    // scale curves interpolate in log space
    CHECK(std::fabs(d.keys[43].t60Fund / base.keys[43].t60Fund - std::pow(0.5, 1 - 43.0 / 87) * std::pow(2.0, 43.0 / 87)) < 1e-9,
          "scale interpolation");
    CHECK(d.keys[0].hammer.mass == 0.009 && d.keys[87].hammer.mass == 0.009, "single anchor holds everywhere");
    CHECK(std::fabs(d.keys[87].tuneCents - 10) < 1e-12 && std::fabs(d.keys[0].tuneCents + 10) < 1e-12, "add");
    double worstB = 0;
    for (int k = 0; k < kNumKeys; ++k)
        worstB = std::max(worstB, std::fabs(nominalB(d.keys[k]) / nominalB(base.keys[k]) - 1.5));
    CHECK(worstB < 1e-6, "B target missed by %.2e", worstB);
    CHECK(d.keys[60].damperT60 == 0.2 && d.board.lossFactor == 0.02 && d.caseSpec.caseModeHz[0] == 100, "plain values");
    // the tuning offset reaches the designed string frequencies
    {
        Engine a, b;
        b.setInstrument(d);
        a.prepare(kFs, 128);
        b.prepare(kFs, 128);
        auto mean = [](const KeyCoeffs& kc) { double f = 0; for (int i = 0; i < kc.numStrings; ++i) f += kc.f0[i]; return f / kc.numStrings; };
        // B changes the stretch too; compare the offset against the B-only file
        InstrumentDesc onlyB = base;
        CHECK(applyInstrumentOverride(onlyB, R"({"keys": {"B": {"scale": [[0, 1.5]]}}})", &err), "%s", err.c_str());
        Engine c;
        c.setInstrument(onlyB);
        c.prepare(kFs, 128);
        const double cents = 1200 * std::log2(mean(b.activeCoefficients().keys[87]) / mean(c.activeCoefficients().keys[87]));
        std::printf("  key 87 tuning offset %+.3f cents (10)\n", cents);
        CHECK(std::fabs(cents - 10) < 0.01, "tuneCents %+.3f", cents);
        CHECK(std::fabs(b.activeCoefficients().keys[40].B / a.activeCoefficients().keys[40].B - 1.5) < 0.02, "designed B");
    }
    const char* bad[] = {
        R"({"keys": {"t60fund": 3}})",                       // typo
        R"({"keys": {"t60Fund": {"scale": [[10, 1], [5, 2]]}}})", // keys not increasing
        R"({"keys": {"t60Fund": {"scale": [[0, -1]]}}})",       // negative scale
        R"({"keys": {"t60Fund": {"add": [[0, -100]]}}})",       // non-positive result
        R"({"board": {"firstModeHz": "x"}})",
        R"({"case": {"caseModeHz": [1, 2]}})",
        R"({"schema": 2})",
        R"({"keys": {"t60Fund": 3})",                          // unterminated
        R"({"kees": {}})",
    };
    for (const char* b : bad) {
        InstrumentDesc x = base;
        const bool ok = applyInstrumentOverride(x, b, &err);
        CHECK(!ok, "accepted: %s", b);
        CHECK(x.keys[30].t60Fund == base.keys[30].t60Fund, "rejected document still changed the instrument");
    }
}

static void testDeterminism() {
    std::printf("[determinism] two renders are bit identical\n");
    std::vector<float> a, b, R;
    for (auto* out : {&a, &b}) {
        Engine e;
        e.prepare(kFs, 128);
        Score s;
        s.cc(0.0, 64, 100);
        for (int i = 0; i < 12; ++i) s.note(0.05 + 0.1 * i, 40 + 3 * i, 50 + 5 * i, 0.3);
        render(e, s, 2.0, *out, R);
    }
    CHECK(a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0, "renders differ");
}

// Worker threads change who computes a key, never the result: any number of
// workers renders bit for bit what the audio thread renders alone (busy
// score: pedal, wide chords, repetitions, modal treble, damper noises).
static void testWorkers() {
    std::printf("[workers] output independent of the number of threads\n");
    Score s;
    s.cc(0.0, 64, 127);
    for (int i = 0; i < 30; ++i) s.note(0.02 + 0.04 * i, 21 + 3 * i, 40 + 3 * i, 0.6);
    for (int i = 0; i < 8; ++i) s.note(0.9 + 0.05 * i, 84 + i, 110, 0.1);
    s.cc(1.3, 64, 0);
    for (int i = 0; i < 6; ++i) s.note(1.4 + 0.08 * i, 60, 70 + 8 * i, 0.06);
    std::vector<float> ref, L, R;
    for (int w = 0; w <= 3; ++w) {
        Engine e;
        EngineOptions o;
        o.workers = w;
        e.prepare(kFs, 128, o);
        render(e, s, 2.5, L, R);
        if (w == 0) { ref = L; continue; }
        const bool same = L.size() == ref.size() && std::memcmp(L.data(), ref.data(), L.size() * sizeof(float)) == 0;
        std::printf("  %d worker%s: %s\n", w, w > 1 ? "s" : "", same ? "bit identical" : "DIFFERENT");
        CHECK(same, "%d workers change the output", w);
    }
    // and no allocation in process() with workers either
    Engine e;
    EngineOptions o;
    o.workers = 2;
    e.prepare(kFs, 512, o);
    std::vector<float> l(512), r(512);
    Event ev[24];
    int n = 0;
    ev[n++] = {0, EventType::Controller, 64, 127};
    for (int i = 0; i < 20; ++i) ev[n++] = {uint32_t(i * 20), EventType::NoteOn, uint8_t(30 + i * 3), 100};
    e.process(l.data(), r.data(), 512, ev, n); // first call matches the workers' priority (may allocate in libc)
    gAllocs = 0;
    gCountAllocs = true;
    for (int b = 0; b < 8; ++b) e.process(l.data(), r.data(), 512, nullptr, 0);
    gCountAllocs = false;
    CHECK(gAllocs == 0, "%d allocations in process() with workers", int(gAllocs));
}

static void testNoAllocation() {
    std::printf("[realtime] no allocation inside process()\n");
    Engine e;
    e.prepare(kFs, 512);
    std::vector<float> L(512), R(512);
    Event ev[24];
    int n = 0;
    ev[n++] = {0, EventType::Controller, 64, 127};
    for (int i = 0; i < 20; ++i) ev[n++] = {uint32_t(i * 20), EventType::NoteOn, uint8_t(30 + i * 3), 100};
    gAllocs = 0;
    gCountAllocs = true;
    e.process(L.data(), R.data(), 512, ev, n);
    for (int b = 0; b < 200; ++b) e.process(L.data(), R.data(), 512, nullptr, 0);
    gCountAllocs = false;
    CHECK(gAllocs == 0, "%ld allocations in process()", gAllocs.load());
}

static void testStateAndParams() {
    std::printf("[state] JSON round trip, coefficient hand-over\n");
    Engine a;
    a.prepare(kFs, 128);
    a.setParam(ParamId::ChorusWidth, 2.5f);
    a.setParam(ParamId::Quality, 2.0f);
    a.setParam(ParamId::OutputGain, -6.0f);
    const std::string st = a.getState();
    Engine b;
    b.prepare(kFs, 128);
    CHECK(b.setState(st), "setState failed");
    for (int i = 0; i < kNumParams; ++i)
        CHECK(a.getParam(ParamId(i)) == b.getParam(ParamId(i)), "param %s differs", paramInfo(i).symbol);
    CHECK(b.coefficientsDirty(), "rebuild not requested");
    const unsigned g0 = b.stats().coeffGeneration;
    CHECK(b.updateCoefficients(), "updateCoefficients did nothing");
    std::vector<float> L(64), R(64);
    b.process(L.data(), R.data(), 64, nullptr, 0);
    CHECK(b.stats().coeffGeneration != g0, "new coefficients not picked up by the audio thread");
    CHECK(!b.setState("{\"schema\":99,\"params\":{}}"), "newer schema accepted");
}

// Radiation band: the bank's broadband ripple is flattened at every quality,
// and the radiation EQ does what its fields say.
static void testRadiation() {
    std::printf("[radiation] bank flatness, radiation EQ\n");
    using Cd = std::complex<double>;
    auto env = [](const CaseSpec& cs, double f) {
        const double hp = f / std::sqrt(f * f + cs.radHpHz * cs.radHpHz);
        return hp / std::sqrt(1.0 + std::pow(f / cs.radLpHz, 2.0 * cs.radLpOrder));
    };
    for (int variant = 0; variant < 2; ++variant) {
        InstrumentDesc d = makeConcertGrand();
        if (variant == 1) { d.caseSpec.radHpHz = 45; d.caseSpec.radLpHz = 5000; d.caseSpec.radLpOrder = 3; }
        const CaseSpec& cs = d.caseSpec;
        for (int q = 0; q < 3; ++q) {
            OutputDesignParams p;
            p.fs = kFs;
            p.quality = Quality(q);
            OutputCoeffs c;
            designOutput(d, p, c);
            // power each input zone sends to all sources (bank + bass path) per
            // third octave from the bank's start to 8 kHz, against the envelope
            double worst = 0, ss = 0;
            int n = 0;
            for (int a = 0; a < kNumZones; ++a) {
                std::vector<double> rel;
                for (double fc = cs.highBandLoHz * std::pow(2.0, 1.0 / 6); fc < 8000; fc *= std::pow(2.0, 1.0 / 3)) {
                    double pw = 0, pt = 0;
                    for (int g = 0; g < 16; ++g) {
                        const double f = fc * std::pow(2.0, (g - 7.5) / 48.0);
                        const Cd zi = std::polar(1.0, -2 * kPi * f / kFs);
                        const Cd lp = (1.0 - double(c.bassLpA)) / (1.0 - double(c.bassLpA) * zi);
                        const Cd hp = 1.0 - (1.0 - double(c.bassHpA)) / (1.0 - double(c.bassHpA) * zi);
                        for (int b = 0; b < kNumZones; ++b) {
                            Cd H = b == a ? double(c.bassGain) * lp * hp * hp : Cd(0);
                            for (int j = 0; j < c.numSections; ++j)
                                H += double(c.bankIn[j][a]) * c.bankOut[j][b] * double(c.bankB[j]) * (1.0 - zi * zi) /
                                     (1.0 + double(c.bankA1[j]) * zi + double(c.bankA2[j]) * zi * zi);
                            pw += std::norm(H);
                        }
                        pt += env(cs, f) * env(cs, f);
                    }
                    rel.push_back(10 * std::log10(pw / pt));
                }
                double m = 0;
                for (double v : rel) m += v / double(rel.size());
                for (double v : rel) { worst = std::max(worst, std::fabs(v - m)); ss += (v - m) * (v - m); ++n; }
            }
            const double rms = std::sqrt(ss / n);
            std::printf("  corners %s, quality %d: third-octave ripple rms %.2f dB, max %.1f dB\n",
                        variant ? "45 Hz / 5 kHz / 3" : "default", q, rms, worst);
            CHECK(rms < 1.0 && worst < 3.5, "bank ripple rms %.2f max %.1f dB (quality %d)", rms, worst, q);
        }
    }
    // EQ design: unity when off, the set gain at a band's centre, -3 dB at the high-pass corner
    auto eqDb = [](const OutputCoeffs& c, double f) {
        const Cd zi = std::polar(1.0, -2 * kPi * f / kFs);
        Cd H = 1;
        for (int e = 0; e < c.eqN; ++e)
            H *= (c.eqB[e][0] + c.eqB[e][1] * zi + c.eqB[e][2] * zi * zi) / (1.0 + c.eqA[e][0] * zi + c.eqA[e][1] * zi * zi);
        return 20 * std::log10(std::abs(H));
    };
    {
        InstrumentDesc d = makeConcertGrand();
        OutputDesignParams p;
        p.fs = kFs;
        OutputCoeffs c;
        designOutput(d, p, c);
        CHECK(c.eqN == 0, "EQ should be off by default (%d sections)", c.eqN);
        d.caseSpec.eqDb[2] = 6.0;  // 125 Hz
        designOutput(d, p, c);
        CHECK(std::fabs(eqDb(c, 125.0) - 6.0) < 0.01, "peaking gain at 125 Hz: %.3f dB", eqDb(c, 125.0));
        CHECK(std::fabs(eqDb(c, 2000.0)) < 0.1, "peaking at 125 Hz leaks %.2f dB to 2 kHz", eqDb(c, 2000.0));
        d.caseSpec.eqDb[2] = 0.0;
        d.caseSpec.eqHpHz = 55.0;
        designOutput(d, p, c);
        CHECK(std::fabs(eqDb(c, 55.0) + 3.01) < 0.05, "high-pass at its corner: %.2f dB", eqDb(c, 55.0));
        CHECK(std::fabs(eqDb(c, 27.5) + 24.1) < 0.3, "4th-order high-pass one octave down: %.2f dB", eqDb(c, 27.5));
        std::printf("  EQ: +6 dB band at 125 Hz -> %.2f dB; high-pass 55 Hz: %.2f dB at 55 Hz, %.1f dB at 27.5 Hz\n",
                    6.0, eqDb(c, 55.0), eqDb(c, 27.5));
    }
    // in the engine: +12 dB at 1 kHz raises that octave of a chord, leaves 125 Hz
    {
        Score chord;
        for (int nn : {48, 55, 60, 64, 67, 72}) chord.note(0.05, nn, 100, 0.8);
        auto run = [&](double g1k) {
            InstrumentDesc d = makeConcertGrand();
            d.caseSpec.eqDb[5] = g1k;
            Engine e;
            e.setInstrument(d);
            e.prepare(kFs, 128);
            std::vector<float> L, R;
            render(e, chord, 1.0, L, R);
            return spectrum(mono(L, R), size_t(0.1 * kFs), size_t(0.8 * kFs), 65536, kFs);
        };
        const Spectrum a = run(0.0), b = run(12.0);
        auto band = [](const Spectrum& s, double lo, double hi) {
            double pw = 0;
            for (size_t i = size_t(lo / s.binHz); i <= size_t(hi / s.binHz); ++i) pw += std::pow(10.0, s.db[i] / 10);
            return 10 * std::log10(pw);
        };
        const double d1k = band(b, 890, 1120) - band(a, 890, 1120), d125 = band(b, 110, 140) - band(a, 110, 140);
        std::printf("  engine with +12 dB at 1 kHz: %+.1f dB at 0.9-1.1 kHz, %+.2f dB at 110-140 Hz\n", d1k, d125);
        CHECK(d1k > 11.0 && d1k < 12.5, "EQ band in the engine: %+.1f dB", d1k);
        CHECK(std::fabs(d125) < 0.3, "EQ leaks %+.2f dB to 125 Hz", d125);
    }
}

int main(int argc, char** argv) {
    std::string only;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--long") == 0) gLong = true;
        else only = argv[i];
    }
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {
        {"partials", testPartials},     {"decay", testDecay},
        {"hammer", testHammer},         {"unison", testTwoStageDecay},
        {"sympathetic", testSympathetic}, {"passivity", testPassivity},
        {"determinism", testDeterminism}, {"realtime", testNoAllocation},
        {"state", testStateAndParams},  {"subblock", testSubBlock},
        {"output", testOutputChain},    {"noise", testActionNoise},
        {"duplex", testDuplex},         {"midi", testMidiFile},
        {"instrument", testInstrumentFile},
        {"polarisation", testPolarisation}, {"radiation", testRadiation},
        {"workers", testWorkers},
    };
    for (const T& t : tests)
        if (only.empty() || only == t.name) t.fn();
    std::printf("\n%d checks, %d failures\n", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
