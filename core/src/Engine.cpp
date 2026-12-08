#include "aether/Engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__SSE__) || defined(__x86_64__)
#include <xmmintrin.h>
#endif

namespace aether {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kSleepEnergy = 1e-13f;   // (m/s)^2, about -130 dB re 1 m/s
constexpr float kWakeVb = 3e-8f;         // m/s board velocity that wakes an undamped string
constexpr float kWatchdogEnergy = 1e4f;  // (m/s)^2, anything above is a numerical blow-up
constexpr float kOutScale = 36.0f;       // bridge velocity (m/s) -> full scale: C4 v127 ~ -9 dBFS, 10-key ff pedal cluster ~ -3.5 dBFS

// Flush denormals to zero for the duration of process().
struct DenormalGuard {
#if defined(__aarch64__)
    uint64_t saved;
    DenormalGuard() {
        asm volatile("mrs %0, fpcr" : "=r"(saved));
        asm volatile("msr fpcr, %0" ::"r"(saved | (uint64_t(1) << 24)));
    }
    ~DenormalGuard() { asm volatile("msr fpcr, %0" ::"r"(saved)); }
#elif defined(__SSE__) || defined(__x86_64__)
    unsigned saved;
    DenormalGuard() : saved(_mm_getcsr()) { _mm_setcsr(saved | 0x8040); }
    ~DenormalGuard() { _mm_setcsr(saved); }
#else
    DenormalGuard() {}
#endif
};

inline float dbToLin(float db) { return std::pow(10.0f, db / 20.0f); }

} // namespace

Engine::Engine() {
    for (int i = 0; i < kNumParams; ++i) params_[i].store(paramInfo(i).def);
    desc_ = makeConcertGrand();
}

Engine::~Engine() = default;

void Engine::setInstrument(const InstrumentDesc& d) {
    desc_ = d;
    dirty_.store(true, std::memory_order_release);
}

DesignParams Engine::designParamsFromCurrent() const {
    DesignParams p;
    p.fs = fs_;
    p.quality = static_cast<Quality>(int(getParam(ParamId::Quality)));
    p.a4 = getParam(ParamId::TuningA4);
    p.stretch = getParam(ParamId::Stretch);
    p.chorusWidth = getParam(ParamId::ChorusWidth);
    p.lengthScale = getParam(ParamId::StringLength);
    p.strikeScale = getParam(ParamId::StrikePoint);
    p.intonation[0] = getParam(ParamId::IntonationBass);
    p.intonation[1] = getParam(ParamId::IntonationMid);
    p.intonation[2] = getParam(ParamId::IntonationTreble);
    p.modalFromKey = opt_.modalFromKey;
    p.rigidBridge = opt_.rigidBridge;
    return p;
}

void Engine::prepare(double sampleRate, int maxBlock, const EngineOptions& opt) {
    fs_ = sampleRate;
    maxBlock_ = std::max(1, maxBlock);
    opt_ = opt;
    opt_.subBlock = std::clamp(opt_.subBlock, 1, std::min(kMaxSubBlock, kVbRing / 2));
    opt_.modalFromKey = std::clamp(opt_.modalFromKey, 0, kNumKeys);

    for (auto& s : slots_) s = std::make_unique<CoeffSet>();
    audioSlot_ = 0;
    controlSlot_ = 1;
    middleSlot_.store(2);

    // One contiguous arena for all waveguide loops.
    size_t total = 0;
    for (int k = 0; k < opt_.modalFromKey; ++k)
        total += size_t(waveguideCapacity(fs_, k)) * size_t(std::clamp(desc_.keys[k].numStrings, 1, kMaxStringsPerKey));
    arena_.assign(total, 0.0f);
    size_t off = 0;
    for (int k = 0; k < kNumKeys; ++k) {
        Chorus& c = chorus_[k];
        c = Chorus{};
        if (k < opt_.modalFromKey) {
            const int cap = waveguideCapacity(fs_, k);
            for (int i = 0; i < std::clamp(desc_.keys[k].numStrings, 1, kMaxStringsPerKey); ++i) {
                c.buf[i] = arena_.data() + off;
                c.cap[i] = cap;
                off += size_t(cap);
            }
        }
    }

    if (opt_.deferDesign) {
        slots_[audioSlot_]->generation = 0; // not ready
        dirty_.store(true);
    } else {
        designAll(desc_, designParamsFromCurrent(), *slots_[audioSlot_], &designCache_);
        dirty_.store(false);
        slots_[audioSlot_]->generation = ++generationCounter_;
    }
    cs_ = slots_[audioSlot_].get();
    boardModesActive_ = cs_->board.numModes;

    hpA_ = float(std::exp(-2 * kPi * 250.0 / fs_));
    lpA_ = float(std::exp(-2 * kPi * 7000.0 / fs_));
    reset();
}

