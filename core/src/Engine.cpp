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
// Action noise levels at parameter 1 (source units for case radiation, N for
// forces). Set so that, at the default 0.5, key and key-bed noise sit about
// 35-40 dB below a forte note; to be refined against recordings (M5).
constexpr float kFingerAmp  = 1.2e-4f;
constexpr float kKeybedAmp  = 3.6e-3f;
constexpr float kBackAmp    = 3.0e-3f;
constexpr float kThumpAmp   = 8.0e-3f;
constexpr float kRumbleN    = 1.5f;
constexpr float kKickN      = 0.3f;    // damper leaving the string
constexpr float kDuplexRad  = 28.0f;   // duplex radiation share (see processSubBlock)
constexpr float kFriction   = 0.15f;   // damper landing: force per (Z * string velocity)
constexpr double kKnockHpHz = 100.0;   // knock: second-order high-pass (a one-sided pulse rings the lowest plate modes)
constexpr float kOutScale = 34.0f;       // bridge velocity (m/s) -> full scale (default ORTF 3 m, room on): C4 v127 ~ -15 dBFS, pedal scenario ~ -5 dBFS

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
    p.horizontal = opt_.horizontal;
    p.lid = int(getParam(ParamId::Lid));
    p.micPreset = int(getParam(ParamId::MicPreset));
    p.micDistance = getParam(ParamId::MicDistance);
    p.roomSize = getParam(ParamId::RoomSize);
    p.reverbTime = getParam(ParamId::ReverbTime);
    return p;
}

void Engine::prepare(double sampleRate, int maxBlock, const EngineOptions& opt) {
    fs_ = sampleRate;
    maxBlock_ = std::max(1, maxBlock);
    opt_ = opt;
    opt_.subBlock = std::clamp(opt_.subBlock, 1, std::min(kMaxSubBlock, kVbRing / 2));
    opt_.modalFromKey = std::clamp(opt_.modalFromKey, 0, kNumKeys);
    opt_.workers = std::clamp(opt_.workers, 0, 7);
    pool_.start(opt_.workers, opt_.workerSpinUs);
    shares_ = 1 + pool_.size();
    priorityMatched_ = false;

    for (auto& s : slots_) s = std::make_unique<CoeffSet>();
    audioSlot_ = 0;
    controlSlot_ = 1;
    middleSlot_.store(2);

    // One contiguous arena for all waveguide loops (both planes).
    const size_t planes = opt_.horizontal ? 2 : 1;
    size_t total = 0;
    for (int k = 0; k < opt_.modalFromKey; ++k)
        total += planes * size_t(waveguideCapacity(fs_, k)) *
                 size_t(std::clamp(desc_.keys[k].numStrings, 1, kMaxStringsPerKey));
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
                if (planes == 2) {
                    c.bufH[i] = arena_.data() + off;
                    off += size_t(cap);
                }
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

    output_.prepare(fs_);
    if (cs_->generation != 0) output_.setCoeffs(cs_->out, false);
    noise_.prepare(fs_);
    knockA_ = float(std::exp(-2.0 * kPi * kKnockHpHz / fs_));
    reset();
}

void Engine::reset() {
    for (int k = 0; k < kNumKeys; ++k) {
        Chorus& c = chorus_[k];
        for (int i = 0; i < kMaxStringsPerKey; ++i) {
            if (c.buf[i]) std::fill(c.buf[i], c.buf[i] + c.cap[i], 0.0f);
            if (c.bufH[i]) std::fill(c.bufH[i], c.bufH[i] + c.cap[i], 0.0f);
        }
        float* bufs[kMaxStringsPerKey];
        float* bufsH[kMaxStringsPerKey];
        int caps[kMaxStringsPerKey];
        for (int i = 0; i < kMaxStringsPerKey; ++i) { bufs[i] = c.buf[i]; bufsH[i] = c.bufH[i]; caps[i] = c.cap[i]; }
        c = Chorus{};
        for (int i = 0; i < kMaxStringsPerKey; ++i) { c.buf[i] = bufs[i]; c.bufH[i] = bufsH[i]; c.cap[i] = caps[i]; }
        c.rng = 0xF1C7104ull + 0x9E3779B97F4A7C15ull * uint64_t(k + 1);
        awake_[k] = false;
    }
    numAwake_ = 0;
    std::memset(knockHp_, 0, sizeof knockHp_);
    std::memset(boardS1_, 0, sizeof boardS1_);
    std::memset(boardS2_, 0, sizeof boardS2_);
    std::memset(boardV1_, 0, sizeof boardV1_);
    std::memset(vbRing_, 0, sizeof vbRing_);
    std::memset(resRing_, 0, sizeof resRing_);
    std::memset(vbPeak_, 0, sizeof vbPeak_);
    output_.reset();
    noise_.reset(0xAC7104ull);
    samplesSinceSustain_ = 0;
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
    const bool wasReady = cs_ && cs_->generation != 0;
    audioSlot_ = middleSlot_.exchange(audioSlot_, std::memory_order_acq_rel) & 3;
    cs_ = slots_[audioSlot_].get();
    onCoefficientsChanged(wasReady);
}

