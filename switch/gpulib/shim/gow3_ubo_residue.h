// gow3 (Switch): word indices of uniform buffer reads known modulo 4 (log 171).
//
// ConvertToUbo reads the game's constants from std140 blocks of vec4; a word at a dynamic index
// went through gow3u_pick (the four components loaded and selected: UAM's TGSI path addresses an
// indirect uniform by vec4 and drops a dynamic component, log 138). The translated shaders index
// those words as base * 16 + k, or (light * 48 + k) >> 2: the component is known. This tracks every
// scalar's value as "r modulo m" (m a power of two up to 2^16; m = 1 unknown, m = 2^16 a constant)
// through + - * << >> & and casts, over every assignment of each variable to a fixed point (loop
// variables included), and gives the residue of an index expression. Exact: a read whose component
// is known loads that component of the same vec4.
//
// The PC prototype (tools/ubo_residue.py) on the scene vertex shaders of log 164: 1408 -> 790
// instructions (p261), 160 -> 40 indexed constant loads, 235 -> 0 selects.
#pragma once
#include <cctype>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Gow3Ubo {

constexpr uint32_t Cap = 1u << 16;

struct Res {
    uint32_t m = 1, r = 0; /* value == r (mod m) */
    bool operator!=(const Res& o) const { return m != o.m || r != o.r; }
};

inline uint32_t TrailingZeros(uint32_t c) {
    if (!c) return 32;
    uint32_t n = 0;
    while (!(c & 1)) c >>= 1, n++;
    return n;
}

inline Res Meet(Res a, Res b) {
    uint32_t m = a.m < b.m ? a.m : b.m;
    while (m > 1 && (a.r % m) != (b.r % m)) m >>= 1;
    return m > 1 ? Res{m, a.r % m} : Res{};
}

using Env = std::unordered_map<std::string, Res>;

class Eval {
public:
    Eval(const std::string& text, const Env& env) : env_(env) { Tokenize(text); }
    Res Parse() { return Shift(); }

private:
    std::vector<std::string> t_;
    size_t i_ = 0;
    const Env& env_;

    void Tokenize(const std::string& s) {
        for (size_t p = 0; p < s.size();) {
            const unsigned char c = s[p];
            if (isspace(c)) { p++; continue; }
            if (isdigit(c)) {
                size_t q = p;
                if (s.compare(p, 2, "0x") == 0) {
                    q += 2;
                    while (q < s.size() && isxdigit((unsigned char)s[q])) q++;
                } else {
                    while (q < s.size() && (isdigit((unsigned char)s[q]) || s[q] == '.' || s[q] == 'e' || s[q] == 'E' ||
                                            ((s[q] == '-' || s[q] == '+') && (s[q - 1] == 'e' || s[q - 1] == 'E'))))
                        q++;
                }
                if (q < s.size() && s[q] == 'u') q++;
                t_.push_back(s.substr(p, q - p));
                p = q;
                continue;
            }
            if (isalpha(c) || c == '_') {
                size_t q = p;
                while (q < s.size() && (isalnum((unsigned char)s[q]) || s[q] == '_')) q++;
                t_.push_back(s.substr(p, q - p));
                p = q;
                continue;
            }
            if ((c == '>' || c == '<') && p + 1 < s.size() && s[p + 1] == c) {
                t_.push_back(s.substr(p, 2));
                p += 2;
                continue;
            }
            t_.push_back(std::string(1, char(c)));
            p++;
        }
    }
    const std::string* Peek() const { return i_ < t_.size() ? &t_[i_] : nullptr; }
    bool Is(const char* s) const { return i_ < t_.size() && t_[i_] == s; }

    static bool Literal(const std::string& t, uint32_t& v) {
        if (t.empty() || !isdigit((unsigned char)t[0])) return false;
        if (t.find_first_of(".eE") != std::string::npos && t.compare(0, 2, "0x") != 0) return false;
        v = uint32_t(std::stoull(t, nullptr, 0));
        return true;
    }

