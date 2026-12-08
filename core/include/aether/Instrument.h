#pragma once
// Instrument description: the scale ("Mensur") of every key, hammer data,
// loss data, bridge and soundboard. All string physics is derived from this.
#include <array>
#include <string>

#include "aether/Config.h"

namespace aether {

struct HammerSpec {
    double mass        = 0.008;  // kg (effective head mass)
    double forceAt1mm  = 30.0;   // N, quasi-static felt force at 1 mm compression
    double p           = 2.6;    // stiffness exponent (Stulov)
    double eps         = 0.8;    // hysteresis amount (Stulov epsilon)
    double tau0        = 1e-5;   // s, hysteresis relaxation time (Stulov tau_0)
};

struct KeySpec {
    int    midiNote      = 60;
    int    numStrings    = 3;
    bool   wound         = false;
    double length        = 0.6;     // m, speaking length (agraffe -> bridge)
    double coreDiameter  = 1.0e-3;  // m (plain: wire diameter)
    double tensionTarget = 1000.0;  // N, wound strings: fixes the winding mass
    double rhoSteel      = 7850.0;  // kg/m^3
    double youngsModulus = 2.0e11;  // Pa
    double strikeRatio   = 0.125;   // strike point as fraction of length from agraffe
    HammerSpec hammer;
    double t60Fund       = 15.0;    // s, internal losses at f0 (aftersound decay)
    double t60At4k       = 1.2;     // s, internal losses at 4 kHz
    double bridgeImpedance = 2500.0;// kg/s, resistive part of the bridge seen by the chorus
    int    zone          = 0;       // bridge zone on the soundboard
    bool   hasDamper     = true;
    double damperT60     = 0.25;    // s, decay with damper fully on the string
    double unisonCents   = 0.6;     // base spread of unison detuning (scaled by Chorus Width)
};

struct BoardSpec {
    double firstModeHz   = 48.0;   // (1,1) plate mode
    double aspect        = 1.45;   // Lx / Ly
    double stiffRatio    = 0.35;   // Dy / Dx (orthotropic, cross-grain incl. ribs)
    double torsionRatio  = 0.45;   // H / Dx
    double lossFactor    = 0.03;   // eta, sigma = pi * f * eta
    double modalMass     = 20.0;   // kg, effective at the bridge (ribs, bridge mass)
    double zoneX[kNumZones] = {0.78, 0.56, 0.38, 0.20};
    double zoneY[kNumZones] = {0.66, 0.48, 0.36, 0.28};
    double zonePan[kNumZones] = {-0.8, -0.3, 0.25, 0.75}; // player's perspective
    unsigned seed = 0x5eedb0a2u;
};

struct InstrumentDesc {
    std::string name = "Concert Grand";
    std::array<KeySpec, kNumKeys> keys{};
    BoardSpec board;
};

// Parametric concert grand (lengths, wire gauges, hammers, losses).
// Values are literature-plausible starting points, to be calibrated in M5.
InstrumentDesc makeConcertGrand();

// Nominal equal-tempered frequency of a key (0 = A0).
double equalTemperedHz(int key, double a4Hz);

// Derived physical quantities of one string.
struct StringPhysics {
    double f0;       // Hz
    double tension;  // N
    double mu;       // kg/m
    double Z;        // kg/s  wave impedance sqrt(T*mu)
    double B;        // inharmonicity coefficient
    double length;   // m
};
StringPhysics deriveString(const KeySpec& k, double f0, double lengthScale);

} // namespace aether
