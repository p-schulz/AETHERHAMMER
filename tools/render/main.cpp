// aether-render: offline renderer for listening tests, golden renders and A/B analysis.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "MidiFile.h"
#include "Score.h"
#include "WavIO.h"
#include "aether/Engine.h"
#include "aether/InstrumentFile.h"

using namespace aether;
using namespace aether::tools;

static void usage() {
    std::puts(
        "usage: aether-render [options]\n"
        "  --out FILE.wav          output (default out.wav)\n"
        "  --score FILE            text score: '<t> on|off|cc|silent <a> [<b>]'\n"
        "  --midi FILE.mid         Standard MIDI File (all channels; notes and CC 64/66/67)\n"
        "  --events-out FILE       write the score that was rendered (text score format)\n"
        "  --batch FILE            render many independent items with one design: lines\n"
        "                          '= OUT.wav SECONDS' start an item, score lines follow;\n"
        "                          the engine is reset between items\n"
        "  --scenario NAME         c4 | scale | chord | pedal | repetition | velocities | sympathetic\n"
        "  --seconds S             length (default: score end + 4 s)\n"
        "  --fs HZ                 sample rate (default 48000)\n"
        "  --block N               host block size (default 128)\n"
        "  --subblock N            bridge bus delay (default 8)\n"
        "  --modal-from KEY        first key (0..88) using modal strings (default 64)\n"
        "  --rigid                 rigid bridge, no soundboard (test mode)\n"
        "  --workers N             extra threads for the string update (default 0; same output)\n"
        "  --param SYMBOL=VALUE    set a macro parameter (repeatable)\n"
        "  --instrument FILE.json  instrument override file (see core/include/aether/InstrumentFile.h);\n"
        "                          \"calibrated\" uses the compiled-in instruments/calibrated_grand.json\n"
        "  --dump                  print the per-key design table and exit\n"
        "  --dump-json FILE        write the per-key model values (JSON) and exit\n");
}

static Score scenario(const std::string& name) {
    Score s;
    if (name == "c4") s.note(0.1, 60, 90, 3.0);
    else if (name == "scale") { for (int i = 0; i < 8; ++i) s.note(0.1 + i * 0.4, 21 + i * 12, 90, 0.35); }
    else if (name == "chord") { for (int n : {48, 52, 55, 60, 64}) s.note(0.1, n, 100, 3.0); }
    else if (name == "pedal") {
        s.cc(0.05, 64, 127);
        for (int n : {36, 43, 48, 52, 55, 60, 64, 67, 72, 76}) s.note(0.1, n, 110, 0.3);
        s.cc(4.0, 64, 0);
    } else if (name == "repetition") { for (int i = 0; i < 8; ++i) s.note(0.1 + i * 0.12, 60, 70 + i * 6, 0.08); }
    else if (name == "velocities") { int i = 0; for (int v : {20, 45, 70, 95, 127}) s.note(0.1 + 1.5 * i++, 60, v, 1.2); }
    else if (name == "sympathetic") { s.silent(0.05, 48); s.note(0.2, 60, 110, 0.3); s.off(3.0, 48); }
    return s;
}