    Res Shift() {
        Res v = Add();
        while (Is(">>") || Is("<<")) {
            const bool left = Is("<<");
            i_++;
            const Res c = Add();
            if (c.m < Cap || c.r > 31) { v = Res{}; continue; }
            const uint32_t s = c.r;
            if (left) {
                uint64_t m = v.m > 1 ? uint64_t(v.m) << s : uint64_t(1) << s;
                if (m > Cap) m = Cap;
                v = Res{uint32_t(m), v.m > 1 ? uint32_t((uint64_t(v.r) << s) % m) : 0};
            } else {
                const uint32_t m = v.m >= (1u << s) ? v.m >> s : 1;
                v = m > 1 ? Res{m, (v.r >> s) % m} : Res{};
            }
        }
        return v;
    }
    Res Add() {
        Res v = Mul();
        while (Is("+") || Is("-")) {
            const bool plus = Is("+");
            i_++;
            const Res w = Mul();
            const uint32_t m = v.m < w.m ? v.m : w.m;
            v = m > 1 ? Res{m, plus ? (v.r + w.r) % m : (v.r + m - w.r % m) % m} : Res{};
        }
        return v;
    }
    Res Mul() {
        Res v = And();
        while (Is("*")) {
            i_++;
            const Res w = And();
            if (w.m >= Cap || v.m >= Cap) {
                const Res k = w.m >= Cap ? w : v, x = w.m >= Cap ? v : w;
                uint64_t m = (x.m > 1 ? uint64_t(x.m) : 1) << TrailingZeros(k.r);
                if (m > Cap) m = Cap;
                v = m > 1 ? Res{uint32_t(m), uint32_t((uint64_t(x.m > 1 ? x.r : 0) * k.r) % m)} : Res{};
            } else if (v.m > 1 && w.m > 1) {
                const uint32_t m = v.m < w.m ? v.m : w.m;
                v = Res{m, uint32_t((uint64_t(v.r) * w.r) % m)};
            } else {
                v = Res{};
            }
        }
        return v;
    }
    Res And() {
        Res v = Unary();
        while (Is("&")) {
            i_++;
            const Res w = Unary();
            /* x & c keeps x's residue below its modulus when c's low bits there are all ones */
            v = (w.m >= Cap && v.m > 1 && (w.r % v.m) == v.m - 1) ? Res{v.m, v.r & w.r % v.m} : Res{};
        }
        return v;
    }
    void SkipGroup() { /* from an opening ( or [ to its match */
        int depth = 0;
        while (Peek()) {
            const std::string& t = t_[i_++];
            if (t == "(" || t == "[") depth++;
            else if ((t == ")" || t == "]") && --depth == 0) return;
        }
    }
    void SkipPostfix() {
        while (Is(".") || Is("[")) {
            if (Is(".")) i_ += 2;
            else SkipGroup();
        }
    }
    Res Unary() {
        const std::string* t = Peek();
        if (!t) return Res{};
        if (*t == "(") {
            i_++;
            const Res v = Parse();
            if (Is(")")) i_++;
            return v;
        }
        uint32_t lit;
        if (Literal(*t, lit)) {
            i_++;
            return Res{Cap, lit % Cap};
        }
        if ((*t == "uint" || *t == "int") && i_ + 1 < t_.size() && t_[i_ + 1] == "(") {
            i_ += 2;
            const Res v = Parse();
            if (Is(")")) i_++;
            return v;
        }
        if ((*t)[0] == '_' && t->size() > 1 && isdigit((unsigned char)(*t)[1])) {
            const std::string name = *t;
            i_++;
            if (Is(".") || Is("[")) {
                SkipPostfix();
                return Res{};
            }
            const auto it = env_.find(name);
            return it == env_.end() ? Res{} : it->second;
        }
        /* a call, a float, a member, anything else: unknown, its whole operand skipped */
        i_++;
        if (Is("(")) SkipGroup();
        SkipPostfix();
        return Res{};
    }
};

