// SPDX-License-Identifier: GPL-2.0-or-later
/* The draw configurations the game's own data implies (A274), as recipe lines for tools/aot.
 *
 * Ported from GOW3rehooked (GPL-2.0-or-later, github.com/cuesta4/GOW3rehooked, 2026-11-23):
 *   src/gpu/shaders/shader_catalog.cpp  the records of the WADs (technique 0x770001: linked VS/PS, vertex declaration,
 *                                       texture bindings; material 0x560001; DDS texture 0xd0001; model 0x520001) and
 *                                       the EBOOT's tables (vertex formats, texture semantics, render resources);
 *   src/gpu/shaders/shader_contract.cpp the configurations: mesh streams per technique (absent streams on the engine's
 *                                       null V#), the material's texture per sampler slot with its sRGB (degamma) flag,
 *                                       the pass views, SPI_PS_INPUT_CNTL from the VS exports and PS semantics, the
 *                                       fetch shader the engine generates.
 * Theirs turns each configuration into its translator's slot specs with its own GCN analysis; here a line carries the
 * descriptors BY SLOT (CTEX texture slot, CVTX vertex buffer slot) and tools/aot (ApplyContract) finds the slots on its
 * own translation's layout. Differences: no MSAA (the port draws single-sampled), no embedded EBOOT programs (the tool
 * finds code only in the WADs), the colour targets by the export formats and the material's class (opaque: the sRGB
 * scene target, translucent: UNORM; pass code: both), as the console's own recipe book shows them (A274). */
