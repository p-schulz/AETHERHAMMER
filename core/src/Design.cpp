#include "aether/Design.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

#include "aether/Rng.h"

namespace aether {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kLn1000 = 6.907755278982137; // T60 -> decay rate

double clampd(double v, double lo, double hi) { return std::min(std::max(v, lo), hi); }

int dispSectionsFor(Quality q) {  // second-order sections
    switch (q) {
    case Quality::Eco: return 2;
    case Quality::High: return 8;
    default: return 4;
    }
}
int dispFitPartialsFor(Quality q) {
    switch (q) {
    case Quality::Eco: return 12;
    case Quality::High: return 40;
    default: return 20;
    }
}
int boardModesFor(Quality q) {
    switch (q) {
    case Quality::Eco: return 32;
    case Quality::High: return 100;
    default: return 64;
    }
}

double regionalIntonation(const double inton[3], int key) {
    if (key <= 39) {
        const double t = key / 39.0;
        return (1 - t) * inton[0] + t * inton[1];
    }
    const double t = (key - 39) / 48.0;
    return (1 - t) * inton[1] + t * inton[2];
}

// Fit a one-pole loss filter b0/(1 + a1 z^-1) to loop gains G0 at w0 and G1 at w1.
void designLossFilter(double G0, double w0, double G1, double w1, float& b0, float& a1) {
    double a = 0.0;
    const double R = G1 / G0;
    auto ratio = [&](double aa) {
        return std::sqrt(1 + 2 * aa * std::cos(w0) + aa * aa) / std::sqrt(1 + 2 * aa * std::cos(w1) + aa * aa);
    };
    if (R < 1.0) {
        double lo = -0.999, hi = 0.0; // ratio(hi)=1, ratio decreases towards lo
        if (ratio(lo) >= R) {
            a = lo;
        } else {
            for (int it = 0; it < 60; ++it) {
                const double mid = 0.5 * (lo + hi);
                if (ratio(mid) > R) hi = mid; else lo = mid;
            }
            a = 0.5 * (lo + hi);
        }
    }
    double bb = G0 * std::sqrt(1 + 2 * a * std::cos(w0) + a * a);
    // Keep the DC loop gain strictly below one (passivity).
    const double dc = bb / (1 + a);
    if (dc > 0.999999) bb *= 0.999999 / dc;
    b0 = float(bb);
    a1 = float(a);
}

double solveThiranA(double targetDelay, double w) {
    // Find A = (1-d)/(1+d) such that the allpass phase delay at w equals targetDelay.
    double lo = 0.3, hi = 1.7;
    for (int it = 0; it < 60; ++it) {
        const double d = 0.5 * (lo + hi);
        const double A = (1 - d) / (1 + d);
        if (phaseDelayAllpass1(A, w) < targetDelay) lo = d; else hi = d;
    }
    const double d = 0.5 * (lo + hi);
    return (1 - d) / (1 + d);
}

struct DispersionFit {
    int M = 0;
    double r[kMaxDispSections]{}, th[kMaxDispSections]{};
    double rmsCents = 0;
    int nfit = 0;
};

// Levenberg-Marquardt fit of M second-order allpass sections so that the loop
// phase delay hits the stiff-string partials f_n = n f0 sqrt(1 + B n^2).
// Real-pole (first-order) cascades cannot do this: each section carries only
// pi of phase, all of it concentrated at DC. Complex poles place group delay
// where it is needed.
// Partials above the fit range get a small weight up to twice the range so
// they deviate smoothly instead of arbitrarily. Pole radius is bounded to keep
// float32 coefficients well conditioned.
constexpr double kOutOfRangeWeight = 0.0003;
constexpr double kOutOfRangeSpan = 2.0;
constexpr double kMaxPoleRadius = 0.99;
class DispersionSolver {
public:
    DispersionSolver(double f0, double B, double fs, int nfit, double lossA1, double maxDelay)
        : lossA1_(lossA1), maxDelay_(maxDelay) {
        const double fmax = std::min(0.45 * fs, 12000.0);
        for (int n = 1; n <= 64; ++n) {
            const double fn = partialHz(f0, B, n);
            if (fn > fmax && n > 1) break;
            const double fn1 = partialHz(f0, B, n + 1);
            w_.push_back(2 * kPi * fn / fs);
            Pt_.push_back(n * fs / fn);
            tg_.push_back(fs / (fn1 - fn));
            // Partials beyond the fit range only keep the filter well behaved.
            wt_.push_back(n <= nfit ? 1.0 / n : (n <= kOutOfRangeSpan * nfit ? kOutOfRangeWeight / n : 0.0));
        }
        nfit_ = std::min<int>(nfit, int(w_.size()));
    }
    int numPartials() const { return int(w_.size()); }
    int nfit() const { return nfit_; }
    double wFit() const { return w_[size_t(std::max(0, nfit_ - 1))]; }
    double w1() const { return w_[0]; }