void Engine::onCoefficientsChanged(bool crossfade) {
    for (auto& c : chorus_) c.modalDamperApplied = -1.0f;
    output_.setCoeffs(cs_->out, crossfade); // copies (~10 KB), no allocation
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
            const float old = sustain_;
            sustain_ = e.data2 / 127.0f;
            const float dt = std::max(0.002f, float(samplesSinceSustain_) / float(fs_));
            const float rate = std::fabs(sustain_ - old) / dt; // pedal travel per second
            samplesSinceSustain_ = 0;
            const float np = getParam(ParamId::NoisePedal);
            if (old < 0.5f && sustain_ >= 0.5f) {
                noise_.trigger(ActionNoise::Type::PedalRumble, np * kRumbleN * std::min(1.0f, 0.2f + rate / 20.0f), 0);
                noise_.trigger(ActionNoise::Type::PedalThump, np * kThumpAmp * 0.3f * std::min(1.0f, rate / 20.0f), 0);
            } else if (old >= 0.5f && sustain_ < 0.5f && rate > 5.0f) {
                // pedal springs back: the lyre and trapwork thump
                noise_.trigger(ActionNoise::Type::PedalThump, np * kThumpAmp * std::min(1.0f, rate / 20.0f), 0);
            }
            updateDamperTargets(sustain_ > old);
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
    if (awake_[key]) return;
    awake_[key] = true;
    c.energy = 0;
    c.awakeSamples = 0;
    c.modalDamperApplied = -1.0f;
    awakeList_[numAwake_++] = key;
}

void Engine::sleep(int key) {
    Chorus& c = chorus_[key];
    for (int i = 0; i < kMaxStringsPerKey; ++i) {
        if (c.buf[i]) std::fill(c.buf[i], c.buf[i] + c.cap[i], 0.0f);
        if (c.bufH[i]) std::fill(c.bufH[i], c.bufH[i] + c.cap[i], 0.0f);
        c.thX1[i] = c.thY1[i] = c.lossY1[i] = 0;
        c.thX1H[i] = c.thY1H[i] = c.lossY1H[i] = 0;
        std::fill(std::begin(c.disp[i]), std::end(c.disp[i]), 0.0f);
        std::fill(std::begin(c.dispH[i]), std::end(c.dispH[i]), 0.0f);
        std::fill(std::begin(c.q1[i]), std::end(c.q1[i]), 0.0f);
        std::fill(std::begin(c.q2[i]), std::end(c.q2[i]), 0.0f);
        std::fill(std::begin(c.q1H[i]), std::end(c.q1H[i]), 0.0f);
        std::fill(std::begin(c.q2H[i]), std::end(c.q2H[i]), 0.0f);
    }
    c.vJ1 = c.vJ2 = c.Fh1 = 0;
    c.vH1 = c.vH2 = c.FhH1 = 0;
    for (int j = 0; j < kDuplexModes; ++j) c.dq1[j] = c.dq2[j] = 0;
    c.dv1 = c.dv2 = 0;
    c.energy = 0;
    c.hammer.active = false;
    awake_[key] = false;
}

