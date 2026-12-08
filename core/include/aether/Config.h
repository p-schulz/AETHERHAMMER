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

enum class Quality : int { Eco = 0, Standard = 1, High = 2 };
enum class StringModel : uint8_t { Waveguide = 0, Modal = 1 };

} // namespace aether