    // params: per section u (logit r), v (log theta)
    static void unpack(const double* x, int M, double* r, double* th) {
        for (int i = 0; i < M; ++i) {
            r[i] = kMaxPoleRadius / (1.0 + std::exp(-x[2 * i]));
            th[i] = std::min(kPi - 1e-3, std::exp(x[2 * i + 1]));
        }
    }
    double filterDelay(int M, const double* r, const double* th, double w) const {
        double P = phaseDelayOnePole(lossA1_, w);
        for (int i = 0; i < M; ++i) P += phaseDelayAllpass2(r[i], th[i], w);
        return P;
    }
    // residuals: weighted cents errors + feasibility penalty
    void residuals(const double* x, int M, std::vector<double>& e) const {
        double r[kMaxDispSections], th[kMaxDispSections];
        unpack(x, M, r, th);
        const size_t K = w_.size();
        e.resize(K + 1);
        // Exact loop: integer delay + Thiran interpolator as they will run.
        const double P1 = filterDelay(M, r, th, w_[0]);
        const double R = Pt_[0] - P1;
        const double N = std::floor(R - 0.5);
        const double A = solveThiranA(R - N, w_[0]);
        for (size_t i = 0; i < K; ++i) {
            const double P = N + phaseDelayAllpass1(A, w_[i]) + filterDelay(M, r, th, w_[i]);
            e[i] = std::sqrt(wt_[i]) * (-1731.234 * (P - Pt_[i]) / tg_[i]);
        }
        e[K] = P1 > maxDelay_ ? 10.0 * (P1 - maxDelay_) : 0.0;
    }
    double rmsCents(const double* x, int M) const {
        std::vector<double> e;
        residuals(x, M, e);
        double s = 0, ws = 0;
        for (int i = 0; i < nfit_; ++i) { s += e[size_t(i)] * e[size_t(i)]; ws += wt_[size_t(i)]; }
        return std::sqrt(s / std::max(ws, 1e-12));
    }
    double cost(const double* x, int M) const {
        std::vector<double> e;
        residuals(x, M, e);
        double s = 0;
        for (double v : e) s += v * v;
        return s;
    }

