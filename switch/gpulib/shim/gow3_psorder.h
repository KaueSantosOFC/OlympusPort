/* gow3_psorder.h: the order of the temporaries of a stage's main() for UAM, which allocates registers in the order of
 * the GLSL (A344, A348). Pure text work on the translated GLSL, shared by the renderer (gow3_render_dk.cpp,
 * PrepareProgram) and the PC check out/experimentos/A348/psorder_check.cpp. */
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

/* A344: see the comment above g_ps_sink in gow3_render_dk.cpp */
inline
bool SinkMovable(const std::string& line, int& name, std::vector<int>& refs, bool textures) {
    static const char* const types[] = {"float ", "int ", "uint ", "bool ", "vec2 ", "vec3 ", "vec4 ", "ivec2 ", "ivec3 ",
                                        "ivec4 ", "uvec2 ", "uvec3 ", "uvec4 ", "bvec2 ", "bvec3 ", "bvec4 "};
    if (line.size() < 12 || line.compare(0, 4, "    ") != 0 || line[4] == ' ' || line.back() != ';') return false;
    size_t at = 4;
    bool typed = false;
    for (const char* t : types) {
        const size_t n = std::strlen(t);
        if (line.compare(4, n, t) == 0) {
            at += n;
            typed = true;
            break;
        }
    }
    if (!typed || line[at] != '_' || !std::isdigit(static_cast<unsigned char>(line[at + 1]))) return false;
    size_t e = at + 1;
    while (e < line.size() && std::isdigit(static_cast<unsigned char>(line[e]))) e++;
    if (line.compare(e, 3, " = ") != 0) return false;
    const size_t rhs = e + 3;
    /* builtins that write through a parameter, or have effects */
    static const char* const walls[] = {"tomic", "frexp", "modf", "Carry", "Borrow", "Extended", "imageStore", "barrier", "Emit"};
    for (const char* w : walls)
        if (line.find(w, rhs) != std::string::npos) return false;
    if (!textures && (line.find("texture", rhs) != std::string::npos || line.find("texel", rhs) != std::string::npos ||
                      line.find("imageLoad", rhs) != std::string::npos))
        name = -1; /* stays where it is, others still move past it */
    else
        name = std::atoi(line.c_str() + at + 1);
    refs.clear();
    for (size_t i = rhs; i + 1 < line.size(); i++) {
        if (line[i] != '_' || !std::isdigit(static_cast<unsigned char>(line[i + 1]))) continue;
        if (i > 0 && (std::isalnum(static_cast<unsigned char>(line[i - 1])) || line[i - 1] == '_')) continue;
        size_t j = i + 1;
        while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j]))) j++;
        if (j < line.size() && (std::isalpha(static_cast<unsigned char>(line[j])) || line[j] == '_')) continue;
        refs.push_back(std::atoi(line.c_str() + i + 1));
        i = j - 1;
    }
    std::sort(refs.begin(), refs.end());
    return true;
}

inline
int SinkDeclarations(std::string& src, bool textures) {
    static const char head[] = "\nvoid main()\n{\n";
    const size_t m = src.find(head);
    if (m == std::string::npos) return 0;
    const size_t body = m + sizeof(head) - 1;
    const size_t end = src.find("\n}\n", body - 1);
    if (end == std::string::npos || end < body) return 0;
    struct Line {
        std::string text;
        int name;
        std::vector<int> refs;
        bool decl;
    };
    std::vector<Line> lines;
    for (size_t at = body; at <= end;) {
        size_t nl = src.find('\n', at);
        if (nl == std::string::npos || nl > end) nl = end;
        Line l{src.substr(at, nl - at), -1, {}, false};
        l.decl = SinkMovable(l.text, l.name, l.refs, textures);
        lines.push_back(std::move(l));
        if (nl == end) break;
        at = nl + 1;
    }
    int moved = 0;
    std::string out;
    out.reserve(end - body + 64);
    std::vector<int> order;
    for (size_t i = 0; i < lines.size();) {
        if (!lines[i].decl) {
            out += lines[i].text;
            out += '\n';
            i++;
            continue;
        }
        size_t j = i;
        while (j < lines.size() && lines[j].decl) j++;
        const int n = int(j - i);
        order.resize(n);
        for (int k = 0; k < n; k++) order[k] = int(i) + k;
        if (n <= 4000)
            for (int k = n - 1; k >= 0; k--) {
                const int name = lines[i + k].name;
                if (name < 0) continue;
                const int pos = int(std::find(order.begin(), order.end(), int(i) + k) - order.begin());
                int user = pos + 1;
                while (user < n && !std::binary_search(lines[order[user]].refs.begin(), lines[order[user]].refs.end(), name)) user++;
                if (user - 1 > pos) {
                    std::rotate(order.begin() + pos, order.begin() + pos + 1, order.begin() + user);
                    moved++;
                }
            }
        for (int k : order) {
            out += lines[k].text;
            out += '\n';
        }
        i = j;
    }
    if (!out.empty()) out.pop_back(); /* the last line's newline is the one before "}" */
    src.replace(body, end - body, out);
    return moved;
}

