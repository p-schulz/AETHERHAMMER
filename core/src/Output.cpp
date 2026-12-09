// Runtime of the radiation / microphone / room stage. No allocation outside
// prepare().
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "aether/Output.h"

namespace aether {

void OutputStage::prepare(double fs) {
    fs_ = fs;
    const int ls = sourceLineLength(fs);
    for (auto& v : src_) v.assign(size_t(ls), 0.0f);
    srcMask_ = uint32_t(ls - 1);
    const int lr = roomLineLength(fs);
    room_.assign(size_t(lr), 0.0f);
    roomMask_ = uint32_t(lr - 1);
    const int lf = fdnLineLength(fs);
    for (auto& v : fdn_) v.assign(size_t(lf), 0.0f);
    fdnMask_ = uint32_t(lf - 1);
    fadeLen_ = std::max(1, int(0.06 * fs));
    reset();
}

void OutputStage::reset() {
    std::memset(bu1_, 0, sizeof bu1_);
    std::memset(bu2_, 0, sizeof bu2_);
    std::memset(by1_, 0, sizeof by1_);
    std::memset(by2_, 0, sizeof by2_);
    std::memset(cy1_, 0, sizeof cy1_);
    std::memset(cy2_, 0, sizeof cy2_);
    std::memset(bassLp_, 0, sizeof bassLp_);
    std::memset(bassHp_, 0, sizeof bassHp_);
    std::memset(bassHp2_, 0, sizeof bassHp2_);
    std::memset(eqS_, 0, sizeof eqS_);
    for (auto& v : src_) std::fill(v.begin(), v.end(), 0.0f);
    std::fill(room_.begin(), room_.end(), 0.0f);
    for (auto& v : fdn_) std::fill(v.begin(), v.end(), 0.0f);
    std::memset(lpCur_, 0, sizeof lpCur_);
    std::memset(lpPrev_, 0, sizeof lpPrev_);
    std::memset(erLp_, 0, sizeof erLp_);
    std::memset(fdnAbs_, 0, sizeof fdnAbs_);
    wpos_ = 0;
    fade_ = 0;
    roomClear_ = true;
}

void OutputStage::setCoeffs(const OutputCoeffs& c, bool crossfade) {
    if (crossfade) {
        prev_ = cur_;
        std::memcpy(lpPrev_, lpCur_, sizeof lpCur_);
        fade_ = fadeLen_;
    } else {
        fade_ = 0;
    }
    if (c.numSections != cur_.numSections) { // quality change: different poles
        std::memset(bu1_, 0, sizeof bu1_);
        std::memset(bu2_, 0, sizeof bu2_);
        std::memset(by1_, 0, sizeof by1_);
        std::memset(by2_, 0, sizeof by2_);
    }
    if (c.eqN != cur_.eqN) std::memset(eqS_, 0, sizeof eqS_);
    cur_ = c;
}

float OutputStage::micSample(const OutputCoeffs& c, int m, float* lp) const {
    float acc = 0;
    const int np = c.numPaths[m];
    for (int i = 0; i < np; ++i) {
        const MicPath& p = c.paths[m][i];
        const float* line = src_[p.src].data();
        const uint32_t b = wpos_ - uint32_t(p.idelay);
        const float x = p.h[0] * line[(b + 1) & srcMask_] + p.h[1] * line[b & srcMask_] +
                        p.h[2] * line[(b - 1) & srcMask_] + p.h[3] * line[(b - 2) & srcMask_];
        lp[i] = x + p.lpA * (lp[i] - x);
        acc += p.gain * lp[i];
    }
    return acc;
}

void OutputStage::process(int n, const float (*lowZ)[kMaxSubBlock], const float (*hiX)[kMaxSubBlock],
                          const float* caseX, const float* caseDirect, bool roomOn, float width, float* outL,
                          float* outR) {
    const OutputCoeffs& c = cur_;
    const int Ns = c.numSections;
    const int M = c.numMics;
    const float roomTarget = roomOn ? 1.0f : 0.0f;
    const float roomStep = 1.0f / float(std::max(1, int(0.05 * fs_)));
    const bool roomActive = roomOn || roomGain_ > 0.0f;
    if (roomOn && roomClear_) roomClear_ = false;

    for (int s = 0; s < n; ++s) {
        // ---- sources ------------------------------------------------------
        float src[kNumSources];
        for (int z = 0; z < kNumZones; ++z) src[z] = lowZ[z][s];
        if (c.bassGain != 0.0f)
            for (int z = 0; z < kNumZones; ++z) {
                const float x = hiX[z][s];
                bassLp_[z] = x + c.bassLpA * (bassLp_[z] - x);                       // low-pass at the bank's start
                bassHp_[z] = bassLp_[z] + c.bassHpA * (bassHp_[z] - bassLp_[z]);     // its low-pass at radHpHz
                const float h1 = bassLp_[z] - bassHp_[z];                            // high-pass = signal - low-pass
                bassHp2_[z] = h1 + c.bassHpA * (bassHp2_[z] - h1);
                src[z] += c.bassGain * (h1 - bassHp2_[z]);                           // twice
            }
        for (int j = 0; j < Ns; ++j) {
            float u = 0;
            for (int z = 0; z < kNumZones; ++z) u += c.bankIn[j][z] * hiX[z][s];
            const float y = c.bankB[j] * (u - bu2_[j]) - c.bankA1[j] * by1_[j] - c.bankA2[j] * by2_[j];
            bu2_[j] = bu1_[j];
            bu1_[j] = u;
            by2_[j] = by1_[j];
            by1_[j] = y;
            for (int z = 0; z < kNumZones; ++z) src[z] += c.bankOut[j][z] * y;
        }
        float cs = 0;
        for (int k = 0; k < kNumCaseModes; ++k) {
            const float y = c.caseB[k] * caseX[s] - c.caseA1[k] * cy1_[k] - c.caseA2[k] * cy2_[k];
            cy2_[k] = cy1_[k];
            cy1_[k] = y;
            cs += y;
        }
        src[kCaseSource] = cs + caseDirect[s];
        float feed = 0;
        for (int i = 0; i < kNumSources; ++i) {
            src_[i][wpos_ & srcMask_] = src[i];
            feed += src[i];
        }
        room_[wpos_ & roomMask_] = feed;

        // ---- microphones --------------------------------------------------
        float mic[kMaxMics] = {};
        float fadeOld = 0;
        if (fade_ > 0) fadeOld = float(fade_) / float(fadeLen_);
        for (int m = 0; m < M; ++m) mic[m] = micSample(c, m, lpCur_[m]);
        float micOld[kMaxMics] = {};
        if (fade_ > 0)
            for (int m = 0; m < prev_.numMics; ++m) micOld[m] = micSample(prev_, m, lpPrev_[m]);

        // ---- room ---------------------------------------------------------
        if (roomActive) {
            roomGain_ += std::clamp(roomTarget - roomGain_, -roomStep, roomStep);
            const int Nf = c.fdnLines;
            const uint32_t lineMask = fdnMask_;
            float a[kMaxFdnLines];
            for (int i = 0; i < Nf; ++i) {
                float o = fdn_[i][(wpos_ - uint32_t(c.fdnDelay[i])) & lineMask];
                if (fade_ > 0 && prev_.fdnDelay[i] != c.fdnDelay[i] && prev_.fdnDelay[i] > 0)
                    o += fadeOld * (fdn_[i][(wpos_ - uint32_t(prev_.fdnDelay[i])) & lineMask] - o);
                fdnAbs_[i] = c.fdnG[i] * (1 - c.fdnBp[i]) * o + c.fdnBp[i] * fdnAbs_[i];
                a[i] = fdnAbs_[i];
            }
            for (int m = 0; m < M; ++m) {
                float er = 0;
                for (int t = 0; t < kNumErTaps; ++t) er += c.erGain[m][t] * room_[(wpos_ - uint32_t(c.erDelay[m][t])) & roomMask_];
                if (fade_ > 0 && m < prev_.numMics) {
                    float erOld = 0;
                    for (int t = 0; t < kNumErTaps; ++t)
                        erOld += prev_.erGain[m][t] * room_[(wpos_ - uint32_t(prev_.erDelay[m][t])) & roomMask_];
                    er += fadeOld * (erOld - er);
                }
                erLp_[m] = er + c.erLpA * (erLp_[m] - er);
                float rev = 0;
                for (int i = 0; i < Nf; ++i) rev += c.fdnOut[m][i] * a[i];
                if (fade_ > 0 && m < prev_.numMics) {
                    float revOld = 0;
                    for (int i = 0; i < Nf; ++i) revOld += prev_.fdnOut[m][i] * a[i];
                    rev += fadeOld * (revOld - rev);
                }
                mic[m] += roomGain_ * (erLp_[m] + rev);
                micOld[m] += roomGain_ * (erLp_[m] + rev);
            }
            // orthonormal Hadamard mixing, then write back with the input
            for (int h = 1; h < Nf; h <<= 1)
                for (int i = 0; i < Nf; i += 2 * h)
                    for (int j = i; j < i + h; ++j) {
                        const float u0 = a[j], u1 = a[j + h];
                        a[j] = u0 + u1;
                        a[j + h] = u0 - u1;
                    }
            const float nrm = 1.0f / std::sqrt(float(Nf));
            const float x = room_[(wpos_ - uint32_t(c.fdnPreDelay)) & roomMask_];
            for (int i = 0; i < Nf; ++i) fdn_[i][wpos_ & lineMask] = a[i] * nrm + c.fdnIn[i] * x;
            if (!roomOn && roomGain_ <= 0.0f) { // faded out: drop the tail so it cannot return later
                for (int i = 0; i < kMaxFdnLines; ++i) std::fill(fdn_[i].begin(), fdn_[i].end(), 0.0f);
                std::memset(fdnAbs_, 0, sizeof fdnAbs_);
                std::memset(erLp_, 0, sizeof erLp_);
                roomClear_ = true;
            }
        }

        // ---- stereo -------------------------------------------------------
        float L = 0, R = 0;
        for (int m = 0; m < M; ++m) {
            L += c.micL[m] * mic[m];
            R += c.micR[m] * mic[m];
        }
        if (fade_ > 0) {
            float Lo = 0, Ro = 0;
            for (int m = 0; m < prev_.numMics; ++m) {
                Lo += prev_.micL[m] * micOld[m];
                Ro += prev_.micR[m] * micOld[m];
            }
            L += fadeOld * (Lo - L);
            R += fadeOld * (Ro - R);
            --fade_;
        }
        const float mid = 0.5f * (L + R), side = 0.5f * (L - R) * width;
        double ch[2] = {mid + side, mid - side};
        for (int e = 0; e < c.eqN; ++e) // transposed direct form II
            for (int k = 0; k < 2; ++k) {
                double* st = eqS_[k][e];
                const double x = ch[k], y = c.eqB[e][0] * x + st[0];
                st[0] = c.eqB[e][1] * x - c.eqA[e][0] * y + st[1];
                st[1] = c.eqB[e][2] * x - c.eqA[e][1] * y;
                ch[k] = y;
            }
        outL[s] = float(ch[0]);
        outR[s] = float(ch[1]);
        ++wpos_; // free-running; every line length is a power of two
    }
}

} // namespace aether
