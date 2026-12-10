#pragma once
// Instrument override files: JSON documents that change an InstrumentDesc
// (usually the built-in concert grand) without recompiling.
//
// {
//   "schema": 1,
//   "name": "Calibrated grand",
//   "keys": {
//     "t60Fund":     {"scale": [[0, 0.9], [39, 1.1], [87, 1.0]]},
//     "hammer.mass": {"set":   [[0, 0.011], [87, 0.004]]},
//     "tuneCents":   {"add":   [[0, -4.0], [87, 6.0]]},
//     "B":           {"scale": [[20, 1.2], [60, 0.9]]},
//     "damperT60":   0.2
//   },
//   "board": {"firstModeHz": 50.0, "lossFactor": 0.025},
//   "case":  {"caseModeHz": [100, 160, 250, 370, 560, 870]}
// }
//
// Key curves are lists of [key, value] anchors (key 0 = A0) interpolated over
// the keys and held constant beyond the first and last anchor. "set" replaces
// the value (interpolated in log space when all anchors are positive), "scale"
// multiplies it (log space), "add" adds to it (linear). A plain number sets
// every key. "B" is a derived target: it sets the inharmonicity coefficient at
// the nominal pitch by solving for the core diameter, after all other fields.
//
// Key fields: length, coreDiameter, tensionTarget, strikeRatio, t60Fund,
// t60At4k, bridgeImpedance, damperT60, unisonCents, duplexRatio, duplexT60,
// tuneCents, hProjection, hBridgeRatio, hHammer, hDetuneCents, boardKnock, hammer.mass,
// hammer.forceAt1mm, hammer.p, hammer.eps, hammer.tau0, B.
// Board fields: firstModeHz, aspect, stiffRatio, torsionRatio, lossFactor,
// modalMass. Case fields: caseFromBoard, highBandLoHz, highBandHiHz,
// radHpHz, radLpHz, radLpOrder, bassGain, caseModeHz[6], caseModeQ[6],
// eqDb[9] (dB, may be negative), eqHpHz.
#include <string>

#include "aether/Instrument.h"

namespace aether {

// Applies an override document. On error d is left unchanged and err says why.
bool applyInstrumentOverride(InstrumentDesc& d, const std::string& json, std::string* err = nullptr);

// Reads a file and applies it to d (normally makeConcertGrand()).
bool loadInstrumentFile(const std::string& path, InstrumentDesc& d, std::string* err = nullptr);

// instruments/calibrated_grand.json, compiled in: the built-in grand fitted to
// the reference recording (README, "Calibration against the reference take").
// An override document like any other: apply it to makeConcertGrand(). The
// plugin's default instrument; the core and the tools keep the built-in grand.
const char* calibratedGrandJson();

// Inharmonicity coefficient of a key at its nominal equal-tempered pitch.
double nominalB(const KeySpec& k);

} // namespace aether