void Engine::noteOn(int key, int velocity) {
    Chorus& c = chorus_[key];
    const bool wasDamped = c.damper > 0.5f && cs_->keys[key].numStrings > 0;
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

    // Action noises: finger on the key, key on the key bed, damper leaving
    // the string (only if it was resting on it).
    const float vel = std::clamp(velocity, 1, 127) / 127.0f;
    const float nk = getParam(ParamId::NoiseKey);
    noise_.trigger(ActionNoise::Type::Finger, nk * kFingerAmp * vel * vel, 0);
    noise_.trigger(ActionNoise::Type::Keybed, nk * kKeybedAmp * vel * std::sqrt(vel),
                   int((flight + 0.002) * fs_));
    if (wasDamped) {
        c.kickDelay = 0;
        c.kickT = 0;
        c.kickAmp = getParam(ParamId::NoiseDamper) * kKickN;
    }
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

void Engine::updateDamperTargets(bool pedalLift) {
    const float range = getParam(ParamId::HalfPedalRange);
    const float pedalDamp = std::clamp(1.0f - (sustain_ - 0.1f) / range, 0.0f, 1.0f);
    const int damperless = int(getParam(ParamId::DamperlessFrom)); // piano key number 1..88, 89 = none
    for (int k = 0; k < kNumKeys; ++k) {
        Chorus& c = chorus_[k];
        float t = c.keyDown ? 0.0f : pedalDamp;
        if (k + 1 >= damperless) t = 0.0f;
        if (t != c.damperTarget) {
            if (c.damperRate <= 0) c.damperRate = float(1.0 / (0.02 * fs_));
            // Pedal lifts all dampers, staggered by the lever geometry: every
            // string gets a small kick (Eco skips this, it wakes every string).
            if (pedalLift && c.damperTarget >= 0.5f && t < 0.5f && c.kickDelay < 0 &&
                cs_->quality != Quality::Eco) {
                const float amp = getParam(ParamId::NoiseDamper) * kKickN * 0.5f;
                if (amp > 0) {
                    c.kickDelay = int((0.002 + 0.013 * double(k) / kNumKeys) * fs_);
                    c.kickT = 0;
                    c.kickAmp = amp;
                }
            }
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
                h.released = true;
                h.releaseV = h.vh;
                h.releaseAt = -1;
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

namespace {
// Rear duplex segment driven by the string's own share of the bridge
// velocity (the board share would make the radiated duplex echo the
// sub-block bus error of every sympathetic string); returns its force on the
// bridge.
inline float duplexStep(Engine::Chorus& c, const DuplexCoeffs& d, float vJ) {
    float f = 0;
    for (int j = 0; j < d.numModes; ++j) {
        const float q = d.a1[j] * c.dq1[j] + d.a2[j] * c.dq2[j] + d.bv1[j] * c.dv1 + d.bv2[j] * c.dv2;
        c.dq2[j] = c.dq1[j];
        c.dq1[j] = q;
        f += d.cB[j] * q;
    }
    c.dv2 = c.dv1;
    c.dv1 = vJ;
    return f;
}
} // namespace

float Engine::readVb(int zone, int age) const {
    return vbRing_[zone][(vbPos_ - age) & (kVbRing - 1)];
}

namespace {
// One waveguide loop up to the bridge: delay read, fractional delay, loss
// (incl. damper), dispersion. Returns the incoming velocity wave.
inline float loopToBridge(const float* buf, int w, int cap, const WaveguideString& ws, float b0, float& thX1,
                          float& thY1, float& lossY1, float* st, int M, const float* da1, const float* da2) {
    int r = w - ws.N;
    if (r < 0) r += cap;
    const float x = buf[r];
    float y = ws.thiranA * (x - thY1) + thX1;   // fractional delay (Thiran)
    thX1 = x;
    thY1 = y;
    y = b0 * y - ws.lossA1 * lossY1;            // frequency dependent loss (+ damper)
    lossY1 = y;
    // dispersion: cascade of second-order allpasses (DF-I, states shared
    // between sections: st[2m], st[2m+1] = x[n-1], x[n-2] of section m)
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
    return -y;
}
} // namespace

void Engine::processWaveguide(int key, int n, float sympGain, const float* extF, float duplexBridge,
                              float duplexRad) {
    const KeyCoeffs& kc = cs_->keys[key];
    Chorus& c = chorus_[key];
    const int ns = kc.numStrings;
    const int M = kc.dispM;
    const float* da1 = kc.dispA1;
    const float* da2 = kc.dispA2;
    const float gd = std::exp(c.damper * kc.lnDamperPerLoop);
    const float yR = kc.yR;
    const float sumZ = kc.sumZ;
    const bool hOn = kc.hOn && c.bufH[0] != nullptr;
    const float kap = hOn ? kc.hKappa : 0.0f;
    const float yH = kc.hYR, dH = kc.hDH;
    const float denom = 1.0f / (1.0f + yR * sumZ);
    const float hHam = hOn ? kc.hHammer : 0.0f;
    const int zone = kc.zone;
    const int D = opt_.subBlock;
    KeyOut& out = keyOut_[key];
    float (*frk)[3] = out.frk;   // bridge force, radiation-only force, knock
    for (int s = 0; s < n; ++s) frk[s][0] = frk[s][1] = frk[s][2] = 0.0f;
    Hammer& h = c.hammer;
    const DuplexCoeffs& dpx = kc.duplex;
    float eAcc = 0;

    float b0[kMaxStringsPerKey], twoZ[kMaxStringsPerKey];
    for (int i = 0; i < ns; ++i) { b0[i] = kc.wg[i].lossB0 * gd; twoZ[i] = 2.0f * kc.wg[i].Z; }

    double compliance = 0;
    if (h.active)
        for (int i = 0; i < ns; ++i)
            compliance += double(kc.wg[i].weight) * kc.wg[i].weight * kc.wg[i].inv2Z / fs_;

    for (int s = 0; s < n; ++s) {
        float vplus[kMaxStringsPerKey], hplus[kMaxStringsPerKey];
        float s2Zv = 0, s2Zh = 0;
        for (int i = 0; i < ns; ++i) {
            vplus[i] = loopToBridge(c.buf[i], c.w[i], c.cap[i], kc.wg[i], b0[i], c.thX1[i], c.thY1[i], c.lossY1[i],
                                    c.disp[i], M, da1, da2);
            s2Zv += twoZ[i] * vplus[i];
        }
        if (hOn) {
            for (int i = 0; i < ns; ++i) {
                hplus[i] = loopToBridge(c.bufH[i], c.wH[i], c.cap[i], kc.wgH[i], b0[i], c.thX1H[i], c.thY1H[i],
                                        c.lossY1H[i], c.dispH[i], M, da1, da2);
                s2Zh += twoZ[i] * hplus[i];
            }
        }
        // Bridge junction: all strings of the chorus meet one node with a
        // resistive admittance plus the (delayed) soundboard velocity; the
        // horizontal plane meets its own horizontal give and the board
        // through bridge rocking (see KeyCoeffs).
        const float vb = sympGain * (opt_.busMode ? vbPred_[zone][s] : readVb(zone, D - s));
        const float uStr = yR * s2Zv * denom;   // string share of the termination velocity
        const float vJ = uStr + vb * denom;
        float Fv = s2Zv - sumZ * vJ;
        if (hOn) {
            const float vH = (kap * vb + yH * s2Zh) * dH;
            Fv += kap * (s2Zh - sumZ * vH);
            for (int i = 0; i < ns; ++i) {
                c.bufH[i][c.wH[i]] = vH - hplus[i];
                eAcc += hplus[i] * hplus[i];
            }
        }
        frk[s][0] += Fv;
        if (dpx.numModes) {
            const float fd = duplexStep(c, dpx, uStr);
            frk[s][0] += duplexBridge * fd;
            frk[s][1] += duplexRad * fd;
        }
        for (int i = 0; i < ns; ++i) {
            c.buf[i][c.w[i]] = vJ - vplus[i];
            eAcc += vplus[i] * vplus[i];
        }

        if (h.active || extF) {
            double v0 = 0;
            int idxN[kMaxStringsPerKey], idxF[kMaxStringsPerKey];
            for (int i = 0; i < ns; ++i) {
                int a1 = c.w[i] - kc.tapNear; if (a1 < 0) a1 += c.cap[i];
                int a2 = c.w[i] - kc.tapFar;  if (a2 < 0) a2 += c.cap[i];
                idxN[i] = a1; idxF[i] = a2;
                v0 += double(kc.wg[i].weight) * (c.buf[i][a1] - c.buf[i][a2]);
            }
            double F = 0;
            if (h.active) {
                const double ysPred = h.ys + v0 / fs_;
                F = hammerStep(h, kc.hammer, ysPred, compliance);
                if (h.released && h.releaseAt < 0) h.releaseAt = s;
                h.ys = ysPred + compliance * F;
                frk[s][2] += kc.knock * float(F);   // knock: straight into the board
                if (key == probeKey_ && probeLen_ < probeCap_) probeBuf_[probeLen_++] = float(F);
                // the felt also pushes the string sideways a little
                if (hOn && F != 0.0) {
                    for (int i = 0; i < ns; ++i) {
                        int a1 = c.wH[i] - kc.tapNear; if (a1 < 0) a1 += c.cap[i];
                        int a2 = c.wH[i] - kc.tapFar;  if (a2 < 0) a2 += c.cap[i];
                        const float inj = float(hHam * kc.wg[i].weight * F * kc.wg[i].inv2Z);
                        c.bufH[i][a1] += inj;
                        c.bufH[i][a2] -= inj;
                    }
                }
            }
            if (extF) F += extF[s]; // damper kick / friction act near the strike point
            if (F != 0.0) {
                for (int i = 0; i < ns; ++i) {
                    const float inj = float(kc.wg[i].weight * F * kc.wg[i].inv2Z);
                    c.buf[i][idxN[i]] += inj;
                    c.buf[i][idxF[i]] -= inj;
                }
            }
        }
        for (int i = 0; i < ns; ++i) {
            if (++c.w[i] == c.cap[i]) c.w[i] = 0;
            if (++c.wH[i] == c.cap[i]) c.wH[i] = 0;
        }
    }
    const float alpha = 1.0f - std::exp(-float(n) / float(0.02 * fs_));
    c.energy += alpha * (eAcc / float(n * ns) - c.energy);
}

void Engine::processModal(int key, int n, float sympGain, const float* extF, float duplexBridge, float duplexRad) {
    const KeyCoeffs& kc = cs_->keys[key];
    Chorus& c = chorus_[key];
    const int ns = kc.numStrings;
    const float yR = kc.yR;
    const bool hOn = kc.hOn;
    const float kap = hOn ? kc.hKappa : 0.0f;
    const float yH = kc.hYR;
    const float hHam = hOn ? kc.hHammer : 0.0f;
    const int zone = kc.zone;
    const int D = opt_.subBlock;
    KeyOut& out = keyOut_[key];
    float (*frk)[3] = out.frk;   // bridge force, radiation-only force, knock
    for (int s = 0; s < n; ++s) frk[s][0] = frk[s][1] = frk[s][2] = 0.0f;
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
            if (hOn) {
                const ModalString& mh = kc.modalH[i];
                for (int j = 0; j < mh.numModes; ++j) {
                    const float r = mh.r[j] * extra;
                    c.a1eH[i][j] = mh.twoCos[j] * r;
                    c.a2eH[i][j] = -r * r;
                }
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
            if (h.released && h.releaseAt < 0) h.releaseAt = s;
            if (key == probeKey_ && probeLen_ < probeCap_) probeBuf_[probeLen_++] = F;
        }
        const float Fhammer = F;
        if (extF) F += extF[s];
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
        // horizontal plane: explicit (it does not touch the hammer contact)
        float FbH = 0;
        if (hOn) {
            for (int i = 0; i < ns; ++i) {
                const ModalString& m = kc.modalH[i];
                const float Fi = 0.5f * m.weight * hHam * (Fhammer + c.FhH1);
                float* q1 = c.q1H[i];
                float* q2 = c.q2H[i];
                const float* a1 = c.a1eH[i];
                const float* a2 = c.a2eH[i];
                float fb = 0;
                for (int j = 0; j < m.numModes; ++j) {
                    const float q = a1[j] * q1[j] + a2[j] * q2[j] + m.bF[j] * Fi + m.bv1[j] * c.vH1 + m.bv2[j] * c.vH2;
                    q2[j] = q1[j];
                    q1[j] = q;
                    fb += m.cB[j] * q;
                }
                FbH += fb;
            }
            c.FhH1 = Fhammer;
        }
        const float vb = sympGain * (opt_.busMode ? vbPred_[zone][s] : readVb(zone, D - s));
        const float vJ = yR * FbSum + vb;
        frk[s][0] += FbSum + kap * FbH;
        frk[s][2] += kc.knock * Fhammer;
        if (kc.duplex.numModes) {
            const float fd = duplexStep(c, kc.duplex, yR * FbSum);
            frk[s][0] += duplexBridge * fd;
            frk[s][1] += duplexRad * fd;
        }
        if (hOn) {
            const float vH = kap * vb + yH * FbH;
            c.vH2 = c.vH1;
            c.vH1 = vH;
            const float v = FbH * inv2Z;
            eAcc += v * v;
        }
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

// String-side action noises of one key for the next n samples: the damper
// kick (half-sine force when it leaves the string) and friction while it
// lands (noise proportional to the string velocity).
void Engine::prepareStringNoise(int key, int n, float* extF) {
    Chorus& c = chorus_[key];
    std::fill(extF, extF + n, 0.0f);
    if (c.kickDelay >= 0) {
        const int len = std::max(1, int(0.0015 * fs_));
        for (int s = 0; s < n; ++s) {
            if (c.kickDelay > 0) { --c.kickDelay; continue; }
            extF[s] += c.kickAmp * std::sin(float(kPi) * float(c.kickT) / float(len));
            if (++c.kickT >= len) { c.kickDelay = -1; break; }
        }
    }
    if (c.damperTarget > c.damper && c.damper > 0.0f) {
        const float nd = getParam(ParamId::NoiseDamper);
        const float z = cs_->keys[key].sumZ;
        const float amp = nd * kFriction * z * std::sqrt(std::max(0.0f, c.energy));
        if (amp > 0) {
            Rng r(c.rng);
            for (int s = 0; s < n; ++s) extF[s] += amp * float(r.bipolar());
            c.rng = r.s;
        }
    }
}

void Engine::stringJob(void* self, int job) { static_cast<Engine*>(self)->runStringJob(job); }

// Relative cost of one key's string update (ns per 8-sample sub-block on a
// 2.3 GHz Xeon, two planes: single/double/triple waveguide 215/315/425,
// modal triple 1350 at 15 modes to 470 at 4; within about 10 %).
float Engine::stringCost(int key) const {
    const KeyCoeffs& kc = cs_->keys[key];
    float per = 0;
    if (kc.model == StringModel::Waveguide) per = 70.0f + 9.0f * float(kc.dispM);
    else
        for (int i = 0; i < kc.numStrings; ++i) per += (25.0f + 26.0f * float(kc.modal[i].numModes)) / float(kc.numStrings);
    return 100.0f + float(kc.numStrings) * per * (kc.hOn ? 1.0f : 0.55f);
}

// Share j of the string update: a contiguous range of awake keys (in key
// order) with about 1/shares of the total cost. Contiguous ranges keep
// neighbouring keys, whose state shares cache lines and prefetch streams, on
// one core; interleaving keys over the threads cost more than the threads
// gained. With one job (no workers, or a single awake key) it is all keys.
void Engine::runStringJob(int job) {
    const int n = job_.n;
    for (int ai = 0; ai < numAwake_; ++ai) {
        const int key = awakeList_[ai];
        if (shareOf_[key] != job) continue;
        Chorus& c = chorus_[key];
        KeyOut& out = keyOut_[key];
        if (c.damper != c.damperTarget) {
            const float step = c.damperRate * n;
            if (c.damper < c.damperTarget) c.damper = std::min(c.damperTarget, c.damper + step);
            else c.damper = std::max(c.damperTarget, c.damper - step);
        }
        float ext[kMaxSubBlock];
        prepareStringNoise(key, n, ext);
        const bool useExt = c.kickDelay >= 0 || (c.damperTarget > c.damper && c.damper > 0.0f);
        if (cs_->keys[key].model == StringModel::Waveguide)
            processWaveguide(key, n, job_.symp, useExt ? ext : nullptr, job_.duplexBridge, job_.duplexRad);
        else
            processModal(key, n, job_.symp, useExt ? ext : nullptr, job_.duplexBridge, job_.duplexRad);
        c.awakeSamples += n;
        Hammer& h = c.hammer;
        out.released = h.released;
        if (h.released) {
            out.releaseV = float(h.releaseV);
            out.releaseAt = h.releaseAt;
            h.released = false;
        }
        // Sleep test, against the board's peak of the previous sub-block.
        out.watchdog = !(c.energy < kWatchdogEnergy); // catches NaN too
        out.sleepReq = opt_.sleepEnabled && !h.active && c.kickDelay < 0 && c.energy < kSleepEnergy &&
                       c.awakeSamples > int(0.1 * fs_) &&
                       (c.damper >= 0.5f || job_.symp * vbPeak_[cs_->keys[key].zone] <= kWakeVb);
    }
}

void Engine::processSubBlock(int start, int n, float* outL, float* outR) {
    for (int z = 0; z < kNumZones; ++z) {
        std::fill(zoneF_[z], zoneF_[z] + n, 0.0f);
        std::fill(zoneRad_[z], zoneRad_[z] + n, 0.0f);
        std::fill(zoneKnock_[z], zoneKnock_[z] + n, 0.0f);
    }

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

    // Action noises (case, board) for this sub-block
    noise_.process(n, caseDirect_, caseNoiseX_, boardNoiseF_);
    samplesSinceSustain_ = std::min(samplesSinceSustain_ + n, 1 << 30);
    // Duplex: the physical bridge-motion drive (passive for gain <= 1) plus a
    // radiation-only share for the transmission over the bridge pins and the
    // string rest that the point junction leaves out.
    const float duplexBridge = getParam(ParamId::Duplex);
    const float duplexRad = kDuplexRad * duplexBridge;
    const float hammerNoise = getParam(ParamId::NoiseHammer);

    // Pending damper kicks wake their (possibly sleeping) strings.
    for (int key = 0; key < kNumKeys; ++key) {
        if (awake_[key]) continue;
        const Chorus& c = chorus_[key];
        if (c.kickDelay >= 0 && c.kickDelay < n) wake(key);
    }

    // Strings. Within a sub-block every key reads only the board's prediction
    // and its own state, so the keys may run on the worker threads: each
    // share is a contiguous range of awake keys with about equal cost, and
    // everything per key (damper motion, string-side noises from the key's
    // own generator, the update, the sleep test) happens in its share. The
    // audio thread then sums the keys' forces into the zones in wake order
    // (the same result on any number of threads) and fires the back-check
    // noises.
    const int P = numAwake_ > 1 ? shares_ : 1;
    if (P > 1) {
        float total = 0;
        for (int key = 0; key < kNumKeys; ++key)
            if (awake_[key]) total += stringCost(key);
        float acc = 0;
        for (int key = 0; key < kNumKeys; ++key)
            if (awake_[key]) {
                const float c = stringCost(key);
                shareOf_[key] = int8_t(std::min(P - 1, int(float(P) * (acc + 0.5f * c) / total)));
                acc += c;
            }
    } else {
        for (int ai = 0; ai < numAwake_; ++ai) shareOf_[awakeList_[ai]] = 0;
    }
    job_ = {n, symp, duplexBridge, duplexRad};
    pool_.run(&Engine::stringJob, this, P);
    for (int ai = 0; ai < numAwake_; ++ai) {
        const int key = awakeList_[ai];
        const KeyOut& out = keyOut_[key];
        const int zone = cs_->keys[key].zone;
        for (int s = 0; s < n; ++s) {
            zoneF_[zone][s] += out.frk[s][0];
            zoneRad_[zone][s] += out.frk[s][1];
            zoneKnock_[zone][s] += out.frk[s][2];
        }
        // hammer falls into the back check
        if (out.released) {
            const double v = std::fabs(out.releaseV);
            // fall time, counted from the release sample; the noise pool has
            // already rendered this sub-block, so the trigger is relative to
            // the next one (the fall is always longer than a sub-block)
            const int fall = int(std::clamp(0.008 / std::max(v, 1e-3), 0.005, 0.06) * fs_);
            const int delay = std::max(0, fall - (n - std::max(0, out.releaseAt)));
            noise_.trigger(ActionNoise::Type::BackCheck, hammerNoise * kBackAmp * float(std::min(1.0, v / 4.0)), delay);
        }
    }
    // Sleeping strings still follow their damper target.
    // (cheap; keeps state consistent when they wake up)

    // Soundboard (low band, modal); radiation sources for the output stage
    const BoardCoeffs& bc = cs_->board;
    const int K = boardModesActive_;
    const float caseCouple = cs_->out.caseFromBoard;
    float peak[kNumZones] = {0, 0, 0, 0};
    for (int s = 0; s < n; ++s) {
        float Fz[kNumZones];
        for (int z = 0; z < kNumZones; ++z) {
            const float x = zoneKnock_[z][s];
            knockHp_[z][0] = x + knockA_ * (knockHp_[z][0] - x);
            const float h1 = x - knockHp_[z][0];
            knockHp_[z][1] = h1 + knockA_ * (knockHp_[z][1] - h1);
            Fz[z] = zoneF_[z][s] + boardNoiseF_[s] + (h1 - knockHp_[z][1]);
        }
        float vb[kNumZones] = {0, 0, 0, 0};
        float low[kNumZones] = {0, 0, 0, 0};
        for (int k = 0; k < K; ++k) {
            const auto& ph = bc.phi[k];
            const auto& lw = bc.lowW[k];
            const float Fk = ph[0] * Fz[0] + ph[1] * Fz[1] + ph[2] * Fz[2] + ph[3] * Fz[3];
            const float v = bc.b0[k] * Fk + boardS1_[k];
            boardS1_[k] = -bc.a1[k] * v + boardS2_[k];
            boardS2_[k] = -bc.b0[k] * Fk - bc.a2[k] * v;
            for (int z = 0; z < kNumZones; ++z) {
                vb[z] += ph[z] * v;
                low[z] += lw[z] * v;
            }
        }
        float vbSum = 0;
        for (int z = 0; z < kNumZones; ++z) {
            vbRing_[z][vbPos_] = vb[z];
            resRing_[z][vbPos_] = opt_.busMode ? vb[z] - ziPred_[z][s] : 0.0f;
            peak[z] = std::max(peak[z], std::fabs(vb[z]));
            lowZ_[z][s] = boardLevel * low[z];
            hiX_[z][s] = (Fz[z] + zoneRad_[z][s]) * bc.zoneYR[z]; // resistive bridge velocity (high band)
            vbSum += vb[z];
        }
        caseX_[s] = caseCouple * vbSum + caseNoiseX_[s];
        vbPos_ = (vbPos_ + 1) & (kVbRing - 1);
    }
    output_.process(n, lowZ_, hiX_, caseX_, caseDirect_, getParam(ParamId::RoomOn) > 0.5f, width, tmpL_, tmpR_);
    for (int s = 0; s < n; ++s) {
        outGainSmoothed_ += 0.001f * (targetGain - outGainSmoothed_);
        outL[start + s] = outGainSmoothed_ * tmpL_[s];
        outR[start + s] = outGainSmoothed_ * tmpR_[s];
    }
    for (int z = 0; z < kNumZones; ++z) vbPeak_[z] = peak[z];

    // Sleep / wake / watchdog
    for (int ai = 0; ai < numAwake_;) {
        const int key = awakeList_[ai];
        const KeyOut& out = keyOut_[key];
        bool remove = false;
        if (out.watchdog) {
            ++watchdogResets_;
            remove = true;
        } else if (out.sleepReq) { // quiet, not struck, not driven by the soundboard any more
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
        if (awake_[key]) continue;
        Chorus& c = chorus_[key];
        c.damper = c.damperTarget; // no motion needed while silent
        if (c.damper < 0.5f && symp * vbPeak_[cs_->keys[key].zone] > kWakeVb) wake(key);
    }
}

void Engine::process(float* outL, float* outR, int frames, const Event* events, int numEvents) {
    DenormalGuard guard;
    if (!priorityMatched_) { // workers run at the audio thread's priority (once; a system call per worker)
        pool_.matchPriorityOfCaller();
        priorityMatched_ = true;
    }
    pool_.wake();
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
