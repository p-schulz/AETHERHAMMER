#pragma once
// Global limits of the AETHERHAMMER core. All runtime memory is sized from
// these at prepare(); process() never allocates.
#include <cstdint>

namespace aether {

constexpr int kNumKeys          = 88;
constexpr int kFirstMidiNote    = 21;   // A0
constexpr int kMaxStringsPerKey = 3;
constexpr int kMaxDispSections  = 8;    // second-order dispersion allpasses per DWG string
constexpr int kMaxStringModes   = 24;   // modes per modal (treble) string
constexpr int kNumZones         = 4;    // bridge zones: bass bridge + 3 treble sections
constexpr int kMaxBoardModes    = 128;  // low-band soundboard modes
constexpr int kMaxSubBlock      = 32;   // global bridge bus delay / sub-block length
constexpr int kMaxHostBlock     = 2048; // Phosphor sends blocks up to 2048 frames

// Radiation, case, microphones, room
constexpr int kNumSources       = kNumZones + 1; // radiating bridge zones + case/rim
constexpr int kCaseSource       = kNumZones;
constexpr int kMaxMics          = 4;
constexpr int kPathsPerSource   = 3;    // direct (or diffracted), lid reflection, floor reflection
constexpr int kMaxPathsPerMic   = kNumSources * kPathsPerSource;
constexpr int kMaxBankSections  = 96;   // soundboard radiation resonator bank
constexpr int kNumCaseModes     = 6;    // rim / frame resonances
constexpr int kNumEqBands       = 9;    // radiation EQ: octave bands 31.25 Hz .. 8 kHz
constexpr int kMaxEqSections    = kNumEqBands + 2; // plus a 4th-order high-pass
constexpr int kNumErTaps        = 5;    // first-order wall images (floor handled per path)
constexpr int kMaxFdnLines      = 16;

enum class Quality : int { Eco = 0, Standard = 1, High = 2 };
enum class StringModel : uint8_t { Waveguide = 0, Modal = 1 };

} // namespace aether
