#include "aether/InstrumentFile.h"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <utility>
#include <vector>

namespace aether {

namespace {

// ---- minimal JSON reader (objects, arrays, numbers, strings, literals) ----

struct JValue {
    enum Type { Null, Number, String, Array, Object, Bool } type = Null;
    double num = 0;
    std::string str;
    std::vector<JValue> arr;
    std::vector<std::pair<std::string, JValue>> obj;
};

struct JParser {
    const std::string& s;
    size_t p = 0;
    std::string err;

    void ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p; }
    bool fail(const std::string& m) {
        if (err.empty()) err = m + " at offset " + std::to_string(p);
        return false;
    }
    bool str(std::string& out) {
        if (p >= s.size() || s[p] != '"') return fail("expected string");
        ++p;
        out.clear();
        while (p < s.size() && s[p] != '"') {
            char c = s[p++];
            if (c == '\\' && p < s.size()) {
                const char e = s[p++];
                c = e == 'n' ? '\n' : e == 't' ? '\t' : e;
                if (e == 'u') { p += 4; c = '?'; }
            }
            out += c;
        }
        if (p >= s.size()) return fail("unterminated string");
        ++p;
        return true;
    }
    bool value(JValue& v, int depth = 0) {
        if (depth > 32) return fail("nesting too deep");
        ws();
        if (p >= s.size()) return fail("unexpected end");
        const char c = s[p];
        if (c == '{') {
            v.type = JValue::Object;
            ++p;
            ws();
            if (p < s.size() && s[p] == '}') { ++p; return true; }
            for (;;) {
                ws();
                std::string k;
                if (!str(k)) return false;
                ws();
                if (p >= s.size() || s[p] != ':') return fail("expected ':'");
                ++p;
                JValue x;
                if (!value(x, depth + 1)) return false;
                v.obj.emplace_back(std::move(k), std::move(x));
                ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == '}') { ++p; return true; }
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            v.type = JValue::Array;
            ++p;
            ws();
            if (p < s.size() && s[p] == ']') { ++p; return true; }
            for (;;) {
                JValue x;
                if (!value(x, depth + 1)) return false;
                v.arr.push_back(std::move(x));
                ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == ']') { ++p; return true; }
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') { v.type = JValue::String; return str(v.str); }
        if (s.compare(p, 4, "true") == 0) { v.type = JValue::Bool; v.num = 1; p += 4; return true; }
        if (s.compare(p, 5, "false") == 0) { v.type = JValue::Bool; p += 5; return true; }
        if (s.compare(p, 4, "null") == 0) { p += 4; return true; }
        char* end = nullptr;
        v.num = std::strtod(s.c_str() + p, &end);
        if (end == s.c_str() + p) return fail("unexpected character");
        v.type = JValue::Number;
        p = size_t(end - s.c_str());
        return true;
    }
};

// ---- key curves ------------------------------------------------------------

enum class Op { Set, Scale, Add };

struct Curve {
    Op op = Op::Set;
    std::vector<std::pair<int, double>> pts;
    bool logInterp = true;

