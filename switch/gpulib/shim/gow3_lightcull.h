/* Lights per object (session 218, plan A): the check of a lit vertex shader's GLSL.
 *
 * The lit VS of the game loops over the lights of a constant buffer L (48 bytes a light: position
 * xyz, w = 1/range) in 5 loops, [0,c1) [c1,c2) [0,c1) [c1,c2) [c2,c3), c1/c2/c3 read from words
 * 36/40/44 (data[9].x, data[10].x, data[11].x) of a block B. Every loop multiplies its light's term
 * by (1 + cos(pi * clamp(w * distance)))^2 / 4: zero once w * distance >= 1. The renderer drops,
 * per draw, the lights whose range cannot reach the object's box (gow3_render_dk.cpp LightCull),
 * which needs the shader to be exactly that:
 *   - B's counts read only as data[9].x (4 times), data[10].x (3) and data[11].x (1);
 *   - 5 loops guarded by those counts, each body (variables renamed in order of appearance, B and
 *     L renamed) one of the known bodies (kKnownLoops, the 5 loops of Hades' program 432);
 *   - L read only inside those loops;
 *   - the world position the loops subtract from the light's (x, y, z) equal to
 *     data[0].c * attr0.x + data[1].c * attr0.y + data[2].c * attr0.z + data[3].c of B, on the
 *     branch where B's data[13].x is 0 when the shader selects on it (rigid objects).
 * Plain C++ on std::string: also built on the PC against dumped GLSL (tools, not shipped). */
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace Gow3LightCull {

/* A282: CheckShader's and FastLoops' results are kept on the SD card by the checked VS's module hash
 * (sdmc:/switch/gow3/luzes_verificadas.bin): bump this whenever either of them changes what it returns */
constexpr uint32_t kCacheVersion = 1;

struct Check {
    bool ok = false;
    std::string trace; /* filled when CheckShader gets want_trace */
    int block_binding = -1, lights_binding = -1; /* uniform block bindings of B and L */
    int flag_word = -1;                           /* the world position selects on this word of B (rigid when 0); -1: never */
    std::string why;                              /* the first reason it was refused */
    uint64_t loop_hash[5] = {};
};

/* the canonical bodies of Hades' program 432 (session 218) */
static const uint64_t kKnownLoops[] = {
    0xb655d29586e14ff7ull, 0xb861fb2fb93c8180ull, 0x1ca99949e30ac2a1ull, 0x1c3086e967f372d5ull, 0x9fccd792b3a158c3ull,
};

inline uint64_t Fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    return h;
}

inline bool IdChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/* the '}' closing the '{' at `open` */
inline size_t MatchBrace(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); i++) {
        if (s[i] == '{') depth++;
        else if (s[i] == '}' && --depth == 0) return i;
    }
    return std::string::npos;
}

inline size_t CountOf(const std::string& s, const std::string& what) {
    size_t n = 0;
    for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) n++;
    return n;
}

/* `region` with B and L renamed and every _N renamed v0, v1... in order of appearance, runs of
 * white space as one space */
inline std::string Canonical(const std::string& region, const std::string& B, const std::string& L) {
    std::string s;
    s.reserve(region.size());
    std::unordered_map<std::string, int> names;
    const std::string pb = "gow3u_vs_" + B, pl = "gow3u_vs_" + L;
    bool space = false;
    for (size_t i = 0; i < region.size();) {
        const char c = region[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            space = true;
            i++;
            continue;
        }
        if (space) s += ' ', space = false;
        const bool start = i == 0 || !IdChar(region[i - 1]);
        if (start && region.compare(i, pb.size(), pb) == 0 && (i + pb.size() >= region.size() || !IdChar(region[i + pb.size()]))) {
            s += "gow3u_vs_B";
            i += pb.size();
            continue;
        }
        if (start && region.compare(i, pl.size(), pl) == 0 && (i + pl.size() >= region.size() || !IdChar(region[i + pl.size()]))) {
            s += "gow3u_vs_L";
            i += pl.size();
            continue;
        }
        if (start && c == '_' && i + 1 < region.size() && region[i + 1] >= '0' && region[i + 1] <= '9') {
            size_t j = i + 1;
            while (j < region.size() && region[j] >= '0' && region[j] <= '9') j++;
            if (j >= region.size() || !IdChar(region[j])) {
                const std::string name = region.substr(i, j - i);
                auto it = names.find(name);
                const int id = it != names.end() ? it->second : (names[name] = int(names.size()));
                s += "v" + std::to_string(id);
                i = j;
                continue;
            }
        }
        s += c;
        i++;
    }
    return s;
}