/* A348 (2026-12-21): the texture reads and the values made from them, in the order their sums take them. After A344 the
 * blur of the depth of field (25 reads, each decoded from sRGB) still kept 103 registers: the translation decodes the
 * red of the 25 reads, then the green, then the blue, and the sums take the reads in the other order, so every read
 * and every decoded value lived to the end. Here, in each run of temporaries (the lines SinkMovable takes; any other
 * line is a wall, as in A344):
 * - a read of the form texture(T,gow3_fin(gow3_uv( vec2(_A, _B), U))) becomes the two coordinates on their own lines
 *   (the same multiplication and clamp per component) and the read of vec2 of them, so the repeated coordinates of a
 *   filter can be shared (UAM's backend shares only within a block, and each sRGB decode is a branch);
 * - a temporary with the same type and expression as an earlier one takes the earlier one's name (both never assigned
 *   again, the expression reading nothing assigned anywhere but in its declaration);
 * - each read gets a rank: the size of the smallest set of reads it is first combined with (a sum s0 + s1, then + s2:
 *   the order the sum takes them), then its first use; a line that depends on reads goes to the group of its
 *   a read `ahead` groups earlier than its rank (that many reads in flight; never before the reads its own operands
 *   come from), a line that combines two or more reads (the sums) to the group of its highest-ranked read, any other
 *   line to the group of its first user but never before its read's; then the lines in (group, position) order
 *   (A344's order kept inside a group). Every operand stays before its user: each value is the same expression of the same values. UAM's
 *   backend fuses a multiplication into the next sum only within a block, so which pairs become one fma changes (the
 *   last bit of those sums): not the same bit for bit, as A344.
 * Blur (PC, UAM): 103 -> 29 registers with ahead 4 (full occupancy), the code 10496 -> 9984 bytes; the lit passes of the
 * sample 51 -> 38-43, 61 -> 44, 49 -> 37. */
namespace Gow3PsOrder {

struct Stats {
    int runs = 0, reads = 0, split = 0, merged = 0, refused = 0;
};

inline bool IsName(const std::string& s, size_t i) { /* "_<digits>" at i, not part of a longer identifier */
    if (i >= s.size() || s[i] != '_' || i + 1 >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i + 1]))) return false;
    if (i > 0 && (std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '_')) return false;
    size_t j = i + 1;
    while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) j++;
    return !(j < s.size() && (std::isalpha(static_cast<unsigned char>(s[j])) || s[j] == '_'));
}

/* a texture read (not a size or level query) after `from` */
inline bool HasRead(const std::string& s, size_t from) {
    for (size_t at = s.find("texture", from); at != std::string::npos; at = s.find("texture", at + 7)) {
        const size_t e = at + 7;
        if (s.compare(e, 4, "Size") == 0 || s.compare(e, 5, "Query") == 0 || s.compare(e, 7, "Samples") == 0) continue;
        return true;
    }
    return s.find("texelFetch", from) != std::string::npos || s.find("imageLoad", from) != std::string::npos;
}

/* the identifiers assigned somewhere other than a top-level "T _N = " declaration: statement starts "x = ", "x.y = ",
 * "x[..] = ", "x += " (anything the analysis cannot see as single-assignment) */
