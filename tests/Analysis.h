#pragma once
// Signal analysis helpers for the physics tests (no dependencies).
#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

namespace aether::test {

constexpr double kPi = 3.14159265358979323846;

inline void fft(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = -2 * kPi / double(len);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1);
            for (size_t j = 0; j < len / 2; ++j) {
                const auto u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// Log-magnitude spectrum of x[start, start+len) with a Hann window, zero padded to nfft.
struct Spectrum {
    std::vector<double> db;
    double binHz = 0;
    double peakFreq(double fLo, double fHi, double* peakDb = nullptr) const {
        size_t a = size_t(std::max(1.0, fLo / binHz)), b = std::min(db.size() - 2, size_t(fHi / binHz));
        size_t best = a;
        for (size_t i = a; i <= b; ++i) if (db[i] > db[best]) best = i;
        const double y0 = db[best - 1], y1 = db[best], y2 = db[best + 1];
        const double den = y0 - 2 * y1 + y2;
        const double d = den != 0 ? 0.5 * (y0 - y2) / den : 0.0;
        if (peakDb) *peakDb = y1 - 0.25 * (y0 - y2) * d;
        return (double(best) + d) * binHz;
    }
    double maxDb() const { return *std::max_element(db.begin(), db.end()); }
};

inline Spectrum spectrum(const std::vector<float>& x, size_t start, size_t len, size_t nfft, double fs) {
    std::vector<std::complex<double>> a(nfft);
    for (size_t i = 0; i < len && start + i < x.size(); ++i) {
        const double w = 0.5 - 0.5 * std::cos(2 * kPi * double(i) / double(len - 1));
        a[i] = w * x[start + i];
    }
    fft(a);
    Spectrum s;
    s.binHz = fs / double(nfft);
    s.db.resize(nfft / 2);
    for (size_t i = 0; i < nfft / 2; ++i) s.db[i] = 10 * std::log10(std::norm(a[i]) + 1e-300);
    return s;
}

// Amplitude of a sinusoid at f inside a Hann window centred at time tc.
inline double toneAmplitude(const std::vector<float>& x, double fs, double f, double tc, double winSec) {
    const size_t len = size_t(winSec * fs);
    const long start = long(tc * fs) - long(len / 2);
    std::complex<double> acc = 0;
    double wsum = 0;
    for (size_t i = 0; i < len; ++i) {
        const long idx = start + long(i);
        if (idx < 0 || size_t(idx) >= x.size()) continue;
        const double w = 0.5 - 0.5 * std::cos(2 * kPi * double(i) / double(len - 1));
        acc += w * double(x[size_t(idx)]) * std::polar(1.0, -2 * kPi * f * double(idx) / fs);
        wsum += w;
    }
    return 2.0 * std::abs(acc) / std::max(wsum, 1e-12);
}

inline double spectralCentroid(const std::vector<float>& x, size_t start, size_t len, double fs) {
    size_t n = 1;
    while (n < len) n <<= 1;
    auto s = spectrum(x, start, len, n, fs);
    double num = 0, den = 0;
    // Magnitude-weighted centroid: sensitive to the upper partials, not only
    // to the (dominant) fundamental.
    for (size_t i = 1; i < s.db.size(); ++i) {
        const double p = std::pow(10.0, s.db[i] / 20.0);
        num += p * double(i) * s.binHz;
        den += p;
    }
    return num / std::max(den, 1e-300);
}

} // namespace aether::test
