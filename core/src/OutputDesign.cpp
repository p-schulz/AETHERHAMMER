// Design of the radiation, case, lid, microphone and room coefficients.
// Runs on the control thread; allocation is allowed here.
#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

#include "aether/Output.h"
#include "aether/Rng.h"

namespace aether {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSoundSpeed = 343.0;  // m/s
constexpr int    kBaseDelay = 2;       // samples, keeps every Lagrange tap causal

struct V3 {
    double x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(double s, V3 a) { return {s * a.x, s * a.y, s * a.z}; }
double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double norm(V3 a) { return std::sqrt(dot(a, a)); }
V3 unit(V3 a) {
    const double n = norm(a);
    return n > 0 ? (1.0 / n) * a : V3{0, 0, 1};
}

int nextPow2(double v) {
    int n = 1;
    while (n < v) n <<= 1;
    return n;
}

double onePoleA(double fc, double fs) { return fc <= 0 ? 0.0 : std::exp(-2 * kPi * std::min(fc, 0.45 * fs) / fs); }

// Case geometry used for occlusion and reflection tests.
struct Geometry {
    double W, L, rimH, boardH, front;
    double alpha;      // lid angle (rad)
    V3 hinge, along, normal; // lid plane: hinge point, in-plane direction across the lid, normal (board side)

    bool insideFootprint(V3 p) const { return p.x > 0 && p.x < W && p.y > 0 && p.y < L; }

    // Height at which the segment a->b leaves the case footprint (b outside),
    // or b.z if b is inside the footprint.
    double exitHeight(V3 a, V3 b) const {
        if (insideFootprint(b)) return b.z;
        double tExit = 1.0;
        const V3 d = b - a;
        auto clip = [&](double p0, double dp, double lo, double hi) {
            if (dp > 0) tExit = std::min(tExit, (hi - p0) / dp);
            else if (dp < 0) tExit = std::min(tExit, (lo - p0) / dp);
        };
        clip(a.x, d.x, 0.0, W);
        clip(a.y, d.y, 0.0, L);
        tExit = std::clamp(tExit, 0.0, 1.0);
        return a.z + tExit * d.z;
    }