/* --- the world position: a linear form in attr0.xyz and 1, with coefficients read from B --- */
struct Coef {
    double c = 0;  /* constant factor */
    int k = -1;    /* B.data[k] */
    int comp = -1; /* .x .y .z .w */
};
struct Value {
    bool ok = false;
    bool lin = false;   /* a linear form (else a coefficient) */
    Coef coef;          /* when !lin */
    Coef term[4];       /* when lin: attr0.x, attr0.y, attr0.z, 1 */
};

struct Evaluator {
    const std::unordered_map<std::string, std::string>* defs = nullptr;
    std::string block;
    int flag_k = -1; /* the ternaries of the world position: B.data[flag_k].x != 0u */
    std::unordered_map<std::string, Value> memo;
    int depth = 0;

    static std::string Trim(const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
        return s.substr(a, b - a);
    }
    /* outer parentheses that enclose the whole expression */
    static std::string Unparen(std::string s) {
        for (;;) {
            s = Trim(s);
            if (s.size() < 2 || s.front() != '(' || s.back() != ')') return s;
            int d = 0;
            bool whole = true;
            for (size_t i = 0; i < s.size(); i++) {
                if (s[i] == '(') d++;
                else if (s[i] == ')' && --d == 0 && i + 1 < s.size()) { whole = false; break; }
            }
            if (!whole) return s;
            s = s.substr(1, s.size() - 2);
        }
    }
    /* top-level positions of `op` (depth 0, not inside a number's exponent) */
    static std::vector<size_t> Split(const std::string& s, char op) {
        std::vector<size_t> at;
        int d = 0;
        for (size_t i = 0; i < s.size(); i++) {
            const char c = s[i];
            if (c == '(' || c == '[') d++;
            else if (c == ')' || c == ']') d--;
            else if (d == 0 && c == op) {
                if ((op == '+' || op == '-') && i >= 2 && (s[i - 1] == 'e' || s[i - 1] == 'E') && s[i - 2] >= '0' && s[i - 2] <= '9') continue;
                at.push_back(i);
            }
        }
        return at;
    }
    static Value Fail() { return Value{}; }
    static Value Const(double c) {
        Value v;
        v.ok = true;
        v.coef.c = c;
        return v;
    }
    static bool IsZero(const Coef& c) { return c.k < 0 && c.c == 0; }

    /* a coefficient alone is the term of 1 (attr0.w is 1) */
    static Value AsLin(const Value& v) {
        if (v.lin) return v;
        Value r;
        r.ok = v.ok;
        r.lin = true;
        r.term[3] = v.coef;
        return r;
    }
    static Value Add(const Value& a, const Value& b) {
        if (!a.ok || !b.ok) return Fail();
        if (!a.lin && !b.lin && a.coef.k < 0 && b.coef.k < 0) return Const(a.coef.c + b.coef.c);
        const Value x = AsLin(a), y = AsLin(b);
        Value r;
        r.ok = r.lin = true;
        for (int t = 0; t < 4; t++) {
            if (IsZero(x.term[t])) r.term[t] = y.term[t];
            else if (IsZero(y.term[t])) r.term[t] = x.term[t];
            else return Fail();
        }
        return r;
    }
    static bool MulCoef(const Coef& a, const Coef& b, Coef& out) {
        if (a.k >= 0 && b.k >= 0) return false;
        out = Coef{};
        out.c = a.c * b.c;
        if (a.k >= 0) out.k = a.k, out.comp = a.comp;
        if (b.k >= 0) out.k = b.k, out.comp = b.comp;
        if (out.c == 0) out = Coef{};
        return true;
    }
    static Value Mul(const Value& a, const Value& b) {
        if (!a.ok || !b.ok) return Fail();
        if (a.lin && b.lin) return Fail();
        if (!a.lin && !b.lin) {
            Value r;
            r.ok = true;
            if (!MulCoef(a.coef, b.coef, r.coef)) return Fail();
            return r;
        }
        const Value& form = a.lin ? a : b;
        const Coef& f = a.lin ? b.coef : a.coef;
        Value r;
        r.ok = r.lin = true;
        for (int t = 0; t < 4; t++) {
            if (IsZero(form.term[t])) continue;
            if (!MulCoef(form.term[t], f, r.term[t])) return Fail();
        }
        return r;
    }