    // Levenberg-Marquardt with forward-difference Jacobian.
    double solve(double* x, int M, int iters) const {
        const int P = 2 * M;
        std::vector<double> e, e2, J, A(static_cast<size_t>(P * P)), g(static_cast<size_t>(P)), d(static_cast<size_t>(P)), xt(static_cast<size_t>(P));
        residuals(x, M, e);
        const int R = int(e.size());
        double c = 0;
        for (double v : e) c += v * v;
        double lambda = 1e-2;
        J.resize(size_t(R * P));
        for (int it = 0; it < iters; ++it) {
            for (int j = 0; j < P; ++j) {
                std::copy(x, x + P, xt.begin());
                const double h = 1e-6 * std::max(1.0, std::fabs(x[j]));
                xt[size_t(j)] += h;
                residuals(xt.data(), M, e2);
                for (int i = 0; i < R; ++i) J[size_t(i * P + j)] = (e2[size_t(i)] - e[size_t(i)]) / h;
            }
            for (int a = 0; a < P; ++a) {
                double ga = 0;
                for (int i = 0; i < R; ++i) ga += J[size_t(i * P + a)] * e[size_t(i)];
                g[size_t(a)] = ga;
                for (int b = 0; b <= a; ++b) {
                    double s = 0;
                    for (int i = 0; i < R; ++i) s += J[size_t(i * P + a)] * J[size_t(i * P + b)];
                    A[size_t(a * P + b)] = A[size_t(b * P + a)] = s;
                }
            }
            bool improved = false;
            for (int tries = 0; tries < 8 && !improved; ++tries) {
                std::vector<double> M2(A);
                for (int a = 0; a < P; ++a) M2[size_t(a * P + a)] += lambda * (A[size_t(a * P + a)] + 1e-9);
                if (!solveLinear(M2, g, d, P)) { lambda *= 10; continue; }
                for (int j = 0; j < P; ++j) xt[size_t(j)] = x[j] - d[size_t(j)];
                residuals(xt.data(), M, e2);
                double c2 = 0;
                for (double v : e2) c2 += v * v;
                if (c2 < c) {
                    std::copy(xt.begin(), xt.end(), x);
                    e.swap(e2);
                    const double rel = (c - c2) / std::max(c, 1e-30);
                    c = c2;
                    lambda = std::max(1e-9, lambda * 0.3);
                    improved = true;
                    if (rel < 1e-10) return c;
                } else {
                    lambda *= 10;
                }
            }
            if (!improved) break;
        }
        return c;
    }

private:
    static bool solveLinear(std::vector<double> A, const std::vector<double>& b, std::vector<double>& x, int n) {
        // Gaussian elimination with partial pivoting (n <= 16).
        std::vector<double> bb(b);
        for (int c = 0; c < n; ++c) {
            int piv = c;
            for (int r = c + 1; r < n; ++r)
                if (std::fabs(A[size_t(r * n + c)]) > std::fabs(A[size_t(piv * n + c)])) piv = r;
            if (std::fabs(A[size_t(piv * n + c)]) < 1e-300) return false;
            if (piv != c) {
                for (int k = 0; k < n; ++k) std::swap(A[size_t(c * n + k)], A[size_t(piv * n + k)]);
                std::swap(bb[size_t(c)], bb[size_t(piv)]);
            }
            for (int r = c + 1; r < n; ++r) {
                const double f = A[size_t(r * n + c)] / A[size_t(c * n + c)];
                for (int k = c; k < n; ++k) A[size_t(r * n + k)] -= f * A[size_t(c * n + k)];
                bb[size_t(r)] -= f * bb[size_t(c)];
            }
        }
        x.assign(size_t(n), 0.0);
        for (int r = n - 1; r >= 0; --r) {
            double s = bb[size_t(r)];
            for (int k = r + 1; k < n; ++k) s -= A[size_t(r * n + k)] * x[size_t(k)];
            x[size_t(r)] = s / A[size_t(r * n + r)];
        }
        return true;
    }

