// AETHERHAMMER: DPF wrapper (VST3, LV2, CLAP, JACK standalone).
//
// The wrapper owns one aether::Engine plus a control thread that designs new
// coefficient sets whenever a "rebuild" parameter changes. The audio thread
// only converts MIDI and calls Engine::process(): no allocation, no locks.
//
// The default instrument is the built-in grand with the compiled-in
// calibration (instruments/calibrated_grand.json), and the parameter defaults
// are the values it was fitted with.
//
// An instrument file given in device.conf is reloaded when it changes
// (checked twice per second on the control thread), so its fields can be
// tuned while playing in any host.
//
// Device-dependent settings (quality ceiling, sub-block size, modal split,
// worker threads, instrument)
// are not part of the project state. They come from
//   $XDG_CONFIG_HOME/aetherhammer/device.conf  (or ~/.config/aetherhammer/device.conf)
// so a project saved on a laptop does not overload the uConsole.
#include "DistrhoPlugin.hpp"
#include "aether/InstrumentFile.h"

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "aether/Engine.h"

START_NAMESPACE_DISTRHO

namespace {

using aether::ParamId;
using aether::kNumParams;

constexpr int kMaxEventsPerChunk = 512;

struct DeviceConfig {
    int maxQuality = 2;   // 0 eco, 1 standard, 2 high
    int subBlock = 8;
    int modalFromKey = 64;
    int workers = 0;      // extra threads for the string update
    int workerSpinUs = 300;
    // "calibrated" (default): the built-in grand with the compiled-in
    // calibration (instruments/calibrated_grand.json); "builtin": the
    // uncalibrated grand; anything else: path of an instrument file.
    std::string instrument = "calibrated";
};

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

DeviceConfig loadDeviceConfig() {
    DeviceConfig cfg;
    std::string path;
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x && *x) path = std::string(x) + "/aetherhammer/device.conf";
    else if (const char* h = std::getenv("HOME"); h && *h) path = std::string(h) + "/.config/aetherhammer/device.conf";
    else return cfg;
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return cfg;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        std::string l = line;
        if (const auto hash = l.find('#'); hash != std::string::npos) l.resize(hash);
        const auto eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = trim(l.substr(0, eq));
        const std::string v = trim(l.substr(eq + 1));
        if (k == "max_quality") {
            if (v == "eco") cfg.maxQuality = 0;
            else if (v == "standard") cfg.maxQuality = 1;
            else if (v == "high") cfg.maxQuality = 2;
            else cfg.maxQuality = std::clamp(std::atoi(v.c_str()), 0, 2);
        } else if (k == "sub_block") {
            cfg.subBlock = std::clamp(std::atoi(v.c_str()), 1, aether::kMaxSubBlock);
        } else if (k == "modal_from_key") {
            cfg.modalFromKey = std::clamp(std::atoi(v.c_str()), 0, aether::kNumKeys);
        } else if (k == "workers") {
            cfg.workers = std::clamp(std::atoi(v.c_str()), 0, 7);
        } else if (k == "worker_spin_us") {
            cfg.workerSpinUs = std::clamp(std::atoi(v.c_str()), 0, 100000);
        } else if (k == "instrument") {
            cfg.instrument = v.empty() ? "calibrated" : v;
            if (!v.empty() && v[0] == '~')
                if (const char* h = std::getenv("HOME")) cfg.instrument = std::string(h) + v.substr(1);
        }
    }
    std::fclose(f);
    return cfg;
}

// Parameter defaults that go with the calibrated instrument: the values it was
// fitted with (velocity curve of the hammer fit; microphones, room and board
// level of the reference take). Without it the core's defaults apply.
struct ProgramValue { ParamId id; float value; };
const ProgramValue kCalibratedDefaults[] = {
    {ParamId::VelocityCurve, 0.85f}, {ParamId::BoardLevel, 1.01f}, {ParamId::Lid, 2},       {ParamId::MicPreset, 2},
    {ParamId::MicDistance, 1.53f},   {ParamId::RoomOn, 1},          {ParamId::RoomSize, 0.2f}, {ParamId::ReverbTime, 0.65f}};

// Factory programs: parameter overrides on top of the defaults.
struct Program { const char* name; ProgramValue values[8]; int count; };