inline void AssignedNames(const std::vector<std::string>& lines, std::vector<std::string>& out) {
    for (const auto& l : lines) {
        size_t i = 0;
        while (i < l.size() && (l[i] == ' ' || l[i] == '\t' || l[i] == '{' || l[i] == '}')) i++;
        size_t j = i;
        while (j < l.size() && (std::isalnum(static_cast<unsigned char>(l[j])) || l[j] == '_')) j++;
        if (j == i) continue;
        const std::string id = l.substr(i, j - i);
        size_t k = j;
        while (k < l.size() && (l[k] == '.' || l[k] == '[' || std::isalnum(static_cast<unsigned char>(l[k])) || l[k] == '_' || l[k] == ']'))
            k++;
        while (k < l.size() && l[k] == ' ') k++;
        if (k < l.size() && (l[k] == '=' || ((l[k] == '+' || l[k] == '-' || l[k] == '*' || l[k] == '/' || l[k] == '|' || l[k] == '&' ||
                                              l[k] == '^' || l[k] == '%') && k + 1 < l.size() && l[k + 1] == '=')) &&
            !(l[k] == '=' && k + 1 < l.size() && l[k + 1] == '='))
            out.push_back(id);
        if (l.compare(i, 3, "for") == 0 || l.compare(i, 5, "while") == 0) out.push_back("*"); /* loops: nothing merged */
    }
}

