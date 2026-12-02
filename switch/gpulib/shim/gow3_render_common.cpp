// gow3 (Switch): API independent parts of the renderers (gow3_render_common.h)
#include "gow3_render_common.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include "shader_recompiler/info.h"

/* lazy_mem.c: asks the kernel whether the range is mapped and readable */
extern "C" int gow3_guest_readable(uint64_t address, uint64_t size);

namespace Gow3Common {

namespace {
void (*g_log)(const char*) = nullptr;
void Log(const std::string& message) {
    if (g_log) g_log(message.c_str());
}
} // namespace

void SetLog(void (*sink)(const char*)) {
    g_log = sink;
}

/* --- GLSL ------------------------------------------------------------------------------------- */

/* Rect lists: three corners per rectangle, the fourth is A + B - corner, where the corner is the
 * vertex sharing x with one neighbour and y with the other (shadPS4's EmitRectListTCS). */
std::string RectListGeometryShader(const std::vector<Gow3::VertexOutput>& outputs) {
    std::string s = "#version 430\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n"
                    "in gl_PerVertex { vec4 gl_Position; } gl_in[];\nout gl_PerVertex { vec4 gl_Position; };\n";
    for (const auto& o : outputs) {
        const std::string l = std::to_string(o.location);
        s += "layout(location = " + l + ") in vec4 vin" + l + "[];\nlayout(location = " + l + ") out vec4 vout" + l + ";\n";
    }
    s += "void put(int i) {\n    gl_Position = gl_in[i].gl_Position;\n";
    for (const auto& o : outputs) s += "    vout" + std::to_string(o.location) + " = vin" + std::to_string(o.location) + "[i];\n";
    s += "    EmitVertex();\n}\n"
         "bool corner(int i) {\n"
         "    vec2 p = gl_in[i].gl_Position.xy, a = gl_in[(i + 1) % 3].gl_Position.xy, b = gl_in[(i + 2) % 3].gl_Position.xy;\n"
         "    return (p.x == a.x && p.y == b.y) || (p.y == a.y && p.x == b.x);\n}\n"
         "void main() {\n    int c = corner(1) ? 1 : (corner(2) ? 2 : 0);\n"
         "    int a = (c + 1) % 3, b = (c + 2) % 3;\n"
         "    put(c); put(a); put(b);\n"
         "    gl_Position = gl_in[a].gl_Position + gl_in[b].gl_Position - gl_in[c].gl_Position;\n";
    for (const auto& o : outputs) {
        const std::string l = std::to_string(o.location);
        s += "    vout" + l + " = vin" + l + "[a] + vin" + l + "[b] - vin" + l + "[c];\n";
    }
    s += "    EmitVertex();\n}\n";
    return s;
}

/* Texel fetches and size queries use guest pixel coordinates, but render targets are stored
 * reduced and guest textures from a lower mip: scale fetch coordinates by storage/guest size and
 * report guest sizes, per texture unit (gow3_tex_scale, set at each draw). */
void ScaleTexelFetches(std::string& glsl) {
    static const char* helpers =
        "uniform vec2 gow3_tex_scale[32];\n"
        "ivec2 gow3_sc(ivec2 c, int u) { return ivec2(vec2(c) * gow3_tex_scale[u]); }\n"
        "ivec3 gow3_sc(ivec3 c, int u) { return ivec3(ivec2(vec2(c.xy) * gow3_tex_scale[u]), c.z); }\n"
        "int gow3_sc(int c, int u) { return int(float(c) * gow3_tex_scale[u].x); }\n"
        "ivec2 gow3_ss(ivec2 s, int u) { return ivec2(vec2(s) / gow3_tex_scale[u] + 0.5); }\n"
        "ivec3 gow3_ss(ivec3 s, int u) { return ivec3(ivec2(vec2(s.xy) / gow3_tex_scale[u] + 0.5), s.z); }\n"
        "int gow3_ss(int s, int u) { return int(float(s) / gow3_tex_scale[u].x + 0.5); }\n";
    bool changed = false;
    /* the unit of a combined sampler named <stage>_tex<unit> */
    auto unit_of = [](const std::string& name) -> int {
        const size_t at = name.rfind("tex");
        if (at == std::string::npos || at + 3 >= name.size() || !isdigit((unsigned char)name[at + 3])) return -1;
        return std::atoi(name.c_str() + at + 3);
    };
    /* arguments of the call whose '(' is at `open`: [start, end) of each, and the closing ')' */
    auto split = [&](size_t open, std::vector<std::pair<size_t, size_t>>& args) -> size_t {
        int depth = 0;
        size_t start = open + 1;
        for (size_t i = open; i < glsl.size(); i++) {
            const char c = glsl[i];
            if (c == '(') depth++;
            else if (c == ')') {
                if (--depth == 0) {
                    args.emplace_back(start, i);
                    return i;
                }
            } else if (c == ',' && depth == 1) {
                args.emplace_back(start, i);
                start = i + 1;
            }
        }
        return std::string::npos;
    };
    for (const char* fn : {"texelFetch(", "textureSize("}) {
        const bool fetch = std::strcmp(fn, "texelFetch(") == 0;
        for (size_t at = glsl.find(fn); at != std::string::npos; at = glsl.find(fn, at + 1)) {
            if (at && (isalnum((unsigned char)glsl[at - 1]) || glsl[at - 1] == '_')) continue;
            const size_t open = at + std::strlen(fn) - 1;
            std::vector<std::pair<size_t, size_t>> args;
            const size_t close = split(open, args);
            if (close == std::string::npos || args.size() < 2) continue;
            std::string sampler = glsl.substr(args[0].first, args[0].second - args[0].first);
            while (!sampler.empty() && sampler.front() == ' ') sampler.erase(0, 1);
            const int unit = unit_of(sampler);
            if (unit < 0 || unit >= MaxTextureUnits) continue;
            const std::string u = std::to_string(unit);
            if (fetch) {
                const auto [a, b] = args[1];
                const std::string coord = glsl.substr(a, b - a);
                const std::string wrapped = " gow3_sc(" + coord + ", " + u + ")";
                glsl.replace(a, b - a, wrapped);
            } else {
                const std::string call = glsl.substr(at, close + 1 - at);
                glsl.replace(at, close + 1 - at, "gow3_ss(" + call + ", " + u + ")");
                at += 8; /* past "gow3_ss(" so the inner call is not wrapped again */
            }
            changed = true;
        }
    }
    if (!changed) return;
    const size_t line = glsl.find('\n');
    /* after #version and any #extension lines */
    size_t insert = line == std::string::npos ? 0 : line + 1;
    while (glsl.compare(insert, 10, "#extension") == 0) insert = glsl.find('\n', insert) + 1;
    glsl.insert(insert, helpers);
}

/* Loops whose bound comes from guest buffers (light lists, sample counts: 157 stages in Eden's
 * cache) run for billions of iterations when that bound is stale or garbage, and the GPU takes
 * seconds per frame until the system ends the game ("an error occurred", no crash report: logs
 * 49-52 at the same place on Gaia, ~2 fps before it). Every loop body SPIRV-Cross writes
 * ("for (...)", "while (...)" or "do", then "{" on its own line) starts by counting into one
 * per-invocation counter and leaves past LoopGuard iterations. */
int GuardLoops(std::string& glsl) {
    int loops = 0;
    std::string out;
    out.reserve(glsl.size() + 1024);
    size_t pos = 0;
    bool header = false; /* the previous line opened a loop */
    while (pos < glsl.size()) {
        size_t end = glsl.find('\n', pos);
        if (end == std::string::npos) end = glsl.size();
        const std::string line = glsl.substr(pos, end - pos);
        out += line;
        out += '\n';
        const size_t first = line.find_first_not_of(' ');
        const std::string text = first == std::string::npos ? std::string() : line.substr(first);
        if (header && text == "{") {
            out += line.substr(0, first) + "    if (++gow3_loops > " + std::to_string(LoopGuard) + ") break;\n";
            loops++;
        }
        header = text == "do" || ((text.rfind("for (", 0) == 0 || text.rfind("while (", 0) == 0) && text.back() == ')');
        pos = end + 1;
    }
    if (!loops) return 0;
    const size_t main_at = out.find("void main()");
    if (main_at == std::string::npos) return 0;
    out.insert(main_at, "int gow3_loops = 0;\n\n");
    glsl.swap(out);
    return loops;
}

/* GL requires the vertex outputs to repeat the interpolation qualifiers of the fragment inputs */
void MatchInterpolation(std::string& vs, const std::string& ps) {
    for (const char* q : {"flat", "noperspective"}) {
        const std::string mark = std::string(") ") + q + " in ";
        for (size_t at = ps.find(mark); at != std::string::npos; at = ps.find(mark, at + 1)) {
            const size_t open = ps.rfind("layout(location = ", at);
            if (open == std::string::npos) continue;
            const std::string loc = ps.substr(open, at - open + 1); /* "layout(location = N)" */
            const std::string plain = loc + " out ";
            const size_t vat = vs.find(plain);
            if (vat != std::string::npos) vs.replace(vat, plain.size(), loc + " " + q + " out ");
        }
    }
}

void FindSamplerUnits(const std::string& glsl, std::vector<std::pair<int, SamplerKind>>& out) {
    static const std::pair<const char*, SamplerKind> kinds[] = {
        {"sampler2DArray", SamplerKind::Tex2DArray}, {"sampler2DMS", SamplerKind::Tex2DMS},
        {"sampler2DShadow", SamplerKind::Shadow},    {"sampler3D", SamplerKind::Tex3D},
        {"samplerCube", SamplerKind::Cube},           {"sampler2D", SamplerKind::Tex2D},
        {"sampler1D", SamplerKind::Tex1D},
    };
    for (size_t at = glsl.find("layout(binding = "); at != std::string::npos; at = glsl.find("layout(binding = ", at + 1)) {
        const size_t close = glsl.find(')', at);
        const size_t line_end = glsl.find('\n', at);
        if (close == std::string::npos || line_end == std::string::npos) break;
        const std::string decl = glsl.substr(close, line_end - close);
        if (decl.find("uniform") == std::string::npos || decl.find("sampler") == std::string::npos) continue;
        const int unit = std::atoi(glsl.c_str() + at + 17);
        for (const auto& [name, kind] : kinds) {
            if (decl.find(std::string(name) + " ") != std::string::npos) {
                out.emplace_back(unit, kind);
                break;
            }
        }
    }
}

/* --- Specialization ---------------------------------------------------------------------------- */

/* Per vertex attribute its number class, swizzle and step rate; per buffer stride and
 * (formatted) format, swizzle and conversion; per image view type and number class. A program
 * translated with other values reads its inputs wrong (vertex attributes become constants), so
 * draws that differ get their own variant. */
uint64_t Specialization(Gow3::TranslatedStage& vs, Gow3::TranslatedStage& ps,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch, const AmdGpu::Regs& regs, bool refresh) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    const auto mapping = [](AmdGpu::CompMapping m) {
        return uint64_t(m.r) | uint64_t(m.g) << 4 | uint64_t(m.b) << 8 | uint64_t(m.a) << 12;
    };
    for (auto* st : {&vs, &ps}) {
        auto& info = *st->info;
        const auto params = AmdGpu::GetParams(st == &vs ? regs.vs_program : regs.ps_program);
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        if (refresh) info.RefreshFlatBuf();
        if (st == &vs && fetch) {
            for (const auto& attrib : fetch->attributes) {
                const auto v = attrib.GetSharp(info);
                mix(uint64_t(AmdGpu::GetNumberClass(v.GetNumberFmt())) | mapping(v.DstSelect()) << 4 |
                    uint64_t(attrib.GetStepRate()) << 20);
            }
        }
        for (const auto& desc : info.buffers) {
            if (desc.IsSpecial()) continue;
            const auto v = desc.GetSharp(info);
            uint64_t x = uint64_t(v.GetStride()) | uint64_t(v.swizzle_enable) << 14;
            if (desc.is_formatted)
                x |= uint64_t(v.GetDataFmt()) << 16 | uint64_t(v.GetNumberFmt()) << 22 | mapping(v.DstSelect()) << 26 |
                     uint64_t(v.GetNumberConversion()) << 42;
            mix(x);
        }
        for (const auto& desc : info.images) {
            const auto image = desc.GetSharp(info);
            mix(uint64_t(image.GetViewType(desc.is_array)) | uint64_t(AmdGpu::IsInteger(image.GetNumberFmt())) << 8);
        }
    }
    return h | 1;
}