int main(int argc, char** argv) {
    std::string out = "out.wav", scoreFile, scen, midiFile, eventsOut;
    double seconds = -1, fs = 48000;
    int block = 128;
    EngineOptions opt;
    bool dump = false;
    std::string dumpJson, instrumentFile, batchFile;
    Engine eng;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { if (i + 1 >= argc) { usage(); std::exit(1); } return argv[++i]; };
        if (a == "--out") out = next();
        else if (a == "--score") scoreFile = next();
        else if (a == "--scenario") scen = next();
        else if (a == "--midi") midiFile = next();
        else if (a == "--events-out") eventsOut = next();
        else if (a == "--seconds") seconds = std::atof(next().c_str());
        else if (a == "--fs") fs = std::atof(next().c_str());
        else if (a == "--block") block = std::atoi(next().c_str());
        else if (a == "--subblock") opt.subBlock = std::atoi(next().c_str());
        else if (a == "--modal-from") opt.modalFromKey = std::atoi(next().c_str());
        else if (a == "--rigid") opt.rigidBridge = true;
        else if (a == "--workers") opt.workers = std::atoi(next().c_str());
        else if (a == "--dump") dump = true;
        else if (a == "--dump-json") dumpJson = next();
        else if (a == "--instrument") instrumentFile = next();
        else if (a == "--batch") batchFile = next();
        else if (a == "--param") {
            std::string kv = next();
            const size_t eq = kv.find('=');
            const int idx = eq == std::string::npos ? -1 : paramIndexFromSymbol(kv.substr(0, eq).c_str());
            if (idx < 0) { std::fprintf(stderr, "unknown parameter '%s'\n", kv.c_str()); return 1; }
            eng.setParam(static_cast<ParamId>(idx), float(std::atof(kv.substr(eq + 1).c_str())));
        } else { usage(); return a == "--help" || a == "-h" ? 0 : 1; }
    }
    if (!instrumentFile.empty()) {
        InstrumentDesc d = makeConcertGrand();
        std::string err;
        const bool ok = instrumentFile == "calibrated" ? applyInstrumentOverride(d, calibratedGrandJson(), &err)
                                                       : loadInstrumentFile(instrumentFile, d, &err);
        if (!ok) {
            std::fprintf(stderr, "%s: %s\n", instrumentFile.c_str(), err.c_str());
            return 1;
        }
        eng.setInstrument(d);
    }
    eng.prepare(fs, block, opt);

    if (!dumpJson.empty()) {
        // Model values per key, for comparison with measurements.
        std::FILE* f = std::fopen(dumpJson.c_str(), "w");
        if (!f) { std::fprintf(stderr, "cannot write %s\n", dumpJson.c_str()); return 1; }
        const CoeffSet& cs = eng.activeCoefficients();
        const InstrumentDesc& d = eng.instrument();
        std::fprintf(f, "{\n \"name\": \"%s\",\n \"fs\": %.0f,\n \"keys\": [\n", d.name.c_str(), fs);
        for (int k = 0; k < kNumKeys; ++k) {
            const KeyCoeffs& kc = cs.keys[k];
            const KeySpec& s = d.keys[k];
            const auto ph = deriveString(s, kc.f0[0], 1.0);
            double f0 = 0;
            std::string f0s;
            for (int i = 0; i < kc.numStrings; ++i) {
                f0 += kc.f0[i] / kc.numStrings;
                char b[32];
                std::snprintf(b, sizeof b, "%s%.6f", i ? ", " : "", double(kc.f0[i]));
                f0s += b;
            }
            std::fprintf(f,
                         "  {\"key\": %d, \"midi\": %d, \"model\": \"%s\", \"numStrings\": %d, \"f0\": %.6f, "
                         "\"B\": %.6e, \"nominalB\": %.6e, \"Z\": %.4f, \"length\": %.5f, \"coreDiameter\": %.6e, "
                         "\"tensionTarget\": %.3f, \"strikeRatio\": %.5f, \"t60Fund\": %.5f, \"t60At4k\": %.5f, "
                         "\"bridgeImpedance\": %.3f, \"damperT60\": %.5f, \"unisonCents\": %.5f, \"f0s\": [%s], "
                         "\"duplexRatio\": %.5f, \"duplexT60\": %.5f, \"tuneCents\": %.4f, "
                         "\"hProjection\": %.4f, \"hBridgeRatio\": %.4f, \"hHammer\": %.4f, \"hDetuneCents\": %.4f, \"boardKnock\": %.5f, "
                         "\"hammer\": {\"mass\": %.6f, \"forceAt1mm\": %.4f, \"p\": %.4f, \"eps\": %.4f, "
                         "\"tau0\": %.4e}}%s\n",
                         k, k + kFirstMidiNote, kc.model == StringModel::Waveguide ? "dwg" : "modal", kc.numStrings, f0,
                         double(kc.B), nominalB(s), ph.Z, s.length, s.coreDiameter, s.tensionTarget, s.strikeRatio,
                         s.t60Fund, s.t60At4k, s.bridgeImpedance, s.damperT60, s.unisonCents, f0s.c_str(), s.duplexRatio,
                         s.duplexT60, s.tuneCents, s.hProjection, s.hBridgeRatio, s.hHammer, s.hDetuneCents, s.boardKnock, s.hammer.mass, s.hammer.forceAt1mm, s.hammer.p, s.hammer.eps,
                         s.hammer.tau0, k + 1 < kNumKeys ? "," : "");
        }
        std::fprintf(f, " ]\n}\n");
        std::fclose(f);
        return 0;
    }

    if (dump) {
        const CoeffSet& cs = eng.activeCoefficients();
        std::printf("key midi model ns   f0(Hz)        B     Z(kg/s)  N/modes M  nfit  rms(c) hammer m(g)  p\n");
        for (int k = 0; k < kNumKeys; ++k) {
            const KeyCoeffs& kc = cs.keys[k];
            const auto ph = deriveString(eng.instrument().keys[k], kc.f0[0], 1.0);
            std::printf("%3d %4d %5s %2d %9.3f %10.3e %8.3f %5d %2d %5d %6.3f %8.2f %5.2f\n", k, k + kFirstMidiNote,
                        kc.model == StringModel::Waveguide ? "dwg" : "modal", kc.numStrings, kc.f0[0], kc.B, ph.Z,
                        kc.model == StringModel::Waveguide ? kc.wg[0].N : kc.modal[0].numModes, kc.dispM, kc.dispFitPartials,
                        kc.dispRmsCents, kc.hammer.mass * 1000, kc.hammer.p);
        }
        std::printf("board modes: %d (%.1f .. %.1f Hz)\n", cs.board.numModes, cs.board.freq[0],
                    cs.board.numModes ? cs.board.freq[cs.board.numModes - 1] : 0.0f);
        const OutputCoeffs& oc = cs.out;
        std::printf("output: %d bank sections, %d mics, common delay %.2f ms, room %.0f m^3, critical distance %.2f m, "
                    "FDN %d lines\n", oc.numSections, oc.numMics, oc.commonDelayMs, oc.roomVolume, oc.criticalDistance,
                    oc.fdnLines);
        static const char* srcName[] = {"zone0", "zone1", "zone2", "zone3", "case"};
        for (int m = 0; m < oc.numMics; ++m) {
            std::printf("  mic %d paths:", m);
            for (int i = 0; i < oc.numPaths[m]; ++i) {
                const MicPath& p = oc.paths[m][i];
                std::printf(" [%s %.2fms g%+.3f%s]", srcName[p.src], 1000.0 * (p.idelay - 1) / fs, p.gain,
                            p.lpA > 0 ? " lp" : "");
            }
            std::printf("\n  mic %d early reflections:", m);
            for (int t = 0; t < kNumErTaps; ++t)
                std::printf(" %.1fms/%.3f", 1000.0 * oc.erDelay[m][t] / fs, oc.erGain[m][t]);
            std::printf("\n");
        }
        return 0;
    }

    if (!batchFile.empty()) {
        std::ifstream in(batchFile);
        if (!in) { std::fprintf(stderr, "cannot read %s\n", batchFile.c_str()); return 1; }
        struct Item { std::string out; double seconds; Score score; };
        std::vector<Item> items;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ss(line);
            if (line[0] == '=') {
                std::string eq; Item it; ss >> eq >> it.out >> it.seconds;
                if (it.out.empty() || !(it.seconds > 0)) { std::fprintf(stderr, "bad batch line: %s\n", line.c_str()); return 1; }
                items.push_back(std::move(it));
                continue;
            }
            if (items.empty()) { std::fprintf(stderr, "score line before the first item: %s\n", line.c_str()); return 1; }
            double t; std::string type; int a = 0, b = 0;
            if (!(ss >> t >> type >> a)) continue;
            ss >> b;
            Score& sc = items.back().score;
            if (type == "on") sc.on(t, a, b);
            else if (type == "off") sc.off(t, a, b ? b : 64);
            else if (type == "cc") sc.cc(t, a, b);
            else if (type == "silent") sc.silent(t, a);
        }
        for (Item& it : items) {
            eng.reset();
            std::vector<float> L, R;
            renderScore(eng, it.score, it.seconds, block, L, R);
            if (!writeWavFloat(it.out, L, R, int(fs))) { std::fprintf(stderr, "cannot write %s\n", it.out.c_str()); return 1; }
        }
        std::printf("%zu items rendered, watchdog resets %d\n", items.size(), eng.stats().watchdogResets);
        return 0;
    }

    Score score;
    if (!scoreFile.empty() && !score.load(scoreFile)) { std::fprintf(stderr, "cannot read %s\n", scoreFile.c_str()); return 1; }
    if (!midiFile.empty()) {
        std::string err;
        if (!loadMidi(midiFile, score, &err)) { std::fprintf(stderr, "%s: %s\n", midiFile.c_str(), err.c_str()); return 1; }
    }
    if (!scen.empty()) score = scenario(scen);
    if (score.events.empty()) score = scenario("c4");
    if (seconds <= 0) seconds = score.end() + 4.0;

    if (!eventsOut.empty()) {
        std::FILE* f = std::fopen(eventsOut.c_str(), "w");
        if (!f) { std::fprintf(stderr, "cannot write %s\n", eventsOut.c_str()); return 1; }
        score.sort();
        for (const TimedEvent& e : score.events) {
            const char* type = e.ev.type == EventType::NoteOn ? "on" : e.ev.type == EventType::NoteOff ? "off"
                             : e.ev.type == EventType::Controller ? "cc" : "silent";
            std::fprintf(f, "%.6f %s %d %d\n", e.time, type, e.ev.data1, e.ev.data2);
        }
        std::fclose(f);
    }

    std::vector<float> L, R;
    renderScore(eng, score, seconds, block, L, R);
    float peak = 0;
    double rms = 0;
    for (size_t i = 0; i < L.size(); ++i) {
        peak = std::max({peak, std::fabs(L[i]), std::fabs(R[i])});
        rms += 0.5 * (double(L[i]) * L[i] + double(R[i]) * R[i]);
    }
    rms = std::sqrt(rms / std::max<size_t>(1, L.size()));
    if (!writeWavFloat(out, L, R, int(fs))) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
    std::printf("%s: %.2f s, peak %.1f dBFS, rms %.1f dBFS, watchdog resets %d\n", out.c_str(), seconds,
                20 * std::log10(peak + 1e-12), 20 * std::log10(rms + 1e-12), eng.stats().watchdogResets);
    return 0;
}
