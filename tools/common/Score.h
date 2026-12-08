#pragma once
// Timed MIDI-like score used by the renderer, the benchmark and tests.
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "aether/Engine.h"

namespace aether::tools {

struct TimedEvent {
    double time;
    Event ev;
};

struct Score {
    std::vector<TimedEvent> events;
    void on(double t, int note, int vel) { events.push_back({t, {0, EventType::NoteOn, uint8_t(note), uint8_t(vel)}}); }
    void off(double t, int note, int rel = 64) { events.push_back({t, {0, EventType::NoteOff, uint8_t(note), uint8_t(rel)}}); }
    void cc(double t, int num, int val) { events.push_back({t, {0, EventType::Controller, uint8_t(num), uint8_t(val)}}); }
    void silent(double t, int note) { events.push_back({t, {0, EventType::KeyDownSilent, uint8_t(note), 0}}); }
    void note(double t, int note, int vel, double dur) { on(t, note, vel); off(t + dur, note); }
    void sort() {
        std::stable_sort(events.begin(), events.end(), [](const TimedEvent& a, const TimedEvent& b) { return a.time < b.time; });
    }
    double end() const {
        double e = 0;
        for (auto& x : events) e = std::max(e, x.time);
        return e;
    }

    // Text format, one event per line:  <time s> on|off|cc|silent <a> [<b>]
    bool load(const std::string& path) {
        std::ifstream in(path);
        if (!in) return false;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ss(line);
            double t; std::string type; int a = 0, b = 0;
            if (!(ss >> t >> type >> a)) continue;
            ss >> b;
            if (type == "on") on(t, a, b);
            else if (type == "off") off(t, a, b ? b : 64);
            else if (type == "cc") cc(t, a, b);
            else if (type == "silent") silent(t, a);
        }
        sort();
        return true;
    }
};

// Render a score offline in host-sized blocks. Coefficients are updated
// synchronously (as a control thread would between blocks).
inline void renderScore(Engine& eng, Score score, double seconds, int block,
                        std::vector<float>& L, std::vector<float>& R) {
    score.sort();
    const double fs = eng.sampleRate();
    const size_t total = size_t(seconds * fs);
    L.assign(total, 0.0f);
    R.assign(total, 0.0f);
    std::vector<Event> evs;
    size_t ei = 0;
    for (size_t pos = 0; pos < total; pos += size_t(block)) {
        const int n = int(std::min<size_t>(size_t(block), total - pos));
        evs.clear();
        while (ei < score.events.size() && size_t(score.events[ei].time * fs) < pos + size_t(n)) {
            Event e = score.events[ei].ev;
            const size_t at = size_t(score.events[ei].time * fs);
            e.frame = uint32_t(at > pos ? at - pos : 0);
            evs.push_back(e);
            ++ei;
        }
        eng.updateCoefficients();
        eng.process(L.data() + pos, R.data() + pos, n, evs.data(), int(evs.size()));
    }
}

} // namespace aether::tools