std::pair<uint32_t, uint32_t> DrawOffsets(const Gow3::TranslatedStage& vs,
                                          const std::optional<Shader::Gcn::FetchShaderData>& fetch,
                                          const AmdGpu::Regs& regs) {
    uint32_t vertex_offset = regs.index_offset, instance_offset = 0;
    if (fetch) {
        const auto ud = vs.info->UserData();
        if (vertex_offset == 0 && fetch->vertex_offset_sgpr != -1) vertex_offset = ud[fetch->vertex_offset_sgpr];
        if (fetch->instance_offset_sgpr != -1) instance_offset = ud[fetch->instance_offset_sgpr];
    }
    return {vertex_offset, instance_offset};
}

/* --- Fast clears --------------------------------------------------------------------------------
 * shadPS4's surface metadata tracking: the PS4 clears color and depth by marking their CMASK /
 * HTILE metadata "cleared" (a fill or a compute shader), never writing the image; the next draw
 * into the target (or an EliminateFastClear pass) applies the clear. */

namespace {
struct Meta {
    bool depth = false;
    bool cleared = false;
};
std::unordered_map<uint64_t, Meta> g_metas; /* CMASK / HTILE address -> state */
uint64_t g_meta_clears[3] = {};             /* by fill, by dispatch, applied */
} // namespace