/* the identifiers of an expression */
inline void Identifiers(const std::string& s, size_t from, std::vector<std::string>& out) {
    for (size_t i = from; i < s.size();) {
        if (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '_') {
            size_t j = i;
            while (j < s.size() && (std::isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) j++;
            if (i == 0 || !(std::isdigit(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '.')) out.push_back(s.substr(i, j - i));
            i = j;
        } else {
            i++;
        }
    }
}

inline std::string Rename(const std::string& l, const std::unordered_map<int, int>& alias) {
    if (alias.empty()) return l;
    std::string out;
    out.reserve(l.size());
    for (size_t i = 0; i < l.size();) {
        if (IsName(l, i)) {
            size_t j = i + 1;
            while (j < l.size() && std::isdigit(static_cast<unsigned char>(l[j]))) j++;
            const int n = std::atoi(l.c_str() + i + 1);
            const auto it = alias.find(n);
            out += it == alias.end() ? l.substr(i, j - i) : "_" + std::to_string(it->second);
            i = j;
        } else {
            out += l[i++];
        }
    }
    return out;
}

/* one run of temporaries, lines[b..e): reordered in place; false (untouched) when its shape is not understood */
inline bool OrderRun(std::vector<std::string>& lines, size_t b, size_t e, const std::vector<int>& last_ref, int ahead, Stats& st) {
    const int n = int(e - b);
    std::vector<int> name(n);
    std::vector<std::vector<int>> refs(n);
    std::vector<char> read(n);
    std::unordered_map<int, int> at;
    for (int i = 0; i < n; i++) {
        if (!SinkMovable(lines[b + i], name[i], refs[i], true) || name[i] < 0) return false;
        read[i] = HasRead(lines[b + i], lines[b + i].find(" = "));
        at[name[i]] = i;
    }
    std::vector<int> reads;
    for (int i = 0; i < n; i++)
        if (read[i]) reads.push_back(i);
    if (reads.empty()) return true;
    if (reads.size() > 512) return false;
    st.runs++;
    st.reads += int(reads.size());
    const size_t words = (reads.size() + 63) / 64;
    std::vector<int> bit(n, -1);
    for (size_t k = 0; k < reads.size(); k++) bit[reads[k]] = int(k);
    std::vector<std::vector<int>> deps(n), users(n);
    for (int i = 0; i < n; i++)
        for (int r : refs[i]) {
            const auto it = at.find(r);
            if (it == at.end() || it->second >= i) continue;
            if (deps[i].empty() || deps[i].back() != it->second) deps[i].push_back(it->second);
        }
    for (int i = 0; i < n; i++) {
        std::sort(deps[i].begin(), deps[i].end());
        deps[i].erase(std::unique(deps[i].begin(), deps[i].end()), deps[i].end());
        for (int j : deps[i]) users[j].push_back(i);
    }
    /* the reads below each line, and the size of the first combination of each read */
    std::vector<uint64_t> set(size_t(n) * words, 0);
    const int inf = 1 << 29;
    std::vector<int> merge(reads.size(), inf), count(n, 0);
    for (int i = 0; i < n; i++) {
        uint64_t* s = &set[size_t(i) * words];
        if (bit[i] >= 0) s[bit[i] / 64] |= 1ull << (bit[i] % 64);
        for (int j : deps[i]) {
            const uint64_t* d = &set[size_t(j) * words];
            for (size_t w = 0; w < words; w++) s[w] |= d[w];
        }
        int c = 0;
        for (size_t w = 0; w < words; w++) c += __builtin_popcountll(s[w]);
        count[i] = c;
        if (c < 2) continue;
        for (size_t w = 0; w < words; w++)
            for (uint64_t v = s[w]; v; v &= v - 1) {
                const int k = int(w * 64 + __builtin_ctzll(v));
                merge[k] = std::min(merge[k], c);
            }
    }
    std::vector<int> by(reads.size());
    for (size_t k = 0; k < reads.size(); k++) by[k] = int(k);
    std::sort(by.begin(), by.end(), [&](int x, int y) {
        const int fx = users[reads[x]].empty() ? inf : users[reads[x]][0], fy = users[reads[y]].empty() ? inf : users[reads[y]][0];
        if (merge[x] != merge[y]) return merge[x] < merge[y];
        if (fx != fy) return fx < fy;
        return x < y;
    });
    std::vector<int> rank(n, -1);
    for (size_t r = 0; r < by.size(); r++) rank[reads[by[r]]] = int(r);
    std::vector<int> top(n, -1), group(n, 0);
    for (int i = 0; i < n; i++) {
        top[i] = rank[i];
        for (int j : deps[i]) top[i] = std::max(top[i], top[j]);
    }
    for (int i = n - 1; i >= 0; i--) {
        if (rank[i] >= 0) {
            group[i] = rank[i] - ahead;
            for (int j : deps[i]) group[i] = std::max(group[i], top[j]);
        } else if (count[i] >= 2) {
            group[i] = top[i]; /* combines reads (a sum of samples): as soon as its reads are there */
        } else {
            /* down to its first user's group (A344's order kept inside a group), never before its own read */
            int g = last_ref[name[i]] >= int(e) || !users[i].empty() ? inf : -inf;
            for (int u : users[i]) g = std::min(g, group[u]);
            group[i] = std::max(g, top[i]);
        }
    }
    std::vector<int> order(n);
    for (int i = 0; i < n; i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](int x, int y) { return group[x] < group[y]; });
    std::vector<int> pos(n);
    for (int p = 0; p < n; p++) pos[order[p]] = p;
    for (int i = 0; i < n; i++)
        for (int j : deps[i])
            if (pos[j] >= pos[i]) {
                st.refused++;
                return false;
            }
    std::vector<std::string> out(n);
    for (int p = 0; p < n; p++) out[p] = std::move(lines[b + order[p]]);
    for (int p = 0; p < n; p++) lines[b + p] = std::move(out[p]);
    return true;
}

/* the whole stage; ahead: reads in flight. Only a stage with at least min_reads texture reads at main()'s top level (a
 * filter): in the lit passes (5-8 reads) the lines that combine reads are not sums that free values, and this order
 * kept more registers than A344's (sample: 37 -> 44, 34 -> 39). Returns false (src untouched) otherwise. */
inline bool ScheduleReads(std::string& src, int ahead, Stats& st, int min_reads = 12) {
    static const char head[] = "\nvoid main()\n{\n";
    const size_t m = src.find(head);
    if (m == std::string::npos) return false;
    const size_t body = m + sizeof(head) - 1;
    const size_t end = src.find("\n}\n", body - 1);
    if (end == std::string::npos || end < body) return false;
    std::vector<std::string> lines;
    for (size_t at = body; at <= end;) {
        size_t nl = src.find('\n', at);
        if (nl == std::string::npos || nl > end) nl = end;
        lines.push_back(src.substr(at, nl - at));
        if (nl == end) break;
        at = nl + 1;
    }
    {
        int count = 0, nm = -1;
        std::vector<int> rf;
        for (const auto& l : lines)
            if (SinkMovable(l, nm, rf, true) && nm >= 0 && HasRead(l, l.find(" = "))) count++;
        if (count < min_reads) return false;
    }
    int next = 0; /* new names after the highest one */
    for (const auto& l : lines)
        for (size_t i = 0; i < l.size(); i++)
            if (IsName(l, i)) next = std::max(next, std::atoi(l.c_str() + i + 1) + 1);
    /* the coordinates of the common read form on their own lines */
    {
        static const char pre[] = " = texture(", mid[] = ",gow3_fin(gow3_uv( vec2(", tail[] = ")));";
        std::vector<std::string> out;
        out.reserve(lines.size() + 64);
        for (auto& l : lines) {
            int nm = -1;
            std::vector<int> rf;
            const size_t eq = l.find(pre);
            const size_t md = eq == std::string::npos ? eq : l.find(mid, eq);
            if (md == std::string::npos || l.compare(0, 9, "    vec4 ") != 0 || !SinkMovable(l, nm, rf, true) || nm < 0 ||
                l.size() < sizeof(tail) || l.compare(l.size() - (sizeof(tail) - 1), sizeof(tail) - 1, tail) != 0) {
                out.push_back(std::move(l));
                continue;
            }
            /* ...vec2(_A, _B), U))); */
            const std::string tex = l.substr(eq + sizeof(pre) - 1, md - (eq + sizeof(pre) - 1));
            const size_t a = md + sizeof(mid) - 1;
            const size_t comma = l.find(", ", a), close = comma == std::string::npos ? comma : l.find("), ", comma);
            if (close == std::string::npos || !IsName(l, a) || !IsName(l, comma + 2)) {
                out.push_back(std::move(l));
                continue;
            }
            const std::string ca = l.substr(a, comma - a), cb = l.substr(comma + 2, close - comma - 2);
            const std::string unit = l.substr(close + 3, l.size() - (sizeof(tail) - 1) - close - 3);
            bool simple = !unit.empty() && ca.find_first_not_of("_0123456789") == std::string::npos &&
                          cb.find_first_not_of("_0123456789") == std::string::npos;
            for (char c : unit) simple = simple && std::isdigit(static_cast<unsigned char>(c));
            for (char c : tex) simple = simple && (std::isalnum(static_cast<unsigned char>(c)) || c == '_');
            if (!simple) {
                out.push_back(std::move(l));
                continue;
            }
            const int u = next++, v = next++;
            out.push_back("    float _" + std::to_string(u) + " = gow3_fin(" + ca + " * gow3_tex_scale4[" + unit + "].z);");
            out.push_back("    float _" + std::to_string(v) + " = gow3_fin(" + cb + " * gow3_tex_scale4[" + unit + "].w);");
            out.push_back("    vec4 _" + std::to_string(nm) + " = texture(" + tex + ",vec2(_" + std::to_string(u) + ", _" + std::to_string(v) + "));");
            st.split++;
        }
        lines.swap(out);
    }
    /* repeated temporaries */
    {
        std::vector<std::string> assigned;
        AssignedNames(lines, assigned);
        std::sort(assigned.begin(), assigned.end());
        const bool loops = std::binary_search(assigned.begin(), assigned.end(), std::string("*"));
        if (!loops) {
            std::unordered_map<int, int> alias;
            std::map<std::string, int> seen;
            std::vector<std::string> out;
            out.reserve(lines.size());
            std::vector<std::string> ids;
            for (auto& l0 : lines) {
                std::string l = Rename(l0, alias);
                int nm = -1;
                std::vector<int> rf;
                if (!SinkMovable(l, nm, rf, true) || nm < 0) {
                    out.push_back(std::move(l));
                    continue;
                }
                const size_t eq = l.find(" = ");
                ids.clear();
                Identifiers(l, eq + 3, ids);
                bool pure = !std::binary_search(assigned.begin(), assigned.end(), "_" + std::to_string(nm));
                for (const auto& id : ids) pure = pure && !std::binary_search(assigned.begin(), assigned.end(), id);
                if (!pure) {
                    out.push_back(std::move(l));
                    continue;
                }
                const std::string key = l.substr(4, l.find(' ', 4) - 4) + "|" + l.substr(eq + 3);
                const auto it = seen.find(key);
                if (it != seen.end()) {
                    alias[nm] = it->second;
                    st.merged++;
                    continue;
                }
                seen.emplace(key, nm);
                out.push_back(std::move(l));
            }
            lines.swap(out);
        }
    }
    /* the last line each name is referenced on */
    std::vector<int> last_ref(next + 1, -1);
    for (int i = 0; i < int(lines.size()); i++) {
        const auto& l = lines[i];
        for (size_t k = 0; k < l.size(); k++)
            if (IsName(l, k)) {
                const int nmb = std::atoi(l.c_str() + k + 1);
                if (nmb >= 0 && nmb <= next) last_ref[nmb] = i;
            }
    }
    /* each run */
    for (size_t i = 0; i < lines.size();) {
        int nm = -1;
        std::vector<int> rf;
        if (!SinkMovable(lines[i], nm, rf, true)) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < lines.size() && SinkMovable(lines[j], nm, rf, true)) j++;
        if (j - i <= 4000) OrderRun(lines, i, j, last_ref, ahead, st);
        i = j;
    }
    std::string out;
    out.reserve(end - body + 1024);
    for (size_t i = 0; i < lines.size(); i++) {
        out += lines[i];
        if (i + 1 < lines.size()) out += '\n';
    }
    src.replace(body, end - body, out);
    return true;
}

