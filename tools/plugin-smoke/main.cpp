// aether-clap-smoke: minimal CLAP host that loads the built plugin and checks
// that it designs its coefficients in the background, plays a note, survives
// parameter rebuilds and round-trips its state. Not a general host.
//
//   aether-clap-smoke path/to/aetherhammer.clap
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "clap/entry.h"
#include "clap/ext/params.h"
#include "clap/ext/state.h"
#include "clap/host.h"
#include "clap/plugin-factory.h"
#include "clap/plugin.h"
#include "clap/process.h"
#include "clap/stream.h"

namespace {

int failures = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) { ++failures; std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); } \
    } while (0)

const void* hostGetExtension(const clap_host_t*, const char*) { return nullptr; }
void hostNoop(const clap_host_t*) {}

const clap_host_t kHost = {
    CLAP_VERSION, nullptr, "aether-clap-smoke", "AETHERHAMMER", "", "0.1",
    hostGetExtension, hostNoop, hostNoop, hostNoop,
};

struct EventList {
    std::vector<clap_event_note_t> notes;
    static uint32_t size(const clap_input_events_t* l) {
        return uint32_t(static_cast<const EventList*>(l->ctx)->notes.size());
    }
    static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t i) {
        return &static_cast<const EventList*>(l->ctx)->notes[i].header;
    }
    void note(bool on, int key, double vel, uint32_t time) {
        clap_event_note_t e{};
        e.header.size = sizeof e;
        e.header.time = time;
        e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
        e.header.type = on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
        e.note_id = -1;
        e.port_index = 0;
        e.channel = 0;
        e.key = int16_t(key);
        e.velocity = vel;
        notes.push_back(e);
    }
};

bool outPush(const clap_output_events_t*, const clap_event_header_t*) { return true; }

struct Runner {
    const clap_plugin_t* plugin;
    uint32_t block;
    std::vector<float> L, R;
    float* chans[2];
    EventList ev;

    Runner(const clap_plugin_t* p, uint32_t b) : plugin(p), block(b), L(b), R(b) { chans[0] = L.data(); chans[1] = R.data(); }

    // Renders 'blocks' blocks; returns the peak. Events go into the first block.
    float run(int blocks) {
        float peak = 0;
        for (int b = 0; b < blocks; ++b) {
            clap_audio_buffer_t out{};
            out.data32 = chans;
            out.channel_count = 2;
            clap_input_events_t in{&ev, EventList::size, EventList::get};
            clap_output_events_t o{nullptr, outPush};
            clap_process_t pr{};
            pr.steady_time = -1;
            pr.frames_count = block;
            pr.audio_outputs = &out;
            pr.audio_outputs_count = 1;
            pr.in_events = &in;
            pr.out_events = &o;
            plugin->process(plugin, &pr);
            ev.notes.clear();
            for (uint32_t i = 0; i < block; ++i) {
                if (!std::isfinite(L[i]) || !std::isfinite(R[i])) return INFINITY;
                peak = std::max(peak, std::max(std::fabs(L[i]), std::fabs(R[i])));
            }
        }
        return peak;
    }
};

struct MemStream {
    std::string data;
    size_t pos = 0;
    static int64_t write(const clap_ostream_t* s, const void* buf, uint64_t n) {
        static_cast<MemStream*>(s->ctx)->data.append(static_cast<const char*>(buf), size_t(n));
        return int64_t(n);
    }
    static int64_t read(const clap_istream_t* s, void* buf, uint64_t n) {
        auto* m = static_cast<MemStream*>(s->ctx);
        const size_t k = std::min<size_t>(size_t(n), m->data.size() - m->pos);
        std::memcpy(buf, m->data.data() + m->pos, k);
        m->pos += k;
        return int64_t(k);
    }
};

void setParam(const clap_plugin_t* plugin, const clap_plugin_params_t* params, clap_id id, double value) {
    struct ParamList {
        clap_event_param_value_t e{};
        static uint32_t size(const clap_input_events_t*) { return 1; }
        static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t) {
            return &static_cast<const ParamList*>(l->ctx)->e.header;
        }
    } pl;
    pl.e.header.size = sizeof pl.e;
    pl.e.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    pl.e.header.type = CLAP_EVENT_PARAM_VALUE;
    pl.e.param_id = id;
    pl.e.note_id = -1;
    pl.e.port_index = -1;
    pl.e.channel = -1;
    pl.e.key = -1;
    pl.e.value = value;
    clap_input_events_t in{&pl, ParamList::size, ParamList::get};
    clap_output_events_t o{nullptr, outPush};
    params->flush(plugin, &in, &o);
}