void MarkMetaCleared(uint64_t address, uint64_t bytes, int source) {
    for (auto& [at, meta] : g_metas) {
        if (at >= address && at < address + std::max<uint64_t>(bytes, 1)) {
            meta.cleared = true;
            g_meta_clears[source]++;
            static int reports;
            if (reports++ < 16) {
                char msg[128];
                std::snprintf(msg, sizeof(msg), "%s 0x%llx marcado limpo (%s)", meta.depth ? "HTILE" : "CMASK",
                              (unsigned long long)at, source ? "dispatch" : "fill");
                Log(msg);
            }
        }
    }
}

bool TakeMetaClear(uint64_t address, bool depth) {
    auto [it, fresh] = g_metas.try_emplace(address);
    if (fresh) {
        it->second.depth = depth;
        char msg[96];
        std::snprintf(msg, sizeof(msg), "metadado %s em 0x%llx", depth ? "HTILE" : "CMASK", (unsigned long long)address);
        Log(msg);
    }
    const bool cleared = it->second.cleared;
    it->second.cleared = false;
    return cleared;
}

void CountMetaClearApplied() {
    g_meta_clears[2]++;
}

std::string MetaSummary() {
    char msg[160];
    std::snprintf(msg, sizeof(msg), "fast clears: %zu metadados, marcados por fill %llu, por dispatch %llu, aplicados %llu",
                  g_metas.size(), (unsigned long long)g_meta_clears[0], (unsigned long long)g_meta_clears[1],
                  (unsigned long long)g_meta_clears[2]);
    return msg;
}

