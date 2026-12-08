// Versioned JSON state: {"format":"aetherhammer","schema":1,"params":{...}}
// The parser is intentionally minimal (flat objects of numbers/strings).
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "aether/Engine.h"

namespace aether {

namespace {
constexpr int kSchemaVersion = 1;

struct Cursor {
    const std::string& s;
    size_t i = 0;
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) ++i; }
    bool eat(char c) { ws(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
    bool str(std::string& out) {
        ws();
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        out.clear();
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            out += s[i++];
        }
        if (i >= s.size()) return false;
        ++i;
        return true;
    }
    bool num(double& v) {
        ws();
        const char* b = s.c_str() + i;
        char* e = nullptr;
        v = std::strtod(b, &e);
        if (e == b) return false;
        i += size_t(e - b);
        return true;
    }
    // Skip any JSON value (used for unknown keys, forward compatibility).
    bool skip() {
        ws();
        if (i >= s.size()) return false;
        char c = s[i];
        if (c == '"') { std::string t; return str(t); }
        if (c == '{' || c == '[') {
            const char open = c, close = c == '{' ? '}' : ']';
            int depth = 0;
            bool inStr = false;
            for (; i < s.size(); ++i) {
                if (inStr) { if (s[i] == '\\') ++i; else if (s[i] == '"') inStr = false; continue; }
                if (s[i] == '"') inStr = true;
                else if (s[i] == open) ++depth;
                else if (s[i] == close && --depth == 0) { ++i; return true; }
            }
            return false;
        }
        while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') ++i;
        return true;
    }
};
} // namespace

std::string Engine::getState(const float* paramValues) const {
    std::string out = "{\"format\":\"aetherhammer\",\"schema\":" + std::to_string(kSchemaVersion) +
                      ",\"instrument\":\"" + desc_.name + "\",\"params\":{";
    char buf[64];
    for (int i = 0; i < kNumParams; ++i) {
        std::snprintf(buf, sizeof buf, "%s\"%s\":%.9g", i ? "," : "", paramInfo(i).symbol,
                      double(paramValues ? paramValues[i] : params_[i].load()));
        out += buf;
    }
    out += "}}";
    return out;
}

bool Engine::setState(const std::string& json) {
    Cursor c{json};
    if (!c.eat('{')) return false;
    bool ok = false;
    std::string key;
    while (c.str(key)) {
        if (!c.eat(':')) return false;
        if (key == "params") {
            if (!c.eat('{')) return false;
            std::string pk;
            while (c.str(pk)) {
                if (!c.eat(':')) return false;
                double v;
                if (c.num(v)) {
                    const int idx = paramIndexFromSymbol(pk.c_str());
                    if (idx >= 0) setParam(static_cast<ParamId>(idx), float(v));
                } else if (!c.skip()) {
                    return false;
                }
                c.eat(',');
            }
            if (!c.eat('}')) return false;
            ok = true;
        } else if (key == "schema") {
            double v;
            if (!c.num(v) || v > kSchemaVersion) return false; // newer schema: refuse
        } else if (!c.skip()) {
            return false;
        }
        c.eat(',');
    }
    return ok && c.eat('}');
}

} // namespace aether
