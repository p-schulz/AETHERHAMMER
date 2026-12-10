#pragma once
// AETHERHAMMER realtime engine. Host independent.
//
// Threading contract:
//  * process() runs on the audio thread: no allocation, no locks.
//  * setParam() may be called from any thread (atomic store).
//  * updateCoefficients() runs on a control thread (or synchronously in
//    offline use); it designs a new coefficient set and hands it to the audio
//    thread through a lock-free triple buffer.
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "aether/Config.h"
#include "aether/Design.h"
#include "aether/Events.h"
#include "aether/Instrument.h"
#include "aether/Noise.h"
#include "aether/Output.h"
#include "aether/Params.h"
#include "aether/Workers.h"

namespace aether {

struct EngineOptions {
    int  subBlock = 8;          // global bridge bus delay in samples (1..kMaxSubBlock)
    int  modalFromKey = 64;     // keys >= this use modal strings (64 = C6)
    bool rigidBridge = false;   // test mode: strings terminate on a rigid bridge, no soundboard
    bool sleepEnabled = true;
    bool horizontal = true;     // second (horizontal) polarisation of every string
    // Global bridge bus (how strings see the soundboard velocity):
    //  0 Delayed:   board velocity delayed by one sub-block.
    //  1 Predicted: zero-input response of the board over the sub-block, exact
    //               for all forces before it; in-block forces are dropped.
    //  2 Hybrid:    predicted + the dropped in-block part, one sub-block late.
    int busMode = 2;
    // Extra threads for the string update (0: everything on the audio
    // thread). Output does not depend on it, bit for bit.
    int workers = 0;
    int workerSpinUs = 300;     // idle workers spin this long before they sleep
    // Plugin use: prepare() does not design coefficients; process() outputs
    // silence until the control thread has published the first set.
    bool deferDesign = false;
};

struct EngineStats {
    int awakeChoruses = 0;
    int awakeStrings = 0;
    int watchdogResets = 0;
    unsigned coeffGeneration = 0;
};

class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Allocates everything. Not realtime safe.
    void prepare(double sampleRate, int maxBlock, const EngineOptions& opt = {});
    void setInstrument(const InstrumentDesc& d); // call before prepare() or followed by updateCoefficients()
    void reset();                                 // silence all state (not realtime safe w.r.t. host timing, but no alloc)

    // Audio thread. Events must be sorted by frame; frames >= 'frames' are clamped.
    void process(float* outL, float* outR, int frames, const Event* events, int numEvents);

    // Any thread.
    void  setParam(ParamId id, float value);
    float getParam(ParamId id) const;
    bool  coefficientsDirty() const { return dirty_.load(std::memory_order_acquire); }
    bool  ready() const { return cs_ != nullptr && cs_->generation != 0; }

    // Control thread. Returns true if a new set was published.
    bool updateCoefficients();

    // State (versioned JSON). paramValues (kNumParams entries) overrides the
    // stored values, e.g. to save requested rather than device-capped values.
    std::string getState(const float* paramValues = nullptr) const;
    bool setState(const std::string& json);

    // Introspection (tests, tools; read from the audio thread's view, not synchronized).
    EngineStats stats() const;
    double chorusEnergy(int key) const;
    double lastContactMs(int key) const;
    double lastPeakForce(int key) const;
    // Record the hammer force (N) of one key, one value per sample, into a
    // caller-owned buffer (tests and calibration tools). key < 0 disables.
    void setForceProbe(int key, float* buffer, int capacity) { probeKey_ = key; probeBuf_ = buffer; probeCap_ = capacity; probeLen_ = 0; }
    int  forceProbeLength() const { return probeLen_; }
    const CoeffSet& activeCoefficients() const { return *slots_[audioSlot_]; }
    const InstrumentDesc& instrument() const { return desc_; }
    double sampleRate() const { return fs_; }