const Program kPrograms[] = {
    {"Calibrated Grand", {{ParamId::VelocityCurve, 0.85f}, {ParamId::BoardLevel, 1.01f}, {ParamId::Lid, 2},
                          {ParamId::MicPreset, 2}, {ParamId::MicDistance, 1.53f}, {ParamId::RoomOn, 1},
                          {ParamId::RoomSize, 0.2f}, {ParamId::ReverbTime, 0.65f}}, 8},
    {"Concert Open",  {{ParamId::Lid, 2}, {ParamId::MicPreset, 2}, {ParamId::MicDistance, 3.0f}, {ParamId::RoomOn, 1},
                       {ParamId::RoomSize, 0.7f}, {ParamId::ReverbTime, 2.2f}}, 6},
    {"Grand Half",    {{ParamId::Lid, 1}, {ParamId::MicPreset, 2}, {ParamId::MicDistance, 3.0f}, {ParamId::RoomOn, 1},
                       {ParamId::RoomSize, 0.5f}, {ParamId::ReverbTime, 1.8f}}, 6},
    {"Grand Closed",  {{ParamId::Lid, 0}, {ParamId::MicPreset, 2}, {ParamId::MicDistance, 2.5f}, {ParamId::RoomOn, 1},
                       {ParamId::RoomSize, 0.3f}, {ParamId::ReverbTime, 1.0f}}, 6},
    {"Studio Close",  {{ParamId::Lid, 2}, {ParamId::MicPreset, 1}, {ParamId::MicDistance, 1.0f}, {ParamId::RoomOn, 0},
                       {ParamId::StereoWidth, 0.9f}}, 5},
    {"Eco Pi",        {{ParamId::Lid, 2}, {ParamId::MicPreset, 2}, {ParamId::MicDistance, 3.0f}, {ParamId::RoomOn, 0},
                       {ParamId::Quality, 0}}, 5},
};
constexpr int kNumPrograms = int(sizeof kPrograms / sizeof kPrograms[0]);

ParameterEnumerationValue kQualityEnum[] = {{0.0f, "Eco"}, {1.0f, "Standard"}, {2.0f, "High"}};
ParameterEnumerationValue kLidEnum[] = {{0.0f, "Closed"}, {1.0f, "Half"}, {2.0f, "Open"}};
ParameterEnumerationValue kMicEnum[] = {{0.0f, "Player"}, {1.0f, "AB Close"}, {2.0f, "ORTF"}, {3.0f, "Hall Far"}};
ParameterEnumerationValue kOnOffEnum[] = {{0.0f, "Off"}, {1.0f, "On"}};

} // namespace

class AetherPlugin : public Plugin {
public:
    AetherPlugin()
        : Plugin(kNumParams, kNumPrograms, 1),
          device_(loadDeviceConfig()) {
        if (device_.instrument != "builtin") {
            aether::InstrumentDesc d = aether::makeConcertGrand();
            std::string err;
            const bool cal = device_.instrument == "calibrated";
            if (!cal) {
                instrumentPath_ = device_.instrument;   // watched from now on, even if it does not load yet
                fileStamp(instrumentPath_, instrumentStamp_);
            }
            const bool ok = cal ? aether::applyInstrumentOverride(d, aether::calibratedGrandJson(), &err)
                                : aether::loadInstrumentFile(device_.instrument, d, &err);
            if (ok) {
                engine_.setInstrument(d);
                calibrated_ = cal;
            } else {
                std::fprintf(stderr, "AETHERHAMMER: instrument %s ignored: %s\n", device_.instrument.c_str(), err.c_str());
            }
        }
        for (int i = 0; i < kNumParams; ++i) requested_[i].store(defaultValue(i));
        applyAllToEngine();
        control_ = std::thread([this] { controlLoop(); });
    }

    ~AetherPlugin() override {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            quit_ = true;
        }
        cv_.notify_all();
        if (control_.joinable()) control_.join();
    }