    std::vector<double> w_, Pt_, tg_, wt_;
    double lossA1_, maxDelay_;
    int nfit_ = 0;
};

DispersionFit fitDispersion(double f0, double B, double fs, int Mmax, int nfitMax, double lossA1,
                            double maxFilterDelay, const DispersionCacheEntry* warm) {
    DispersionSolver S(f0, B, fs, nfitMax, lossA1, maxFilterDelay);
    DispersionFit best;
    best.nfit = S.nfit();
    {
        double x0[2];
        best.M = 0;
        best.rmsCents = S.rmsCents(x0, 0);
    }
    if (Mmax <= 0) return best;
    const double wlo = S.w1(), whi = std::max(S.wFit(), 1.5 * S.w1());
    double bestCost = 1e300;
    auto consider = [&](const double* x, int M) {
        if (S.cost(x, M) >= bestCost) return;
        double r[kMaxDispSections], th[kMaxDispSections];
        DispersionSolver::unpack(x, M, r, th);
        if (S.filterDelay(M, r, th, S.w1()) > maxFilterDelay) return;
        bestCost = S.cost(x, M);
        best.M = M;
        best.rmsCents = S.rmsCents(x, M);
        for (int i = 0; i < M; ++i) { best.r[i] = r[i]; best.th[i] = th[i]; }
    };
    double x[2 * kMaxDispSections];
    const int M = Mmax;
    if (warm && warm->M == M) {
        for (int i = 0; i < M; ++i) {
            const double rr = std::min(warm->r[i] / kMaxPoleRadius, 0.999999);
            x[2 * i] = std::log(rr / (1 - rr));
            x[2 * i + 1] = std::log(warm->th[i]);
        }
        S.solve(x, M, 40);
        consider(x, M);
        if (best.M == M && best.rmsCents < 0.05) return best;
    }
    // Deterministic starts: pole angles spread over the fitted band, then
    // seeded random perturbations of it (same seed -> same design everywhere).
    // Ten starts usually suffice; a poor fit (local minimum) gets up to 60.
    Rng rng(0xD15Bull);
    for (int start = 0; start < 60; ++start) {
        if (start >= 10 && best.M == M && best.rmsCents < 0.3) break;
        for (int i = 0; i < M; ++i) {
            const double t = M > 1 ? double(i) / (M - 1) : 0.5;
            double th = 0.3 * wlo + t * (whi - 0.3 * wlo);
            double u = 2.5;
            if (start == 1) th = wlo * std::pow(whi / wlo, t);
            if (start >= 2) { th *= 0.7 + 0.6 * rng.uniform(); u = 2.5 + rng.bipolar(); }
            x[2 * i] = u;
            x[2 * i + 1] = std::log(std::max(th, 1e-4));
        }
        S.solve(x, M, 100);
        consider(x, M);
        if (best.M == M && best.rmsCents < 0.02) break;
    }
    if (best.M == 0) best.rmsCents = S.rmsCents(x, 0);
    return best;
}

// Process-wide memo: several engine instances (or a re-prepare) with the same
// pitch, B and budget reuse the fit. Only touched from control threads.
DispersionFit memoFitDispersion(double f0, double B, double fs, int Mmax, int nfitMax, double lossA1,
                                double maxFilterDelay, const DispersionCacheEntry* warm) {
    using Key = std::tuple<double, double, double, int, int, double, double>;
    static std::mutex mtx;
    static std::map<Key, DispersionFit> memo;
    const Key key{f0, B, fs, Mmax, nfitMax, lossA1, maxFilterDelay};
    {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = memo.find(key);
        if (it != memo.end()) return it->second;
    }
    const DispersionFit fit = fitDispersion(f0, B, fs, Mmax, nfitMax, lossA1, maxFilterDelay, warm);
    std::lock_guard<std::mutex> lock(mtx);
    if (memo.size() > 4096) memo.clear();
    memo.emplace(key, fit);
    return fit;
}

void crownWeights(int key, int n, float* w) {
    Rng rng(0xC0A1u + uint64_t(key) * 7919u);
    double s = 0;
    double tmp[kMaxStringsPerKey];
    for (int i = 0; i < n; ++i) { tmp[i] = 1.0 + 0.10 * rng.bipolar(); s += tmp[i]; }
    for (int i = 0; i < n; ++i) w[i] = float(tmp[i] / s);
}

void unisonDetune(int key, int n, double cents, double* out) {
    Rng rng(0xD37u + uint64_t(key) * 104729u);
    double mean = 0;
    for (int i = 0; i < n; ++i) { out[i] = cents * rng.bipolar(); mean += out[i]; }
    mean /= n;
    for (int i = 0; i < n; ++i) out[i] -= mean; // keep the chorus centred on the target pitch
}

} // namespace

double partialHz(double f1, double B, int n) {
    return n * f1 * std::sqrt((1.0 + B * n * n) / (1.0 + B));
}

double phaseDelayAllpass1(double a, double w) {
    if (w < 1e-9) return (1 - a) / (1 + a);
    const double ph = -w + 2.0 * std::atan2(a * std::sin(w), 1 + a * std::cos(w));
    return -ph / w;
}

double phaseDelayOnePole(double a1, double w) {
    if (w < 1e-9) return -a1 / (1 + a1);
    return -std::atan2(a1 * std::sin(w), 1 + a1 * std::cos(w)) / w;
}

double phaseDelayAllpass2(double r, double th, double w) {
    // H = e^{-2jw} D(e^{jw}) / conj(D(e^{jw})), D(z) = (1 - r e^{j th} z)(1 - r e^{-j th} z)
    const double p1 = w + th, p2 = w - th;
    const double argD = std::atan2(-r * std::sin(p1), 1 - r * std::cos(p1)) +
                        std::atan2(-r * std::sin(p2), 1 - r * std::cos(p2));
    const double ph = -2 * w + 2 * argD;
    return -ph / w;
}

double magOnePole(double b0, double a1, double w) {
    return b0 / std::sqrt(1 + 2 * a1 * std::cos(w) + a1 * a1);
}