    /* the components of a vector expression: vec4(...) or _N, then any .swizzle chain */
    bool Components(const std::string& e, std::vector<std::string>& comps) {
        const std::string s = Unparen(e);
        std::vector<std::string> v;
        size_t rest = 0;
        if (s.compare(0, 5, "vec4(") == 0) {
            int d = 0;
            size_t close = std::string::npos;
            for (size_t i = 4; i < s.size(); i++) {
                if (s[i] == '(') d++;
                else if (s[i] == ')' && --d == 0) { close = i; break; }
            }
            if (close == std::string::npos) return false;
            const std::string inner = s.substr(5, close - 5);
            size_t from = 0;
            for (size_t at : Split(inner, ',')) v.push_back(Trim(inner.substr(from, at - from))), from = at + 1;
            v.push_back(Trim(inner.substr(from)));
            if (v.size() != 4) return false;
            rest = close + 1;
        } else if (!s.empty() && s[0] == '_') {
            size_t j = 1;
            while (j < s.size() && IdChar(s[j])) j++;
            const std::string name = s.substr(0, j);
            if (!defs->count(name) || ++depth > 64) return false;
            const bool ok = Components(defs->at(name), v);
            depth--;
            if (!ok) return false;
            rest = j;
        } else {
            return false;
        }
        while (rest < s.size()) {
            if (s[rest] != '.') return false;
            size_t j = rest + 1;
            std::vector<std::string> nv;
            while (j < s.size() && s[j] != '.') {
                const char c = s[j++];
                const int i = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1;
                if (i < 0 || i >= int(v.size())) return false;
                nv.push_back(v[i]);
            }
            if (nv.empty()) return false;
            v = nv;
            rest = j;
        }
        comps = v;
        return true;
    }

    std::string* trace = nullptr; /* the PC test: the expressions that failed */
    Value Eval(const std::string& expr) {
        if (++depth > 200) { depth--; return Fail(); }
        const std::string e = Unparen(expr);
        Value r = EvalInner(e);
        if (!r.ok && trace && trace->size() < 4000) *trace += "  falhou: " + e + "\n";
        depth--;
        return r;
    }

    Value EvalInner(const std::string& s) {
        if (s.empty()) return Fail();
        /* ternary on the rigid flag: its else branch */
        {
            const auto q = Split(s, '?');
            if (!q.empty()) {
                const std::string cond = Unparen(s.substr(0, q[0]));
                const std::string rest = s.substr(q[0] + 1);
                const auto colon = Split(rest, ':');
                if (colon.empty() || !defs->count(cond)) return Fail();
                const std::string& c = defs->at(cond);
                const std::string pre = "gow3u_vs_" + block + ".data[", post = "].x != 0u";
                if (c.compare(0, pre.size(), pre) != 0 || c.size() <= pre.size() + post.size() ||
                    c.compare(c.size() - post.size(), post.size(), post) != 0)
                    return Fail();
                const std::string idx = c.substr(pre.size(), c.size() - pre.size() - post.size());
                for (char ch : idx) if (ch < '0' || ch > '9') return Fail();
                const int k = std::atoi(idx.c_str());
                if (k < 4 || (flag_k >= 0 && flag_k != k)) return Fail();
                flag_k = k;
                return Eval(rest.substr(colon[0] + 1));
            }
        }
        {
            const auto plus = Split(s, '+');
            if (!plus.empty()) {
                Value acc = Eval(s.substr(0, plus[0]));
                for (size_t i = 0; i < plus.size(); i++) {
                    const size_t to = i + 1 < plus.size() ? plus[i + 1] : s.size();
                    acc = Add(acc, Eval(s.substr(plus[i] + 1, to - plus[i] - 1)));
                }
                return acc;
            }
        }
        if (!Split(s, '-').empty() || s[0] == '-') return Fail();
        {
            const auto star = Split(s, '*');
            if (!star.empty()) {
                Value acc = Eval(s.substr(0, star[0]));
                for (size_t i = 0; i < star.size(); i++) {
                    const size_t to = i + 1 < star.size() ? star[i + 1] : s.size();
                    acc = Mul(acc, Eval(s.substr(star[i] + 1, to - star[i] - 1)));
                }
                return acc;
            }
        }
        if (!Split(s, '/').empty()) return Fail();
        /* a number */
        if ((s[0] >= '0' && s[0] <= '9') || s[0] == '.') {
            char* end = nullptr;
            const double v = std::strtod(s.c_str(), &end);
            if (end && *end == 0) return Const(v);
            return Fail();
        }
        /* uintBitsToFloat(gow3u_vs_B.data[K].c) */
        {
            const std::string pre = "uintBitsToFloat(gow3u_vs_" + block + ".data[";
            if (s.compare(0, pre.size(), pre) == 0) {
                const size_t close = s.find(']', pre.size());
                if (close == std::string::npos) return Fail();
                const std::string idx = s.substr(pre.size(), close - pre.size());
                for (char c : idx) if (c < '0' || c > '9') return Fail();
                if (s.size() != close + 4 || s[close + 1] != '.' || s[close + 3] != ')') return Fail();
                const char c = s[close + 2];
                Value v;
                v.ok = true;
                v.coef.c = 1.0;
                v.coef.k = std::atoi(idx.c_str());
                v.coef.comp = c == 'x' ? 0 : c == 'y' ? 1 : c == 'z' ? 2 : c == 'w' ? 3 : -1;
                if (v.coef.comp < 0) return Fail();
                return v;
            }
        }
        /* attr0 components */
        if (s.compare(0, 12, "vs_in_attr0.") == 0 && s.size() == 13) {
            const int t = s[12] == 'x' ? 0 : s[12] == 'y' ? 1 : s[12] == 'z' ? 2 : -1;
            if (t < 0) return Fail();
            Value v;
            v.ok = v.lin = true;
            v.term[t].c = 1.0;
            return v;
        }
        /* a variable */
        if (s[0] == '_' && defs->count(s)) {
            auto m = memo.find(s);
            if (m != memo.end()) return m->second;
            const Value v = Eval(defs->at(s));
            memo[s] = v;
            return v;
        }
        /* one component of a vector: _N.c or vec4(...).swizzles */
        std::vector<std::string> comps;
        if (Components(s, comps) && comps.size() == 1) return Eval(comps[0]);
        return Fail();
    }
};