protected:
    // ---- information ------------------------------------------------------
    const char* getLabel() const override { return "AETHERHAMMER"; }
    const char* getDescription() const override {
        return "Physically modelled grand piano: Stulov hammers, waveguide and modal strings, "
               "bridge coupling, modal soundboard.";
    }
    const char* getMaker() const override { return "AETHERHAMMER"; }
    const char* getHomePage() const override { return DISTRHO_PLUGIN_URI; }
    const char* getLicense() const override { return "MIT"; }
    uint32_t getVersion() const override { return d_version(0, 1, 3); }

    // ---- parameters -------------------------------------------------------
    void initParameter(uint32_t index, Parameter& p) override {
        const aether::ParamInfo& info = aether::paramInfo(int(index));
        p.hints = kParameterIsAutomatable;
        p.name = info.name;
        p.shortName = info.name;
        p.symbol = info.symbol;
        p.unit = info.unit;
        p.ranges.min = info.min;
        p.ranges.max = info.max;
        p.ranges.def = defaultValue(int(index));
        if (!info.implemented) p.description = "Reserved: no audible effect in this version.";
        if (info.steps > 1) p.hints |= kParameterIsInteger;
        auto setEnum = [&p](ParameterEnumerationValue* values, uint8_t count) {
            p.enumValues.count = count;
            p.enumValues.restrictedMode = true;
            p.enumValues.values = values;
            p.enumValues.deleteLater = false; // static arrays: DPF must not delete them
        };
        switch (ParamId(index)) {
        case ParamId::Quality:   setEnum(kQualityEnum, 3); break;
        case ParamId::Lid:       setEnum(kLidEnum, 3); break;
        case ParamId::MicPreset: setEnum(kMicEnum, 4); break;
        case ParamId::RoomOn:
            p.hints |= kParameterIsBoolean;
            setEnum(kOnOffEnum, 2);
            break;
        default: break;
        }
    }

    float getParameterValue(uint32_t index) const override {
        return index < uint32_t(kNumParams) ? requested_[index].load(std::memory_order_relaxed) : 0.0f;
    }

    void setParameterValue(uint32_t index, float value) override {
        if (index >= uint32_t(kNumParams)) return;
        const float v = aether::clampParam(ParamId(index), value);
        requested_[index].store(v, std::memory_order_relaxed);
        applyToEngine(int(index));
        if (aether::paramInfo(int(index)).rebuild) cv_.notify_one();
    }

    // ---- programs ---------------------------------------------------------
    void initProgramName(uint32_t index, String& name) override {
        if (index < uint32_t(kNumPrograms)) name = kPrograms[index].name;
    }

    void loadProgram(uint32_t index) override {
        if (index >= uint32_t(kNumPrograms)) return;
        for (int i = 0; i < kNumParams; ++i) requested_[i].store(defaultValue(i));
        const Program& pr = kPrograms[index];
        for (int i = 0; i < pr.count; ++i)
            requested_[int(pr.values[i].id)].store(aether::clampParam(pr.values[i].id, pr.values[i].value));
        applyAllToEngine();
        cv_.notify_one();
    }

    // ---- state (versioned JSON, see core/src/State.cpp) -------------------
    void initState(uint32_t index, State& state) override {
        if (index != 0) return;
        state.key = "aether_state";
        state.label = "Instrument State";
        state.defaultValue = "";
        state.hints = kStateIsOnlyForDSP;
    }

    String getState(const char* key) const override {
        if (std::strcmp(key, "aether_state") != 0) return String();
        // Store the requested values, not the device-capped ones.
        float values[kNumParams];
        for (int i = 0; i < kNumParams; ++i) values[i] = requested_[i].load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(descMutex_); // the state names the instrument, which a reload replaces
        return String(engine_.getState(values).c_str());
    }

    void setState(const char* key, const char* value) override {
        if (std::strcmp(key, "aether_state") != 0 || value == nullptr || *value == '\0') return;
        if (!engine_.setState(value)) return; // unknown or newer schema: keep current state
        for (int i = 0; i < kNumParams; ++i) requested_[i].store(engine_.getParam(ParamId(i)));
        applyAllToEngine();
        cv_.notify_one();
    }

    // ---- audio ------------------------------------------------------------
    void activate() override {
        std::lock_guard<std::mutex> lk(mutex_);
        aether::EngineOptions opt;
        opt.subBlock = device_.subBlock;
        opt.modalFromKey = device_.modalFromKey;
        opt.workers = device_.workers;
        opt.workerSpinUs = device_.workerSpinUs;
        opt.deferDesign = true; // the control thread designs; silence until then
        engine_.prepare(getSampleRate(), int(getBufferSize()), opt);
        prepared_ = true;
        cv_.notify_one();
    }

    void deactivate() override {
        std::lock_guard<std::mutex> lk(mutex_);
        prepared_ = false;
    }

    void run(const float**, float** outputs, uint32_t frames, const MidiEvent* midi, uint32_t midiCount) override {
        float* L = outputs[0];
        float* R = outputs[1];
        uint32_t pos = 0, mi = 0;
        // Events are processed in chunks so a flood of MIDI never overflows the
        // fixed event buffer and never drops a note-off.
        do {
            int n = 0;
            while (mi < midiCount && n < kMaxEventsPerChunk) {
                const MidiEvent& m = midi[mi];
                const uint8_t* data = m.size > MidiEvent::kDataSize ? m.dataExt : m.data;
                const uint32_t at = std::max(m.frame, pos);
                if (aether::eventFromMidi(data, int(m.size), at - pos, events_[n])) ++n;
                ++mi;
            }
            const uint32_t end = mi < midiCount ? std::max(pos, std::min(frames, midi[mi].frame)) : frames;
            engine_.process(L + pos, R + pos, int(end - pos), events_, n);
            pos = end;
        } while (pos < frames || mi < midiCount);
    }