    double at(int key) const {
        if (key <= pts.front().first) return pts.front().second;
        for (size_t i = 1; i < pts.size(); ++i) {
            const auto& a = pts[i - 1];
            const auto& b = pts[i];
            if (key <= b.first) {
                const double t = double(key - a.first) / double(b.first - a.first);
                if (logInterp) return std::exp(std::log(a.second) + t * (std::log(b.second) - std::log(a.second)));
                return a.second + t * (b.second - a.second);
            }
        }
        return pts.back().second;
    }
    double apply(double base, int key) const {
        const double v = at(key);
        return op == Op::Set ? v : op == Op::Scale ? base * v : base + v;
    }
};

bool parseCurve(const JValue& v, Curve& c, std::string& err, const std::string& name) {
    if (v.type == JValue::Number) {
        c.op = Op::Set;
        c.pts = {{0, v.num}};
        c.logInterp = false;
        return true;
    }
    if (v.type != JValue::Object || v.obj.size() != 1) {
        err = name + ": expected a number or {\"set\"|\"scale\"|\"add\": [[key, value], ...]}";
        return false;
    }
    const std::string& op = v.obj[0].first;
    if (op == "set") c.op = Op::Set;
    else if (op == "scale") c.op = Op::Scale;
    else if (op == "add") c.op = Op::Add;
    else { err = name + ": unknown operation '" + op + "'"; return false; }
    const JValue& a = v.obj[0].second;
    if (a.type != JValue::Array || a.arr.empty()) { err = name + ": anchor list is empty"; return false; }
    bool positive = true;
    for (const JValue& pt : a.arr) {
        if (pt.type != JValue::Array || pt.arr.size() != 2 || pt.arr[0].type != JValue::Number ||
            pt.arr[1].type != JValue::Number) {
            err = name + ": anchors must be [key, value] pairs";
            return false;
        }
        const int k = int(std::lround(pt.arr[0].num));
        if (k < 0 || k >= kNumKeys) { err = name + ": key out of range"; return false; }
        if (!c.pts.empty() && k <= c.pts.back().first) { err = name + ": keys must increase"; return false; }
        c.pts.emplace_back(k, pt.arr[1].num);
        positive &= pt.arr[1].num > 0;
    }
    if (c.op == Op::Scale && !positive) { err = name + ": scale factors must be positive"; return false; }
    c.logInterp = c.op == Op::Scale || (c.op == Op::Set && positive);
    return true;
}

using KeyField = std::function<double&(KeySpec&)>;

const std::vector<std::pair<std::string, KeyField>>& keyFields() {
    static const std::vector<std::pair<std::string, KeyField>> f = {
        {"length", [](KeySpec& k) -> double& { return k.length; }},
        {"coreDiameter", [](KeySpec& k) -> double& { return k.coreDiameter; }},
        {"tensionTarget", [](KeySpec& k) -> double& { return k.tensionTarget; }},
        {"strikeRatio", [](KeySpec& k) -> double& { return k.strikeRatio; }},
        {"t60Fund", [](KeySpec& k) -> double& { return k.t60Fund; }},
        {"t60At4k", [](KeySpec& k) -> double& { return k.t60At4k; }},
        {"bridgeImpedance", [](KeySpec& k) -> double& { return k.bridgeImpedance; }},
        {"damperT60", [](KeySpec& k) -> double& { return k.damperT60; }},
        {"unisonCents", [](KeySpec& k) -> double& { return k.unisonCents; }},
        {"duplexRatio", [](KeySpec& k) -> double& { return k.duplexRatio; }},
        {"duplexT60", [](KeySpec& k) -> double& { return k.duplexT60; }},
        {"tuneCents", [](KeySpec& k) -> double& { return k.tuneCents; }},
        {"hProjection", [](KeySpec& k) -> double& { return k.hProjection; }},
        {"hBridgeRatio", [](KeySpec& k) -> double& { return k.hBridgeRatio; }},
        {"hHammer", [](KeySpec& k) -> double& { return k.hHammer; }},
        {"hDetuneCents", [](KeySpec& k) -> double& { return k.hDetuneCents; }},
        {"boardKnock", [](KeySpec& k) -> double& { return k.boardKnock; }},
        {"hammer.mass", [](KeySpec& k) -> double& { return k.hammer.mass; }},
        {"hammer.forceAt1mm", [](KeySpec& k) -> double& { return k.hammer.forceAt1mm; }},
        {"hammer.p", [](KeySpec& k) -> double& { return k.hammer.p; }},
        {"hammer.eps", [](KeySpec& k) -> double& { return k.hammer.eps; }},
        {"hammer.tau0", [](KeySpec& k) -> double& { return k.hammer.tau0; }},
    };
    return f;
}

bool positiveField(const std::string& n) {
    return n != "tuneCents" && n != "unisonCents" && n != "duplexRatio" && n != "hProjection" && n != "hHammer" &&
           n != "hDetuneCents" && n != "boardKnock";
}

// Core diameter that gives inharmonicity B at the nominal pitch (B grows
// monotonically with the core diameter for plain and wound strings).
void solveCoreForB(KeySpec& k, double B) {
    double lo = std::log(k.coreDiameter * 0.2), hi = std::log(k.coreDiameter * 5.0);
    for (int i = 0; i < 80; ++i) {
        const double mid = 0.5 * (lo + hi);
        KeySpec t = k;
        t.coreDiameter = std::exp(mid);
        if (nominalB(t) < B) lo = mid;
        else hi = mid;
    }
    k.coreDiameter = std::exp(0.5 * (lo + hi));
}

bool applyScalars(const JValue& v, const char* what,
                  const std::vector<std::pair<const char*, double*>>& scalars,
                  const std::vector<std::pair<const char*, std::pair<double*, int>>>& arrays, std::string& err,
                  const std::vector<std::pair<const char*, std::pair<double*, int>>>& signedArrays = {}) {
    if (v.type != JValue::Object) { err = std::string(what) + ": expected an object"; return false; }
    for (const auto& [name, x] : v.obj) {
        bool done = false;
        for (const auto& [n, ptr] : scalars)
            if (name == n) {
                if (x.type != JValue::Number || !(x.num > 0)) { err = std::string(what) + "." + name + ": expected a positive number"; return false; }
                *ptr = x.num;
                done = true;
            }
        for (const auto& [n, arr] : arrays)
            if (name == n) {
                if (x.type != JValue::Array || int(x.arr.size()) != arr.second) {
                    err = std::string(what) + "." + name + ": expected " + std::to_string(arr.second) + " numbers";
                    return false;
                }
                for (int i = 0; i < arr.second; ++i) {
                    if (x.arr[size_t(i)].type != JValue::Number || !(x.arr[size_t(i)].num > 0)) {
                        err = std::string(what) + "." + name + ": expected positive numbers";
                        return false;
                    }
                    arr.first[i] = x.arr[size_t(i)].num;
                }
                done = true;
            }
        for (const auto& [n, arr] : signedArrays)
            if (name == n) {
                if (x.type != JValue::Array || int(x.arr.size()) != arr.second) {
                    err = std::string(what) + "." + name + ": expected " + std::to_string(arr.second) + " numbers";
                    return false;
                }
                for (int i = 0; i < arr.second; ++i) {
                    const JValue& e = x.arr[size_t(i)];
                    if (e.type != JValue::Number || !std::isfinite(e.num)) {
                        err = std::string(what) + "." + name + ": expected numbers";
                        return false;
                    }
                    arr.first[i] = e.num;
                }
                done = true;
            }
        if (!done) { err = std::string(what) + ": unknown field '" + name + "'"; return false; }
    }
    return true;
}

} // namespace

double nominalB(const KeySpec& k) {
    return deriveString(k, equalTemperedHz(k.midiNote - kFirstMidiNote, 440.0), 1.0).B;
}

bool applyInstrumentOverride(InstrumentDesc& dOut, const std::string& json, std::string* errOut) {
    std::string err;
    auto fail = [&](const std::string& m) { if (errOut) *errOut = m; return false; };
    JParser jp{json, 0, {}};
    JValue root;
    if (!jp.value(root)) return fail(jp.err);
    jp.ws();
    if (jp.p != json.size()) return fail("trailing characters after the document");
    if (root.type != JValue::Object) return fail("the document must be an object");

    InstrumentDesc d = dOut;
    for (const auto& [section, v] : root.obj) {
        if (section == "schema") {
            if (v.type != JValue::Number || v.num > 1) return fail("unsupported schema (this build reads schema 1)");
        } else if (section == "name") {
            if (v.type != JValue::String) return fail("name: expected a string");
            d.name = v.str;
        } else if (section == "comment" || section == "_comment" || section == "source") {
            // free text
        } else if (section == "keys") {
            if (v.type != JValue::Object) return fail("keys: expected an object");
            const JValue* bTarget = nullptr;
            for (const auto& [name, cv] : v.obj) {
                if (name == "B") { bTarget = &cv; continue; }
                const KeyField* field = nullptr;
                for (const auto& f : keyFields())
                    if (f.first == name) field = &f.second;
                if (!field) return fail("keys: unknown field '" + name + "'");
                Curve c;
                if (!parseCurve(cv, c, err, "keys." + name)) return fail(err);
                for (int k = 0; k < kNumKeys; ++k) {
                    double& x = (*field)(d.keys[size_t(k)]);
                    if (name == "duplexRatio" && x <= 0 && c.op != Op::Set) continue; // no duplex on this key
                    const double nv = c.apply(x, k);
                    if (positiveField(name) && !(nv > 0)) return fail("keys." + name + ": value must stay positive");
                    x = nv;
                }
            }
            if (bTarget) {
                Curve c;
                if (!parseCurve(*bTarget, c, err, "keys.B")) return fail(err);
                for (int k = 0; k < kNumKeys; ++k) {
                    KeySpec& ks = d.keys[size_t(k)];
                    const double B = c.apply(nominalB(ks), k);
                    if (!(B > 0)) return fail("keys.B: value must stay positive");
                    solveCoreForB(ks, B);
                }
            }
        } else if (section == "board") {
            BoardSpec& b = d.board;
            if (!applyScalars(v, "board",
                              {{"firstModeHz", &b.firstModeHz}, {"aspect", &b.aspect}, {"stiffRatio", &b.stiffRatio},
                               {"torsionRatio", &b.torsionRatio}, {"lossFactor", &b.lossFactor},
                               {"modalMass", &b.modalMass}},
                              {}, err))
                return fail(err);
        } else if (section == "case") {
            CaseSpec& c = d.caseSpec;
            if (!applyScalars(v, "case",
                              {{"caseFromBoard", &c.caseFromBoard}, {"highBandLoHz", &c.highBandLoHz},
                               {"highBandHiHz", &c.highBandHiHz}, {"radHpHz", &c.radHpHz}, {"radLpHz", &c.radLpHz},
                               {"radLpOrder", &c.radLpOrder}, {"bassGain", &c.bassGain}, {"eqHpHz", &c.eqHpHz}},
                              {{"caseModeHz", {c.caseModeHz, kNumCaseModes}}, {"caseModeQ", {c.caseModeQ, kNumCaseModes}}},
                              err, {{"eqDb", {c.eqDb, kNumEqBands}}}))
                return fail(err);
        } else {
            return fail("unknown section '" + section + "'");
        }
    }
    dOut = d;
    return true;
}

bool loadInstrumentFile(const std::string& path, InstrumentDesc& d, std::string* err) {
    std::ifstream in(path);
    if (!in) { if (err) *err = "cannot open " + path; return false; }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return applyInstrumentOverride(d, text, err);
}

} // namespace aether