/* GOW3_HASH_IGNORE_BEGIN */
/* (A350 is opt-in, dk_ps_sink +16, which changes the cache version by itself: left out of the translator hash until
 * it is the default, so the default's caches and the [Y] pack stay valid) */
/* A350 (2026-12-21): a vertex output the program's pixel stage never reads becomes a plain global of the VS. deko3d
 * compiles each stage alone, so UAM kept every output and all the arithmetic that only fed one: the depth pre-pass
 * and shadow programs pair the scene's VS (8-10 outputs) with a pixel stage that reads none or two. Host (UAM of the
 * PC, 17 VS of the AOT sample): 194 -> 151 instructions and 38 -> 22 registers in the common scenery VS, 186 -> 127
 * in a pre-pass one, -3.5% in 4 lit VS. The position keeps its own code ("invariant gl_Position", A299), so the
 * pre-pass and the EQUAL pass still place a vertex the same. Only outputs declared "layout(location = N) out T name;"
 * and pixel inputs "layout(location = N) [flat|noperspective|centroid|smooth] in T name;": any other input form in the
 * pixel stage leaves the VS as it is. Not for the rect lists (their geometry stage reads every output). Returns the
 * outputs made globals. */
inline int StripUnreadOutputs(std::string& vs, const std::string& ps) {
    bool read[64] = {};
    /* the declaration's qualifiers after "layout(...) " or at the line's start; true when it is an input */
    auto is_input = [](const std::string& line, size_t q) {
        for (const char* w : {"flat ", "noperspective ", "centroid ", "smooth "})
            if (line.compare(q, std::strlen(w), w) == 0) q += std::strlen(w);
        return line.compare(q, 3, "in ") == 0;
    };
    size_t at = 0;
    while (at < ps.size()) {
        size_t end = ps.find('\n', at);
        if (end == std::string::npos) end = ps.size();
        const std::string line = ps.substr(at, end - at);
        at = end + 1;
        if (line.empty() || line[0] == ' ' || line[0] == '\t') continue; /* inside a function or a block */
        if (line.compare(0, 7, "layout(") == 0) {
            const size_t close = line.find(')');
            if (close == std::string::npos || close + 1 >= line.size() || line[close + 1] != ' ') continue;
            if (!is_input(line, close + 2)) continue;
            /* an input: only "layout(location = N)" */
            if (line.compare(0, 18, "layout(location = ") != 0 || line.find_first_not_of("0123456789", 18) != close || close == 18) return 0;
            const int loc = std::atoi(line.c_str() + 18);
            if (loc >= 64) return 0;
            read[loc] = true;
        } else if (is_input(line, 0)) {
            return 0; /* an input without a location */
        }
    }
    int made = 0;
    std::string out;
    out.reserve(vs.size());
    at = 0;
    while (at < vs.size()) {
        size_t end = vs.find('\n', at);
        if (end == std::string::npos) end = vs.size();
        const std::string line = vs.substr(at, end - at);
        bool done = false;
        if (line.compare(0, 18, "layout(location = ") == 0) {
            const size_t close = line.find(')');
            const int loc = std::atoi(line.c_str() + 18);
            if (close != std::string::npos && line.find_first_not_of("0123456789", 18) == close && line.compare(close, 6, ") out ") == 0 &&
                loc >= 0 && loc < 64 && !read[loc]) {
                /* "T name;": two words and the semicolon */
                const std::string rest = line.substr(close + 6);
                const size_t sp = rest.find(' ');
                if (sp != std::string::npos && rest.size() > sp + 2 && rest.back() == ';' && rest.find(' ', sp + 1) == std::string::npos &&
                    rest.find('[') == std::string::npos) {
                    out += rest;
                    made++;
                    done = true;
                }
            }
        }
        if (!done) out += line;
        if (end < vs.size()) out += '\n';
        at = end + 1;
    }
    if (made) vs.swap(out);
    return made;
}

/* GOW3_HASH_IGNORE_END */
} // namespace Gow3PsOrder