/* Compute shaders that write metadata: without running them, a V# in the user data that starts
 * at a metadata surface counts as a clear, as shadPS4 assumes for compute writes to metadata
 * without address swizzling. Only V#s in the user data itself: a value that looks like a pointer
 * to a table of them need not be one (reading it crashed the console). */
void ScanDispatchForMetaClears(const AmdGpu::Regs& regs) {
    if (g_metas.empty()) return;
    const auto& ud = regs.cs_program.user_data;
    for (size_t i = 0; i + 1 < ud.size(); i++) {
        const uint64_t base = (uint64_t(ud[i]) | uint64_t(ud[i + 1]) << 32) & 0xfffffffffffull; /* V# base: 44 bits */
        if (base && g_metas.count(base)) MarkMetaCleared(base, 1, 1);
    }
}

namespace {
float Unorm(uint32_t v, uint32_t bits) {
    return float(v & ((1u << bits) - 1)) / float((1u << bits) - 1);
}
float Snorm(uint32_t v, uint32_t bits) {
    const int32_t s = int32_t(v << (32 - bits)) >> (32 - bits);
    return std::max(float(s) / float((1u << (bits - 1)) - 1), -1.f);
}
float Half(uint32_t h) {
    const uint32_t e = (h >> 10) & 0x1f, m = h & 0x3ff, sign = (h & 0x8000) << 16;
    uint32_t bits;
    if (!e) bits = m ? sign | ((127 - 14) << 23) | (m << 13) : sign; /* subnormals approximated */
    else if (e == 31) bits = sign | 0x7f800000 | (m << 13);
    else bits = sign | ((e + 112) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}
float SmallFloat(uint32_t v, uint32_t mantissa_bits) { /* 11/10-bit floats: 5-bit exponent, no sign */
    const uint32_t e = (v >> mantissa_bits) & 0x1f, m = v & ((1u << mantissa_bits) - 1);
    if (!e) return std::ldexp(float(m) / float(1u << mantissa_bits), -14);
    if (e == 31) return 65504.f;
    return std::ldexp(1.f + float(m) / float(1u << mantissa_bits), int(e) - 15);
}
} // namespace

/* Like LiverpoolToVK::ColorBufferClearValue */
std::array<float, 4> ClearColor(const AmdGpu::ColorBuffer& col) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    const uint32_t c0 = col.clear_word0, c1 = col.clear_word1;
    const NF n = col.GetFixedNumberFormat();
    const bool snorm = n == NF::Snorm, flt = n == NF::Float, integer = n == NF::Uint || n == NF::Sint;
    auto comp = [&](uint32_t v, uint32_t bits) {
        if (integer) return float(v & ((1ull << bits) - 1));
        if (flt && bits == 16) return Half(v);
        if (flt && bits == 32) { float f; std::memcpy(&f, &v, 4); return f; }
        return snorm ? Snorm(v, bits) : Unorm(v, bits);
    };
    std::array<float, 4> c{0.f, 0.f, 0.f, 1.f};
    switch (DF(col.info.format)) {
    case DF::Format8: c[0] = comp(c0, 8); break;
    case DF::Format8_8: c[0] = comp(c0, 8), c[1] = comp(c0 >> 8, 8); break;
    case DF::Format8_8_8_8:
        c = {comp(c0, 8), comp(c0 >> 8, 8), comp(c0 >> 16, 8), comp(c0 >> 24, 8)};
        break;
    case DF::Format16: c[0] = comp(c0, 16); break;
    case DF::Format16_16: c[0] = comp(c0, 16), c[1] = comp(c0 >> 16, 16); break;
    case DF::Format16_16_16_16:
        c = {comp(c0, 16), comp(c0 >> 16, 16), comp(c1, 16), comp(c1 >> 16, 16)};
        break;
    case DF::Format32: c[0] = comp(c0, 32); break;
    case DF::Format32_32: c[0] = comp(c0, 32), c[1] = comp(c1, 32); break;
    case DF::Format2_10_10_10:
        c = {Unorm(c0, 10), Unorm(c0 >> 10, 10), Unorm(c0 >> 20, 10), Unorm(c0 >> 30, 2)};
        break;
    case DF::Format10_11_11:
        c = {SmallFloat(c0, 6), SmallFloat(c0 >> 11, 6), SmallFloat(c0 >> 22, 5), 1.f};
        break;
    case DF::Format11_11_10:
        c = {SmallFloat(c0, 5), SmallFloat(c0 >> 10, 6), SmallFloat(c0 >> 21, 6), 1.f};
        break;
    default: break;
    }
    return col.Swizzle().Apply(c);
}