    // Internal state, public only for the DSP helpers in Engine.cpp.
    struct Hammer {
        bool   active = false;
        bool   contact = false;
        bool   everContacted = false;
        bool   statsDone = false;
        double yh = 0, vh = 0;   // hammer position / velocity
        double ys = 0;           // string displacement at the strike point (waveguide)
        double Xprev = 0, I = 0; // hysteresis state
        double F = 0;
        double peakF = 0;
        int    sinceContact = 0;
        int    contactSamples = 0;
        int    lastContactSamples = 0;
        double lastPeakF = 0;
        bool   released = false;  // main contact just ended (back-check noise)
        double releaseV = 0;      // hammer velocity at that moment (m/s, < 0)
        int    releaseAt = -1;    // sample of the release inside the sub-block
    };

    // Cache-line aligned: neighbouring keys may run on different worker
    // threads, and both ends of the struct are written every sample.
    struct alignas(128) Chorus {
        // waveguide
        float* buf[kMaxStringsPerKey]{};
        int    cap[kMaxStringsPerKey]{};
        int    w[kMaxStringsPerKey]{};
        float  thX1[kMaxStringsPerKey]{}, thY1[kMaxStringsPerKey]{};
        float  lossY1[kMaxStringsPerKey]{};
        float  disp[kMaxStringsPerKey][2 * kMaxDispSections + 2]{};
        // waveguide, horizontal polarisation
        float* bufH[kMaxStringsPerKey]{};
        int    wH[kMaxStringsPerKey]{};
        float  thX1H[kMaxStringsPerKey]{}, thY1H[kMaxStringsPerKey]{};
        float  lossY1H[kMaxStringsPerKey]{};
        float  dispH[kMaxStringsPerKey][2 * kMaxDispSections + 2]{};
        // modal
        float  q1[kMaxStringsPerKey][kMaxStringModes]{};
        float  q2[kMaxStringsPerKey][kMaxStringModes]{};
        float  qNew[kMaxStringsPerKey][kMaxStringModes]{};
        float  a1e[kMaxStringsPerKey][kMaxStringModes]{};
        float  a2e[kMaxStringsPerKey][kMaxStringModes]{};
        float  vJ1 = 0, vJ2 = 0;
        float  q1H[kMaxStringsPerKey][kMaxStringModes]{};
        float  q2H[kMaxStringsPerKey][kMaxStringModes]{};
        float  qNewH[kMaxStringsPerKey][kMaxStringModes]{};
        float  a1eH[kMaxStringsPerKey][kMaxStringModes]{};
        float  a2eH[kMaxStringsPerKey][kMaxStringModes]{};
        float  vH1 = 0, vH2 = 0;
        float  FhH1 = 0;         // hammer force of the previous sample (horizontal share)
        float  Fh1 = 0;          // hammer force of the previous sample (modal)
        float  modalDamperApplied = -1;
        // common
        Hammer hammer;
        float  energy = 0;
        int    awakeSamples = 0;
        uint64_t rng = 0;         // friction noise of this key (own generator: keys may run on any thread)
        bool   keyDown = false;
        float  damper = 1;        // 1 = damper fully on the strings
        float  damperTarget = 1;
        float  damperRate = 0;    // per sample
        // damper lift kick (string-side action noise)
        int    kickDelay = -1;    // samples until the kick starts, -1 = none
        int    kickT = 0;
        float  kickAmp = 0;       // N
        // rear duplex segment
        float  dq1[kDuplexModes]{}, dq2[kDuplexModes]{};
        float  dv1 = 0, dv2 = 0;
    };

private:

    void applyEvent(const Event& e);
    void noteOn(int key, int velocity);
    void noteOff(int key, int releaseVelocity);
    void keyDownSilent(int key);
    void updateDamperTargets(bool pedalLift = false);
    void prepareStringNoise(int key, int n, float* extF);
    void wake(int key);
    void sleep(int key);
    void processSubBlock(int start, int n, float* outL, float* outR);
    void processWaveguide(int key, int n, float sympGain, const float* extF, float duplexBridge, float duplexRad);
    void processModal(int key, int n, float sympGain, const float* extF, float duplexBridge, float duplexRad);
    static void stringJob(void* self, int job);
    void runStringJob(int job);
    float stringCost(int key) const;
    double hammerStep(Hammer& h, const HammerCoeffs& hc, double ysPred, double compliance);
    void swapCoefficientsIfReady();
    void onCoefficientsChanged(bool crossfade);
    DesignParams designParamsFromCurrent() const;
    float readVb(int zone, int age) const;