double stringDecayRate(const KeySpec& k, double f0, double f) {
    const double s0 = kLn1000 / k.t60Fund;
    double b2;
    if (f0 < 3500.0) b2 = std::max(0.0, (kLn1000 / k.t60At4k - s0) / (16e6 - f0 * f0));
    else b2 = (kLn1000 / k.t60At4k) / 16e6;
    return s0 + b2 * std::max(0.0, f * f - f0 * f0);
}

void designHammer(const HammerSpec& h, double intonation, double fs, HammerCoeffs& out) {
    out.mass = h.mass;
    out.p = clampd(h.p + 0.3 * intonation, 1.5, 5.0);
    out.eps = h.eps;
    out.tau = h.tau0;
    const double f1 = h.forceAt1mm * std::pow(2.0, intonation);
    out.F0 = f1 / ((1.0 - out.eps) * std::pow(1e-3, out.p));
    const double dt = 1.0 / fs;
    const double a = std::exp(-dt / out.tau);
    const double c1 = out.tau * (1 - a);
    const double c2 = (out.tau * out.tau * (1 - a) - out.tau * dt * a) / dt;
    out.a = a;
    out.cCur = c1 - c2;
    out.cPrev = c2;
}

int waveguideCapacity(double fs, int key) {
    const double f = equalTemperedHz(key, 440.0);
    return int(std::ceil(1.10 * fs / f)) + 8;
}

std::array<double, kNumKeys> computeTuning(const InstrumentDesc& d, double a4, double stretch, double lengthScale) {
    std::array<double, kNumKeys> B{}, cents{}, f{};
    for (int k = 0; k < kNumKeys; ++k)
        B[k] = deriveString(d.keys[k], equalTemperedHz(k, a4), lengthScale).B;
    // Octave stretch so that partial 2 of key j meets partial 1 of key j+12.
    auto octUp = [&](int j) { return 1200.0 * std::log2(partialHz(1.0, B[j], 2) / 2.0); };
    cents[48] = 0;
    cents[60] = octUp(48);
    cents[36] = -octUp(36);
    for (int k = 37; k < 60; ++k) {
        if (k == 48) continue;
        cents[k] = k < 48 ? cents[36] + (k - 36) / 12.0 * (cents[48] - cents[36])
                          : cents[48] + (k - 48) / 12.0 * (cents[60] - cents[48]);
    }
    for (int k = 61; k < kNumKeys; ++k) cents[k] = cents[k - 12] + octUp(k - 12);
    for (int k = 35; k >= 0; --k) cents[k] = cents[k + 12] - octUp(k);
    for (int k = 0; k < kNumKeys; ++k)
        f[k] = equalTemperedHz(k, a4) * std::pow(2.0, (stretch * cents[k] + d.keys[k].tuneCents) / 1200.0);
    return f;
}