/* --- Guest memory ------------------------------------------------------------------------------ */

bool GuestReadable(uint64_t address, uint64_t size) {
    return address >= 0x10000 && address < (1ull << 40) && gow3_guest_readable(address, size);
}

uint64_t SampleSum(const uint8_t* data, uint32_t bytes) {
    uint64_t h = 1469598103934665603ull ^ bytes;
    auto mix = [&h](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    const uint32_t head = std::min<uint32_t>(bytes & ~7u, 256);
    for (uint32_t i = 0; i < head; i += 8) {
        uint64_t v;
        std::memcpy(&v, data + i, 8);
        mix(v);
    }
    if (bytes >= 8) {
        const uint32_t step = std::max<uint32_t>((bytes - 8) / 64, 8) & ~7u;
        for (uint32_t i = head; i + 8 <= bytes; i += step) {
            uint64_t v;
            std::memcpy(&v, data + i, 8);
            mix(v);
        }
        uint64_t last;
        std::memcpy(&last, data + bytes - 8, 8);
        mix(last);
    }
    return h;
}

uint64_t DenseSum(const uint8_t* data, uint32_t bytes) {
    uint64_t h = 1469598103934665603ull ^ bytes;
    if (bytes < 8) return h;
    const uint32_t step = std::max<uint32_t>(bytes / 16384, 64) & ~7u;
    for (uint32_t i = 0; i + 8 <= bytes; i += step) {
        uint64_t v;
        std::memcpy(&v, data + i, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    uint64_t last;
    std::memcpy(&last, data + bytes - 8, 8);
    return (h ^ last) * 1099511628211ull;
}

} // namespace Gow3Common