#include "contrato.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace Contrato {
namespace {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s32 = int32_t;
using s64 = int64_t;

struct Reader {
    const u8* data;
    size_t size;
    void Range(size_t p, size_t n, size_t end) const {
        if (end > size || p > end || n > end - p) throw std::runtime_error("faixa fora do registro");
    }
    template <class T> T Read(size_t p) const {
        Range(p, sizeof(T), size);
        T v;
        std::memcpy(&v, data + p, sizeof(T));
        return v;
    }
    size_t Relative(size_t p, size_t begin, size_t end) const {
        const s64 target = s64(p) + Read<s32>(p);
        if (target < s64(begin) || target >= s64(end)) throw std::runtime_error("referencia relativa fora do registro");
        return size_t(target);
    }
    std::string Text(size_t p, size_t n) const {
        Range(p, n, size);
        const char* t = reinterpret_cast<const char*>(data + p);
        return {t, strnlen(t, n)};
    }
};

struct Image {
    u8 type = 9, dfmt = 14, nfmt = 7;
    bool degamma = false, unnorm = false;
    u16 source = 0xffff; /* analysis only (CONTRATO_ORIGEM): the texture semantic and where the image came from */
    char origin = 'd';    /* m material, v pass view, d default */
    auto operator<=>(const Image&) const = default;
};
const bool g_origin = std::getenv("CONTRATO_ORIGEM") != nullptr;
Image ApiFormat(u32 api) {
    Image i;
    i.dfmt = u8(api & 63), i.nfmt = u8(api >> 8 & 15);
    return i;
}
constexpr u32 NullWord = 0x77200; /* the engine's null V# word 3: 32_32_32_32 float, (0, 0, 0, 1) */
u32 BufferFormat(u32 api) { return api ? ((api & 15) << 15) | ((api >> 8 & 7) << 12) | (api >> 12 & 0xfff) : NullWord; }

/* a linked shader (stage header, then the code): our code hash (FNV-1a of the code words up to s_endpgm, as the
 * console's g_where and tools/aot ScanWads) and the header bytes (registers, usage, semantics) */
struct Shader {
    u64 hash = 0;
    u32 stage = 0;
    std::vector<u8> header;
    u32 Reg(u32 i) const {
        u32 v = 0;
        if (16 + i * 4 + 4 <= header.size()) std::memcpy(&v, header.data() + 16 + i * 4, 4);
        return v;
    }
};
Shader Header(const Reader& f, size_t p, u32 stage, size_t end) {
    const size_t fixed = stage == 0 ? 60 : 40;
    f.Range(p, fixed, end);
    const size_t code = p + f.Read<u32>(p + 8), count = f.data[p + 3];
    const size_t n = fixed + count * 4 + (stage == 0 ? size_t(f.data[p + 56]) * 2 : size_t(f.data[p + 36]) * 4 + size_t(f.data[p + 37]) * 2);
    f.Range(p, n, end);
    if (f.Read<u32>(p + 12) != 0xffffffffu || ((n + 3) & ~size_t(3)) != code - p) throw std::runtime_error("cabecalho de shader ligado invalido");
    f.Range(code, 8, end);
    const size_t footer = code + (u64(f.Read<u32>(code + 4)) + 1) * 8;
    f.Range(footer, 28, end);
    if (std::memcmp(f.data + footer, "OrbShdr\x07", 8) || ((f.Read<u32>(footer + 8) >> 2) & 15) != stage)
        throw std::runtime_error("estagio do shader ligado diferente");
    Shader s;
    s.stage = stage;
    s.header.assign(f.data + p, f.data + p + n);
    u64 fnv = 1469598103934665603ull;
    for (size_t w = 0; w < 16384 && code + w * 4 + 4 <= f.size; w++) {
        u32 x;
        std::memcpy(&x, f.data + code + w * 4, 4);
        fnv = (fnv ^ x) * 1099511628211ull;
        if (x == 0xbf810000u) break;
    }
    s.hash = fnv;
    return s;
}

/* ---- the EBOOT ---------------------------------------------------------------------------------------------------- */
size_t Rva(const Reader& f, u64 address, size_t size = 1) {
    const size_t elf = f.Read<u32>(0) == 0x1d3d154fu ? 32 + size_t(f.Read<u16>(24)) * 32 : 0;
    if (f.Read<u32>(elf) != 0x464c457fu) throw std::runtime_error("EBOOT em formato desconhecido");
    const u64 ph = elf + f.Read<u64>(elf + 32);
    for (u32 i = 0; i < f.Read<u16>(elf + 56); ++i) {
        const u64 p = ph + i * 56, va = f.Read<u64>(p + 16), bytes = f.Read<u64>(p + 32);
        if (f.Read<u32>(p) != 1 || va > address || address - va > bytes || size > bytes - (address - va)) continue;
        size_t offset = f.Read<u64>(p + 8);
        if (elf)
            for (u32 n = 0; n < f.Read<u16>(24); ++n) {
                const size_t entry = 32 + n * 32;
                const u64 flags = f.Read<u64>(entry);
                if ((flags & 0x800) && (flags >> 20 & 0xfff) == i) {
                    if (flags & 10 || f.Read<u64>(entry + 16) < bytes) throw std::runtime_error("segmento do EBOOT comprimido/cifrado");
                    offset = f.Read<u64>(entry + 8);
                    break;
                }
            }
        f.Range(offset + address - va, size, f.size);
        return offset + address - va;
    }
    throw std::runtime_error("endereco fora do EBOOT");
}
struct View {
    u32 semantic;
    Image image;
    bool fixed_type;
    std::string condition;
};
struct Eboot {
    bool ok = false;
    std::array<u32, 24> vertex_formats{};
    std::array<u8, 49> semantic_types{};
    std::vector<View> views;
} g_eboot;
const View* ViewOf(u32 semantic) {
    for (const auto& v : g_eboot.views)
        if (v.semantic == semantic) return &v;
    return nullptr;
}

/* ---- the WADs ----------------------------------------------------------------------------------------------------- */
std::mutex g_lock;
std::vector<Shader> g_shaders;            /* by first appearance */
std::unordered_map<u64, int> g_shader_of; /* code hash -> g_shaders index */
int Intern(Shader&& s) {
    auto [it, fresh] = g_shader_of.emplace(s.hash, int(g_shaders.size()));
    if (fresh) g_shaders.push_back(std::move(s));
    return it->second;
}
struct Tech {
    u32 key = 0;
    u64 perm = 0;
    std::vector<std::array<u32, 3>> vertex; /* slot, source (stream), V# word 3 */
    std::vector<std::array<u32, 2>> textures; /* sampler slot, source (texture semantic) */
    int vs = -1, ps = -1;
};
struct Material {
    u32 flags = 0;
    std::array<u8, 6> blend{0xff, 0xff, 1, 1, 0, 0};
    std::vector<std::pair<u32, std::vector<std::pair<u32, std::string>>>> layers; /* technique key, (semantic, texture) */
    bool PassShader() const { return flags & 0x1000; }
    bool Translucent() const { return (flags & 0x8000) || blend[0] != 0xff; }
};
using Streams = std::vector<u32>; /* the stream sources a mesh supplies (the strides do not reach the specialization) */

u32 TextureFormat(const Reader& f, size_t dds) {
    const u32 flags = f.Read<u32>(dds + 0x4c), fourcc = f.Read<u32>(dds + 0x50);
    const u32 bits = f.Read<u32>(dds + 0x54), alpha = f.Read<u32>(dds + 0x64);
    u32 kind = 0;
    if (flags & 4) {
        if (fourcc == 0x31545844) kind = 1;
        if (fourcc == 0x32545844 || fourcc == 0x33545844) kind = 2;
        if (fourcc == 0x34545844 || fourcc == 0x35545844) kind = 3;
    } else if (bits == 8) kind = (flags >> 6 & 1) + 5;
    else if (bits == 32) kind = 4;
    else if (bits == 16) {
        if (flags & 0x40) kind = alpha == 0 ? 10 : alpha == 0xf000 ? 9 : alpha == 0x8000 ? 8 : 0;
        else if (flags & 1) kind = alpha == 0xff || alpha == 0xff00 ? 7 : 11;
        else if (flags == 0x20000) kind = 11;
    }
    static constexpr std::array<u32, 12> formats{0, 0xfac023, 0xfac024, 0xfac025, 0xf2e00a, 0x800001, 0x324001, 0xb24003, 0x9f5012, 0x9f5013, 0x3ac010, 0x924002};
    if (!kind) throw std::runtime_error("formato DDS desconhecido");
    return formats[kind];
}
Tech Technique(const Reader& f, size_t base, size_t begin, size_t end) {
    f.Range(base, 0x8c, end);
    Tech t;
    t.key = f.Read<u32>(base + 0x14), t.perm = f.Read<u64>(base + 0x20);
    static constexpr std::array<std::array<u32, 3>, 6> lists{{{0, 0x64, 0x3a}, {1, 0x68, 0x3c}, {1, 0x6c, 0x3e}, {1, 0x70, 0x40}, {1, 0x74, 0x42}, {2, 0x78, 0x44}}};
    for (const auto& [kind, offset, count_offset] : lists) {
        const u32 count = f.Read<u16>(base + count_offset);
        const size_t list = count ? f.Relative(base + offset, begin, end) : 0;
        f.Range(list, size_t(count) * 4, count ? end : f.size);
        for (u32 i = 0; i < count; ++i) {
            const u32 word = f.Read<u32>(list + i * 4), slot = (word >> 9) & 511, source = (word >> 20) & 2047;
            if (kind == 0) {
                const u32 format = (word >> 2) & 127, components = (word & 3) + 1;
                if (format < 1 || format > 6 || slot >= 16) throw std::runtime_error("formato ou slot de vertice desconhecido");
                t.vertex.push_back({slot, source, BufferFormat(g_eboot.vertex_formats[(format - 1) * 4 + components - 1])});
            } else if (kind == 2) t.textures.push_back({slot, source});
        }
    }
    std::lock_guard<std::mutex> guard(g_lock);
    if (f.Read<s32>(base + 0x84)) t.vs = Intern(Header(f, f.Relative(base + 0x84, begin, end), 1, end));
    if (f.Read<s32>(base + 0x88)) t.ps = Intern(Header(f, f.Relative(base + 0x88, begin, end), 0, end));
    return t;
}
std::vector<std::pair<u32, Streams>> Geometry(const Reader& f, size_t base, size_t end) {
    std::vector<std::pair<u32, Streams>> meshes; /* material index in the model, streams */
    f.Range(base, 0x18, end);
    const u32 count = f.Read<u16>(base + 8);
    f.Range(base + 0x18, size_t(count) * 4, end);
    for (u32 g = 0; g < count; ++g) {
        const size_t group = base + f.Read<u32>(base + 0x18 + g * 4);
        f.Range(group, 4, end);
        f.Range(group + 4, size_t(f.data[group + 2]) * 4, end);
        for (u32 l = 0; l < f.data[group + 2]; ++l) {
            const size_t lod = group + f.Read<u32>(group + 4 + l * 4);
            f.Range(lod, 0x14, end);
            const u32 parts = f.Read<u16>(lod + 4);
            const size_t table = f.Relative(lod + 0x10, base, end);
            f.Range(table, size_t(parts) * 4, end);
            for (u32 p = 0; p < parts; ++p) {
                const size_t part = f.Relative(table + p * 4, base, end);
                if ((f.Read<u32>(part) & 0xfff00ff) != 0x17) continue;
                f.Range(part, 0x20, end);
                const u32 in_part = f.Read<u32>(part + 0x10);
                const size_t start = part + f.Read<u64>(part + 0x18);
                f.Range(start, size_t(in_part) * 0x24, end);
                for (u32 m = 0; m < in_part; ++m) {
                    const size_t mesh = start + m * 0x24;
                    const u32 streams = f.Read<u16>(mesh);
                    const size_t first = streams ? f.Relative(mesh + 0x14, base, end) : 0;
                    f.Range(first, size_t(streams) * 12, streams ? end : f.size);
                    auto& entry = meshes.emplace_back(f.Read<u16>(part + 8), Streams{});
                    for (u32 s = 0; s < streams; ++s) entry.second.push_back(f.data[first + s * 12 + 5]);
                    std::sort(entry.second.begin(), entry.second.end());
                }
            }
        }
    }
    return meshes;
}

/* ---- configurations --------------------------------------------------------------------------------------------- */
struct VsJob {
    int vs;
    std::array<u32, 16> words;
    bool rect;
    auto operator<=>(const VsJob&) const = default;
};
struct PsJob {
    int ps;
    std::vector<std::pair<u32, Image>> images; /* by sampler slot */
    int cls;                                    /* 0 opaque material, 1 translucent material, 2 pass code */
    auto operator<=>(const PsJob&) const = default;
};
struct Stats {
    u64 wads = 0, records = 0, failed = 0, techs = 0, materials = 0, textures = 0, meshes = 0;
    u64 programs = 0, packed = 0, no_target = 0, setup_failed = 0, pass_techs = 0;
    std::map<std::string, u64> why;
} g_stats;

std::set<Streams> g_layouts; /* every mesh stream set of the game (pass-only techniques draw every mesh) */
struct PassTech {
    int vs, ps;
    std::vector<std::array<u32, 3>> vertex;
    std::vector<std::array<u32, 2>> textures;
    auto operator<=>(const PassTech&) const = default;
};
std::set<PassTech> g_pass_techs;
std::unordered_set<std::string> g_lines_seen;
std::vector<std::string> g_lines;

/* SPI_PS_INPUT_CNTL: the pixel interpolants matched against the vertex exports (theirs, unchanged) */
std::vector<u32> PixelInputs(const std::vector<u8>& pixel, const std::vector<u8>& vertex) {
    std::map<u32, u32> exports;
    if (!vertex.empty()) {
        const size_t first = 40 + size_t(vertex[3]) * 4 + size_t(vertex[36]) * 4;
        for (u32 i = 0; i < vertex[37]; ++i) exports[vertex[first + i * 2]] = vertex[first + i * 2 + 1];
    }
    std::vector<u32> result;
    const size_t first = 60 + size_t(pixel[3]) * 4;
    for (u32 i = 0; i < pixel[56]; ++i) {
        const u32 semantic = pixel[first + i * 2] | pixel[first + i * 2 + 1] << 8;
        if (semantic & 0xe000) throw std::runtime_error("semanticas de pixel empacotadas");
        const auto found = exports.find(semantic & 255);
        if (found != exports.end() && found->second & 0xc0) throw std::runtime_error("exportacoes de vertice empacotadas");
        u32 offset = found != exports.end() ? found->second & 31 : 32;
        if (semantic & 0x1000) offset |= 32;
        result.push_back(offset | (semantic & 0x700));
    }
    return result;
}
/* the fetch shader the engine builds for a vertex program from its vertex semantics (theirs, unchanged) */
std::vector<u32> GenerateFetch(const std::vector<u8>& header, u32 rsrc1, u32 rsrc2) {
    const u32 base = ((rsrc2 >> 1 & 31) + 3) & ~3u, total = ((rsrc1 >> 6 & 15) + 1) * 8, chunk = std::max(1u, (total - std::min(base, total)) / 4);
    std::vector<u32> code;
    const u32 count = header[36], first = 40 + header[3] * 4;
    for (u32 begin = 0; begin < count; begin += chunk) {
        const u32 end = std::min(count, begin + chunk);
        for (u32 k = begin; k < end; ++k) code.push_back(0xC0800300u | (base + 4 * (k - begin)) << 15 | header[first + k * 4] * 4);
        code.push_back(0xBF8C007Fu);
        for (u32 k = begin; k < end; ++k)
            code.push_back(0xE0002000u | ((header[first + k * 4 + 2] - 1u) & 3) << 18),
                code.push_back(0x80000000u | (base / 4 + k - begin) << 16 | header[first + k * 4 + 1] << 8);
    }
    code.push_back(0xBF8C0000u), code.push_back(0xBE802000u);
    return code;
}

/* the colour targets a pixel program draws to: per bound MRT the CB format and the PS's export format for it, as the
 * console's recipe book has them (A274, 3170 programs met in play):
 *   one MRT exporting 4: the sRGB scene target (2386), UNORM (75); translucent materials also with a second UNORM
 *     target bound that the PS does not export to (55); pass code also with no colour target at all (depth only, 24)
 *     and into a 16_16 float target (5)
 *   one MRT exporting 9: sRGB (pass code: also 32 float, 4/7)
 *   two MRTs: UNORM both (620), sRGB both (2); material draws also with MRT 0 alone, in their class's format (48) */
struct TargetSet {
    std::string col;
    u64 targets = 0;
};
std::vector<TargetSet> Targets(u32 col_format, int cls) {
    std::vector<u32> cbs;
    for (u32 cb = 0; cb < 8; cb++)
        if (col_format >> (4 * cb) & 15) cbs.push_back(cb);
    if (cbs.empty()) return {TargetSet{}};
    struct F {
        u32 cb, dfmt, nfmt, exp;
    };
    std::vector<std::vector<F>> choice; /* per alternative, per bound MRT */
    const auto exp = [&](u32 cb) { return col_format >> (4 * cb) & 15; };
    bool depth_only = false;
    if (cbs.size() == 1 && exp(cbs[0]) == 4) {
        const u32 cb = cbs[0];
        if (cls != 1) choice.push_back({{cb, 10, 9, 4}});
        if (cls != 0) choice.push_back({{cb, 10, 0, 4}});
        if (cls == 1 && cb == 0) choice.push_back({{0, 10, 0, 4}, {1, 10, 0, 0}});
        if (cls == 2) choice.push_back({{cb, 5, 7, 4}}), depth_only = true;
    } else if (cbs.size() == 1 && exp(cbs[0]) == 9) {
        choice.push_back({{cbs[0], 10, 9, 9}});
        if (cls == 2) choice.push_back({{cbs[0], 4, 7, 9}});
    } else {
        bool all4 = true;
        for (u32 cb : cbs) all4 &= exp(cb) == 4;
        if (!all4) return {};
        std::vector<F> unorm, srgb;
        for (u32 cb : cbs) unorm.push_back({cb, 10, 0, 4}), srgb.push_back({cb, 10, 9, 4});
        choice.push_back(unorm);
        if (cls == 2) choice.push_back(srgb);
        /* material draws with MRT 0 bound alone (the other exports go nowhere): its class's scene format (A274: 48
         * met in play, translucent UNORM 38, opaque sRGB 10) */
        if (cls != 2 && cbs[0] == 0) choice.push_back({{0, 10, cls == 1 ? 0u : 9u, 4}});
    }
    std::vector<TargetSet> out;
    for (const auto& c : choice) {
        TargetSet t;
        for (const F& f : c) {
            const char* sw = f.dfmt == 10 ? "6547" : f.dfmt == 5 ? "5400" : "4000";
            char b[48];
            std::snprintf(b, sizeof(b), "%s%u:%u/%u/0/%u/%s", t.col.empty() ? "" : " ", f.cb, f.dfmt, f.nfmt, f.exp, sw);
            t.col += b;
            t.targets ^= u64((f.dfmt << 8) | (f.nfmt << 4) | f.exp) << (f.cb * 8);
        }
        out.push_back(t);
    }
    if (depth_only) out.push_back(TargetSet{});
    return out;
}

void Emit(const VsJob& v, const PsJob& p, const char* path) {
    const Shader& vs = g_shaders[size_t(v.vs)];
    const Shader& ps = g_shaders[size_t(p.ps)];
    std::vector<u32> inputs;
    try {
        inputs = PixelInputs(ps.header, vs.header);
    } catch (const std::exception& e) {
        g_stats.packed++;
        return;
    }
    const auto targets = Targets(ps.Reg(3), p.cls);
    if (targets.empty()) {
        g_stats.no_target++;
        return;
    }
    std::string tail;
    char b[64];
    tail += "\tPSIN";
    for (u32 x : inputs) std::snprintf(b, sizeof(b), " %x", x), tail += b;
    std::string ctex = "\tCTEX";
    for (const auto& [slot, im] : p.images) {
        std::snprintf(b, sizeof(b), " %u:%u/%u/%u/%u", slot, im.type, im.dfmt, im.nfmt, unsigned(im.degamma) | unsigned(im.unnorm) << 1), ctex += b;
        if (g_origin) std::snprintf(b, sizeof(b), "/%u%c", im.source, im.origin), ctex += b;
    }
    std::string cvtx = "\tCVTX";
    std::string fetch = "\tRFETCH";
    if (vs.header.size() > 37 && vs.header[36]) {
        for (u32 slot = 0; slot < 16; slot++)
            if (v.words[slot] != NullWord) std::snprintf(b, sizeof(b), " %u:%x", slot, v.words[slot]), cvtx += b;
        for (u32 w : GenerateFetch(vs.header, vs.Reg(0), vs.Reg(1))) std::snprintf(b, sizeof(b), " %x", w), fetch += b;
    }
    for (const auto& t : targets) {
        char head[160];
        std::snprintf(head, sizeof(head), "%016llx\t%016llx\t%016llx\t%u", (unsigned long long)vs.hash, (unsigned long long)ps.hash,
                      (unsigned long long)t.targets, unsigned(v.rect));
        std::string body = std::string(head) + tail + "\tCOL " + t.col + ctex + cvtx + fetch;
        if (!g_lines_seen.insert(body).second) continue;
        u64 h = 1469598103934665603ull;
        for (char c : body) h = (h ^ u8(c)) * 1099511628211ull;
        const size_t tab = body.find('\t', body.find('\t', body.find('\t', body.find('\t') + 1) + 1) + 1); /* after rect */
        std::snprintf(b, sizeof(b), "\tC%016llx\t3fff\t3fff", (unsigned long long)h);
        g_lines.push_back("0\t" + body.substr(0, tab) + b + body.substr(tab) + "\tCPATH " + path + " " + std::to_string(p.cls));
        g_stats.programs++;
    }
}

/* the vertex job of a technique: the streams a mesh supplies on their V# words, the others on the null V#; without a
 * mesh every stream bound */
VsJob VertexJob(const Tech& t, const Streams* streams) {
    VsJob j{t.vs, {}, false};
    j.words.fill(NullWord);
    for (const auto& [slot, source, word] : t.vertex) {
        if (streams && !std::binary_search(streams->begin(), streams->end(), source)) continue;
        j.words[slot] = word;
    }
    return j;
}
/* the rect twin of a program with no vertex semantics (pass code draws a RectList) */
std::vector<VsJob> WithRect(VsJob j) {
    std::vector<VsJob> out{j};
    const auto& h = g_shaders[size_t(j.vs)].header;
    if (h.size() > 36 && h[36] == 0) j.rect = true, out.push_back(j);
    return out;
}
/* the pixel jobs of a technique: pass views for pass semantics, else the material's texture (no material: the
 * semantic's default 2D, cube or volume); the conditional pass views (fog) off as well, for the job-flag permutations */
std::vector<PsJob> PixelJobs(const Tech& t, const std::map<u32, Image>* material, int cls) {
    Image fallback = ApiFormat(0xfac00a);
    PsJob job{t.ps, {}, cls};
    std::vector<u32> conditional;
    for (const auto& [slot, source] : t.textures) {
        if (slot >= 32) throw std::runtime_error("slot de textura fora da tabela");
        const View* view = ViewOf(source);
        Image image = view ? view->image : fallback;
        if (!view && source < g_eboot.semantic_types.size()) image.type = g_eboot.semantic_types[source];
        if (material && !view) {
            const auto found = material->find(source);
            if (found == material->end()) continue;
            image = found->second;
        }
        if (g_origin) image.source = u16(source), image.origin = view ? 'v' : material ? 'm' : 'd';
        auto it = std::find_if(job.images.begin(), job.images.end(), [&](const auto& x) { return x.first == slot; });
        if (it != job.images.end()) it->second = image;
        else job.images.emplace_back(slot, image);
        if (material && t.perm != ~u64{} && (t.perm & 4) && view && !view->condition.empty()) conditional.push_back(slot);
    }
    std::sort(job.images.begin(), job.images.end());
    std::vector<PsJob> out{job};
    if (!conditional.empty()) {
        PsJob off = job;
        for (auto& [slot, image] : off.images)
            if (std::find(conditional.begin(), conditional.end(), slot) != conditional.end()) image = fallback;
        out.push_back(off);
    }
    return out;
}

/* pass code binds its generic slots (GenericSampler0-6, EffectSampler0) at draw time, the sRGB decode and unnormalized
 * coordinates its own choice: A274, 50 pass programs met in play with such slots, 43 with every one in the same mode
 * (none 22, degamma 14, degamma and unnormalized 7). The job as it is, and both modes on all of them */
bool GenericSemantic(u32 source) { return source == 24 || (source >= 31 && source <= 37); }
std::vector<PsJob> PassModes(std::vector<PsJob> jobs, const Tech& t) {
    std::vector<u32> generic;
    for (const auto& [slot, source] : t.textures)
        if (GenericSemantic(source) && !ViewOf(source)) generic.push_back(slot);
    if (generic.empty()) return jobs;
    const size_t n = jobs.size();
    for (size_t i = 0; i < n; i++)
        for (const bool unnorm : {false, true}) {
            PsJob j = jobs[i];
            for (auto& [slot, image] : j.images)
                if (std::find(generic.begin(), generic.end(), slot) != generic.end()) image.degamma = true, image.unnorm = unnorm;
            jobs.push_back(j);
        }
    return jobs;
}

void Contract(std::vector<Tech>& techs, std::vector<Material>& materials, std::unordered_map<std::string, Image>& textures,
              std::vector<std::vector<Streams>>& geometry, std::vector<std::array<u32, 3>>& edges) {
    std::unordered_map<u32, std::vector<size_t>> families;
    std::unordered_map<u32, u8> family_perms;
    for (size_t i = 0; i < techs.size(); ++i) {
        families[techs[i].key].push_back(i);
        if (techs[i].perm == 0) family_perms[techs[i].key] |= 1;
        else if (techs[i].perm == 2) family_perms[techs[i].key] |= 2;
    }
    /* material draws select bit 1 (dynamic shadow) and bit 2 (render job flag): odd permutations are never chosen, nor
     * the base fallback (~0) once a family has both 0 and 2 */
    const auto skip = [&](const Tech& r) { return r.perm == ~u64{} ? (family_perms[r.key] & 3) == 3 : (r.perm & 1) != 0; };
    std::unordered_set<u32> material_keys;
    for (const auto& m : materials)
        if (!m.PassShader())
            for (const auto& l : m.layers) material_keys.insert(l.first);
    /* each material layer's images by texture semantic */
    std::vector<std::vector<std::optional<std::map<u32, Image>>>> layer_images(materials.size());
    for (size_t mi = 0; mi < materials.size(); ++mi) {
        const auto& m = materials[mi];
        for (const auto& [key, list] : m.layers) {
            std::optional<std::map<u32, Image>> images;
            if (!m.PassShader()) {
                images.emplace();
                /* flipbook layers (several textures on one semantic) are sampled without their degamma flag (GOW3rehooked's
                 * note; A274: BAS150's lightning, 20 frames on DiffuseMapSampler, met in play without it) */
                std::map<u32, int> per_semantic;
                for (const auto& [semantic, name] : list) per_semantic[semantic]++;
                for (const auto& [semantic, name] : list) {
                    const auto found = textures.find(name);
                    if (found == textures.end()) {
                        g_stats.why["textura do material fora do WAD"]++;
                        images.reset();
                        break;
                    }
                    Image image = found->second;
                    image.unnorm = false;
                    if (per_semantic[semantic] > 1) image.degamma = false;
                    if (m.flags & 0x40) image.degamma = true; /* bit 0x40: every texture degamma'd */
                    (*images)[semantic] = image;
                }
            }
            layer_images[mi].push_back(std::move(images));
        }
    }
    /* model meshes: the mesh's streams with the material's textures, for every layer technique (exact pairs) */
    std::set<size_t> reached;
    std::set<std::pair<size_t, size_t>> material_reached; /* (material, layer) with a mesh */
    for (const auto& [g, mesh, mi] : edges) {
        if (g >= geometry.size() || mesh >= geometry[g].size() || mi >= materials.size()) continue;
        const Streams& streams = geometry[g][mesh];
        const auto& m = materials[mi];
        for (size_t li = 0; li < m.layers.size(); ++li) {
            for (const size_t index : families[m.layers[li].first]) {
                const Tech& t = techs[index];
                if (t.vs < 0 || (!m.PassShader() && skip(t))) continue;
                reached.insert(index);
                if (t.ps < 0 || m.PassShader() || !layer_images[mi][li]) continue;
                material_reached.insert({mi, li});
                VsJob vj = VertexJob(t, &streams);
                std::vector<VsJob> vjs = WithRect(vj);
                /* the same technique on a mesh without the skinning streams (blend weights 8, indices 10): A274, 40 of
                 * the vertex declarations met in play the edges did not give (a skinned mesh's material on a rigid one) */
                {
                    VsJob rigid = vj;
                    for (const auto& [slot, source, word] : t.vertex)
                        if (source == 8 || source == 10) rigid.words[slot] = NullWord;
                    if (rigid.words != vj.words)
                        for (const auto& r : WithRect(rigid)) vjs.push_back(r);
                }
                if (m.flags & 0x40) { /* TextFX glyphs: a fixed declaration */
                    VsJob glyph = vj;
                    glyph.words.fill(NullWord);
                    const auto format_word = [](u32 kind, u32 components) {
                        const u32 api = g_eboot.vertex_formats[(kind - 1) * 4 + components - 1];
                        return api ? (api & 15) << 15 | (api >> 8 & 7) << 12 | (api >> 12 & 4095) : NullWord;
                    };
                    for (const auto& [slot, count] : std::array<std::pair<u32, u32>, 5>{{{0, 2}, {1, 3}, {2, 2}, {3, 2}, {12, 3}}})
                        glyph.words[slot] = format_word(2, count);
                    vjs.push_back(glyph);
                }
                for (const auto& pj : PixelJobs(t, &*layer_images[mi][li], m.Translucent() ? 1 : 0))
                    for (const auto& v : vjs) Emit(v, pj, "malha");
            }
        }
    }
    /* material layers no mesh of this WAD draws: the technique's own declaration */
    for (size_t mi = 0; mi < materials.size(); ++mi) {
        const auto& m = materials[mi];
        if (m.PassShader()) continue;
        for (size_t li = 0; li < m.layers.size(); ++li) {
            if (!layer_images[mi][li] || material_reached.count({mi, li})) continue;
            for (const size_t index : families[m.layers[li].first]) {
                const Tech& t = techs[index];
                if (t.vs < 0 || t.ps < 0 || skip(t)) continue;
                for (const auto& pj : PixelJobs(t, &*layer_images[mi][li], m.Translucent() ? 1 : 0))
                    for (const auto& v : WithRect(VertexJob(t, nullptr))) Emit(v, pj, "material");
            }
        }
    }
    /* pass-only techniques (shadow, velocity, ...): every mesh stream set of the game, at the end */
    for (size_t index = 0; index < techs.size(); ++index) {
        const Tech& t = techs[index];
        if (t.vs < 0 || t.ps < 0 || material_keys.count(t.key)) continue;
        g_pass_techs.insert(PassTech{t.vs, t.ps, t.vertex, t.textures});
    }
}

/* ---- one WAD ---------------------------------------------------------------------------------------------------- */
void Scan(const Reader& f) {
    struct Group {
        std::vector<std::string> references;
        bool model = false;
    };
    std::vector<Group> groups, models;
    std::vector<std::pair<std::string, std::vector<std::pair<u32, Streams>>>> geometry;
    std::vector<std::string> material_names;
    std::vector<Tech> techs;
    std::vector<Material> materials;
    std::unordered_map<std::string, Image> textures;
    for (size_t record = 0; record + 64 <= f.size;) {
        const u32 type = f.Read<u32>(record), length = f.Read<u32>(record + 4);
        const size_t base = record + 64, bytes = type == 0 ? 0 : length, end = base + bytes;
        if (end > f.size) break;
        g_stats.records++;
        const std::string name = f.Text(record + 8, 56);
        if (type == 2) groups.emplace_back();
        if (type == 1 && !bytes && !groups.empty()) groups.back().references.push_back(name);
        if (type == 3 && !groups.empty()) {
            if (groups.back().model) models.push_back(std::move(groups.back()));
            groups.pop_back();
        }
        try {
            if (type == 0x770001 && name.rfind("dbg_", 0) != 0) {
                f.Range(base, 12, end);
                const u32 count = f.Read<u32>(base + 8);
                f.Range(base + 12, size_t(count) * 4, end);
                std::vector<Tech> list;
                for (u32 g = 0; g < count; ++g) {
                    const size_t group = base + f.Read<u32>(base + 12 + g * 4);
                    f.Range(group, 16, end);
                    const u32 entries = f.Read<u32>(group);
                    const size_t at = group + f.Read<u64>(group + 8);
                    f.Range(at, size_t(entries) * 8, end);
                    for (u32 n = 0; n < entries; ++n) list.push_back(Technique(f, group + f.Read<u64>(at + n * 8), base, end));
                }
                for (auto& t : list) techs.push_back(std::move(t));
            } else if (type == 0x560001) {
                f.Range(base, 0x58, end);
                Material m;
                m.flags = f.Read<u32>(base + 0x4c);
                size_t layer = base + 0x58;
                for (u32 n = 0; n < f.Read<u16>(base + 0x50); ++n) {
                    f.Range(layer, 0x80, end);
                    const u32 count = f.data[layer + 0x18];
                    f.Range(layer + 0x80, size_t(count) * 0x68, end);
                    auto& item = m.layers.emplace_back(f.Read<u32>(layer + 0x24), std::vector<std::pair<u32, std::string>>{});
                    for (u32 t = 0; t < count; ++t) {
                        const size_t p = layer + 0x80 + t * 0x68;
                        item.second.emplace_back(f.data[p], f.Text(p + 0x30, 56));
                    }
                    layer += 0x80 + size_t(count) * 0x68;
                }
                /* the render-state block: its entry 1 holds the blend at bytes 16-21 */
                if (f.Read<u16>(base + 0x52)) {
                    f.Range(layer, 8, end);
                    const u32 count = f.Read<u16>(layer + 2);
                    const size_t table = layer + f.Read<u16>(layer + 4);
                    f.Range(table, size_t(count) * 4, end);
                    for (u32 n = 0; n < count; ++n)
                        if (f.Read<u16>(table + n * 4) == 1) {
                            const size_t state = layer + f.Read<u16>(table + n * 4 + 2);
                            f.Range(state, 32, end);
                            std::memcpy(m.blend.data(), f.data + state + 16, m.blend.size());
                            break;
                        }
                }
                materials.push_back(std::move(m));
                material_names.push_back(name);
            } else if (type == 0x520001) {
                const u32 version = (f.Read<u32>(base) >> 16) & 0xfff;
                if (version == 1) geometry.emplace_back(name, Geometry(f, base, end));
                else if (version == 2 && !groups.empty()) groups.back().model = true;
            } else if (type == 0xd0001 && bytes >= 4 && (f.Read<u32>(base) & 255) == 7) {
                f.Range(base, 0xcc, end);
                if (f.Read<u32>(base + 0x4c) != 0x20534444) throw std::runtime_error("textura sem cabecalho DDS");
                const size_t dds = base + 0x50;
                Image image = ApiFormat(TextureFormat(f, dds));
                const u32 depth = f.Read<u32>(dds + 20);
                image.degamma = f.Read<u32>(dds + 4) & 0x10000000;
                image.type = (f.data[dds + 0x6d] & 0xfe) ? 11 : (f.data[dds + 0x6e] & 0x20) && depth ? 10 : 9;
                textures[name] = image;
            }
        } catch (const std::exception& e) {
            g_stats.failed++;
            g_stats.why[std::string("registro: ") + e.what()]++;
        }
        record = (end + 15) & ~size_t(15);
    }
    std::unordered_map<std::string, u32> material_index, geometry_index;
    for (u32 i = 0; i < material_names.size(); ++i) material_index.emplace(material_names[i], i);
    for (u32 i = 0; i < geometry.size(); ++i) geometry_index.emplace(geometry[i].first, i);
    std::vector<std::array<u32, 3>> edges;
    for (const auto& model : models) {
        std::vector<u32> order;
        for (const auto& r : model.references)
            if (const auto it = material_index.find(r); it != material_index.end()) order.push_back(it->second);
        for (const auto& r : model.references) {
            const auto found = geometry_index.find(r);
            if (found == geometry_index.end()) continue;
            const auto& meshes = geometry[found->second].second;
            for (u32 i = 0; i < meshes.size(); ++i)
                if (meshes[i].first < order.size()) edges.push_back({found->second, i, order[meshes[i].first]});
        }
    }
    std::vector<std::vector<Streams>> streams;
    for (auto& [_, meshes] : geometry) {
        auto& s = streams.emplace_back();
        for (auto& [__, mesh] : meshes) {
            g_layouts.insert(mesh);
            s.push_back(std::move(mesh));
            g_stats.meshes++;
        }
    }
    g_stats.techs += techs.size(), g_stats.materials += materials.size(), g_stats.textures += textures.size();
    Contract(techs, materials, textures, streams, edges);
}
} // namespace

