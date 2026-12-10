// aether-bench: CPU load per scenario and quality level (M1 gate).
// Reports % of one core at the given sample rate. On the uConsole, run with
// --cpu-ghz 1.5 (or the overclocked value) to also get cycles per sample.
#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "Score.h"
#include "aether/Engine.h"

using namespace aether;
using namespace aether::tools;

namespace {

Score makeScenario(const std::string& name, double seconds) {
    Score s;
    if (name == "idle") return s;
    if (name == "typical") {
        // Moderate playing: two voices, 4 notes per second, no pedal.
        const int mel[] = {60, 62, 64, 65, 67, 69, 71, 72};
        for (double t = 0.1; t < seconds - 0.5; t += 0.25) {
            const int i = int(t * 4) % 8;
            s.note(t, mel[i], 80, 0.22);
            if (int(t * 4) % 4 == 0) s.note(t, 36 + i, 70, 0.9);
        }
        return s;
    }
    // worst: sustain pedal down, ff clusters of 10 keys, repetitions
    s.cc(0.0, 64, 127);
    for (double t = 0.1; t < seconds - 0.5; t += 0.5) {
        const int base = 30 + (int(t * 2) * 7) % 40;
        for (int k = 0; k < 10; ++k) s.note(t, base + k, 120, 0.1);
        s.note(t + 0.25, 60, 110, 0.05);
    }
    return s;
}

} // namespace

int main(int argc, char** argv) {
    double fs = 48000, seconds = 10, ghz = 0;
    int block = 128, subBlock = 8, modalFrom = 64, workers = 0, spinUs = 300;
    bool horizontal = true, realtime = false;
    std::string only;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() { return std::string(i + 1 < argc ? argv[++i] : "0"); };
        if (a == "--fs") fs = std::atof(next().c_str());
        else if (a == "--seconds") seconds = std::atof(next().c_str());
        else if (a == "--block") block = std::atoi(next().c_str());
        else if (a == "--subblock") subBlock = std::atoi(next().c_str());
        else if (a == "--modal-from") modalFrom = std::atoi(next().c_str());
        else if (a == "--cpu-ghz") ghz = std::atof(next().c_str());
        else if (a == "--scenario") only = next();
        else if (a == "--one-plane") horizontal = false;
        else if (a == "--workers") workers = std::atoi(next().c_str());
        else if (a == "--realtime") realtime = true;
        else if (a == "--worker-spin-us") spinUs = std::atoi(next().c_str());
        else { std::puts("usage: aether-bench [--fs HZ] [--seconds S] [--block N] [--subblock N] [--modal-from KEY] [--cpu-ghz G] [--scenario idle|typical|worst] [--one-plane] [--workers N] [--worker-spin-us US] [--realtime]"); return 0; }
    }
    std::printf("fs %.0f Hz, block %d, sub-block %d, modal from key %d, %.0f s per run, %s, %d worker thread%s\n", fs, block,
                subBlock, modalFrom, seconds, horizontal ? "two string planes" : "one string plane", workers,
                workers == 1 ? "" : "s");
    if (workers > 0) std::puts("(load = wall time of process() on the audio thread per block; the workers' spinning is not counted)");
    std::printf("%-8s %-8s %9s %9s %9s %10s %9s %8s%s\n", "quality", "scenario", "load %", "p99 blk %", "max blk %", "ns/sample", "strings", "resets",
                ghz > 0 ? "  cycles/sample" : "");
    const char* qn[] = {"eco", "standard", "high"};
    for (int q = 0; q < 3; ++q) {
        for (const std::string sc : {"idle", "typical", "worst"}) {
            if (!only.empty() && only != sc) continue;
            Engine eng;
            eng.setParam(ParamId::Quality, float(q));
            EngineOptions opt;
            opt.subBlock = subBlock;
            opt.modalFromKey = modalFrom;
            opt.horizontal = horizontal;
            opt.workers = workers;
            opt.workerSpinUs = spinUs;
            eng.prepare(fs, block, opt);
            Score score = makeScenario(sc, seconds);
            score.sort();
            const size_t total = size_t(seconds * fs);
            std::vector<float> L(static_cast<size_t>(block)), R(static_cast<size_t>(block));
            std::vector<Event> evs;
            size_t ei = 0;
            double busy = 0, maxBlock = 0, strings = 0;
            int blocks = 0;
            double maxAt = 0;
            std::vector<double> times;
            times.reserve(total / size_t(block) + 1);
            const auto start = std::chrono::steady_clock::now();
            for (size_t pos = 0; pos + size_t(block) <= total; pos += size_t(block)) {
                // --realtime: one block per block period, as a host calls it (idle workers fall asleep in between)
                if (realtime)
                    std::this_thread::sleep_until(start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                              std::chrono::duration<double>(double(pos) / fs)));
                evs.clear();
                while (ei < score.events.size() && size_t(score.events[ei].time * fs) < pos + size_t(block)) {
                    Event e = score.events[ei].ev;
                    const size_t at = size_t(score.events[ei].time * fs);
                    e.frame = uint32_t(at > pos ? at - pos : 0);
                    evs.push_back(e);
                    ++ei;
                }
                const auto t0 = std::chrono::steady_clock::now();
                eng.process(L.data(), R.data(), block, evs.data(), int(evs.size()));
                const auto t1 = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(t1 - t0).count();
                busy += dt;
                if (dt > maxBlock) { maxBlock = dt; maxAt = double(pos) / fs; }
                times.push_back(dt);
                strings += eng.stats().awakeStrings;
                ++blocks;
            }
            const double audio = blocks * double(block) / fs;
            const double load = 100.0 * busy / audio;
            const double maxLoad = 100.0 * maxBlock / (block / fs);
            std::sort(times.begin(), times.end());
            const double p99 = times.empty() ? 0.0 : times[std::min(times.size() - 1, size_t(0.99 * double(times.size())))];
            const double p99Load = 100.0 * p99 / (block / fs);
            const double nsPerSample = 1e9 * busy / (blocks * double(block));
            std::printf("%-8s %-8s %9.2f %9.2f %9.2f %10.1f %9.1f %8d", qn[q], sc.c_str(), load, p99Load, maxLoad, nsPerSample,
                        strings / std::max(1, blocks), eng.stats().watchdogResets);
            if (std::getenv("AETHER_BENCH_MAXAT")) std::printf("  max@%.3fs", maxAt);
            if (ghz > 0) std::printf("  %13.0f", nsPerSample * ghz);
            std::printf("\n");
        }
    }
    return 0;
}
