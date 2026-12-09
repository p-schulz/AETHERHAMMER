#pragma once
// Standard MIDI File (format 0 and 1) reader for the offline tools.
// All channels are merged into one piano. Note on/off, sustain, sostenuto
// and soft pedal (CC 64/66/67) are kept; everything else is dropped.
// Tempo changes from any track build the tempo map (SMPTE time is supported).
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "Score.h"

namespace aether::tools {

inline bool parseMidi(const std::vector<uint8_t>& d, Score& out, std::string* err = nullptr) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    size_t p = 0;
    auto u32 = [&](size_t at) { return uint32_t(d[at]) << 24 | uint32_t(d[at + 1]) << 16 | uint32_t(d[at + 2]) << 8 | d[at + 3]; };
    auto u16 = [&](size_t at) { return uint32_t(d[at]) << 8 | d[at + 1]; };
    if (d.size() < 14 || std::string(d.begin(), d.begin() + 4) != "MThd") return fail("not a MIDI file");
    const uint32_t hlen = u32(4);
    const uint32_t format = u16(8), ntrk = u16(10), div = u16(12);
    if (format > 1) return fail("MIDI format 2 is not supported");
    p = 8 + hlen;

    struct Raw { uint64_t tick; uint32_t order; double tempoUs; Event ev; bool tempo; };
    std::vector<Raw> raw;
    uint32_t order = 0;
    for (uint32_t t = 0; t < ntrk; ++t) {
        if (p + 8 > d.size()) return fail("truncated track header");
        if (std::string(d.begin() + long(p), d.begin() + long(p) + 4) != "MTrk") return fail("missing MTrk");
        const size_t end = p + 8 + u32(p + 4);
        if (end > d.size()) return fail("truncated track");
        p += 8;
        uint64_t tick = 0;
        uint8_t status = 0;
        auto varlen = [&](uint32_t& v) {
            v = 0;
            for (int i = 0; i < 4 && p < end; ++i) {
                const uint8_t b = d[p++];
                v = (v << 7) | (b & 0x7f);
                if (!(b & 0x80)) return true;
            }
            return false;
        };
        while (p < end) {
            uint32_t delta;
            if (!varlen(delta)) return fail("bad delta time");
            tick += delta;
            if (p >= end) break;
            uint8_t b = d[p];
            if (b == 0xff) { // meta
                if (p + 2 > end) return fail("truncated meta event");
                const uint8_t type = d[p + 1];
                p += 2;
                uint32_t len;
                if (!varlen(len) || p + len > end) return fail("bad meta length");
                if (type == 0x51 && len == 3)
                    raw.push_back({tick, order++, double(uint32_t(d[p]) << 16 | uint32_t(d[p + 1]) << 8 | d[p + 2]), {}, true});
                p += len;
                if (type == 0x2f) break;
                continue;
            }
            if (b == 0xf0 || b == 0xf7) { // sysex
                ++p;
                uint32_t len;
                if (!varlen(len) || p + len > end) return fail("bad sysex length");
                p += len;
                continue;
            }
            if (b & 0x80) { status = b; ++p; }
            else if (!status) return fail("running status without status");
            const uint8_t hi = status & 0xf0;
            const int nData = (hi == 0xc0 || hi == 0xd0) ? 1 : 2;
            if (p + size_t(nData) > end) return fail("truncated channel event");
            const uint8_t a = d[p], c = nData > 1 ? d[p + 1] : 0;
            p += size_t(nData);
            Event ev{};
            bool keep = true;
            if (hi == 0x90 && c > 0) ev = {0, EventType::NoteOn, a, c};
            else if (hi == 0x80 || (hi == 0x90 && c == 0)) ev = {0, EventType::NoteOff, a, uint8_t(hi == 0x80 && c ? c : 64)};
            else if (hi == 0xb0 && (a == 64 || a == 66 || a == 67)) ev = {0, EventType::Controller, a, c};
            else keep = false;
            if (keep) raw.push_back({tick, order++, 0, ev, false});
        }
        p = end;
    }
    std::stable_sort(raw.begin(), raw.end(), [](const Raw& x, const Raw& y) {
        return x.tick != y.tick ? x.tick < y.tick : x.order < y.order;
    });
    // ticks -> seconds
    double secPerTick;
    const bool smpte = div & 0x8000;
    if (smpte) {
        const int fps = 256 - int(div >> 8);
        secPerTick = 1.0 / ((fps == 29 ? 29.97 : fps) * double(div & 0xff));
    } else {
        if (div == 0) return fail("zero division");
        secPerTick = 0.5 / div; // 120 bpm until the first tempo event
    }
    double t = 0;
    uint64_t lastTick = 0;
    for (const Raw& r : raw) {
        t += double(r.tick - lastTick) * secPerTick;
        lastTick = r.tick;
        if (r.tempo) { if (!smpte) secPerTick = r.tempoUs * 1e-6 / div; continue; }
        out.events.push_back({t, r.ev});
    }
    out.sort();
    return true;
}

inline bool loadMidi(const std::string& path, Score& out, std::string* err = nullptr) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { if (err) *err = "cannot open file"; return false; }
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parseMidi(d, out, err);
}

} // namespace aether::tools
