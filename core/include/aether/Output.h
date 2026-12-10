#pragma once
// Radiation, case, lid, virtual microphones and room.
//
// Everything here sits behind the soundboard and never feeds back into the
// strings, so it runs as a plain linear path:
//
//   bridge zones --+-- low band (board modes, from the engine) --+
//                  +-- high band resonator bank ----------------+--> 4 zone sources
//   board/noise ------ case (rim/frame) resonators -----------------> case source
//   sources --> per mic: direct (or diffracted) + lid image + floor image paths
//           --> room feed (omni, 1 m) --> first-order wall images + FDN
//   mics --> stereo (mic pan, M/S width)
#include <cstdint>
#include <vector>

#include "aether/Config.h"
#include "aether/Instrument.h"

namespace aether {

struct MicPath {
    int   src = 0;          // source index (zone or case)
    int   idelay = 2;       // integer part of the delay (samples, >= 2)
    float h[4]{};           // 3rd-order Lagrange interpolator
    float gain = 0;         // 1/r, directivities, reflection, occlusion, polarity
    float lpA = 0;          // one-pole lowpass y += (1 - lpA)(x - y); 0 = flat
};

struct OutputCoeffs {
    // High-band soundboard: parallel resonators with fixed poles. Inputs are
    // the resistive bridge velocities of the zones, outputs the zone sources.
    int   numSections = 0;
    float bankB[kMaxBankSections]{};   // y = B (u - u[n-2]) - A1 y[n-1] - A2 y[n-2]
    float bankA1[kMaxBankSections]{};
    float bankA2[kMaxBankSections]{};
    float bankIn[kMaxBankSections][kNumZones]{};
    float bankOut[kMaxBankSections][kNumZones]{};
    // Bass band (radHpHz .. highBandLoHz, below the bank): each zone's
    // resistive bridge velocity through a one-pole low-pass and a second-
    // order high-pass (two one-poles: the board is a dipole below its first
    // modes) to its own source.
    float bassGain = 0, bassLpA = 0, bassHpA = 0;
    // Case / rim / frame resonators (driven by the board and by action noises).
    float caseB[kNumCaseModes]{}, caseA1[kNumCaseModes]{}, caseA2[kNumCaseModes]{};
    float caseFromBoard = 0;
    // Radiation EQ on the stereo output (biquads, a0 = 1; double: the low
    // sections' poles sit close to the unit circle).
    int    eqN = 0;
    double eqB[kMaxEqSections][3]{}, eqA[kMaxEqSections][2]{};
    // Microphones.
    int     numMics = 2;
    int     numPaths[kMaxMics]{};
    MicPath paths[kMaxMics][kMaxPathsPerMic];
    float   micL[kMaxMics]{}, micR[kMaxMics]{};
    // Room: the feed is the omni pressure of all sources at 1 m.
    int   erDelay[kMaxMics][kNumErTaps]{};
    float erGain[kMaxMics][kNumErTaps]{};
    float erLpA = 0;
    int   fdnLines = 8;
    int   fdnPreDelay = 0;
    int   fdnDelay[kMaxFdnLines]{};
    float fdnG[kMaxFdnLines]{};        // absorption: y = G (1 - Bp) x + Bp y[n-1]
    float fdnBp[kMaxFdnLines]{};
    float fdnIn[kMaxFdnLines]{};
    float fdnOut[kMaxMics][kMaxFdnLines]{};
    // Information (tools, tests).
    float commonDelayMs = 0;      // removed acoustic delay (keeps plugin latency at 0)
    float criticalDistance = 0;   // m
    float roomVolume = 0;         // m^3
};

struct OutputDesignParams {
    double  fs = 48000;
    Quality quality = Quality::Standard;
    int     lid = 2;              // 0 closed, 1 short stick, 2 long stick
    int     micPreset = 2;        // 0 player, 1 AB close, 2 ORTF, 3 hall far
    double  micDistance = 3.0;    // m, mic pair centre to piano centre
    double  roomSize = 0.5;       // 0..1
    double  reverbTime = 1.8;     // s (mid frequencies)
};

// Line lengths allocated at prepare() (powers of two).
int sourceLineLength(double fs);
int roomLineLength(double fs);
int fdnLineLength(double fs);

void designOutput(const InstrumentDesc& d, const OutputDesignParams& p, OutputCoeffs& out);

// Runtime part. prepare() allocates; process() does not.
class OutputStage {
public:
    void prepare(double fs);
    void reset();
    // Copies the coefficients. With crossfade, the previous set keeps playing
    // and fades out over ~60 ms (lid, mic and room changes without clicks).
    void setCoeffs(const OutputCoeffs& c, bool crossfade);

    // lowZ / hiX: per-zone low-band source and resistive bridge velocity,
    // caseX: excitation of the case resonators; all [.][kMaxSubBlock].
    // caseDirect: broadband radiation of the case (action noises).
    void process(int n, const float (*lowZ)[kMaxSubBlock], const float (*hiX)[kMaxSubBlock], const float* caseX,
                 const float* caseDirect, bool roomOn, float width, float* outL, float* outR);

private:
    float micSample(const OutputCoeffs& c, int m, float* lpState) const;

    double fs_ = 48000;
    OutputCoeffs cur_, prev_;
    int   fade_ = 0, fadeLen_ = 1;

    // bank / case state
    float bu1_[kMaxBankSections]{}, bu2_[kMaxBankSections]{};
    float by1_[kMaxBankSections]{}, by2_[kMaxBankSections]{};
    float cy1_[kNumCaseModes]{}, cy2_[kNumCaseModes]{};
    float bassLp_[kNumZones]{}, bassHp_[kNumZones]{}, bassHp2_[kNumZones]{};
    double eqS_[2][kMaxEqSections][2]{};   // output EQ state per channel

    // delay lines
    std::vector<float> src_[kNumSources];
    uint32_t srcMask_ = 0;
    std::vector<float> room_;
    uint32_t roomMask_ = 0;
    std::vector<float> fdn_[kMaxFdnLines];
    uint32_t fdnMask_ = 0;
    uint32_t wpos_ = 0;   // free-running write position shared by all lines

    float lpCur_[kMaxMics][kMaxPathsPerMic]{}, lpPrev_[kMaxMics][kMaxPathsPerMic]{};
    float erLp_[kMaxMics]{};
    float fdnAbs_[kMaxFdnLines]{};
    float roomGain_ = 1;  // smoothed on/off
    bool  roomClear_ = true;
};

} // namespace aether