// Wait (rendering silence) until the plugin answers a probe note, i.e. the
// background design has published a coefficient set.
bool waitUntilReady(Runner& r, double timeoutSec) {
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < timeoutSec) {
        r.ev.note(true, 108, 0.6, 0);
        const float p = r.run(8);
        r.ev.note(false, 108, 0.5, 0);
        r.run(1);
        if (p > 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s plugin.clap\n", argv[0]); return 2; }
    // No device.conf: the plugin's own defaults (calibrated grand), whatever this machine has configured.
    setenv("XDG_CONFIG_HOME", "/nonexistent-aetherhammer-smoke", 1);
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return 2; }
    auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(lib, "clap_entry"));
    if (!entry || !entry->init(argv[1])) { std::fprintf(stderr, "no clap_entry\n"); return 2; }
    auto* factory = static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
    const clap_plugin_descriptor_t* desc = factory->get_plugin_descriptor(factory, 0);
    std::printf("plugin: %s (%s) %s\n", desc->name, desc->id, desc->version);
    const clap_plugin_t* plugin = factory->create_plugin(factory, &kHost, desc->id);
    CHECK(plugin && plugin->init(plugin), "create/init");
    if (!plugin) return 1;

    const auto* params = static_cast<const clap_plugin_params_t*>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
    const auto* state = static_cast<const clap_plugin_state_t*>(plugin->get_extension(plugin, CLAP_EXT_STATE));
    CHECK(params && state, "params/state extensions");

    const uint32_t nParams = params->count(plugin);
    std::printf("[params] %u\n", nParams);
    clap_id qualityId = CLAP_INVALID_ID, gainId = CLAP_INVALID_ID;
    for (uint32_t i = 0; i < nParams; ++i) {
        clap_param_info_t info{};
        params->get_info(plugin, i, &info);
        CHECK(std::strlen(info.name) <= 16, "name '%s' longer than 16 characters", info.name);
        if (!std::strcmp(info.name, "Quality")) qualityId = info.id;
        if (!std::strcmp(info.name, "Output Gain")) gainId = info.id;
        // defaults of the calibrated grand (plugin/AetherPlugin.cpp, kCalibratedDefaults)
        if (!std::strcmp(info.name, "Velocity Curve")) {
            double v = 0;
            params->get_value(plugin, info.id, &v);
            std::printf("[defaults] Velocity Curve: default %.2f, value %.2f\n", info.default_value, v);
            CHECK(std::fabs(info.default_value - 0.85) < 1e-6 && std::fabs(v - 0.85) < 1e-6,
                  "Velocity Curve default %.3f, value %.3f (calibrated grand: 0.85)", info.default_value, v);
        }
        if (!std::strcmp(info.name, "Mic Distance"))
            CHECK(std::fabs(info.default_value - 1.53) < 1e-6, "Mic Distance default %.3f (calibrated grand: 1.53)",
                  info.default_value);
    }
    CHECK(nParams == 28, "expected 28 parameters, got %u", nParams);
    CHECK(qualityId != CLAP_INVALID_ID && gainId != CLAP_INVALID_ID, "Quality/Output Gain present");

    const double fs = 48000;
    const uint32_t block = 128;
    CHECK(plugin->activate(plugin, fs, 1, 2048), "activate");
    CHECK(plugin->start_processing(plugin), "start_processing");
    Runner r(plugin, block);

    std::printf("[design] background coefficient design\n");
    const auto t0 = std::chrono::steady_clock::now();
    // Cold design is a few seconds natively; emulators (qemu) need far longer.
    const char* tEnv = std::getenv("AETHER_SMOKE_TIMEOUT");
    const bool ready = waitUntilReady(r, tEnv ? std::atof(tEnv) : 60.0);
    const double tReady = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ready, "plugin never produced sound");
    std::printf("  ready after %.2f s\n", tReady);
    r.run(int(2 * fs / block)); // let the probe decay

    std::printf("[note] C4 velocity 100\n");
    r.ev.note(true, 60, 100.0 / 127.0, 17);
    const float peak = r.run(int(1.0 * fs / block));
    r.ev.note(false, 60, 0.5, 0);
    const float tail = (r.run(int(1.0 * fs / block)), r.run(int(0.2 * fs / block)));
    std::printf("  peak %.3f (%.1f dBFS), after note-off %.2e\n", peak, 20 * std::log10(peak + 1e-12), tail);
    CHECK(std::isfinite(peak) && peak > 1e-3 && peak < 1.0, "C4 peak out of range");
    CHECK(tail < peak * 0.05f, "damper did not stop the note");

    std::printf("[rebuild] Quality -> Eco while playing\n");
    {
        double before = 0;
        params->get_value(plugin, qualityId, &before);
        r.ev.note(true, 48, 0.8, 0);
        r.run(4);
        setParam(plugin, params, qualityId, 0.0);
        double after = -1;
        params->get_value(plugin, qualityId, &after);
        CHECK(after == 0.0, "Quality not applied (%.1f)", after);
        float p = 0;
        for (int i = 0; i < 100; ++i) {
            p = std::max(p, r.run(int(0.05 * fs / block)));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(std::isfinite(p) && p < 1.0, "output broke during rebuild (peak %.3f)", p);
        std::printf("  quality %.0f -> %.0f, peak during swap %.3f\n", before, after, p);
        r.ev.note(false, 48, 0.5, 0);
        r.run(int(0.5 * fs / block));
    }

    std::printf("[state] save / load\n");
    {
        MemStream ms;
        clap_ostream_t os{&ms, MemStream::write};
        CHECK(state->save(plugin, &os), "state save");
        CHECK(ms.data.find("\"quality\":0") != std::string::npos, "state does not contain quality 0");
        std::printf("  %zu bytes\n", ms.data.size());
        setParam(plugin, params, gainId, -6.0);
        MemStream ms2;
        clap_ostream_t os2{&ms2, MemStream::write};
        CHECK(state->save(plugin, &os2), "state save 2");
        setParam(plugin, params, gainId, 0.0);
        MemStream in{ms2.data, 0};
        clap_istream_t is{&in, MemStream::read};
        CHECK(state->load(plugin, &is), "state load");
        double g = 0;
        params->get_value(plugin, gainId, &g);
        CHECK(std::fabs(g + 6.0) < 1e-6, "output gain not restored from state (%.2f)", g);
    }

    plugin->stop_processing(plugin);
    plugin->deactivate(plugin);
    plugin->destroy(plugin);

    // A second instance with "instrument = <file>" in device.conf: a change of
    // the file reaches the instrument (its name shows up in the state) without
    // reloading the plugin. Not activated: the control thread watches the file
    // anyway, and a second cold design would cost minutes under qemu.
    std::printf("[reload] instrument file edited while loaded\n");
    {
        char dir[] = "/tmp/aether-smoke-XXXXXX";
        CHECK(mkdtemp(dir) != nullptr, "mkdtemp");
        const std::string base = dir, conf = base + "/aetherhammer", inst = base + "/inst.json";
        mkdir(conf.c_str(), 0755);
        auto write = [](const std::string& path, const std::string& text) {
            FILE* f = std::fopen(path.c_str(), "w");
            if (f) { std::fputs(text.c_str(), f); std::fclose(f); }
        };
        write(inst, "{\"name\": \"Reload A\", \"board\": {\"lossFactor\": 0.03}}\n");
        write(conf + "/device.conf", "instrument = " + inst + "\n");
        setenv("XDG_CONFIG_HOME", dir, 1);
        const clap_plugin_t* p2 = factory->create_plugin(factory, &kHost, desc->id);
        CHECK(p2 && p2->init(p2), "create/init second instance");
        const auto* st2 = p2 ? static_cast<const clap_plugin_state_t*>(p2->get_extension(p2, CLAP_EXT_STATE)) : nullptr;
        auto stateHas = [&](const char* needle) {
            MemStream ms;
            clap_ostream_t os{&ms, MemStream::write};
            return st2 && st2->save(p2, &os) && ms.data.find(needle) != std::string::npos;
        };
        CHECK(stateHas("Reload A"), "instrument file not loaded at start");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        write(inst, "{\"name\": \"Reload B\", \"board\": {\"lossFactor\": 0.025}}\n");
        const auto t0 = std::chrono::steady_clock::now();
        bool seen = false;
        while (!seen && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            seen = stateHas("Reload B");
        }
        const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  %s after %.2f s\n", seen ? "reloaded" : "not reloaded", dt);
        CHECK(seen, "edited instrument file not reloaded within 20 s");
        // a file that does not parse keeps the previous instrument; the next good one loads
        write(inst, "{\"name\": \"Reload C\", \"board\": {\"lossFactor\": }\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));
        CHECK(stateHas("Reload B") && !stateHas("Reload C"), "broken file replaced the instrument");
        write(inst, "{\"name\": \"Reload D\"}\n");
        seen = false;
        const auto t1 = std::chrono::steady_clock::now();
        while (!seen && std::chrono::steady_clock::now() - t1 < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            seen = stateHas("Reload D");
        }
        std::printf("  broken file kept the previous instrument; the next good file %s\n", seen ? "loaded" : "did NOT load");
        CHECK(seen, "instrument not reloaded after a broken file");
        if (p2) p2->destroy(p2);
        std::remove((conf + "/device.conf").c_str());
        rmdir(conf.c_str());
        std::remove(inst.c_str());
        rmdir(dir);
    }
    entry->deinit();
    dlclose(lib);
    std::printf("%s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