/* the binding of `uniform ... } gow3u_vs_<name>;`, -1 if not a uniform block */
inline int UniformBinding(const std::string& g, const std::string& name) {
    const std::string tail = "} gow3u_vs_" + name + ";";
    const size_t at = g.find(tail);
    if (at == std::string::npos) return -1;
    const size_t lay = g.rfind("layout(binding = ", at);
    if (lay == std::string::npos) return -1;
    const size_t open = g.find('{', lay);
    if (open == std::string::npos || open > at) return -1;
    const std::string head = g.substr(lay, open - lay);
    if (head.find(") uniform ") == std::string::npos) return -1;
    return std::atoi(g.c_str() + lay + 17);
}

inline Check CheckShader(const std::string& g, bool want_trace = false) {
    Check r;
    auto refuse = [&](const std::string& why) {
        r.ok = false;
        if (r.why.empty()) r.why = why;
        return r;
    };
    /* B: the block of the first loop guard */
    const std::string guard9 = ".data[9].x) <= int(";
    size_t at = g.find(guard9);
    if (at == std::string::npos) return refuse("sem laco de luzes");
    const size_t nb = g.rfind("gow3u_vs_", at);
    if (nb == std::string::npos) return refuse("bloco sem nome");
    const std::string B = g.substr(nb + 9, at - nb - 9);
    for (char c : B) if (!IdChar(c)) return refuse("nome do bloco");
    const std::string pb = "gow3u_vs_" + B + ".data[";
    if (CountOf(g, pb + "9]") != 4 || CountOf(g, pb + "9].x") != 4 || CountOf(g, pb + "10]") != 3 ||
        CountOf(g, pb + "10].x") != 3 || CountOf(g, pb + "11]") != 1 || CountOf(g, pb + "11].x") != 1)
        return refuse("contagens lidas fora do padrao");
    /* every read of B at a constant index (a computed one could reach the counts) */
    for (size_t p = g.find(pb); p != std::string::npos; p = g.find(pb, p + 1)) {
        size_t e = p + pb.size();
        while (e < g.size() && g[e] >= '0' && g[e] <= '9') e++;
        if (e == p + pb.size() || e >= g.size() || g[e] != ']') return refuse("bloco lido por indice calculado");
    }
    /* the 5 loops */
    struct Loop { size_t from, to; int guard; };
    std::vector<Loop> loops;
    for (size_t f = g.find("for (;;)"); f != std::string::npos; f = g.find("for (;;)", f + 8)) {
        const size_t open = g.find('{', f);
        if (open == std::string::npos) break;
        const size_t close = MatchBrace(g, open);
        if (close == std::string::npos) return refuse("chaves");
        const std::string head = g.substr(open, std::min<size_t>(200, close - open));
        int guard = -1;
        for (int k : {9, 10, 11})
            if (head.find("if (int(" + pb + std::to_string(k) + "].x) <= int(") != std::string::npos) guard = k;
        if (guard >= 0) loops.push_back({f, close + 1, guard});
    }
    if (loops.size() != 5 || loops[0].guard != 9 || loops[1].guard != 10 || loops[2].guard != 9 || loops[3].guard != 10 ||
        loops[4].guard != 11)
        return refuse("lacos fora do padrao");
    /* L: the first other buffer the first loop reads */
    const std::string region0 = g.substr(loops[0].from, loops[0].to - loops[0].from);
    std::string L;
    for (size_t p = region0.find("uintBitsToFloat(gow3u_vs_"); p != std::string::npos; p = region0.find("uintBitsToFloat(gow3u_vs_", p + 1)) {
        const size_t s0 = p + 25, dot = region0.find('.', s0);
        if (dot == std::string::npos) break;
        const std::string name = region0.substr(s0, dot - s0);
        if (name != B) { L = name; break; }
    }
    if (L.empty()) return refuse("buffer de luzes");
    /* L only inside the loops */
    const std::string pl = "gow3u_vs_" + L + ".";
    for (size_t p = g.find(pl); p != std::string::npos; p = g.find(pl, p + 1)) {
        bool inside = false;
        for (const Loop& l : loops) inside = inside || (p > l.from && p < l.to);
        if (!inside) return refuse("luzes lidas fora dos lacos");
    }
    r.block_binding = UniformBinding(g, B);
    r.lights_binding = UniformBinding(g, L);
    if (r.block_binding < 0 || r.lights_binding < 0) return refuse("bloco ou luzes fora de bloco uniforme");
    /* the loop bodies */
    for (int i = 0; i < 5; i++) {
        r.loop_hash[i] = Fnv(Canonical(g.substr(loops[i].from, loops[i].to - loops[i].from), B, L));
        bool known = false;
        for (uint64_t h : kKnownLoops) known = known || h == r.loop_hash[i];
        if (!known) refuse("laco " + std::to_string(i + 1) + " desconhecido");
    }
    /* the world position the loops subtract */
    std::string world[3];
    static const char* comps[3] = {"].x) - _", "].y) - _", "].z) - _"};
    for (int c = 0; c < 3; c++) {
        const size_t p = region0.find(comps[c]);
        if (p == std::string::npos) return refuse("posicao no mundo");
        size_t s0 = p + 7, e = s0 + 1;
        while (e < region0.size() && region0[e] >= '0' && region0[e] <= '9') e++;
        world[c] = region0.substr(s0, e - s0);
        for (const Loop& l : loops)
            if (g.substr(l.from, l.to - l.from).find(std::string(comps[c]).substr(0, 7) + world[c] + ";") == std::string::npos)
                return refuse("posicao diferente entre lacos");
    }
    /* definitions: "<type> _N = expr;" */
    std::unordered_map<std::string, std::string> defs;
    size_t line = 0;
    while (line < g.size()) {
        size_t eol = g.find('\n', line);
        if (eol == std::string::npos) eol = g.size();
        std::string l = Evaluator::Trim(g.substr(line, eol - line));
        line = eol + 1;
        static const char* types[] = {"float ", "vec4 ", "vec3 ", "vec2 ", "bool "};
        for (const char* t : types) {
            const size_t tl = std::strlen(t);
            if (l.compare(0, tl, t) != 0 || l.size() < tl + 4 || l[tl] != '_' || l.back() != ';') continue;
            const size_t eq = l.find(" = ", tl);
            if (eq == std::string::npos) break;
            defs[l.substr(tl, eq - tl)] = l.substr(eq + 3, l.size() - eq - 4);
            break;
        }
    }
    Evaluator ev;
    ev.defs = &defs;
    ev.block = B;
    if (want_trace) ev.trace = &r.trace;
    for (int c = 0; c < 3; c++) {
        const Value v = ev.Eval(world[c]);
        if (!v.ok || !v.lin) return refuse("posicao no mundo nao linear");
        for (int t = 0; t < 4; t++)
            if (v.term[t].k != t || v.term[t].comp != c || v.term[t].c != 1.0) return refuse("posicao no mundo diferente");
    }
    r.flag_word = ev.flag_k >= 0 ? ev.flag_k * 4 : -1;
    /* the flag word must not be a count or a light (9..11) */
    if (ev.flag_k >= 9 && ev.flag_k <= 11) return refuse("seletor nas contagens");
    if (!r.why.empty()) return r;
    r.ok = true;
    return r;
}

