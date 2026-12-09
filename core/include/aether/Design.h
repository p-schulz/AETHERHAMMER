#pragma once
// Coefficient design: converts the instrument description plus macro
// parameters into filter coefficients. Runs off the audio thread.
#include <array>

#include "aether/Config.h"
#include "aether/Instrument.h"
#include "aether/Output.h"
#include "aether/Params.h"

namespace aether {

struct HammerCoeffs {
    double mass = 0.008;
    double F0 = 0;          // Stulov F_0 (instantaneous stiffness, N/m^p)
    double p = 2.5;
    double eps = 0.8;
    double tau = 1e-5;
    // Exponential integrator for the hysteresis integral, exact for
    // x^p piecewise linear between samples:
    //   I[n] = a I[n-1] + cCur X[n] + cPrev X[n-1]
    double a = 0, cCur = 0, cPrev = 0;
};

struct WaveguideString {
    int   N = 0;            // integer loop delay (samples)
    float thiranA = 0;      // first-order Thiran allpass (fractional delay)
    float lossB0 = 1;       // one-pole loss filter  H = b0 / (1 + a1 z^-1)
    float lossA1 = 0;
    float Z = 1;            // wave impedance (kg/s)
    float inv2Z = 0.5f;
    float weight = 1;       // share of the hammer force
};

struct ModalString {
    int   numModes = 0;
    float weight = 1;
    float Z = 1;
    std::array<float, kMaxStringModes> twoCos{};  // 2 cos(theta)
    std::array<float, kMaxStringModes> r{};       // pole radius (internal losses)
    std::array<float, kMaxStringModes> sigma{};   // decay rate 1/s (info)
    std::array<float, kMaxStringModes> bF{};      // hammer force -> q   (applied to F[k-1])
    std::array<float, kMaxStringModes> bv1{};     // bridge velocity v[k-1] -> q
    std::array<float, kMaxStringModes> bv2{};     // bridge velocity v[k-2] -> q
    std::array<float, kMaxStringModes> phiH{};    // mode shape at the strike point
    std::array<float, kMaxStringModes> cB{};      // q -> bridge force
};

// Rear duplex segment: modes driven by the bridge velocity, force back into
// the bridge zone (two modes, all strings of the chorus combined).
constexpr int kDuplexModes = 2;
struct DuplexCoeffs {
    int   numModes = 0;
    float a1[kDuplexModes]{}, a2[kDuplexModes]{};
    float bv1[kDuplexModes]{}, bv2[kDuplexModes]{};
    float cB[kDuplexModes]{};
    float freq = 0;     // segment fundamental (info)
};

struct KeyCoeffs {
    StringModel model = StringModel::Waveguide;
    int   numStrings = 1;
    int   zone = 0;
    float f0[kMaxStringsPerKey]{};    // tuned frequency per string
    float B = 0;
    float yR = 0;                     // resistive bridge admittance 1/Z_b
    float sumZ = 0;
    // waveguide: dispersion = cascade of second-order allpasses
    //   H_i(z) = (a2 + a1 z^-1 + z^-2) / (1 + a1 z^-1 + a2 z^-2)
    int   dispM = 0;
    float dispA1[kMaxDispSections]{};
    float dispA2[kMaxDispSections]{};
    int   dispFitPartials = 0;        // partials covered by the fit (info)
    int   tapNear = 1, tapFar = 2;    // hammer taps (ages in the loop buffer)
    float lnDamperPerLoop = 0;        // ln(loop gain) added by a fully applied damper
    float dispRmsCents = 0;           // design residual (info)
    WaveguideString wg[kMaxStringsPerKey];
    // modal
    float damperSigma = 0;            // 1/s added by a fully applied damper
    ModalString modal[kMaxStringsPerKey];
    // hammer
    HammerCoeffs hammer;
    DuplexCoeffs duplex;
    // horizontal polarisation: a second loop (waveguide) or mode set (modal)
    // per string. Bridge junction (string forces Fv, Fh on the bridge,
    // termination velocities u, vH, soundboard velocity vb):
    //   u = yR Fv + vb,   vH = hKappa vb + hYR Fh,   board force Fv + hKappa Fh
    // Passive: the board sees the force it returns its velocity to.
    bool  hOn = false;
    float hKappa = 0;                 // bridge rocking (board coupling of the horizontal plane)
    float hYR = 0;                    // own horizontal admittance
    float hHammer = 0;                // share of the hammer force
    float hDH = 1;                    // waveguide junction: 1 / (1 + hYR sumZ)
    float knock = 0;                  // share of the hammer force fed to the board (KeySpec::boardKnock)
    WaveguideString wgH[kMaxStringsPerKey];   // delay and fractional delay; loss and Z as wg
    ModalString modalH[kMaxStringsPerKey];
};

struct BoardCoeffs {
    int numModes = 0;
    // Bilinear (prewarped) velocity admittance per mode:
    //   v = (b0 - b0 z^-2) / (1 + a1 z^-1 + a2 z^-2) * F
    std::array<float, kMaxBoardModes> b0{}, a1{}, a2{};
    std::array<float, kMaxBoardModes> freq{};
    std::array<std::array<float, kNumZones>, kMaxBoardModes> phi{};
    // Low-band radiation of each mode, distributed over the zone sources.
    std::array<std::array<float, kNumZones>, kMaxBoardModes> lowW{};
    float zoneYR[kNumZones]{};
};

struct DesignParams {
    double fs = 48000;
    Quality quality = Quality::Standard;
    double a4 = 440;
    double stretch = 1;
    double chorusWidth = 1;
    double lengthScale = 1;
    double strikeScale = 1;
    double intonation[3] = {0, 0, 0}; // bass, mid, treble
    int    modalFromKey = 64;          // keys >= this use modal strings
    bool   rigidBridge = false;        // test mode: no bridge coupling at all
    bool   horizontal = true;          // second polarisation (false: vertical plane only)
    // radiation, microphones, room
    int    lid = 2;
    int    micPreset = 2;
    double micDistance = 3.0;
    double roomSize = 0.5;
    double reverbTime = 1.8;
};

// Cache of the (expensive) dispersion fits, keyed by pitch, B and budget.
// Only used from the control thread.
struct DispersionCacheEntry {
    double f0 = 0, B = 0, fs = 0, maxDelay = 0;
    int K = -1, nfit = 0;
    int M = 0;
    double r[kMaxDispSections]{}, th[kMaxDispSections]{};
    double rmsCents = 0;
};
struct DesignCache {
    std::array<DispersionCacheEntry, kNumKeys> disp{};
};

struct CoeffSet {
    double fs = 48000;
    Quality quality = Quality::Standard;
    std::array<KeyCoeffs, kNumKeys> keys{};
    BoardCoeffs board;
    OutputCoeffs out;
    unsigned generation = 0;
};

// Capacity of the waveguide loop buffer for a key (allocated once at prepare).
int waveguideCapacity(double fs, int key);

// Stretched tuning (partial-matched octaves blended with equal temperament).
std::array<double, kNumKeys> computeTuning(const InstrumentDesc& d, double a4, double stretch, double lengthScale);

// Full design of all coefficients. 'out' must be preallocated.
void designAll(const InstrumentDesc& d, const DesignParams& p, CoeffSet& out, DesignCache* cache = nullptr);

// Frequency of partial n of a stiff string whose first partial is f1.
double partialHz(double f1, double B, int n);

// Exposed for tests and tools.
double phaseDelayAllpass1(double a, double w);   // (a + z^-1)/(1 + a z^-1)
double phaseDelayAllpass2(double r, double theta, double w); // poles r e^{+-j theta}
double phaseDelayOnePole(double a1, double w);   // b0/(1 + a1 z^-1)
double magOnePole(double b0, double a1, double w);
double stringDecayRate(const KeySpec& k, double f0, double f); // internal loss sigma(f), 1/s
void   designHammer(const HammerSpec& h, double intonation, double fs, HammerCoeffs& out);

} // namespace aether