void designAll(const InstrumentDesc& d, const DesignParams& p, CoeffSet& out, DesignCache* cache) {
    out.fs = p.fs;
    out.quality = p.quality;
    const double fs = p.fs;
    const auto tuned = computeTuning(d, p.a4, p.stretch, p.lengthScale);
    const int Mmax = dispSectionsFor(p.quality);
    const int nfitMax = dispFitPartialsFor(p.quality);

    for (int k = 0; k < kNumKeys; ++k) {
        const KeySpec& ks = d.keys[k];
        KeyCoeffs& kc = out.keys[k];
        const int ns = std::clamp(ks.numStrings, 1, kMaxStringsPerKey);
        kc.numStrings = ns;
        kc.zone = std::clamp(ks.zone, 0, kNumZones - 1);
        kc.model = k >= p.modalFromKey ? StringModel::Modal : StringModel::Waveguide;
        kc.yR = p.rigidBridge ? 0.0f : float(1.0 / ks.bridgeImpedance);

        const double inton = regionalIntonation(p.intonation, k);
        designHammer(ks.hammer, inton, fs, kc.hammer);

        double det[kMaxStringsPerKey];
        unisonDetune(k, ns, ks.unisonCents * p.chorusWidth, det);
        float w[kMaxStringsPerKey];
        crownWeights(k, ns, w);

        const double fKey = tuned[k];
        const StringPhysics phys = deriveString(ks, fKey, p.lengthScale);
        kc.B = float(phys.B);
        const double beta = clampd(ks.strikeRatio * p.strikeScale, 0.02, 0.45);
        double sumZ = 0;

        if (kc.model == StringModel::Waveguide) {
            // Loss filter (shared by the chorus, designed at the key pitch).
            const double w0 = 2 * kPi * fKey / fs;
            double fh = clampd(4 * fKey, 2000.0, 0.3 * fs);
            if (fh < 1.5 * fKey) fh = std::min(0.45 * fs, 2 * fKey);
            const double w1 = 2 * kPi * fh / fs;
            const double G0 = std::exp(-stringDecayRate(ks, fKey, fKey) / fKey);
            const double G1 = std::exp(-stringDecayRate(ks, fKey, fh) / fKey);
            float lb0, la1;
            designLossFilter(G0, w0, G1, w1, lb0, la1);

            const int D2 = std::max(2, int(std::lround(beta * fs / fKey)));
            const int minN = D2 + 6;
            const double maxFilterDelay = fs / fKey - minN - 1.5;
            DispersionFit fit;
            DispersionCacheEntry* ce = cache ? &cache->disp[k] : nullptr;
            if (ce && ce->f0 == fKey && ce->B == phys.B && ce->fs == fs && ce->K == Mmax && ce->nfit == nfitMax &&
                ce->maxDelay == maxFilterDelay) {
                fit.M = ce->M;
                fit.rmsCents = ce->rmsCents;
                fit.nfit = nfitMax;
                for (int i = 0; i < ce->M; ++i) { fit.r[i] = ce->r[i]; fit.th[i] = ce->th[i]; }
            } else {
                fit = memoFitDispersion(fKey, phys.B, fs, Mmax, nfitMax, la1, maxFilterDelay,
                                        ce && ce->K == Mmax ? ce : nullptr);
                if (ce) {
                    ce->f0 = fKey; ce->B = phys.B; ce->fs = fs; ce->K = Mmax; ce->nfit = nfitMax;
                    ce->maxDelay = maxFilterDelay; ce->M = fit.M; ce->rmsCents = fit.rmsCents;
                    for (int i = 0; i < fit.M; ++i) { ce->r[i] = fit.r[i]; ce->th[i] = fit.th[i]; }
                }
            }
            kc.dispM = fit.M;
            for (int i = 0; i < kMaxDispSections; ++i) {
                kc.dispA1[i] = i < fit.M ? float(-2 * fit.r[i] * std::cos(fit.th[i])) : 0.0f;
                kc.dispA2[i] = i < fit.M ? float(fit.r[i] * fit.r[i]) : 0.0f;
            }
            kc.dispFitPartials = fit.nfit;
            kc.dispRmsCents = float(fit.rmsCents);
            kc.lnDamperPerLoop = float(-kLn1000 / (ks.damperT60 * fKey));

            const int cap = waveguideCapacity(fs, k);
            int Nmin = 1 << 30;
            for (int i = 0; i < ns; ++i) {
                const double fi = fKey * std::pow(2.0, det[i] / 1200.0);
                kc.f0[i] = float(fi);
                const StringPhysics ph = deriveString(ks, fi, p.lengthScale);
                const double wi = 2 * kPi * fi / fs;
                double Pd = phaseDelayOnePole(la1, wi);
                for (int j = 0; j < fit.M; ++j) Pd += phaseDelayAllpass2(fit.r[j], fit.th[j], wi);
                const double R = fs / fi - Pd;
                int N = int(std::floor(R - 0.5));
                N = std::clamp(N, minN, cap - 1);
                WaveguideString& s = kc.wg[i];
                s.N = N;
                s.thiranA = float(solveThiranA(R - N, wi));
                s.lossB0 = lb0;
                s.lossA1 = la1;
                s.Z = float(ph.Z);
                s.inv2Z = float(0.5 / ph.Z);
                s.weight = w[i];
                sumZ += ph.Z;
                Nmin = std::min(Nmin, N);
                // horizontal plane: same string, its own pitch offset
                const double fh = fi * std::pow(2.0, ks.hDetuneCents / 1200.0);
                const double wh = 2 * kPi * fh / fs;
                double Ph = phaseDelayOnePole(la1, wh);
                for (int j = 0; j < fit.M; ++j) Ph += phaseDelayAllpass2(fit.r[j], fit.th[j], wh);
                const double Rh = fs / fh - Ph;
                int Nh = std::clamp(int(std::floor(Rh - 0.5)), minN, cap - 1);
                WaveguideString& sh = kc.wgH[i];
                sh = s;
                sh.N = Nh;
                sh.thiranA = float(solveThiranA(Rh - Nh, wh));
                Nmin = std::min(Nmin, Nh);
            }
            kc.tapNear = std::max(1, Nmin / 2 - D2 / 2);
            kc.tapFar = std::min(kc.tapNear + D2, Nmin - 1);
        } else {
            kc.damperSigma = float(kLn1000 / d.keys[k].damperT60);
            kc.dispM = 0;
            auto modeSet = [&](double fi, float weight, ModalString& m) {
                const StringPhysics ph = deriveString(ks, fi, p.lengthScale);
                m.weight = weight;
                m.Z = float(ph.Z);
                const double T = 1.0 / fs;
                int nm = 0;
                for (int n = 1; n <= kMaxStringModes; ++n) {
                    const double fn = partialHz(fi, ph.B, n);
                    if (fn > 0.45 * fs) break;
                    const double sg = stringDecayRate(ks, fi, fn);
                    const double r = std::exp(-sg * T);
                    const double th = 2 * kPi * fn * T;
                    const double wd = 2 * kPi * fn;
                    const double sgnN = (n & 1) ? -1.0 : 1.0; // (-1)^n
                    const double GF = 2.0 * std::sin(n * kPi * beta) / (ph.mu * ph.length);
                    const double Gv = 2.0 * sgnN / (n * kPi);
                    m.twoCos[nm] = float(2 * std::cos(th));
                    m.r[nm] = float(r);
                    m.sigma[nm] = float(sg);
                    m.bF[nm] = float(T * GF * r * std::sin(th) / wd);
                    m.bv1[nm] = float(T * Gv);
                    m.bv2[nm] = float(-T * Gv * r * (std::cos(th) + sg / wd * std::sin(th)));
                    m.phiH[nm] = float(std::sin(n * kPi * beta));
                    m.cB[nm] = float(-ph.tension * (n * kPi / ph.length) * sgnN);
                    ++nm;
                }
                m.numModes = nm;
                return ph.Z;
            };
            for (int i = 0; i < ns; ++i) {
                const double fi = fKey * std::pow(2.0, det[i] / 1200.0);
                kc.f0[i] = float(fi);
                sumZ += modeSet(fi, w[i], kc.modal[i]);
                modeSet(fi * std::pow(2.0, ks.hDetuneCents / 1200.0), w[i], kc.modalH[i]);
            }
        }
        kc.sumZ = float(sumZ);

        // Horizontal polarisation: own horizontal give yH, board coupling
        // through bridge rocking (see KeyCoeffs).
        const double kap = clampd(ks.hProjection, 0.0, 1.0);
        const double hh = std::max(0.0, ks.hHammer);
        kc.hOn = p.horizontal && (kap > 0 || hh > 0);
        kc.hKappa = kc.hOn ? float(kap) : 0.0f;
        kc.hHammer = kc.hOn ? float(hh) : 0.0f;
        kc.hYR = (kc.hOn && !p.rigidBridge) ? float(1.0 / (std::max(ks.hBridgeRatio, 0.1) * ks.bridgeImpedance)) : 0.0f;
        kc.hDH = float(1.0 / (1.0 + double(kc.hYR) * sumZ));
        kc.knock = p.rigidBridge ? 0.0f : float(std::max(0.0, ks.boardKnock));

        // Rear duplex segment (same tension and mass per length as the string).
        kc.duplex = DuplexCoeffs{};
        if (ks.duplexRatio > 0) {
            const StringPhysics ph = deriveString(ks, fKey, p.lengthScale);
            const double Ld = ph.length / ks.duplexRatio;
            const double fd = fKey * ks.duplexRatio;
            const double T = 1.0 / fs;
            const double sg = 6.9078 / ks.duplexT60;
            DuplexCoeffs& dc = kc.duplex;
            for (int n = 1; n <= kDuplexModes; ++n) {
                const double fn = n * fd;
                if (fn > 0.45 * fs) break;
                const double r = std::exp(-sg * T);
                const double th = 2 * kPi * fn * T;
                const double wd = 2 * kPi * fn;
                const double sgnN = (n & 1) ? -1.0 : 1.0;
                const double Gv = 2.0 * sgnN / (n * kPi);
                const int j = dc.numModes++;
                dc.a1[j] = float(2 * r * std::cos(th));
                dc.a2[j] = float(-r * r);
                dc.bv1[j] = float(T * Gv);
                dc.bv2[j] = float(-T * Gv * r * (std::cos(th) + sg / wd * std::sin(th)));
                // all strings of the chorus have their own segment
                dc.cB[j] = float(-ns * ph.tension * (n * kPi / Ld) * sgnN);
            }
            dc.freq = float(fd);
        }
    }

    // ---- Soundboard low band: orthotropic plate modes -------------------------
    const BoardSpec& b = d.board;
    struct Mode { double f; int a, bb; };
    std::vector<Mode> modes;
    const double r = b.aspect;
    auto rawF = [&](int a, int bb) {
        const double A = a, Bm = bb * r;
        return std::sqrt(A * A * A * A + 2 * b.torsionRatio * A * A * Bm * Bm + b.stiffRatio * Bm * Bm * Bm * Bm);
    };
    const double scale = b.firstModeHz / rawF(1, 1);
    const double fCut = std::min(700.0, 0.45 * fs);
    for (int a = 1; a <= 60; ++a)
        for (int bb = 1; bb <= 60; ++bb) {
            const double f = scale * rawF(a, bb);
            if (f <= fCut) modes.push_back({f, a, bb});
        }
    std::sort(modes.begin(), modes.end(), [](const Mode& x, const Mode& y) { return x.f < y.f; });
    const int K = std::min<int>({int(modes.size()), boardModesFor(p.quality), kMaxBoardModes});
    BoardCoeffs& bc = out.board;
    bc.numModes = p.rigidBridge ? 0 : K;
    Rng rng(b.seed);
    for (int i = 0; i < K; ++i) {
        const Mode& md = modes[i];
        // Small deterministic scatter so the spectrum is not perfectly regular.
        const double f = md.f * (1.0 + 0.03 * rng.bipolar());
        const double w = 2 * kPi * f;
        const double sg = kPi * f * b.lossFactor;
        const double Kb = w / std::tan(w / (2 * fs));
        const double a0 = Kb * Kb + 2 * sg * Kb + w * w;
        bc.b0[i] = float((Kb / b.modalMass) / a0);
        bc.a1[i] = float((2 * w * w - 2 * Kb * Kb) / a0);
        bc.a2[i] = float((Kb * Kb - 2 * sg * Kb + w * w) / a0);
        bc.freq[i] = float(f);
        double e2 = 0;
        for (int z = 0; z < kNumZones; ++z) {
            const double ph = std::sin(md.a * kPi * b.zoneX[z]) * std::sin(md.bb * kPi * b.zoneY[z]);
            bc.phi[i][z] = float(ph);
            e2 += ph * ph;
        }
        // Radiation efficiency below coincidence: odd-odd modes act as
        // monopoles, the others as dipoles/quadrupoles. Each mode radiates
        // from the zones in proportion to its shape energy there.
        const bool oddA = md.a & 1, oddB = md.bb & 1;
        const double eff = (oddA && oddB) ? 1.0 : ((oddA || oddB) ? 0.3 : 0.1);
        // (normalised to the reference mass: modalMass sets the coupling, not the level)
        const double rad = eff / double(md.a * md.bb) * (b.modalMass / kRefModalMass);
        for (int z = 0; z < kNumZones; ++z)
            bc.lowW[i][z] = float(e2 > 0 ? rad * double(bc.phi[i][z]) * bc.phi[i][z] / e2 : 0.0);
    }
    for (int z = 0; z < kNumZones; ++z) {
        double s = 0; int c = 0;
        for (int k = 0; k < kNumKeys; ++k)
            if (d.keys[k].zone == z) { s += 1.0 / d.keys[k].bridgeImpedance; ++c; }
        bc.zoneYR[z] = float(c ? s / c : 0.0);
    }

    // ---- Radiation, case, lid, microphones, room ----------------------------
    OutputDesignParams op;
    op.fs = fs;
    op.quality = p.quality;
    op.lid = p.lid;
    op.micPreset = p.micPreset;
    op.micDistance = p.micDistance;
    op.roomSize = p.roomSize;
    op.reverbTime = p.reverbTime;
    designOutput(d, op, out.out);
    // the case is driven by the board velocity: same normalisation as the low band
    out.out.caseFromBoard *= float(b.modalMass / kRefModalMass);
}

} // namespace aether