/* A277 (plan A): the 5 loops of a VS that CheckShader accepted, cheaper with the same result:
 *   - a light out of reach (t = w * distance >= 1: its factor (1 + cos(pi))^2 / 4 is 0, every term it adds is 0) goes
 *     on to the next light right away, before the normalisation, the cos and the products. LightCullApply already drops
 *     those lights for rigid draws; skinned ones keep them all (78-168 draws a frame in the crowds of 2026-12-06).
 *   - cos(2 pi * fract(x / 2 pi)) (the translation of GCN's v_cos, which takes turns) is cos(x) for x = pi * clamp(t)
 *     in [0, pi].
 * The empty string when a loop is not in that shape (the program keeps its own VS). */
inline std::string FastLoops(const std::string& g, std::string* why = nullptr) {
    auto fail = [&](const std::string& w) {
        if (why) *why = w;
        return std::string();
    };
    auto simple = [](const std::string& s) {
        if (s.size() < 2 || s[0] != '_') return false;
        for (size_t i = 1; i < s.size(); i++)
            if (s[i] < '0' || s[i] > '9') return false;
        return true;
    };
    const std::string guard9 = ".data[9].x) <= int(";
    const size_t at = g.find(guard9);
    if (at == std::string::npos) return fail("sem laco");
    const size_t nb = g.rfind("gow3u_vs_", at);
    if (nb == std::string::npos) return fail("bloco");
    const std::string pb = "gow3u_vs_" + g.substr(nb + 9, at - nb - 9) + ".data[";
    struct Loop { size_t from, to; std::string idx; };
    std::vector<Loop> loops;
    for (size_t f = g.find("for (;;)"); f != std::string::npos; f = g.find("for (;;)", f + 8)) {
        const size_t open = g.find('{', f);
        if (open == std::string::npos) break;
        const size_t close = MatchBrace(g, open);
        if (close == std::string::npos) return fail("chaves");
        const std::string head = g.substr(open, std::min<size_t>(200, close - open));
        for (int k : {9, 10, 11}) {
            const std::string gs = "if (int(" + pb + std::to_string(k) + "].x) <= int(";
            const size_t p = head.find(gs);
            if (p == std::string::npos) continue;
            const size_t s0 = p + gs.size(), e = head.find("))", s0);
            if (e == std::string::npos) return fail("guarda");
            loops.push_back({f, close + 1, head.substr(s0, e - s0)});
        }
    }
    if (loops.size() != 5) return fail("lacos: " + std::to_string(loops.size()));
    std::string out = g;
    for (int i = 4; i >= 0; i--) {
        const Loop& l = loops[size_t(i)];
        if (!simple(l.idx)) return fail("indice do laco");
        std::string body = out.substr(l.from, l.to - l.from);
        const std::string pi = " = 3.141592502593994140625 * clamp(";
        const size_t p = body.find(pi);
        if (p == std::string::npos || body.find(pi, p + 1) != std::string::npos) return fail("pi * clamp no laco " + std::to_string(i + 1));
        size_t xs = p;
        while (xs > 0 && IdChar(body[xs - 1])) xs--;
        const std::string X = body.substr(xs, p - xs);
        const size_t ts = p + pi.size(), te = body.find(", 0.0, 1.0);", ts);
        if (te == std::string::npos) return fail("clamp");
        const std::string T = body.substr(ts, te - ts);
        if (!simple(X) || !simple(T)) return fail("nomes");
        const size_t eol = body.find('\n', te);
        size_t ind = body.rfind('\n', xs);
        if (eol == std::string::npos || ind == std::string::npos) return fail("linha");
        const std::string indent = body.substr(ind + 1, body.find_first_not_of(' ', ind + 1) - ind - 1);
        /* the turns: Y = (1 / 2 pi) * X, used only by the cos */
        const std::string yd = " = 0.15915493667125701904296875 * " + X + ";";
        const size_t yp = body.find(yd);
        if (yp == std::string::npos || body.find(yd, yp + 1) != std::string::npos) return fail("voltas");
        size_t ys = yp;
        while (ys > 0 && IdChar(body[ys - 1])) ys--;
        const std::string Y = body.substr(ys, yp - ys);
        if (!simple(Y)) return fail("nome das voltas");
        const std::string turns = "cos(6.283185482025146484375 * uintBitsToFloat((2147483648u & floatBitsToUint(" + X +
                                  ")) | floatBitsToUint(fract(abs(((0.15915493667125701904296875 == 0.0) || (" + X + " == 0.0)) ? 0.0 : " + Y +
                                  ")))))";
        const size_t cp = body.find(turns);
        if (cp == std::string::npos || cp < eol || body.find(turns, cp + 1) != std::string::npos) return fail("cos no laco " + std::to_string(i + 1));
        if (CountOf(body, Y) != 2) return fail("voltas usadas fora do cos");
        body.replace(cp, turns.size(), "cos(" + X + ")");
        /* the test right after t's own definition, itself moved up to right after the last of its operands defined in
         * the body (the first loop computed its N.L before t: skipped too) */
        size_t tp = body.find("float " + T + " = ");
        if (tp == std::string::npos || body.find("float " + T + " = ", tp + 1) != std::string::npos) return fail("definicao de t");
        const size_t ls = body.rfind('\n', tp) + 1, le = body.find('\n', tp) + 1;
        if (le == 0 || le > xs) return fail("t depois de x");
        std::string tline = body.substr(ls, le - ls);
        size_t ins = 0;
        for (size_t k = tline.find('='); k < tline.size(); k++) {
            if (tline[k] != '_' || IdChar(tline[k - 1])) continue;
            size_t e = k + 1;
            while (e < tline.size() && tline[e] >= '0' && tline[e] <= '9') e++;
            if (e == k + 1 || (e < tline.size() && IdChar(tline[e]))) continue;
            const std::string tok = tline.substr(k, e - k);
            for (const char* ty : {"float ", "uint ", "int ", ""}) {
                const std::string d = std::string(ty) + tok + " = ";
                for (size_t q = body.find(d); q != std::string::npos && q < ls; q = body.find(d, q + 1)) {
                    const size_t qs = body.rfind('\n', q) + 1;
                    if (body.find_first_not_of(' ', qs) != q) continue; /* the start of a statement */
                    ins = std::max(ins, body.find('\n', q) + 1);
                }
            }
            k = e - 1;
        }
        const std::string test = indent + "if (" + T + " >= 1.0) { " + l.idx + " = " + l.idx + " + 1u; continue; }\n";
        if (ins > 0 && ins < ls) {
            body.erase(ls, le - ls);
            body.insert(ins, tline + test);
        } else {
            body.insert(le, test);
        }
        out.replace(l.from, l.to - l.from, body);
    }
    return out;
}