void Engine::reset() {
    for (int k = 0; k < kNumKeys; ++k) {
        Chorus& c = chorus_[k];
        for (int i = 0; i < kMaxStringsPerKey; ++i)
            if (c.buf[i]) std::fill(c.buf[i], c.buf[i] + c.cap[i], 0.0f);
        float* bufs[kMaxStringsPerKey];
        int caps[kMaxStringsPerKey];
        for (int i = 0; i < kMaxStringsPerKey; ++i) { bufs[i] = c.buf[i]; caps[i] = c.cap[i]; }
        c = Chorus{};
        for (int i = 0; i < kMaxStringsPerKey; ++i) { c.buf[i] = bufs[i]; c.cap[i] = caps[i]; }
    }
    numAwake_ = 0;
    std::memset(boardS1_, 0, sizeof boardS1_);
    std::memset(boardS2_, 0, sizeof boardS2_);
    std::memset(boardV1_, 0, sizeof boardV1_);
    std::memset(vbRing_, 0, sizeof vbRing_);
    std::memset(resRing_, 0, sizeof resRing_);
    std::memset(vbPeak_, 0, sizeof vbPeak_);
    std::memset(hpX1_, 0, sizeof hpX1_);
    std::memset(hpY1_, 0, sizeof hpY1_);
    std::memset(lpY1_, 0, sizeof lpY1_);
    vbPos_ = 0;
    sustain_ = 0;
    outGainSmoothed_ = dbToLin(getParam(ParamId::OutputGain)) * kOutScale;
    updateDamperTargets();
    for (auto& c : chorus_) c.damper = c.damperTarget;
}

void Engine::setParam(ParamId id, float value) {
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return;
    const float v = clampParam(id, value);
    const float old = params_[i].exchange(v, std::memory_order_acq_rel);
    if (old != v && paramInfo(id).rebuild) dirty_.store(true, std::memory_order_release);
}

float Engine::getParam(ParamId id) const {
    const int i = static_cast<int>(id);
    if (i < 0 || i >= kNumParams) return 0.0f;
    return params_[i].load(std::memory_order_relaxed);
}

bool Engine::updateCoefficients() {
    if (!dirty_.exchange(false, std::memory_order_acq_rel)) return false;
    CoeffSet& dst = *slots_[controlSlot_];
    designAll(desc_, designParamsFromCurrent(), dst, &designCache_);
    dst.generation = ++generationCounter_;
    controlSlot_ = middleSlot_.exchange(controlSlot_ | kNewFlag, std::memory_order_acq_rel) & 3;
    return true;
}

void Engine::swapCoefficientsIfReady() {
    if (!(middleSlot_.load(std::memory_order_acquire) & kNewFlag)) return;
    audioSlot_ = middleSlot_.exchange(audioSlot_, std::memory_order_acq_rel) & 3;
    cs_ = slots_[audioSlot_].get();
    onCoefficientsChanged();
}