    // Does segment a->b cross the lid panel?
    bool hitsLid(V3 a, V3 b) const {
        const double da = dot(a - hinge, normal), db = dot(b - hinge, normal);
        if ((da > 0) == (db > 0)) return false;
        const double t = da / (da - db);
        const V3 q = a + t * (b - a);
        const double u = dot(q - hinge, along);
        return u >= 0 && u <= W && q.y >= front && q.y <= L;
    }
};

// 3rd-order Lagrange coefficients for a delay of d samples (d >= kBaseDelay).
void lagrange(double d, MicPath& p) {
    const int D = int(std::floor(d));
    const double f = d - D;
    // taps x[n-(D-1)], x[n-D], x[n-D-1], x[n-D-2]; total delay (D-1) + (1 + f)
    const double t = 1.0 + f;
    p.idelay = D;
    p.h[0] = float(-(t - 1) * (t - 2) * (t - 3) / 6.0);
    p.h[1] = float(t * (t - 2) * (t - 3) / 2.0);
    p.h[2] = float(-t * (t - 1) * (t - 3) / 2.0);
    p.h[3] = float(t * (t - 1) * (t - 2) / 6.0);
}

struct MicDef {
    V3 pos, axis;
    double pattern; // 0 omni, 0.5 cardioid, 1 figure-8
};

double micGain(const MicDef& m, V3 towardSource) {
    return (1.0 - m.pattern) + m.pattern * dot(m.axis, unit(towardSource));
}

// Energy response of a pattern in a diffuse field (omni = 1).
double diffuseFactor(double p) { return (1 - p) * (1 - p) + p * p / 3.0; }

// Magnitude of the high band's target envelope at f.
double radEnvelope(const CaseSpec& cs, double f) {
    const double hp = f / std::sqrt(f * f + cs.radHpHz * cs.radHpHz);
    const double lp = 1.0 / std::sqrt(1.0 + std::pow(f / cs.radLpHz, 2.0 * cs.radLpOrder));
    return hp * lp;
}

// Response of bank section j at frequency f.
std::complex<double> sectionResponse(const OutputCoeffs& out, int j, double f, double fs) {
    const std::complex<double> zi = std::polar(1.0, -2 * kPi * f / fs);
    return double(out.bankB[j]) * (1.0 - zi * zi) / (1.0 + double(out.bankA1[j]) * zi + double(out.bankA2[j]) * zi * zi);
}

// Flattens the bank's broadband ripple. Per third octave, the power that one
// input zone sends to all zone sources, the bass path's tail included, follows the envelope: each section's
// input weight from that zone is scaled by the correction of its band
// (interpolated between band centres), a few times over because neighbouring
// sections overlap. The colouring inside a band (peaks and notches on single
// partials) stays. Without this the random layout left a ripple of up to
// +-9 dB per third octave that depended on the seed, the bank's start and the
// quality setting, and so could not be calibrated. Each zone's total power is
// kept.
void flattenBank(const CaseSpec& cs, double fs, double fLo, double fHi, const std::vector<double>& secHz,
                 OutputCoeffs& out) {
    const int Ns = out.numSections;
    const double oct = std::log2(fHi / fLo);
    const int nb = std::max(1, int(std::lround(3.0 * oct)));
    constexpr int kPerBand = 16;
    const int G = nb * kPerBand;
    std::vector<std::complex<double>> h(static_cast<size_t>(G) * static_cast<size_t>(Ns));
    std::vector<std::complex<double>> hBass(static_cast<size_t>(G));
    std::vector<double> T(static_cast<size_t>(G));
    for (int g = 0; g < G; ++g) {
        const double f = fLo * std::pow(2.0, (g + 0.5) * oct / G);
        const double e = radEnvelope(cs, f);
        T[size_t(g)] = e * e;
        // bass path (Output.cpp): one-pole low-pass at the bank's start, two one-pole high-passes
        const std::complex<double> zi = std::polar(1.0, -2 * kPi * f / fs);
        const std::complex<double> lp = (1.0 - double(out.bassLpA)) / (1.0 - double(out.bassLpA) * zi);
        const std::complex<double> hp = 1.0 - (1.0 - double(out.bassHpA)) / (1.0 - double(out.bassHpA) * zi);
        hBass[size_t(g)] = double(out.bassGain) * lp * hp * hp;
        for (int j = 0; j < Ns; ++j) h[size_t(g) * size_t(Ns) + size_t(j)] = sectionResponse(out, j, f, fs);
    }
    double sT = 0;
    std::vector<double> TB(static_cast<size_t>(nb), 0.0);
    for (int g = 0; g < G; ++g) {
        TB[size_t(g / kPerBand)] += T[size_t(g)];
        sT += T[size_t(g)];
    }
    // power per grid point that zone a sends to all sources
    auto power = [&](int a, std::vector<double>& P) {
        double sum = 0;
        for (int g = 0; g < G; ++g) {
            const std::complex<double>* hg = &h[size_t(g) * size_t(Ns)];
            double pw = 0;
            for (int b = 0; b < kNumZones; ++b) {
                std::complex<double> H = 0;
                for (int j = 0; j < Ns; ++j) H += double(out.bankIn[j][a]) * double(out.bankOut[j][b]) * hg[j];
                if (b == a) H += hBass[size_t(g)];
                pw += std::norm(H);
            }
            P[size_t(g)] = pw;
            sum += pw;
        }
        return sum;
    };
    std::vector<double> P(static_cast<size_t>(G)), PB(static_cast<size_t>(nb)), logC(static_cast<size_t>(nb));
    for (int a = 0; a < kNumZones; ++a) {
        const double sP0 = power(a, P);
        if (!(sP0 > 0)) continue;
        std::vector<double> total(static_cast<size_t>(Ns), 1.0);
        for (int it = 0; it < 12; ++it) {
            const double sP = it == 0 ? sP0 : power(a, P);
            std::fill(PB.begin(), PB.end(), 0.0);
            for (int g = 0; g < G; ++g) PB[size_t(g / kPerBand)] += P[size_t(g)];
            for (int k = 0; k < nb; ++k)
                logC[size_t(k)] = std::clamp(0.5 * std::log((TB[size_t(k)] / sT) / std::max(PB[size_t(k)] / sP, 1e-30)),
                                             -0.7, 0.7);
            for (int j = 0; j < Ns; ++j) {
                const double x = std::clamp(std::log2(secHz[size_t(j)] / fLo) * nb / oct - 0.5, 0.0, nb - 1.0);
                const int k0 = std::min(int(x), nb - 1), k1 = std::min(k0 + 1, nb - 1);
                const double c = std::exp(logC[size_t(k0)] + (x - k0) * (logC[size_t(k1)] - logC[size_t(k0)]));
                const double t = std::clamp(total[size_t(j)] * c, 0.125, 8.0); // at most +-12 dB in all
                out.bankIn[j][a] = float(out.bankIn[j][a] * t / total[size_t(j)]);
                total[size_t(j)] = t;
            }
        }
        const double s = std::sqrt(sP0 / std::max(power(a, P), 1e-30));
        for (int j = 0; j < Ns; ++j) out.bankIn[j][a] = float(out.bankIn[j][a] * s);
    }
}

void designBank(const CaseSpec& cs, const OutputDesignParams& p, OutputCoeffs& out) {
    const double fLo = cs.highBandLoHz, fHi = std::min(cs.highBandHiHz, 0.45 * p.fs);
    // Sections per octave by quality (5.3 / 8 / 10.7): a sparser bank colours
    // the partials with wider, deeper peaks and notches.
    const double perOct = p.quality == Quality::Eco ? 16.0 / 3.0 : (p.quality == Quality::High ? 32.0 / 3.0 : 8.0);
    const int Ns = std::clamp(int(std::lround(perOct * std::log2(fHi / fLo))), 8, kMaxBankSections);
    out.numSections = Ns;
    const double ratio = std::pow(fHi / fLo, 1.0 / (Ns - 1));
    Rng rng(cs.seed);
    std::vector<double> secHz(static_cast<size_t>(Ns));
    for (int j = 0; j < Ns; ++j) {
        const double f = fLo * std::pow(ratio, j) * (1.0 + 0.15 * (ratio - 1) * rng.bipolar());
        secHz[size_t(j)] = f;
        const double bw = 0.9 * f * (ratio - 1.0);
        const double r = std::exp(-kPi * bw / p.fs);
        const double th = 2 * kPi * f / p.fs;
        out.bankA1[j] = float(-2 * r * std::cos(th));
        out.bankA2[j] = float(r * r);
        out.bankB[j] = float(0.5 * (1 - r * r)); // unity peak gain
        // Each section "lives" somewhere along the bridge: it is driven by and
        // radiates from nearby zones, so bass and treble stay apart spatially.
        const double home = rng.uniform() * (kNumZones - 1);
        for (int z = 0; z < kNumZones; ++z) {
            const double w = std::exp(-(z - home) * (z - home) / (2 * 1.1 * 1.1));
            const double si = rng.uniform() < 0.5 ? -1.0 : 1.0;
            const double so = rng.uniform() < 0.5 ? -1.0 : 1.0;
            out.bankIn[j][z] = float(si * w * (0.6 + 0.4 * rng.uniform()));
            out.bankOut[j][z] = float(so * w * (0.6 + 0.4 * rng.uniform()) * radEnvelope(cs, f));
        }
    }
    // Each section is weighted with the target envelope at its frequency;
    // normalise each zone's own response to the envelope's energy.
    for (int z = 0; z < kNumZones; ++z) {
        double eH = 0, eT = 0;
        for (int g = 0; g < 400; ++g) {
            const double f = fLo * std::pow(fHi / fLo, g / 399.0);
            std::complex<double> H = 0;
            for (int j = 0; j < Ns; ++j) H += double(out.bankIn[j][z]) * out.bankOut[j][z] * sectionResponse(out, j, f, p.fs);
            eH += std::norm(H);
            eT += radEnvelope(cs, f) * radEnvelope(cs, f);
        }
        const double s = std::sqrt(eT / std::max(eH, 1e-30));
        for (int j = 0; j < Ns; ++j) out.bankOut[j][z] = float(out.bankOut[j][z] * s);
    }
    // Below the bank: a smooth band per zone. (Starting the bank itself lower
    // stretches its sections over more octaves; the coarser colouring put
    // 25-30 dB notches on single partials and misled the strike-point fit.)
    const bool bass = cs.bassGain > 0 && fLo > 1.5 * cs.radHpHz;
    out.bassGain = bass ? float(cs.bassGain) : 0.0f;
    out.bassLpA = float(onePoleA(fLo, p.fs));
    out.bassHpA = float(onePoleA(cs.radHpHz, p.fs));
    flattenBank(cs, p.fs, fLo, fHi, secHz, out);
}

// Radiation EQ: RBJ peaking sections one octave wide (Q = 1/(2 sinh(ln2/2)))
// and a 4th-order Butterworth high-pass as two RBJ high-pass sections.
// tools/python/refcompare.py mirrors these formulas to fit the gains.
void designEq(const CaseSpec& cs, double fs, OutputCoeffs& out) {
    int n = 0;
    auto add = [&](double b0, double b1, double b2, double a0, double a1, double a2) {
        out.eqB[n][0] = b0 / a0; out.eqB[n][1] = b1 / a0; out.eqB[n][2] = b2 / a0;
        out.eqA[n][0] = a1 / a0; out.eqA[n][1] = a2 / a0;
        ++n;
    };
    const double q = 1.0 / (2.0 * std::sinh(std::log(2.0) / 2.0));
    for (int i = 0; i < kNumEqBands; ++i) {
        const double g = std::clamp(cs.eqDb[i], -24.0, 24.0);
        const double f = 31.25 * std::pow(2.0, i);
        if (std::fabs(g) < 1e-3 || f >= 0.45 * fs) continue;
        const double A = std::pow(10.0, g / 40.0), w = 2 * kPi * f / fs, al = std::sin(w) / (2 * q), c = std::cos(w);
        add(1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }
    if (cs.eqHpHz > 0) {
        const double w = 2 * kPi * std::min(cs.eqHpHz, 0.45 * fs) / fs, c = std::cos(w);
        for (const double qs : {0.54119610014619698, 1.3065629648763766}) {
            const double al = std::sin(w) / (2 * qs);
            add((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
        }
    }
    out.eqN = n;
}

void designCase(const CaseSpec& cs, double fs, OutputCoeffs& out) {
    for (int k = 0; k < kNumCaseModes; ++k) {
        const double f = cs.caseModeHz[k];
        const double r = std::exp(-kPi * f / (cs.caseModeQ[k] * fs));
        const double th = 2 * kPi * f / fs;
        out.caseA1[k] = float(-2 * r * std::cos(th));
        out.caseA2[k] = float(r * r);
        out.caseB[k] = float((1 - r) * 2 * std::sin(th)); // ~unity peak gain
    }
    out.caseFromBoard = float(cs.caseFromBoard);
}

// Microphone positions for a preset. Mic 0 is the left channel and sits on
// the bass side (player's perspective).
int micPreset(const Geometry& g, const OutputDesignParams& p, MicDef* mics) {
    const V3 C{g.W / 2, g.L / 2, g.rimH};
    V3 u;
    double spacing, pattern, splay;
    switch (p.micPreset) {
    case 0: u = unit(V3{0.0, -0.45 - C.y, 1.25 - C.z}); spacing = 0.17; pattern = 0.0; splay = 0; break; // player
    case 1: u = unit(V3{1.0, 0.15, 0.55}); spacing = 0.60; pattern = 0.0; splay = 0; break;               // AB close
    case 3: u = unit(V3{1.0, -0.30, 0.25}); spacing = 1.00; pattern = 0.0; splay = 0; break;             // hall far
    default: u = unit(V3{1.0, -0.25, 0.30}); spacing = 0.17; pattern = 0.5; splay = 55; break;           // ORTF
    }
    V3 P = C + p.micDistance * u;
    P.z = std::max(P.z, 0.3);
    // horizontal direction across the pair, pointing to the bass side
    V3 r = unit(V3{-u.y, u.x, 0.0});
    if (std::fabs(u.x) < 1e-6 && std::fabs(u.y) < 1e-6) r = V3{-1, 0, 0};
    const V3 bass{g.W * 0.25, g.L * 0.75, 0};
    if (dot(r, bass - V3{C.x, C.y, 0}) < 0) r = -1.0 * r;
    const V3 aim = unit(C - P);
    const double s = std::sin(splay * kPi / 180), c = std::cos(splay * kPi / 180);
    mics[0] = {P + (spacing / 2) * r, unit(c * aim + s * r), pattern};
    mics[1] = {P - (spacing / 2) * r, unit(c * aim - s * r), pattern};
    return 2;
}

void designFdn(const OutputDesignParams& p, double V, const MicDef* mics, int numMics, OutputCoeffs& out) {
    static const double kBaseMs[kMaxFdnLines] = {29.7, 37.1, 41.1, 43.7, 47.3, 53.1, 59.3, 67.7,
                                                 31.3, 35.9, 39.7, 45.1, 51.7, 57.1, 63.7, 71.9};
    const int N = p.quality == Quality::High ? 16 : 8;
    out.fdnLines = N;
    const double scale = std::clamp(std::cbrt(V / 1500.0), 0.5, 1.6);
    const int maxLen = fdnLineLength(p.fs) - 4;
    const double T = p.reverbTime;
    const double tLow = 1.1 * T, tHigh = 0.45 * T; // mid-band T60 ~ T
    for (int i = 0; i < N; ++i) {
        const int m = std::clamp(int(std::lround(kBaseMs[i] * scale * p.fs / 1000.0)), 8, maxLen);
        out.fdnDelay[i] = m;
        const double g = std::pow(10.0, -3.0 * m / (p.fs * tLow));
        const double alpha = tHigh / tLow;
        out.fdnG[i] = float(g);
        out.fdnBp[i] = float(std::log(10.0) / 4.0 * std::log10(g) * (1.0 - 1.0 / (alpha * alpha)));
        out.fdnIn[i] = float(((i & 1) ? -1.0 : 1.0) / std::sqrt(double(N)));
    }
    // Output vectors: rows of a Hadamard matrix (decorrelated per mic).
    for (int m = 0; m < kMaxMics; ++m)
        for (int i = 0; i < N; ++i) {
            const int row = m + 1;
            const int bits = __builtin_popcount(unsigned(row & i));
            out.fdnOut[m][i] = float(((bits & 1) ? -1.0 : 1.0) / std::sqrt(double(N)));
        }
    // Level: diffuse-field energy relative to the direct sound of the omni
    // feed at 1 m is 16 pi T / (0.161 V) (Sabine). Calibrate the FDN's
    // impulse-response energy numerically.
    std::vector<std::vector<float>> lines(static_cast<size_t>(N));
    for (int i = 0; i < N; ++i) lines[size_t(i)].assign(size_t(out.fdnDelay[i]), 0.0f);
    std::vector<float> abs(static_cast<size_t>(N), 0.0f), a(static_cast<size_t>(N));
    std::vector<size_t> pos(static_cast<size_t>(N), 0);
    const size_t len = size_t(std::min(1.2 * tLow * p.fs, 30.0 * p.fs));
    double E[kMaxMics] = {};
    for (size_t t = 0; t < len; ++t) {
        const float x = t == 0 ? 1.0f : 0.0f;
        for (int i = 0; i < N; ++i) {
            const float o = lines[size_t(i)][pos[size_t(i)]];
            abs[size_t(i)] = out.fdnG[i] * (1 - out.fdnBp[i]) * o + out.fdnBp[i] * abs[size_t(i)];
            a[size_t(i)] = abs[size_t(i)];
        }
        for (int m = 0; m < numMics; ++m) {
            double y = 0;
            for (int i = 0; i < N; ++i) y += out.fdnOut[m][i] * a[size_t(i)];
            E[m] += y * y;
        }
        // fast Walsh-Hadamard transform (orthonormal)
        for (int h = 1; h < N; h <<= 1)
            for (int i = 0; i < N; i += 2 * h)
                for (int j = i; j < i + h; ++j) {
                    const float u0 = a[size_t(j)], u1 = a[size_t(j + h)];
                    a[size_t(j)] = u0 + u1;
                    a[size_t(j + h)] = u0 - u1;
                }
        const float nrm = 1.0f / std::sqrt(float(N));
        for (int i = 0; i < N; ++i) {
            lines[size_t(i)][pos[size_t(i)]] = a[size_t(i)] * nrm + out.fdnIn[i] * x;
            if (++pos[size_t(i)] == lines[size_t(i)].size()) pos[size_t(i)] = 0;
        }
    }
    const double ratio = 16 * kPi * T / (0.161 * V);
    for (int m = 0; m < numMics; ++m) {
        const double target = ratio * diffuseFactor(mics[m].pattern);
        const double s = std::sqrt(target / std::max(E[m], 1e-30));
        for (int i = 0; i < N; ++i) out.fdnOut[m][i] = float(out.fdnOut[m][i] * s);
    }
    out.criticalDistance = float(1.0 / std::sqrt(ratio));
}

} // namespace

int sourceLineLength(double fs) { return nextPow2(0.1 * fs); }
int roomLineLength(double fs) { return nextPow2(0.3 * fs); }
int fdnLineLength(double fs) { return nextPow2(0.15 * fs); }

void designOutput(const InstrumentDesc& d, const OutputDesignParams& p, OutputCoeffs& out) {
    out = OutputCoeffs{};
    const CaseSpec& cs = d.caseSpec;
    const double fs = p.fs;
    designBank(cs, p, out);
    designCase(cs, fs, out);
    designEq(cs, fs, out);

    // ---- geometry ---------------------------------------------------------
    Geometry g;
    g.W = cs.width;
    g.L = cs.length;
    g.rimH = cs.rimHeight;
    g.boardH = cs.boardHeight;
    g.front = cs.lidFrontY;
    g.alpha = cs.lidAngleDeg[std::clamp(p.lid, 0, 2)] * kPi / 180.0;
    g.hinge = V3{0.0, 0.0, g.rimH};
    g.along = V3{std::cos(g.alpha), 0.0, std::sin(g.alpha)};
    g.normal = V3{std::sin(g.alpha), 0.0, -std::cos(g.alpha)}; // points to the board side

    V3 srcPos[kNumSources];
    for (int z = 0; z < kNumZones; ++z) srcPos[z] = V3{cs.zoneX[z], cs.zoneY[z], cs.boardHeight};
    srcPos[kCaseSource] = V3{cs.caseX, cs.caseY, cs.caseZ};

    MicDef mics[kMaxMics];
    const int M = micPreset(g, p, mics);
    out.numMics = M;
    out.micL[0] = 1.0f;
    out.micR[1] = 1.0f;

    const double lpDiffract = 1000.0, lpLidTrans = 400.0, lpLidRefl = 6000.0, lpFloor = 1500.0;
    struct Raw { int src; double dist, gain, lpHz; };
    std::vector<Raw> raw[kMaxMics];
    double minDirect = 1e9;
    for (int m = 0; m < M; ++m) {
        const MicDef& mic = mics[m];
        for (int i = 0; i < kNumSources; ++i) {
            const V3 S = srcPos[i];
            const bool zone = i < kNumZones;
            // Board patches radiate mostly away from the board face.
            auto srcUp = [&](V3 dir) { return zone ? 0.5 + 0.5 * std::max(0.0, unit(dir).z) : 1.0; };
            auto srcDown = [&](V3 dir) { return zone ? 0.5 + 0.5 * std::max(0.0, -unit(dir).z) : 1.0; };

            // direct, possibly diffracted over the rim or through the lid
            {
                const V3 d = mic.pos - S;
                const double r = norm(d);
                double gain = srcUp(d) * micGain(mic, -1.0 * d) / std::max(r, 0.3);
                double lp = 0;
                if (zone) {
                    if (g.exitHeight(S, mic.pos) < g.rimH && !g.insideFootprint(mic.pos)) {
                        gain *= 0.3;
                        lp = lpDiffract;
                    } else if (g.hitsLid(S, mic.pos)) {
                        gain *= 0.5;   // a closed lid passes the low band, not the treble
                        lp = lpLidTrans;
                    }
                }
                raw[m].push_back({i, r, gain, lp});
                minDirect = std::min(minDirect, r);
            }
            // lid reflection (image source across the lid plane)
            if (zone && g.alpha > 1e-3 && dot(mic.pos - g.hinge, g.normal) > 0) {
                const V3 Si = S - 2.0 * dot(S - g.hinge, g.normal) * g.normal;
                const V3 d = mic.pos - Si;
                const double dn = dot(d, g.normal);
                if (std::fabs(dn) > 1e-9) {
                    const double t = dot(g.hinge - Si, g.normal) / dn;
                    const V3 q = Si + t * d;
                    const double uq = dot(q - g.hinge, g.along);
                    if (t > 0 && t < 1 && uq >= 0 && uq <= g.W && q.y >= g.front && q.y <= g.L) {
                        const double r = norm(d);
                        double gain = 0.9 * srcUp(q - S) * micGain(mic, q - mic.pos) / std::max(r, 0.3);
                        if (!g.insideFootprint(mic.pos) && g.exitHeight(q, mic.pos) < g.rimH) gain *= 0.3;
                        raw[m].push_back({i, r, gain, lpLidRefl});
                    }
                }
            }
            // floor reflection (bottom side of the board radiates inverted)
            {
                const V3 Sf{S.x, S.y, -S.z};
                const V3 d = mic.pos - Sf;
                const double t = S.z / std::max(d.z, 1e-9);
                const V3 q = Sf + t * d; // point on the floor
                bool ok = d.z > 0;
                if (ok && g.insideFootprint(q)) ok = g.exitHeight(q, mic.pos) < g.boardH * 0.8;
                if (ok) {
                    const double r = norm(d);
                    const double gain = (zone ? -0.45 : 0.6) * srcDown(q - S) * micGain(mic, q - mic.pos) /
                                        std::max(r, 0.3);
                    raw[m].push_back({i, r, gain, lpFloor});
                }
            }
        }
    }
    const double commonDelay = minDirect / kSoundSpeed; // removed: latency stays 0
    out.commonDelayMs = float(1000 * commonDelay);
    const double maxDelay = sourceLineLength(fs) - 8;
    for (int m = 0; m < M; ++m) {
        int n = 0;
        for (const Raw& r : raw[m]) {
            if (n >= kMaxPathsPerMic) break;
            MicPath& pth = out.paths[m][n++];
            pth.src = r.src;
            const double dly = std::clamp((r.dist / kSoundSpeed - commonDelay) * fs + kBaseDelay, double(kBaseDelay),
                                          maxDelay);
            lagrange(dly, pth);
            pth.gain = float(r.gain);
            pth.lpA = float(onePoleA(r.lpHz, fs));
        }
        out.numPaths[m] = n;
    }

    // ---- room: first-order wall images + FDN ----------------------------------
    const double s = std::clamp(p.roomSize, 0.0, 1.0);
    const double Lr = 7.0 * std::pow(40.0 / 7.0, s), Wr = 5.0 * std::pow(25.0 / 5.0, s), Hr = 3.0 * std::pow(14.0 / 3.0, s);
    const double V = Lr * Wr * Hr;
    const double Sarea = 2 * (Lr * Wr + Lr * Hr + Wr * Hr);
    out.roomVolume = float(V);
    const double alphaW = std::clamp(0.161 * V / (p.reverbTime * Sarea), 0.03, 0.95);
    const double R = std::sqrt(1 - alphaW);
    // piano centre placed at 35 % of the room length, centred across
    const V3 origin{0.35 * Lr - g.W / 2, 0.5 * Wr - g.L / 2, 0.0};
    const V3 S = origin + V3{g.W / 2, g.L / 2, g.boardH};
    const V3 images[kNumErTaps] = {
        {-S.x, S.y, S.z}, {2 * Lr - S.x, S.y, S.z}, {S.x, -S.y, S.z}, {S.x, 2 * Wr - S.y, S.z}, {S.x, S.y, 2 * Hr - S.z}};
    int minEr = roomLineLength(fs);
    for (int m = 0; m < M; ++m) {
        const V3 mp = origin + mics[m].pos;
        for (int t = 0; t < kNumErTaps; ++t) {
            const V3 d = images[t] - mp;
            const double r = norm(d);
            const int dly = std::clamp(int(std::lround((r / kSoundSpeed - commonDelay) * fs)) + kBaseDelay, kBaseDelay,
                                       roomLineLength(fs) - 4);
            out.erDelay[m][t] = dly;
            out.erGain[m][t] = float(R * micGain(mics[m], d) / std::max(r, 1.0));
            minEr = std::min(minEr, dly);
        }
    }
    out.erLpA = float(onePoleA(5000.0, fs));
    out.fdnPreDelay = minEr;
    designFdn(p, V, mics, M, out);
}

} // namespace aether