bool LoadEboot(const uint8_t* data, size_t size, std::string& error) {
    try {
        const Reader e{data, size};
        if (e.Read<u32>(Rva(e, 0x3f7db0)) != 1 || e.Read<u64>(Rva(e, 0x3f7db8, 8)) != 2 || e.Read<u32>(Rva(e, 0x3f84d0)) != 2 ||
            e.Read<u64>(Rva(e, 0x3f84d8, 8)) != 4)
            throw std::runtime_error("EBOOT nao e o CUSA01623 01.02 (seletores de permutacao)");
        const size_t format_table = Rva(e, 0x3cdac0, sizeof(g_eboot.vertex_formats));
        for (u32 n = 0; n < g_eboot.vertex_formats.size(); ++n) g_eboot.vertex_formats[n] = e.Read<u32>(format_table + n * 4);
        /* render resources (0x3c42a0, 22 x 0x34) and their aliases */
        struct Resource {
            u32 alias, target, sampled, sample_log2;
            bool configured, degamma;
        };
        std::array<Resource, 22> res{};
        const size_t table = Rva(e, 0x3c42a0, 22 * 0x34), aliases = Rva(e, 0x2ebc90, 22 * 4), ms = Rva(e, 0x2ebc80, 3 * 4);
        for (u32 i = 0; i < res.size(); ++i) {
            const size_t p = table + i * 0x34;
            bool configured = false;
            for (u32 n = 0; n < 3; ++n) configured |= e.Read<u32>(ms + n * 4) == i;
            res[i] = {e.Read<u32>(aliases + i * 4), e.Read<u32>(p + 12), e.Read<u32>(p + 16), e.Read<u32>(p + 20), configured, bool(e.data[p + 0x23])};
        }
        /* texture semantics (0x3cc880, 49 x 0x4e): the pass views by name, the type each declares */
        std::unordered_map<std::string, u32> semantics;
        const size_t names = Rva(e, 0x3cc880, 49 * 0x4e);
        for (u32 i = 0; i < 49; ++i) {
            const std::string name = e.Text(names + i * 0x4e + 9, 0x4e - 9);
            if (name.empty() || !semantics.emplace(name, i).second) throw std::runtime_error("tabela de semanticas do EBOOT invalida");
            const u8 dimension = e.data[names + i * 0x4e + 2]; /* 2: 2D, 3: volume, 4: cube */
            g_eboot.semantic_types[i] = dimension == 3 ? 10 : dimension == 4 ? 11 : 9;
        }
        g_eboot.views.clear();
        const auto add_view = [&](const char* name, u32 api, u32 type, bool degamma, bool unnorm, const char* condition) {
            View v{semantics.at(name), ApiFormat(api), true, condition};
            v.image.type = u8(type), v.image.degamma = degamma, v.image.unnorm = unnorm;
            g_eboot.views.push_back(v);
        };
        /* single-sampled here: the multisampled views (type 14) are read as 2D (AmdGpu::no_msaa) */
        for (const auto& [name, id] : std::array<std::pair<const char*, u32>, 4>{{{"WhiteBuffer", 8}, {"DepthBuffer", 20}, {"RefractionMapSampler", 6}, {"ReflectionMapSampler", 13}}}) {
            const Resource& r = res[res[id].alias];
            const bool depth = id == 20, refraction = id == 6;
            add_view(name, depth ? 0x204704u : refraction ? 0xf2e00au : r.sampled, 9, !depth && (refraction || r.degamma), id == 8, "");
        }
        add_view("FogTextureSampler", 0x97770c, 10, false, false, "fog_mode == 1");
        add_view("SpatialLightingSampler", 0xfac00a, 11, false, false, "");
        g_eboot.ok = true;
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

void ScanWad(const std::string& name, const uint8_t* data, size_t size) {
    if (!g_eboot.ok) return;
    g_stats.wads++;
    try {
        Scan(Reader{data, size});
    } catch (const std::exception& e) {
        g_stats.why[name + ": " + e.what()]++;
    }
}

void Finish(std::vector<std::string>& lines) {
    /* pass-only techniques: their own declaration (every stream), then each distinct stream presence of the game's meshes */
    for (const auto& pt : g_pass_techs) {
        g_stats.pass_techs++;
        Tech t;
        t.vs = pt.vs, t.ps = pt.ps, t.vertex = pt.vertex, t.textures = pt.textures;
        std::set<VsJob> vjs;
        for (const auto& v : WithRect(VertexJob(t, nullptr))) vjs.insert(v);
        std::set<u32> masks;
        for (const auto& streams : g_layouts) {
            u32 mask = 0, bit = 0;
            for (const auto& b : t.vertex) mask |= u32(std::binary_search(streams.begin(), streams.end(), b[1])) << bit++;
            if (masks.insert(mask).second) vjs.insert(VertexJob(t, &streams));
        }
        try {
            for (const auto& pj : PassModes(PixelJobs(t, nullptr, 2), t))
                for (const auto& v : vjs) Emit(v, pj, "passe");
        } catch (const std::exception& e) {
            g_stats.setup_failed++;
        }
    }
    g_pass_techs.clear();
    lines.swap(g_lines);
    g_lines.clear();
    g_lines_seen.clear();
}

std::string Report() {
    char b[512];
    std::snprintf(b, sizeof(b),
                  "contrato: %llu WADs, %llu registros (%llu falharam), %llu tecnicas, %llu materiais, %llu texturas, %llu malhas, %zu shaders; "
                  "%llu programas (%llu tecnicas so de passe; recusados: %llu entradas empacotadas, %llu alvos desconhecidos)",
                  (unsigned long long)g_stats.wads, (unsigned long long)g_stats.records, (unsigned long long)g_stats.failed,
                  (unsigned long long)g_stats.techs, (unsigned long long)g_stats.materials, (unsigned long long)g_stats.textures,
                  (unsigned long long)g_stats.meshes, g_shaders.size(), (unsigned long long)g_stats.programs, (unsigned long long)g_stats.pass_techs,
                  (unsigned long long)g_stats.packed, (unsigned long long)g_stats.no_target);
    std::string s = b;
    int shown = 0;
    for (const auto& [why, n] : g_stats.why)
        if (shown++ < 12) s += "\n  " + std::to_string(n) + " " + why;
    return s;
}
} // namespace Contrato