void Engine::onCoefficientsChanged() {
    for (auto& c : chorus_) c.modalDamperApplied = -1.0f;
    if (cs_->board.numModes != boardModesActive_) {
        std::memset(boardS1_, 0, sizeof boardS1_);
        std::memset(boardS2_, 0, sizeof boardS2_);
        std::memset(boardV1_, 0, sizeof boardV1_);
        boardModesActive_ = cs_->board.numModes;
    }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------

void Engine::applyEvent(const Event& e) {
    const int key = int(e.data1) - kFirstMidiNote;
    switch (e.type) {
    case EventType::NoteOn:
        if (key >= 0 && key < kNumKeys) {
            if (e.data2 == 0) noteOff(key, 64); else noteOn(key, e.data2);
        }
        break;
    case EventType::NoteOff:
        if (key >= 0 && key < kNumKeys) noteOff(key, e.data2);
        break;
    case EventType::KeyDownSilent:
        if (key >= 0 && key < kNumKeys) keyDownSilent(key);
        break;
    case EventType::Controller:
        if (e.data1 == 64) {
            sustain_ = e.data2 / 127.0f;
            updateDamperTargets();
        }
        break;
    case EventType::AllNotesOff:
        for (auto& c : chorus_) c.keyDown = false;
        sustain_ = 0;
        updateDamperTargets();
        break;
    default:
        break;
    }
}

void Engine::wake(int key) {
    Chorus& c = chorus_[key];
    if (c.awake) return;
    c.awake = true;
    c.energy = 0;
    c.awakeSamples = 0;
    c.modalDamperApplied = -1.0f;
    awakeList_[numAwake_++] = key;
}

void Engine::sleep(int key) {
    Chorus& c = chorus_[key];
    for (int i = 0; i < kMaxStringsPerKey; ++i) {
        if (c.buf[i]) std::fill(c.buf[i], c.buf[i] + c.cap[i], 0.0f);
        c.thX1[i] = c.thY1[i] = c.lossY1[i] = 0;
        std::fill(std::begin(c.disp[i]), std::end(c.disp[i]), 0.0f);
        std::fill(std::begin(c.q1[i]), std::end(c.q1[i]), 0.0f);
        std::fill(std::begin(c.q2[i]), std::end(c.q2[i]), 0.0f);
    }
    c.vJ1 = c.vJ2 = c.Fh1 = 0;
    c.energy = 0;
    c.hammer.active = false;
    c.awake = false;
}

void Engine::noteOn(int key, int velocity) {
    Chorus& c = chorus_[key];
    wake(key);
    c.keyDown = true;
    // The key travel lifts the damper well before the hammer arrives; the
    // modelled flight starts just below the string, so the damper is already up.
    c.damperTarget = 0;
    c.damper = 0;

    const float gamma = getParam(ParamId::VelocityCurve);
    const double x = std::pow(std::clamp(velocity, 1, 127) / 127.0, double(gamma));
    const double vMin = 0.3, vMax = 6.0;
    const double vh = vMin * std::pow(vMax / vMin, x);
    const double latency = getParam(ParamId::MechLatency);
    const double flight = 0.0003 + latency * std::min(0.2, 0.047 / vh);

    Hammer& h = c.hammer;
    h = Hammer{};
    h.active = true;
    h.vh = vh;
    h.yh = -vh * flight;
    h.ys = 0;
}

void Engine::noteOff(int key, int releaseVelocity) {
    Chorus& c = chorus_[key];
    c.keyDown = false;
    const double tFall = 0.05 + (0.01 - 0.05) * std::clamp(releaseVelocity, 0, 127) / 127.0;
    c.damperRate = float(1.0 / (tFall * fs_));
    updateDamperTargets();
}

void Engine::keyDownSilent(int key) {
    Chorus& c = chorus_[key];
    c.keyDown = true;
    c.damperRate = float(1.0 / (0.03 * fs_));
    updateDamperTargets();
}

void Engine::updateDamperTargets() {
    const float range = getParam(ParamId::HalfPedalRange);
    const float pedalDamp = std::clamp(1.0f - (sustain_ - 0.1f) / range, 0.0f, 1.0f);
    const int damperless = int(getParam(ParamId::DamperlessFrom)); // piano key number 1..88, 89 = none
    for (int k = 0; k < kNumKeys; ++k) {
        Chorus& c = chorus_[k];
        float t = c.keyDown ? 0.0f : pedalDamp;
        if (k + 1 >= damperless) t = 0.0f;
        if (t != c.damperTarget) {
            if (c.damperRate <= 0) c.damperRate = float(1.0 / (0.02 * fs_));
            c.damperTarget = t;
        }
    }
}

// ---------------------------------------------------------------------------
// Hammer: Stulov felt, implicit contact solved with safeguarded Newton
// ---------------------------------------------------------------------------

double Engine::hammerStep(Hammer& h, const HammerCoeffs& hc, double ysPred, double compliance) {
    const double dt = 1.0 / fs_;
    const double xPred = (h.yh + h.vh * dt) - ysPred;
    const double k = dt * dt / hc.mass + compliance;
    const double et = hc.eps / hc.tau;
    const double alpha = 1.0 - et * hc.cCur;
    const double beta = et * (hc.a * h.I + hc.cPrev * h.Xprev);
    const double F0 = hc.F0, p = hc.p;

    // Unknown: felt compression x in [0, xPred]; F = (xPred - x) / k.
    //   h(x) = F0 (alpha x^p - beta) - (xPred - x) / k = 0
    // h is increasing and convex, so Newton started at x = xPred (h >= 0)
    // converges monotonically from the right without leaving the bracket.
    double F = 0;
    if (xPred > 0 && alpha * std::pow(xPred, p) > beta) {
        const double invK = 1.0 / k;
        double xc = xPred;
        for (int it = 0; it < 30; ++it) {
            const double xp1 = std::pow(xc, p - 1);
            const double hv = F0 * (alpha * xp1 * xc - beta) - (xPred - xc) * invK;
            const double dh = F0 * alpha * p * xp1 + invK;
            double xn = xc - hv / dh;
            if (xn < 0) xn = 0;
            const bool done = std::fabs(xn - xc) <= 1e-12 * xPred;
            xc = xn;
            if (done) break;
        }
        F = (xPred - xc) * invK;
    }
    const double x = xPred - k * F;
    const double X = x > 0 ? std::pow(x, p) : 0.0;
    h.I = hc.a * h.I + hc.cCur * X + hc.cPrev * h.Xprev;
    h.Xprev = X;
    h.vh -= F * dt / hc.mass;
    h.yh += h.vh * dt;
    h.F = F;

    if (F > 0) {
        if (!h.contact) { h.contact = true; h.contactSamples = 0; h.peakF = 0; }
        ++h.contactSamples;
        h.peakF = std::max(h.peakF, F);
        h.sinceContact = 0;
    } else {
        if (h.contact) {
            h.contact = false;
            h.everContacted = true;
            if (!h.statsDone) { // statistics of the first (main) contact
                h.lastContactSamples = h.contactSamples;
                h.lastPeakF = h.peakF;
                h.statsDone = true;
            }
        }
        ++h.sinceContact;
    }
    if (!h.contact && ((h.everContacted && h.sinceContact > int(0.05 * fs_) && x < -1e-4) ||
                       h.sinceContact > int(1.0 * fs_)))
        h.active = false;
    return F;
}

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

float Engine::readVb(int zone, int age) const {
    return vbRing_[zone][(vbPos_ - age) & (kVbRing - 1)];
}

void Engine::processWaveguide(int key, int n, float sympGain) {
    const KeyCoeffs& kc = cs_->keys[key];
    Chorus& c = chorus_[key];
    const int ns = kc.numStrings;
    const int M = kc.dispM;
    const float* da1 = kc.dispA1;
    const float* da2 = kc.dispA2;
    const float gd = std::exp(c.damper * kc.lnDamperPerLoop);
    const float yR = kc.yR;
    const float sumZ = kc.sumZ;
    const float denom = 1.0f / (1.0f + yR * sumZ);
    const int zone = kc.zone;
    const int D = opt_.subBlock;
    float* zf = zoneF_[zone];
    Hammer& h = c.hammer;
    float eAcc = 0;

    float b0[kMaxStringsPerKey], twoZ[kMaxStringsPerKey];
    for (int i = 0; i < ns; ++i) { b0[i] = kc.wg[i].lossB0 * gd; twoZ[i] = 2.0f * kc.wg[i].Z; }

    double compliance = 0;
    if (h.active)
        for (int i = 0; i < ns; ++i)
            compliance += double(kc.wg[i].weight) * kc.wg[i].weight * kc.wg[i].inv2Z / fs_;

    for (int s = 0; s < n; ++s) {
        float vplus[kMaxStringsPerKey];
        float s2Zv = 0;
        for (int i = 0; i < ns; ++i) {
            const WaveguideString& ws = kc.wg[i];
            int r = c.w[i] - ws.N;
            if (r < 0) r += c.cap[i];
            const float x = c.buf[i][r];
            // fractional delay (Thiran)
            float y = ws.thiranA * (x - c.thY1[i]) + c.thX1[i];
            c.thX1[i] = x;
            c.thY1[i] = y;
            // frequency dependent loss (+ damper)
            y = b0[i] * y - ws.lossA1 * c.lossY1[i];
            c.lossY1[i] = y;
            // dispersion: cascade of second-order allpasses (DF-I, states shared
            // between sections: st[2m], st[2m+1] = x[n-1], x[n-2] of section m)
            float* st = c.disp[i];
            for (int m = 0; m < M; ++m) {
                const float x1 = st[2 * m], x2 = st[2 * m + 1];
                const float y1 = st[2 * m + 2], y2 = st[2 * m + 3];
                const float o = da2[m] * (y - y2) + da1[m] * (x1 - y1) + x2;
                st[2 * m + 1] = x1;
                st[2 * m] = y;
                y = o;
            }
            st[2 * M + 1] = st[2 * M];
            st[2 * M] = y;
            vplus[i] = -y;
            s2Zv += twoZ[i] * vplus[i];
        }
        // Bridge junction: all strings of the chorus meet one node with a
        // resistive admittance plus the (delayed) soundboard velocity.
        const float vb = sympGain * (opt_.busMode ? vbPred_[zone][s] : readVb(zone, D - s));
        const float vJ = (yR * s2Zv + vb) * denom;
        zf[s] += s2Zv - sumZ * vJ;
        for (int i = 0; i < ns; ++i) {
            c.buf[i][c.w[i]] = vJ - vplus[i];
            eAcc += vplus[i] * vplus[i];
        }

        if (h.active) {
            double v0 = 0;
            int idxN[kMaxStringsPerKey], idxF[kMaxStringsPerKey];
            for (int i = 0; i < ns; ++i) {
                int a1 = c.w[i] - kc.tapNear; if (a1 < 0) a1 += c.cap[i];
                int a2 = c.w[i] - kc.tapFar;  if (a2 < 0) a2 += c.cap[i];
                idxN[i] = a1; idxF[i] = a2;
                v0 += double(kc.wg[i].weight) * (c.buf[i][a1] - c.buf[i][a2]);
            }
            const double ysPred = h.ys + v0 / fs_;
            const double F = hammerStep(h, kc.hammer, ysPred, compliance);
            h.ys = ysPred + compliance * F;
            if (key == probeKey_ && probeLen_ < probeCap_) probeBuf_[probeLen_++] = float(F);
            if (F != 0.0) {
                for (int i = 0; i < ns; ++i) {
                    const float inj = float(kc.wg[i].weight * F * kc.wg[i].inv2Z);
                    c.buf[i][idxN[i]] += inj;
                    c.buf[i][idxF[i]] -= inj;
                }
            }
        }
        for (int i = 0; i < ns; ++i)
            if (++c.w[i] == c.cap[i]) c.w[i] = 0;
    }
    const float alpha = 1.0f - std::exp(-float(n) / float(0.02 * fs_));
    c.energy += alpha * (eAcc / float(n * ns) - c.energy);
}

void Engine::processModal(int key, int n, float sympGain) {
    const KeyCoeffs& kc = cs_->keys[key];
    Chorus& c = chorus_[key];
    const int ns = kc.numStrings;
    const float yR = kc.yR;
    const int zone = kc.zone;
    const int D = opt_.subBlock;
    float* zf = zoneF_[zone];
    Hammer& h = c.hammer;

    if (c.damper != c.modalDamperApplied) {
        const float extra = std::exp(-c.damper * kc.damperSigma / float(fs_));
        for (int i = 0; i < ns; ++i) {
            const ModalString& m = kc.modal[i];
            for (int j = 0; j < m.numModes; ++j) {
                const float r = m.r[j] * extra;
                c.a1e[i][j] = m.twoCos[j] * r;
                c.a2e[i][j] = -r * r;
            }
        }
        c.modalDamperApplied = c.damper;
    }
    const float inv2Z = kc.sumZ > 0 ? 0.5f / kc.sumZ : 0.0f;
    float eAcc = 0;

    // The hammer force enters every mode half in the current and half in the
    // previous sample. The current half gives the string an instantaneous
    // compliance at the strike point, so the contact is solved implicitly
    // (a purely delayed coupling chatters with stiff treble felts).
    double compliance = 0;
    if (h.active) {
        for (int i = 0; i < ns; ++i) {
            const ModalString& m = kc.modal[i];
            double ci = 0;
            for (int j = 0; j < m.numModes; ++j) ci += double(m.phiH[j]) * m.bF[j] * 0.5;
            compliance += double(m.weight) * m.weight * ci;
        }
    }

    for (int s = 0; s < n; ++s) {
        // 1) prediction of q[k] from the past
        float ysPred = 0;
        for (int i = 0; i < ns; ++i) {
            const ModalString& m = kc.modal[i];
            const float Fi1 = 0.5f * m.weight * c.Fh1;
            float* q1 = c.q1[i];
            float* q2 = c.q2[i];
            float* qp = c.qNew[i];
            const float* a1 = c.a1e[i];
            const float* a2 = c.a2e[i];
            float y = 0;
            for (int j = 0; j < m.numModes; ++j) {
                const float q = a1[j] * q1[j] + a2[j] * q2[j] + m.bF[j] * Fi1 + m.bv1[j] * c.vJ1 + m.bv2[j] * c.vJ2;
                qp[j] = q;
                y += m.phiH[j] * q;
            }
            ysPred += m.weight * y;
        }
        // 2) hammer contact (implicit)
        float F = 0;
        if (h.active) {
            F = float(hammerStep(h, kc.hammer, ysPred, compliance));
            if (key == probeKey_ && probeLen_ < probeCap_) probeBuf_[probeLen_++] = F;
        }
        // 3) correction, bridge force, state shift
        float FbSum = 0;
        for (int i = 0; i < ns; ++i) {
            const ModalString& m = kc.modal[i];
            const float Fi = 0.5f * m.weight * F;
            float* q1 = c.q1[i];
            float* q2 = c.q2[i];
            const float* qp = c.qNew[i];
            float fb = 0;
            for (int j = 0; j < m.numModes; ++j) {
                const float q = qp[j] + m.bF[j] * Fi;
                q2[j] = q1[j];
                q1[j] = q;
                fb += m.cB[j] * q;
            }
            FbSum += fb;
        }
        const float vb = sympGain * (opt_.busMode ? vbPred_[zone][s] : readVb(zone, D - s));
        const float vJ = yR * FbSum + vb;
        zf[s] += FbSum;
        c.vJ2 = c.vJ1;
        c.vJ1 = vJ;
        c.Fh1 = F;
        const float v = FbSum * inv2Z;
        eAcc += v * v;
    }
    const float alpha = 1.0f - std::exp(-float(n) / float(0.02 * fs_));
    c.energy += alpha * (eAcc / float(n) - c.energy);
}

// ---------------------------------------------------------------------------
// Block processing
// ---------------------------------------------------------------------------

void Engine::processSubBlock(int start, int n, float* outL, float* outR) {
    for (int z = 0; z < kNumZones; ++z) std::fill(zoneF_[z], zoneF_[z] + n, 0.0f);

    const float symp = getParam(ParamId::SympResonance);
    const float boardLevel = getParam(ParamId::BoardLevel);
    const float width = getParam(ParamId::StereoWidth);
    const float targetGain = dbToLin(getParam(ParamId::OutputGain)) * kOutScale;

    // Bus prediction: zero-input response of every board mode over the
    // sub-block. Exact for everything that happened before this sub-block.
    if (opt_.busMode) {
        const BoardCoeffs& bc = cs_->board;
        const int D = opt_.subBlock;
        for (int z = 0; z < kNumZones; ++z) std::fill(ziPred_[z], ziPred_[z] + n, 0.0f);
        for (int k = 0; k < boardModesActive_; ++k) {
            float s1 = boardS1_[k], s2 = boardS2_[k];
            const float a1 = bc.a1[k], a2 = bc.a2[k];
            const auto& ph = bc.phi[k];
            for (int s = 0; s < n; ++s) {
                const float v = s1;
                s1 = -a1 * v + s2;
                s2 = -a2 * v;
                for (int z = 0; z < kNumZones; ++z) ziPred_[z][s] += ph[z] * v;
            }
        }
        for (int z = 0; z < kNumZones; ++z)
            for (int s = 0; s < n; ++s)
                vbPred_[z][s] = ziPred_[z][s] +
                                (opt_.busMode == 2 ? resRing_[z][(vbPos_ - (D - s)) & (kVbRing - 1)] : 0.0f);
    }

    // Strings
    for (int ai = 0; ai < numAwake_; ++ai) {
        const int key = awakeList_[ai];
        Chorus& c = chorus_[key];
        // damper motion
        if (c.damper != c.damperTarget) {
            const float step = c.damperRate * n;
            if (c.damper < c.damperTarget) c.damper = std::min(c.damperTarget, c.damper + step);
            else c.damper = std::max(c.damperTarget, c.damper - step);
        }
        if (cs_->keys[key].model == StringModel::Waveguide) processWaveguide(key, n, symp);
        else processModal(key, n, symp);
        c.awakeSamples += n;
    }
    // Sleeping strings still follow their damper target.
    // (cheap; keeps state consistent when they wake up)

    // Soundboard (low band, modal) + radiation
    const BoardCoeffs& bc = cs_->board;
    const int K = boardModesActive_;
    float gL[kNumZones], gR[kNumZones];
    for (int z = 0; z < kNumZones; ++z) {
        const double pan = width * desc_.board.zonePan[z];
        gL[z] = float(std::cos((pan + 1) * kPi * 0.25));
        gR[z] = float(std::sin((pan + 1) * kPi * 0.25));
    }
    const float wL = 0.5f * (1 + width), wR = 0.5f * (1 - width); // board modes: width blend
    float peak[kNumZones] = {0, 0, 0, 0};
    for (int s = 0; s < n; ++s) {
        float Fz[kNumZones];
        for (int z = 0; z < kNumZones; ++z) Fz[z] = zoneF_[z][s];
        float vb[kNumZones] = {0, 0, 0, 0};
        float lowL = 0, lowR = 0;
        for (int k = 0; k < K; ++k) {
            const auto& ph = bc.phi[k];
            const float Fk = ph[0] * Fz[0] + ph[1] * Fz[1] + ph[2] * Fz[2] + ph[3] * Fz[3];
            const float v = bc.b0[k] * Fk + boardS1_[k];
            boardS1_[k] = -bc.a1[k] * v + boardS2_[k];
            boardS2_[k] = -bc.b0[k] * Fk - bc.a2[k] * v;
            for (int z = 0; z < kNumZones; ++z) vb[z] += ph[z] * v;
            lowL += bc.radL[k] * v;
            lowR += bc.radR[k] * v;
        }
        for (int z = 0; z < kNumZones; ++z) {
            vbRing_[z][vbPos_] = vb[z];
            resRing_[z][vbPos_] = opt_.busMode ? vb[z] - ziPred_[z][s] : 0.0f;
            peak[z] = std::max(peak[z], std::fabs(vb[z]));
        }
        vbPos_ = (vbPos_ + 1) & (kVbRing - 1);

        // High band: resistive bridge velocity per zone, band limited.
        float hiL = 0, hiR = 0;
        for (int z = 0; z < kNumZones; ++z) {
            const float x = Fz[z] * bc.zoneYR[z];
            const float hp = hpA_ * (hpY1_[z] + x - hpX1_[z]);
            hpX1_[z] = x;
            hpY1_[z] = hp;
            lpY1_[z] = hp + lpA_ * (lpY1_[z] - hp);
            hiL += gL[z] * lpY1_[z];
            hiR += gR[z] * lpY1_[z];
        }
        outGainSmoothed_ += 0.001f * (targetGain - outGainSmoothed_);
        const float lo = boardLevel;
        const float L = hiL + lo * (wL * lowL + wR * lowR);
        const float R = hiR + lo * (wL * lowR + wR * lowL);
        outL[start + s] = outGainSmoothed_ * L;
        outR[start + s] = outGainSmoothed_ * R;
    }
    for (int z = 0; z < kNumZones; ++z) vbPeak_[z] = peak[z];

    // Sleep / wake / watchdog
    for (int ai = 0; ai < numAwake_;) {
        const int key = awakeList_[ai];
        Chorus& c = chorus_[key];
        bool remove = false;
        if (!(c.energy < kWatchdogEnergy)) { // catches NaN too
            ++watchdogResets_;
            remove = true;
        } else if (opt_.sleepEnabled && !c.hammer.active && c.energy < kSleepEnergy &&
                   c.awakeSamples > int(0.1 * fs_) &&
                   (c.damper >= 0.5f || symp * vbPeak_[cs_->keys[key].zone] <= kWakeVb)) {
            // Quiet, not struck, and not driven by the soundboard any more.
            remove = true;
        }
        if (remove) {
            sleep(key);
            awakeList_[ai] = awakeList_[--numAwake_];
        } else {
            ++ai;
        }
    }
    for (int key = 0; key < kNumKeys; ++key) {
        Chorus& c = chorus_[key];
        if (c.awake) continue;
        c.damper = c.damperTarget; // no motion needed while silent
        if (c.damper < 0.5f && symp * vbPeak_[cs_->keys[key].zone] > kWakeVb) wake(key);
    }
}

void Engine::process(float* outL, float* outR, int frames, const Event* events, int numEvents) {
    DenormalGuard guard;
    swapCoefficientsIfReady();
    if (cs_->generation == 0) { // deferred design not finished yet
        std::fill(outL, outL + frames, 0.0f);
        std::fill(outR, outR + frames, 0.0f);
        return;
    }
    int pos = 0, ei = 0;
    const int S = opt_.subBlock;
    while (pos < frames) {
        while (ei < numEvents && int(events[ei].frame) <= pos) applyEvent(events[ei++]);
        int end = std::min(frames, pos + S);
        if (ei < numEvents) end = std::min(end, std::max(pos + 1, int(events[ei].frame)));
        processSubBlock(pos, end - pos, outL, outR);
        pos = end;
    }
    while (ei < numEvents) applyEvent(events[ei++]);
}

// ---------------------------------------------------------------------------
// Introspection
// ---------------------------------------------------------------------------

EngineStats Engine::stats() const {
    EngineStats s;
    s.awakeChoruses = numAwake_;
    for (int i = 0; i < numAwake_; ++i) s.awakeStrings += cs_->keys[awakeList_[i]].numStrings;
    s.watchdogResets = watchdogResets_;
    s.coeffGeneration = cs_->generation;
    return s;
}

double Engine::chorusEnergy(int key) const { return chorus_[std::clamp(key, 0, kNumKeys - 1)].energy; }

double Engine::lastContactMs(int key) const {
    return 1000.0 * chorus_[std::clamp(key, 0, kNumKeys - 1)].hammer.lastContactSamples / fs_;
}

double Engine::lastPeakForce(int key) const { return chorus_[std::clamp(key, 0, kNumKeys - 1)].hammer.lastPeakF; }

} // namespace aether