/* A346 (on by default; sdmc:/switch/gow3/dk_luz_enderecos = 0 turns it off): the 5 light loops of FastLoops' VS with
 * less bookkeeping a pass. UAM's code for a lit pass was 61 instructions (2026-12-19, a debug build of the host UAM
 * printing the code after register allocation), 18 of them not the light's own math:
 *   - the light record's vec4 index: SPIR-V's byte offsets (A = E * 48u; B = A >> 2u; C = (A + K) >> 2u; data[B >> 2u],
 *     data[C >> 2u], data[((A + K) >> 2u) >> 2u]) became shr/shr/shl chains for every vec4 read (11 instructions).
 *     Here A_li = E * 3u once and data[A_li + K / 16]: the same index for any K (48 E is a multiple of 16).
 *   - the shared guard ++gow3_loops > 4096 (an add, a compare and a predicated break with its 4 moves, every pass).
 *     Here the loop's own bound, min(count, 4096), once before the loop: every pass still moves the index on by at least
 *     one, so a loop still ends within 4096 passes; the light count the game writes is far below that.
 * The same lit pass: 47 instructions; a light out of reach: 21 instead of 33. The empty string when a loop is not in
 * the expected shape (the caller keeps the VS it had). */
inline std::string SimplifyLoops(const std::string& g, std::string* why = nullptr, unsigned* indices = nullptr) {
    auto fail = [&](const std::string& w) {
        if (why) *why = w;
        return std::string();
    };
    auto trim = [](const std::string& s) {
        const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    auto ident = [](const std::string& s) {
        if (s.empty() || s[0] != '_') return false;
        for (char c : s)
            if (!IdChar(c)) return false;
        return true;
    };
    auto replace_all = [](std::string& s, const std::string& from, const std::string& to) {
        size_t n = 0;
        for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) {
            s.replace(p, from.size(), to);
            n++;
        }
        return n;
    };
    std::string out = g;
    int done = 0;
    unsigned swapped = 0;
    std::vector<size_t> starts;
    for (size_t f = out.find("for (;;)"); f != std::string::npos; f = out.find("for (;;)", f + 8)) starts.push_back(f);
    for (size_t li = starts.size(); li-- > 0;) {
        const size_t f = starts[li];
        const size_t open = out.find('{', f);
        const size_t close = open == std::string::npos ? std::string::npos : MatchBrace(out, open);
        if (close == std::string::npos) return fail("chaves");
        std::vector<std::string> L;
        for (size_t p = f; p <= close;) {
            size_t e = out.find('\n', p);
            if (e == std::string::npos || e > close) e = close + 1;
            L.push_back(out.substr(p, e - p));
            p = e + 1;
        }
        if (L.size() < 12 || trim(L[1]) != "{" || trim(L[2]) != "if (++gow3_loops > 4096) break;") continue;
        const std::string t3 = trim(L[3]), g0 = "if (int(";
        const size_t le = t3.find(") <= int(");
        if (t3.rfind(g0, 0) != 0 || le == std::string::npos) continue;
        const std::string cnt = t3.substr(g0.size(), le - g0.size());
        if (cnt.find(".data[9].x") == std::string::npos && cnt.find(".data[10].x") == std::string::npos &&
            cnt.find(".data[11].x") == std::string::npos) continue; /* not a light loop */
        if (cnt.find('(') != std::string::npos || cnt.find(')') != std::string::npos) return fail("contagem: " + cnt);
        const std::string bound = "_gow3_n" + std::to_string(li);
        /* the byte offsets (A = E * 48u), their dword indices (B = A >> 2u, C = (A + K) >> 2u) */
        struct Dw { std::string li; unsigned k; };
        std::unordered_map<std::string, Dw> dw;
        std::vector<std::pair<std::string, std::string>> offs; /* A, A_li */
        for (size_t k = 4; k < L.size(); k++) {
            const std::string t = trim(L[k]);
            if (t.rfind("uint ", 0) != 0 || t.back() != ';') continue;
            const size_t eq = t.find(" = ");
            if (eq == std::string::npos) continue;
            const std::string name = t.substr(5, eq - 5), rhs = t.substr(eq + 3, t.size() - eq - 4);
            if (!ident(name)) continue;
            const std::string m48 = " * 48u";
            if (rhs.size() > m48.size() && rhs.compare(rhs.size() - m48.size(), m48.size(), m48) == 0 &&
                rhs.find(';') == std::string::npos) {
                const std::string li_name = name + "_li";
                if (out.find(li_name) != std::string::npos) return fail("nome " + li_name);
                L[k] += " uint " + li_name + " = " + rhs.substr(0, rhs.size() - m48.size()) + " * 3u;";
                offs.push_back({name, li_name});
                continue;
            }
            for (const auto& a : offs) {
                if (rhs == a.first + " >> 2u") dw[name] = {a.second, 0};
                const std::string pre = "(" + a.first + " + ", post = "u) >> 2u";
                if (rhs.rfind(pre, 0) == 0 && rhs.size() > pre.size() + post.size() &&
                    rhs.compare(rhs.size() - post.size(), post.size(), post) == 0) {
                    const std::string num = rhs.substr(pre.size(), rhs.size() - pre.size() - post.size());
                    if (!num.empty() && num.size() < 6 && num.find_first_not_of("0123456789") == std::string::npos)
                        dw[name] = {a.second, unsigned(std::stoul(num))};
                }
            }
        }
        auto index = [](const std::string& li_name, unsigned k) {
            return k / 16 ? "(" + li_name + " + " + std::to_string(k / 16) + "u)" : li_name;
        };
        std::string lp;
        for (size_t k = 0; k < L.size(); k++) {
            if (k == 2) continue; /* the shared guard */
            lp += L[k];
            if (k + 1 < L.size()) lp += "\n";
        }
        if (!replace_all(lp, "int(" + cnt + ")", bound)) return fail("contagem no laco");
        for (const auto& kv : dw) {
            const std::string r = index(kv.second.li, kv.second.k);
            swapped += unsigned(replace_all(lp, "(uint(" + kv.first + ") >> 2u)", r));
            swapped += unsigned(replace_all(lp, "[uint(" + kv.first + ") >> 2u]", "[" + r + "]"));
        }
        for (const auto& a : offs) {
            const std::string pre = "uint((" + a.first + " + ", post = "u) >> 2u) >> 2u";
            for (size_t p = lp.find(pre); p != std::string::npos; p = lp.find(pre, p + 1)) {
                const size_t ns = p + pre.size(), ne = lp.find_first_not_of("0123456789", ns);
                if (ne == ns || ne == std::string::npos || ne - ns > 5 || lp.compare(ne, post.size(), post) != 0) continue;
                const std::string r = index(a.second, unsigned(std::stoul(lp.substr(ns, ne - ns))));
                lp.replace(p, ne + post.size() - p, r);
                swapped++;
            }
        }
        const size_t ls = out.rfind('\n', f) + 1;
        const std::string ind = out.substr(ls, f - ls);
        if (ind.find_first_not_of(' ') != std::string::npos) return fail("recuo do laco");
        out.replace(f, close + 1 - f, lp);
        out.insert(ls, ind + "int " + bound + " = min(int(" + cnt + "), 4096);\n");
        done++;
    }
    if (done != 5) return fail("lacos: " + std::to_string(done));
    if (indices) *indices = swapped;
    return out;
}

} // namespace Gow3LightCull