private:
    // Default of parameter i: the calibrated instrument's fitted value, or the core's.
    float defaultValue(int i) const {
        if (calibrated_)
            for (const ProgramValue& v : kCalibratedDefaults)
                if (int(v.id) == i) return v.value;
        return aether::paramInfo(i).def;
    }

    void applyToEngine(int i) {
        float v = requested_[i].load(std::memory_order_relaxed);
        if (ParamId(i) == ParamId::Quality) v = std::min(v, float(device_.maxQuality));
        engine_.setParam(ParamId(i), v);
    }

    void applyAllToEngine() {
        for (int i = 0; i < kNumParams; ++i) applyToEngine(i);
    }

    // Modification time and size of a file (0 if it does not exist).
    static bool fileStamp(const std::string& path, long long& stamp) {
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0) { stamp = 0; return false; }
        stamp = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec + (long long)st.st_size * 7919LL;
        return true;
    }

    // Reloads the instrument file when it has changed and then stayed the same
    // for one check (editors write in steps). A file that does not parse keeps
    // the previous instrument. The new description reaches the audio thread
    // through the normal redesign (dirty flag), like a rebuild parameter.
    void checkInstrumentFile() {
        if (instrumentPath_.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastCheck_ < std::chrono::milliseconds(500)) return;
        lastCheck_ = now;
        long long stamp = 0;
        fileStamp(instrumentPath_, stamp);
        if (stamp == instrumentStamp_) { pendingStamp_ = -1; return; }
        if (stamp != pendingStamp_) { pendingStamp_ = stamp; return; } // wait until it settles
        pendingStamp_ = -1;
        instrumentStamp_ = stamp;
        aether::InstrumentDesc d = aether::makeConcertGrand();
        std::string err;
        if (!aether::loadInstrumentFile(instrumentPath_, d, &err)) {
            std::fprintf(stderr, "AETHERHAMMER: %s not reloaded: %s\n", instrumentPath_.c_str(), err.c_str());
            return;
        }
        {
            std::lock_guard<std::mutex> dl(descMutex_);
            engine_.setInstrument(d);
        }
        std::fprintf(stderr, "AETHERHAMMER: reloaded %s\n", instrumentPath_.c_str());
    }

    // Designs coefficient sets off the audio thread. Cold design of the full
    // keyboard takes seconds on the CM4; later changes hit the design cache.
    void controlLoop() {
        std::unique_lock<std::mutex> lk(mutex_);
        while (!quit_) {
            checkInstrumentFile();
            if (prepared_ && engine_.coefficientsDirty()) {
                engine_.updateCoefficients();
                continue;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(50));
        }
    }

    DeviceConfig device_;
    bool calibrated_ = false;       // the compiled-in calibrated grand is playing
    // instrument file watched for changes (control thread only)
    std::string instrumentPath_;
    long long instrumentStamp_ = 0, pendingStamp_ = -1;
    std::chrono::steady_clock::time_point lastCheck_{};
    mutable std::mutex descMutex_;  // control thread (reload) vs. host thread (getState)
    aether::Engine engine_;
    std::atomic<float> requested_[kNumParams];
    aether::Event events_[kMaxEventsPerChunk];

    std::thread control_;
    std::mutex mutex_;              // control thread vs. activate/deactivate, never the audio thread
    std::condition_variable cv_;
    bool quit_ = false;
    bool prepared_ = false;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(AetherPlugin)
};

Plugin* createPlugin() { return new AetherPlugin(); }

END_NAMESPACE_DISTRHO