    // configuration
    double fs_ = 48000;
    int maxBlock_ = 512;
    EngineOptions opt_;
    InstrumentDesc desc_;

    // parameters
    std::atomic<float> params_[kNumParams];
    std::atomic<bool> dirty_{true};

    // coefficients (triple buffer)
    std::unique_ptr<CoeffSet> slots_[3];
    int audioSlot_ = 0;
    int controlSlot_ = 1;
    std::atomic<int> middleSlot_{2};
    static constexpr int kNewFlag = 4;
    const CoeffSet* cs_ = nullptr;
    DesignCache designCache_;
    unsigned generationCounter_ = 0;

    // strings
    std::vector<float> arena_;
    Chorus chorus_[kNumKeys];
    int awakeList_[kNumKeys]{};
    int numAwake_ = 0;

    // soundboard
    float boardS1_[kMaxBoardModes]{}, boardS2_[kMaxBoardModes]{}, boardV1_[kMaxBoardModes]{};
    int   boardModesActive_ = 0;
    static constexpr int kVbRing = 64;
    float vbRing_[kNumZones][kVbRing]{};
    int   vbPos_ = 0;           // next write index
    float vbPeak_[kNumZones]{}; // last sub-block peak, for waking sleeping strings
    float zoneF_[kNumZones][kMaxSubBlock]{};
    float zoneRad_[kNumZones][kMaxSubBlock]{}; // radiation-only bridge force (duplex)
    float zoneKnock_[kNumZones][kMaxSubBlock]{}; // hammer knock force, high-passed into the board
    float knockHp_[kNumZones][2]{};
    float knockA_ = 0;
    float vbPred_[kNumZones][kMaxSubBlock]{}; // bus velocity seen by the strings in the current sub-block
    float ziPred_[kNumZones][kMaxSubBlock]{};  // zero-input board velocity over the sub-block
    float resRing_[kNumZones][kVbRing]{};      // actual - predicted board velocity (hybrid bus)

    // radiation, case, microphones, room
    OutputStage output_;
    float lowZ_[kNumZones][kMaxSubBlock]{};
    float hiX_[kNumZones][kMaxSubBlock]{};
    float caseX_[kMaxSubBlock]{};
    // action noises
    ActionNoise noise_;
    float caseDirect_[kMaxSubBlock]{}, caseNoiseX_[kMaxSubBlock]{}, boardNoiseF_[kMaxSubBlock]{};
    // Per-key output of the string update in one sub-block: bridge force,
    // radiation-only force (duplex) and hammer knock into its zone, plus the
    // string-side noise force prepared before the update. Keys write only
    // their own slot, so they can run on any thread; the slots are summed
    // into the zones in wake order afterwards.
    // Written by the thread that updates the key, read by the audio thread:
    // forces per sample (f, r, k interleaved, so a sub-block of 8 samples
    // is 96 bytes) and the key's status after the sub-block.
    struct alignas(128) KeyOut {
        float frk[kMaxSubBlock][3];
        bool  released;           // hammer fell off the string (back-check noise)
        bool  sleepReq;           // quiet enough to sleep
        bool  watchdog;           // energy not finite or runaway
        float releaseV;
        int   releaseAt;
    };
    KeyOut keyOut_[kNumKeys]{};
    // Owned by the audio thread (kept apart from the per-key state the
    // workers write): which keys are awake, and which share updates them.
    bool   awake_[kNumKeys]{};
    int8_t shareOf_[kNumKeys]{};
    struct StringJob { int n; float symp, duplexBridge, duplexRad; } job_{};
    int shares_ = 1;   // string jobs per sub-block (1 + workers)
    WorkerPool pool_;
    bool priorityMatched_ = false;
    int   samplesSinceSustain_ = 0;
    float tmpL_[kMaxSubBlock]{}, tmpR_[kMaxSubBlock]{};
    float outGainSmoothed_ = 1;

    // pedals
    float sustain_ = 0;  // 0..1
    int   watchdogResets_ = 0;
    int    probeKey_ = -1;
    float* probeBuf_ = nullptr;
    int    probeCap_ = 0, probeLen_ = 0;
};

} // namespace aether
