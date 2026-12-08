#pragma once
#include <cstdint>

namespace aether {

// Small deterministic generator (SplitMix64). Presets must sound identical on
// every platform, so no std:: distributions are used.
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t next() {
        uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); } // [0,1)
    double bipolar() { return 2.0 * uniform() - 1.0; }                             // [-1,1)
};

} // namespace aether
