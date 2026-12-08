#pragma once
// Minimal WAV I/O for tools and tests (32-bit float, interleaved).
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace aether::tools {

inline bool writeWavFloat(const std::string& path, const std::vector<float>& L, const std::vector<float>& R, int fs) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const uint32_t frames = uint32_t(L.size());
    const uint16_t ch = 2, bits = 32, fmt = 3;
    const uint32_t dataBytes = frames * ch * 4;
    auto w32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
    std::fwrite("RIFF", 1, 4, f); w32(36 + dataBytes); std::fwrite("WAVE", 1, 4, f);
    std::fwrite("fmt ", 1, 4, f); w32(16); w16(fmt); w16(ch); w32(uint32_t(fs));
    w32(uint32_t(fs) * ch * 4); w16(ch * 4); w16(bits);
    std::fwrite("data", 1, 4, f); w32(dataBytes);
    std::vector<float> inter(size_t(frames) * 2);
    for (uint32_t i = 0; i < frames; ++i) { inter[2 * i] = L[i]; inter[2 * i + 1] = R[i]; }
    std::fwrite(inter.data(), 4, inter.size(), f);
    std::fclose(f);
    return true;
}

} // namespace aether::tools