/* Every assignment `[type] _N = expr;` of the text, by variable */
inline std::unordered_map<std::string, std::vector<std::string>> Assignments(const std::string& glsl) {
    std::unordered_map<std::string, std::vector<std::string>> out;
    for (size_t p = 0; p < glsl.size(); p++) {
        if (glsl[p] != '_' || (p && (isalnum((unsigned char)glsl[p - 1]) || glsl[p - 1] == '_' || glsl[p - 1] == '.'))) continue;
        size_t q = p + 1;
        while (q < glsl.size() && isdigit((unsigned char)glsl[q])) q++;
        if (q == p + 1 || (q < glsl.size() && (isalpha((unsigned char)glsl[q]) || glsl[q] == '_'))) continue;
        size_t e = q;
        while (e < glsl.size() && glsl[e] == ' ') e++;
        if (e >= glsl.size() || glsl[e] != '=' || (e + 1 < glsl.size() && glsl[e + 1] == '=')) {
            p = q - 1;
            continue;
        }
        const size_t semi = glsl.find(';', e);
        if (semi == std::string::npos) break;
        out[glsl.substr(p, q - p)].push_back(glsl.substr(e + 1, semi - e - 1));
        p = semi;
    }
    return out;
}

inline Env Residues(const std::string& glsl) {
    const auto assigns = Assignments(glsl);
    Env env;
    for (int round = 0; round < 8; round++) {
        bool changed = false;
        for (const auto& [name, exprs] : assigns) {
            Res val;
            bool first = true;
            for (const auto& e : exprs) {
                const Res v = Eval(e, env).Parse();
                val = first ? v : Meet(val, v);
                first = false;
            }
            auto it = env.find(name);
            if (it == env.end() || it->second != val) {
                env[name] = val;
                changed = true;
            }
        }
        if (!changed) break;
    }
    return env;
}

/* The read of word `index` of the uvec4/vec4 block `block` (e.g. "gow3u_vs_buf75"): its component
 * directly when the residue is known (the base of "base + k" shifted once, so reads of one row
 * share it), else empty */
inline std::string DirectRead(const std::string& block, const std::string& index, const Env& env, uint32_t max_words) {
    const Res r = Eval(index, env).Parse();
    if (r.m < 4) return {};
    const char comp = "xyzw"[r.r & 3];
    if (r.m >= Cap) {
        if (r.r >= max_words) return {};
        return block + ".data[" + std::to_string(r.r >> 2) + "]." + comp;
    }
    /* "B + k" at the top level with B a multiple of 4 */
    int depth = 0;
    size_t plus = std::string::npos;
    for (size_t p = 0; p < index.size(); p++) {
        if (index[p] == '(' || index[p] == '[') depth++;
        else if (index[p] == ')' || index[p] == ']') depth--;
        else if (!depth && index[p] == '+') plus = p;
    }
    if (plus != std::string::npos) {
        std::string base = index.substr(0, plus), add = index.substr(plus + 1);
        while (!base.empty() && base.back() == ' ') base.pop_back();
        while (!add.empty() && add.front() == ' ') add.erase(0, 1);
        uint32_t k = 0;
        size_t d = 0;
        while (d < add.size() && isdigit((unsigned char)add[d])) d++;
        const bool lit = d && (d == add.size() || (d + 1 == add.size() && add[d] == 'u'));
        if (lit) {
            k = uint32_t(std::stoul(add.substr(0, d)));
            const Res b = Eval(base, env).Parse();
            if (b.m >= 4 && (b.r & 3) == 0)
                return block + ".data[(uint(" + base + ") >> 2u)" + (k >> 2 ? " + " + std::to_string(k >> 2) + "u" : "") + "]." +
                       "xyzw"[k & 3];
        }
    }
    return block + ".data[uint(" + index + ") >> 2u]." + comp;
}

} // namespace Gow3Ubo
