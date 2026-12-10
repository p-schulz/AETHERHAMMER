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
    // Rear duplex: free segment between bridge and hitch pin (0 = none).
    double duplexRatio   = 0.0;     // segment fundamental / string fundamental (= L / L_duplex)
    double duplexT60     = 0.5;     // s, felt and hitch-pin losses
    double tuneCents     = 0.0;     // tuner's offset on top of the computed stretch
    // Horizontal polarisation (the string's second transverse plane). It
    // loses energy into the bridge's horizontal give 1/(hBridgeRatio *
    // bridgeImpedance) and drives the soundboard through bridge rocking with
    // the factor hProjection (the board moves its termination by the same
    // factor). It drains far more slowly than the vertical plane and carries
    // the aftersound.
    double hProjection   = 0.25;    // bridge rocking: horizontal force -> board, board -> horizontal termination
    double hBridgeRatio  = 10.0;    // horizontal / vertical bridge impedance
    double hHammer       = 0.15;    // share of the hammer force in the horizontal plane
    double hDetuneCents  = 0.15;    // pitch of the horizontal plane against the vertical
    // Knock: share of the hammer's contact force that reaches the soundboard
    // directly at the key's bridge zone (frame, and the string's quasi-static
    // push on the bridge while the hammer holds it). The 0.5-4 ms pulse puts
    // its energy at 100 Hz-1.5 kHz; the board modes make it ring (body).
    // Default: 0 up to C4, rising to 0.4 at C5 (makeConcertGrand).
    double boardKnock    = 0.0;
};

constexpr double kRefModalMass = 20.0;

struct BoardSpec {
    double firstModeHz   = 48.0;   // (1,1) plate mode
    double aspect        = 1.45;   // Lx / Ly
    double stiffRatio    = 0.35;   // Dy / Dx (orthotropic, cross-grain incl. ribs)
    double torsionRatio  = 0.45;   // H / Dx
    double lossFactor    = 0.03;   // eta, sigma = pi * f * eta
    // kg, effective at the bridge (ribs, bridge mass). Sets the coupling: how
    // fast the strings drain into the board and how strongly the board drives
    // other strings. The radiated low band and the case drive are normalised
    // to kRefModalMass, so their level does not follow it (board_level and
    // caseFromBoard set that).
    double modalMass     = 20.0;
    double zoneX[kNumZones] = {0.78, 0.56, 0.38, 0.20};
    double zoneY[kNumZones] = {0.66, 0.48, 0.36, 0.28};
    unsigned seed = 0x5eedb0a2u;
};

// Case, lid and radiation geometry. Piano frame: x from the bass side (left,
// player's view) to the treble side, y from the keyboard front edge towards
// the tail, z up from the floor. Units: m, Hz.
struct CaseSpec {
    double width       = 1.57;   // x extent of the case
    double length      = 2.74;   // y extent (concert grand)
    double boardHeight = 0.72;   // soundboard above the floor
    double rimHeight   = 1.00;   // top of the rim = lid hinge height
    double lidFrontY   = 0.40;   // lid covers y in [lidFrontY, length]
    double lidAngleDeg[3] = {0.0, 13.0, 32.0}; // closed, short stick, long stick
    // Radiating patches of the soundboard around the bridge zones.
    double zoneX[kNumZones] = {0.42, 0.72, 0.98, 1.24};
    double zoneY[kNumZones] = {2.05, 1.40, 0.95, 0.62};
    double caseX = 0.80, caseY = 1.30, caseZ = 0.50; // rim/frame radiation centre
    double caseModeHz[kNumCaseModes] = {98, 162, 245, 370, 560, 870};
    double caseModeQ[kNumCaseModes]  = {14, 18, 20, 22, 25, 25};
    double caseFromBoard = 0.02;  // rim excitation by the soundboard (relative)
    double highBandLoHz = 250, highBandHiHz = 16000; // resonator bank range
    // Envelope of the radiated band: first-order high-pass at radHpHz,
    // low-pass of order radLpOrder (need not be whole) at radLpHz. From
    // radHpHz up to the bank, each zone radiates its bridge velocity
    // directly with the gain bassGain: the modal low band alone (monopole
    // weights) leaves the bass partials 15-30 dB short.
    double radHpHz = 60, radLpHz = 7000, radLpOrder = 1.0, bassGain = 2.0;
    // Radiation EQ, fitted to a recording (refcompare.py eq): peaking filters
    // one octave wide at 31.25 Hz * 2^i (dB), and a 4th-order Butterworth
    // high-pass at eqHpHz (0 = off). It filters the stereo output; the whole
    // radiation path is linear, so that equals filtering every source.
    double eqDb[kNumEqBands] = {};
    double eqHpHz = 0;
    unsigned seed = 0xca5e0123u;
};

struct InstrumentDesc {
    std::string name = "Concert Grand";
    std::array<KeySpec, kNumKeys> keys{};
    BoardSpec board;
    CaseSpec  caseSpec;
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
