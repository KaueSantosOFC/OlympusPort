// gow3 (Switch): guest textures (T#) and samplers (S#) as OpenGL objects.
//  - layout of the mip chain as shadPS4's ImageInfo::UpdateSize (texture_cache/image_info.cpp),
//  - detiling on the CPU, a port of shadPS4's host_shaders/tiling.comp (GCN addrlib),
//  - only a reduced mip is loaded (MaxDim per side): the console has little memory left, and
//    the guest keeps every level anyway; textures beyond the budget are evicted, least recently
//    used first.
#include <glad/glad.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <list>
#include <new>
#include <unordered_map>
#include <vector>
#include "gow3_texture.h"
#include "gow3_texture_decode.h"
#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/amdgpu/tiling.h"
#include "video_core/texture_cache/tile.h"

namespace Gow3 {
namespace {

using AmdGpu::ArrayMode;
using AmdGpu::DataFormat;
using AmdGpu::NumberFormat;

uint32_t g_max_dim = 256;
uint64_t g_budget = 24ull << 20;
uint64_t g_bytes = 0;
uint64_t g_frame = 0;
uint32_t g_frame_loads = 0;
constexpr uint32_t MaxLoadsPerFrame = 48; /* the rest wait for the next frames: no long stalls */
TextureStats g_stats{};

/* ------------------------------------------------------------------------------------------
 * GCN addressing (tiling.comp)
 * ---------------------------------------------------------------------------------------- */

constexpr uint32_t MicroTileW = 8, MicroTileH = 8, PipeInterleaveBits = 8;

struct Tiling {
    uint32_t bpp;       /* bits per element (texel, or 4x4 block) */
    uint32_t micro_mode, thickness;
    bool macro;
    ArrayMode array_mode;
    uint32_t pipe_config, bank_width, bank_height, num_banks, num_bank_bits, tile_split, aspect;
    uint32_t num_pipes, num_pipe_bits, bank_swizzle;
};

inline uint32_t Bit(uint32_t v, uint32_t b) { return (v >> b) & 1; }

uint32_t PixelIndexInMicroTile(const Tiling& t, uint32_t x, uint32_t y, uint32_t z) {
    uint32_t p[9] = {};
    const uint32_t x0 = Bit(x, 0), x1 = Bit(x, 1), x2 = Bit(x, 2), y0 = Bit(y, 0), y1 = Bit(y, 1),
                   y2 = Bit(y, 2), z0 = Bit(z, 0), z1 = Bit(z, 1), z2 = Bit(z, 2);
    if (t.micro_mode == 0) { /* display */
        switch (t.bpp) {
        case 8: p[0] = x0, p[1] = x1, p[2] = x2, p[3] = y1, p[4] = y0, p[5] = y2; break;
        case 16: p[0] = x0, p[1] = x1, p[2] = x2, p[3] = y0, p[4] = y1, p[5] = y2; break;
        case 32: p[0] = x0, p[1] = x1, p[2] = y0, p[3] = x2, p[4] = y1, p[5] = y2; break;
        case 64: p[0] = x0, p[1] = y0, p[2] = x1, p[3] = x2, p[4] = y1, p[5] = y2; break;
        default: p[0] = y0, p[1] = x0, p[2] = x1, p[3] = x2, p[4] = y1, p[5] = y2; break;
        }
    } else if (t.micro_mode != 4) { /* thin, depth (rotated: not on the PS4) */
        p[0] = x0, p[1] = y0, p[2] = x1, p[3] = y1, p[4] = x2, p[5] = y2;
    } else { /* thick */
        if (t.bpp == 8 || t.bpp == 16) p[0] = x0, p[1] = y0, p[2] = x1, p[3] = y1, p[4] = z0, p[5] = z1;
        else if (t.bpp == 32) p[0] = x0, p[1] = y0, p[2] = x1, p[3] = z0, p[4] = y1, p[5] = z1;
        else p[0] = x0, p[1] = y0, p[2] = z0, p[3] = x1, p[4] = y1, p[5] = z1;
        p[6] = x2, p[7] = y2;
        if (t.thickness == 8) p[8] = z2;
    }
    uint32_t n = 0;
    for (int i = 0; i < 9; i++) n |= p[i] << i;
    return n;
}

uint32_t MicroTiledAddr(const Tiling& t, uint32_t x, uint32_t y, uint32_t slice, uint32_t pitch, uint32_t height) {
    const uint32_t tile_bytes = MicroTileW * MicroTileH * t.thickness * t.bpp / 8;
    const uint32_t slice_bytes = (pitch * height * t.thickness * t.bpp + 7) / 8;
    const uint32_t tiles_per_row = pitch / MicroTileW;
    const uint32_t slice_offset = (slice / t.thickness) * slice_bytes;
    const uint32_t tile_offset = ((y / MicroTileH) * tiles_per_row + x / MicroTileW) * tile_bytes;
    const uint32_t pixel = PixelIndexInMicroTile(t, x, y, slice);
    return slice_offset + tile_offset + pixel * t.bpp / 8;
}

bool Is3D(ArrayMode m) {
    return m == ArrayMode::Array3DTiledThin1 || m == ArrayMode::Array3DTiledThick || m == ArrayMode::Array3DTiledXThick;
}
bool Is2D(ArrayMode m) {
    return m == ArrayMode::Array2DTiledThin1 || m == ArrayMode::Array2DTiledThick || m == ArrayMode::Array2DTiledXThick;
}

uint32_t PipeFromCoord(const Tiling& t, uint32_t x, uint32_t y, uint32_t slice) {
    const uint32_t tx = x / MicroTileW, ty = y / MicroTileH;
    const uint32_t x3 = Bit(tx, 0), x4 = Bit(tx, 1), x5 = Bit(tx, 2), y3 = Bit(ty, 0), y4 = Bit(ty, 1), y5 = Bit(ty, 2);
    uint32_t p0 = 0, p1 = 0, p2 = 0;
    if (t.pipe_config == 0) {
        p0 = x3 ^ y3;
    } else if (t.pipe_config == 10) { /* P8_32x32_8x16 */
        p0 = x4 ^ y3 ^ x5, p1 = x3 ^ y4, p2 = x5 ^ y5;
    } else if (t.pipe_config == 12) { /* P8_32x32_16x16 */
        p0 = x3 ^ y3 ^ x4, p1 = x4 ^ y4, p2 = x5 ^ y5;
    }
    uint32_t pipe = p0 | (p1 << 1) | (p2 << 2);
    uint32_t swizzle = 0;
    if (Is3D(t.array_mode)) swizzle += std::max(1u, t.num_pipes / 2 - 1) * (slice / t.thickness);
    swizzle &= t.num_pipes - 1;
    return pipe ^ swizzle;
}

uint32_t BankFromCoord(const Tiling& t, uint32_t x, uint32_t y, uint32_t slice, uint32_t split_slice) {
    const uint32_t tx = x / MicroTileW / (t.bank_width * t.num_pipes), ty = y / MicroTileH / t.bank_height;
    const uint32_t x3 = Bit(tx, 0), x4 = Bit(tx, 1), x5 = Bit(tx, 2), x6 = Bit(tx, 3);
    const uint32_t y3 = Bit(ty, 0), y4 = Bit(ty, 1), y5 = Bit(ty, 2), y6 = Bit(ty, 3);
    uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    if (t.num_banks == 16) b0 = x3 ^ y6, b1 = x4 ^ y5 ^ y6, b2 = x5 ^ y4, b3 = x6 ^ y3;
    else if (t.num_banks == 8) b0 = x3 ^ y5, b1 = x4 ^ y4 ^ y5, b2 = x5 ^ y3;
    else if (t.num_banks == 4) b0 = x3 ^ y4, b1 = x4 ^ y3;
    else if (t.num_banks == 2) b0 = x3 ^ y3;
    uint32_t bank = b0 | (b1 << 1) | (b2 << 2) | (b3 << 3);
    uint32_t slice_rot = 0, split_rot = 0;
    if (Is2D(t.array_mode)) slice_rot = (t.num_banks / 2 - 1) * (slice / t.thickness);
    else if (Is3D(t.array_mode)) slice_rot = std::max(1u, t.num_pipes / 2 - 1) * (slice / t.thickness) / t.num_pipes;
    if (t.array_mode == ArrayMode::Array2DTiledThin1 || t.array_mode == ArrayMode::Array3DTiledThin1 ||
        t.array_mode == ArrayMode::ArrayPrt2DTiledThin1 || t.array_mode == ArrayMode::ArrayPrt3DTiledThin1)
        split_rot = (t.num_banks / 2 + 1) * split_slice;
    bank ^= t.bank_swizzle + slice_rot;
    bank ^= split_rot;
    return bank & (t.num_banks - 1);
}

uint32_t MacroTiledAddr(const Tiling& t, uint32_t x, uint32_t y, uint32_t slice, uint32_t pitch, uint32_t height) {
    const uint32_t micro_bytes_full = MicroTileW * MicroTileH * t.thickness * t.bpp / 8;
    uint32_t element = PixelIndexInMicroTile(t, x, y, slice) * t.bpp / 8;
    uint32_t micro_bytes = micro_bytes_full, slices_per_tile = 1, split_slice = 0;
    if (micro_bytes_full > t.tile_split && t.thickness == 1) {
        slices_per_tile = micro_bytes_full / t.tile_split;
        split_slice = element / t.tile_split;
        element %= t.tile_split;
        micro_bytes = t.tile_split;
    }
    const uint32_t mt_pitch = MicroTileW * t.bank_width * t.num_pipes * t.aspect;
    const uint32_t mt_height = MicroTileH * t.bank_height * t.num_banks / t.aspect;
    const uint32_t mt_bytes = micro_bytes * (mt_pitch / MicroTileW) * (mt_height / MicroTileH) / (t.num_pipes * t.num_banks);
    const uint32_t mt_per_row = pitch / mt_pitch;
    const uint32_t mt_offset = ((y / mt_height) * mt_per_row + x / mt_pitch) * mt_bytes;
    const uint32_t slice_bytes = mt_per_row * (height / mt_height) * mt_bytes;
    const uint32_t slice_offset = slice_bytes * (split_slice + slices_per_tile * (slice / t.thickness));
    const uint32_t tile_row = (y / MicroTileH) % t.bank_height;
    const uint32_t tile_col = ((x / MicroTileW) / t.num_pipes) % t.bank_width;
    const uint32_t tile_offset = (tile_row * t.bank_width + tile_col) * micro_bytes;
    const uint32_t total = slice_offset + mt_offset + element + tile_offset;
    if (AmdGpu::IsPrt(t.array_mode)) {
        x %= mt_pitch;
        y %= mt_height;
    }
    const uint32_t pipe = PipeFromCoord(t, x, y, slice);
    const uint32_t bank = BankFromCoord(t, x, y, slice, split_slice);
    const uint32_t interleave = total & ((1u << PipeInterleaveBits) - 1);
    const uint32_t rest = total >> PipeInterleaveBits;
    return interleave | (pipe << PipeInterleaveBits) | (bank << (PipeInterleaveBits + t.num_pipe_bits)) |
           (rest << (PipeInterleaveBits + t.num_pipe_bits + t.num_bank_bits));
}

/* ------------------------------------------------------------------------------------------
 * Formats
 * ---------------------------------------------------------------------------------------- */

struct GlFormat {
    GLenum internal = 0, format = 0, type = 0;
    bool compressed = false;
};

GlFormat FormatOf(DataFormat d, NumberFormat n, bool depth) {
    const bool srgb = n == NumberFormat::Srgb, snorm = n == NumberFormat::Snorm, flt = n == NumberFormat::Float;
    const bool uint = n == NumberFormat::Uint, sint = n == NumberFormat::Sint;
    if (depth) {
        if (d == DataFormat::Format16) return {GL_DEPTH_COMPONENT16, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT};
        return {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT};
    }
    switch (d) {
    case DataFormat::Format8:
        if (uint) return {GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE};
        return {snorm ? GLenum(GL_R8_SNORM) : GLenum(GL_R8), GL_RED, snorm ? GLenum(GL_BYTE) : GLenum(GL_UNSIGNED_BYTE)};
    case DataFormat::Format8_8:
        return {snorm ? GLenum(GL_RG8_SNORM) : GLenum(GL_RG8), GL_RG, snorm ? GLenum(GL_BYTE) : GLenum(GL_UNSIGNED_BYTE)};
    case DataFormat::Format8_8_8_8:
        if (uint) return {GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE};
        return {srgb ? GLenum(GL_SRGB8_ALPHA8) : snorm ? GLenum(GL_RGBA8_SNORM) : GLenum(GL_RGBA8), GL_RGBA,
                snorm ? GLenum(GL_BYTE) : GLenum(GL_UNSIGNED_BYTE)};
    case DataFormat::Format16:
        if (flt) return {GL_R16F, GL_RED, GL_HALF_FLOAT};
        if (uint) return {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT};
        return {snorm ? GLenum(GL_R16_SNORM) : GLenum(GL_R16), GL_RED, snorm ? GLenum(GL_SHORT) : GLenum(GL_UNSIGNED_SHORT)};
    case DataFormat::Format16_16:
        if (flt) return {GL_RG16F, GL_RG, GL_HALF_FLOAT};
        return {snorm ? GLenum(GL_RG16_SNORM) : GLenum(GL_RG16), GL_RG, snorm ? GLenum(GL_SHORT) : GLenum(GL_UNSIGNED_SHORT)};
    case DataFormat::Format16_16_16_16:
        if (flt) return {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
        return {snorm ? GLenum(GL_RGBA16_SNORM) : GLenum(GL_RGBA16), GL_RGBA, snorm ? GLenum(GL_SHORT) : GLenum(GL_UNSIGNED_SHORT)};
    case DataFormat::Format32:
        if (uint) return {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT};
        if (sint) return {GL_R32I, GL_RED_INTEGER, GL_INT};
        return {GL_R32F, GL_RED, GL_FLOAT};
    case DataFormat::Format32_32: return {GL_RG32F, GL_RG, GL_FLOAT};
    case DataFormat::Format32_32_32: return {GL_RGB32F, GL_RGB, GL_FLOAT};
    case DataFormat::Format32_32_32_32: return {GL_RGBA32F, GL_RGBA, GL_FLOAT};
    case DataFormat::Format2_10_10_10: return {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
    case DataFormat::Format10_11_11:
    case DataFormat::Format11_11_10: return {GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV};
    case DataFormat::Format5_6_5: return {GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5};
    case DataFormat::Format4_4_4_4: return {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4_REV};
    case DataFormat::Format1_5_5_5:
    case DataFormat::Format5_5_5_1: return {GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV};
    /* S3TC / RGTC / BPTC */
    case DataFormat::FormatBc1: return {srgb ? 0x8C4Du : 0x83F1u, 0, 0, true};
    case DataFormat::FormatBc2: return {srgb ? 0x8C4Eu : 0x83F2u, 0, 0, true};
    case DataFormat::FormatBc3: return {srgb ? 0x8C4Fu : 0x83F3u, 0, 0, true};
    case DataFormat::FormatBc4: return {snorm ? 0x8DBCu : 0x8DBBu, 0, 0, true};
    case DataFormat::FormatBc5: return {snorm ? 0x8DBEu : 0x8DBDu, 0, 0, true};
    case DataFormat::FormatBc6: return {snorm ? 0x8E8Eu : 0x8E8Fu, 0, 0, true};
    case DataFormat::FormatBc7: return {srgb ? 0x8E8Du : 0x8E8Cu, 0, 0, true};
    default: return {};
    }
}

GLint SwizzleGl(AmdGpu::CompSwizzle s) {
    switch (s) {
    case AmdGpu::CompSwizzle::Zero: return GL_ZERO;
    case AmdGpu::CompSwizzle::One: return GL_ONE;
    case AmdGpu::CompSwizzle::Red: return GL_RED;
    case AmdGpu::CompSwizzle::Green: return GL_GREEN;
    case AmdGpu::CompSwizzle::Blue: return GL_BLUE;
    default: return GL_ALPHA;
    }
}

/* ------------------------------------------------------------------------------------------
 * Cache
 * ---------------------------------------------------------------------------------------- */

struct Key {
    uint64_t address;
    uint64_t desc; /* format, size, levels, tiling, target */
    bool operator==(const Key& o) const { return address == o.address && desc == o.desc; }
};
struct KeyHash {
    size_t operator()(const Key& k) const { return std::hash<uint64_t>()(k.address * 0x9E3779B97F4A7C15ull ^ k.desc); }
};
struct Entry {
    GLuint texture = 0;
    uint64_t bytes = 0, last_used = 0;
    bool integer = false;
    float scale = 1.f; /* loaded size / guest size (a lower mip) */
    std::list<Key>::iterator lru;
    uint64_t span = 0;        /* guest bytes of the mip chain */
    uint64_t hash = 0;        /* of sampled guest bytes: a change reloads the texture (video frames) */
    uint64_t checked = 0;     /* frame of the last hash check */
};

/* A cheap fingerprint of guest texture memory: 256 words spread over it plus its start */
uint64_t SampleHash(uint64_t address, uint64_t span) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(uintptr_t(address));
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t step = std::max<uint64_t>(span / 256, 8) & ~uint64_t(7);
    for (uint64_t at = 0; at + 8 <= span; at += step) {
        uint64_t w;
        std::memcpy(&w, p + at, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    return h;
}
std::unordered_map<Key, Entry, KeyHash> g_cache;
std::list<Key> g_lru; /* front: most recent */

void Evict(uint64_t needed) {
    while (g_bytes + needed > g_budget && !g_lru.empty()) {
        const Key k = g_lru.back();
        auto it = g_cache.find(k);
        if (it != g_cache.end()) {
            if (it->second.last_used == g_frame) break; /* everything left is in use this frame */
            glDeleteTextures(1, &it->second.texture);
            g_bytes -= it->second.bytes;
            g_cache.erase(it);
            g_stats.evicted++;
        }
        g_lru.pop_back();
    }
}

/* counted, and the last one kept for the log: data format | number format << 8 | tiling << 16 */
void Unsupported(const AmdGpu::Image& image) {
    g_stats.unsupported++;
    g_stats.last_unsupported = uint32_t(image.GetDataFmt()) | uint32_t(image.GetNumberFmt()) << 8 |
                               uint32_t(image.tiling_index) << 16 | uint32_t(image.GetType()) << 24;
}

} // namespace
extern "C" int gow3_guest_readable(uint64_t address, uint64_t size); /* lazy_mem.c */
namespace {

bool Readable(uint64_t address, uint64_t size) {
    return address >= 0x10000 && address + size < (1ull << 40) && gow3_guest_readable(address, size);
}

} // namespace

void TextureConfigure(uint32_t max_dim, uint64_t budget_bytes) {
    g_max_dim = max_dim;
    g_budget = budget_bytes;
}

void TextureSetBudget(uint64_t budget_bytes) {
    g_budget = budget_bytes;
    Evict(0);
}

void TextureNewFrame() {
    g_frame++;
    g_frame_loads = 0;
}

TextureStats TextureGetStats() {
    TextureStats s = g_stats;
    s.bytes = g_bytes;
    s.textures = uint32_t(g_cache.size());
    return s;
}

GuestTexture LoadGuestTexture(const AmdGpu::Image& image, GLenum target, bool is_depth);

/* Out of memory while loading: the texture stays a placeholder instead of ending the game */
GuestTexture GetGuestTexture(const AmdGpu::Image& image, GLenum target, bool is_depth) {
    try {
        return LoadGuestTexture(image, target, is_depth);
    } catch (const std::bad_alloc&) {
        g_stats.out_of_memory++;
        return {};
    }
}

void (*g_log)(const char*) = nullptr;

void TextureSetLog(void (*sink)(const char*)) {
    g_log = sink;
}

/* sdmc:/switch/gow3/dump_targets: the first few 3D textures (color grading LUTs) as PPM, their
 * slices side by side, read from guest memory like the upload (works in the emulator too) */
void DumpVolume(const AmdGpu::Image& image, const std::vector<uint8_t>& data, uint32_t w, uint32_t h, uint32_t d,
                uint32_t pitch, uint32_t padded_h, AmdGpu::TileMode tile_mode) {
    static int dumped = 0;
    static const bool enabled = [] {
        FILE* flag = std::fopen("sdmc:/switch/gow3/dump_targets", "r");
        if (flag) std::fclose(flag);
        return flag != nullptr;
    }();
    if (!enabled || dumped >= 4) return;
    dumped++;
    char path[96];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/tex3d_%llx.ppm", (unsigned long long)image.Address());
    if (FILE* f = std::fopen(path, "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", w * d, h);
        std::vector<uint8_t> row(size_t(w) * d * 3);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t z = 0; z < d; z++)
                for (uint32_t x = 0; x < w; x++)
                    std::memcpy(&row[(size_t(z) * w + x) * 3], &data[((size_t(z) * h + y) * w + x) * 4], 3);
            std::fwrite(row.data(), 1, row.size(), f);
        }
        std::fclose(f);
    }
    const auto sw = image.DstSelect();
    if (g_log) {
        const uint32_t* raw = reinterpret_cast<const uint32_t*>(&image);
        char words[96];
        std::snprintf(words, sizeof(words), "%08x %08x %08x %08x %08x %08x %08x %08x", raw[0], raw[1], raw[2], raw[3],
                      raw[4], raw[5], raw[6], raw[7]);
        char msg[384];
        std::snprintf(msg, sizeof(msg),
                      "textura 3D 0x%llx %ux%ux%u fmt %u/%u tile %u pitch %u (layout %ux%u) swizzle %u%u%u%u T# [%s] -> %s",
                      (unsigned long long)image.Address(), w, h, d, unsigned(image.GetDataFmt()),
                      unsigned(image.GetNumberFmt()), unsigned(tile_mode), image.Pitch(), pitch, padded_h,
                      unsigned(sw.r), unsigned(sw.g), unsigned(sw.b), unsigned(sw.a), words, path);
        g_log(msg);
    }
}

/* Layout and detiling of a guest T#, shared with the deko3d renderer (gow3_texture_decode.h) */
bool DecodeGuestImage(const AmdGpu::Image& image, bool layered, uint32_t max_dim, DecodedImage& out) {
    const DataFormat dfmt = image.GetDataFmt();
    const NumberFormat nfmt = image.GetNumberFmt();
    const uint32_t width = uint32_t(image.width) + 1, height = uint32_t(image.height) + 1;
    const bool volume = image.GetType() == AmdGpu::ImageType::Color3D;
    const uint32_t depth = volume ? uint32_t(image.depth) + 1 : 1;
    const uint32_t layers = volume ? 1 : image.NumLayers();
    const uint32_t levels = std::max(1u, image.NumLevels());

    /* Layout of the guest mip chain (ImageInfo::UpdateSize) */
    const bool block = AmdGpu::IsBlockCoded(dfmt);
    const uint32_t bits = AmdGpu::NumBitsPerBlock(dfmt);
    const AmdGpu::TileMode tile_mode = image.GetTileMode();
    const ArrayMode array_mode = AmdGpu::GetArrayMode(tile_mode);
    if (array_mode == ArrayMode::ArrayLinearGeneral) {
        Unsupported(image);
        return false;
    }
    struct Mip {
        uint32_t pitch, height; /* in elements */
        uint64_t offset, size;
    };
    std::vector<Mip> mips(levels);
    uint64_t total = 0;
    const uint32_t thickness = AmdGpu::GetMicroTileThickness(array_mode);
    for (uint32_t m = 0; m < levels; m++) {
        uint32_t w = image.Pitch() >> m, h = height >> m;
        if (block) w = (w + 3) / 4, h = (h + 3) / 4;
        w = std::max(w, 1u), h = std::max(h, 1u);
        uint32_t d = std::max(depth >> m, 1u);
        if (image.pow2pad) w = std::bit_ceil(w), h = std::bit_ceil(h), d = std::bit_ceil(d);
        std::tuple<uint32_t, uint32_t, size_t> sz;
        if (array_mode == ArrayMode::ArrayLinearAligned) {
            sz = VideoCore::ImageSizeLinearAligned(w, h, bits, 1);
        } else {
            d += (-d) & (thickness - 1);
            if (AmdGpu::IsMacroTiled(array_mode)) {
                if (block) { Unsupported(image); return false; } /* shadPS4 asserts this never happens */
                sz = VideoCore::ImageSizeMacroTiled(w, h, thickness, bits, 1, tile_mode, m, false);
            } else {
                sz = VideoCore::ImageSizeMicroTiled(w, h, thickness, bits, 1);
            }
        }
        mips[m] = {std::get<0>(sz), std::get<1>(sz), total, uint64_t(std::get<2>(sz)) * d * layers};
        total += mips[m].size;
    }
    if (!Readable(image.Address(), total)) return false;

    /* First level to load: the largest that fits max_dim (the console has no memory to spare) */
    uint32_t first = std::min<uint32_t>(image.base_level, levels - 1);
    while (first + 1 < levels && std::max(width >> first, height >> first) > max_dim) first++;
    const uint32_t load = std::min(levels - first, 8u);
    out.width = std::max(width >> first, 1u);
    out.height = std::max(height >> first, 1u);
    out.slices = volume ? std::max(depth >> first, 1u) : layers;
    if (std::max(out.width, out.height) > 2048) { /* one huge level with no mips: not loaded */
        g_stats.too_large++;
        Unsupported(image);
        g_stats.unsupported--;
        return false;
    }

    Tiling t{};
    t.bpp = bits;
    t.micro_mode = uint32_t(AmdGpu::GetMicroTileMode(tile_mode));
    t.thickness = thickness;
    t.macro = AmdGpu::IsMacroTiled(array_mode);
    t.array_mode = array_mode;
    if (t.macro) {
        const auto mtm = AmdGpu::CalculateMacrotileMode(tile_mode, bits, 1);
        t.pipe_config = uint32_t(AmdGpu::GetPipeConfig(tile_mode));
        t.bank_width = AmdGpu::GetBankWidth(mtm);
        t.bank_height = AmdGpu::GetBankHeight(mtm);
        t.num_banks = AmdGpu::GetNumBanks(mtm);
        t.num_bank_bits = std::bit_width(t.num_banks) - 1;
        t.tile_split = AmdGpu::CalculateTileSplit(tile_mode, array_mode, AmdGpu::MicroTileMode(t.micro_mode), bits);
        t.aspect = AmdGpu::GetMacrotileAspect(mtm);
        t.num_pipes = AmdGpu::GetPipeCount(AmdGpu::PipeConfig(t.pipe_config));
        t.num_pipe_bits = std::bit_width(t.num_pipes) - 1;
        t.bank_swizzle = image.GetBankSwizzle();
    }
    const bool linear = array_mode == ArrayMode::ArrayLinearAligned;
    const uint32_t elem = bits / 8;
    out.dfmt = dfmt;
    out.nfmt = nfmt;
    out.block = block;
    out.elem = elem;
    out.volume = volume;
    out.levels = load;
    out.scale = float(out.width) / float(width);
    out.span = total;
    out.data.resize(load);

    const uint8_t* src = reinterpret_cast<const uint8_t*>(uintptr_t(image.Address()));
    for (uint32_t i = 0; i < load; i++) {
        const uint32_t m = first + i;
        const Mip& mip = mips[m];
        const uint32_t mw = std::max(width >> m, 1u), mh = std::max(height >> m, 1u);
        const uint32_t ew = block ? (mw + 3) / 4 : mw, eh = block ? (mh + 3) / 4 : mh;
        const uint32_t slices = volume ? std::max(depth >> m, 1u) : layers;
        const uint32_t out_slices = layered ? slices : 1;
        std::vector<uint8_t>& linear_data = out.data[i];
        linear_data.resize(size_t(ew) * eh * out_slices * elem);
        for (uint32_t s = 0; s < out_slices; s++) {
            if (linear) { /* rows as they are */
                for (uint32_t y = 0; y < eh; y++)
                    std::memcpy(&linear_data[(size_t(s) * eh + y) * ew * elem],
                                src + mip.offset + (uint64_t(s) * mip.height + y) * mip.pitch * elem, size_t(ew) * elem);
                continue;
            }
            for (uint32_t y = 0; y < eh; y++) {
                for (uint32_t x = 0; x < ew; x++) {
                    const uint64_t at = mip.offset + (t.macro ? MacroTiledAddr(t, x, y, s, mip.pitch, mip.height)
                                                              : MicroTiledAddr(t, x, y, s, mip.pitch, mip.height));
                    std::memcpy(&linear_data[((size_t(s) * eh + y) * ew + x) * elem], src + at, elem);
                }
            }
        }
        if (i == 0 && volume && elem == 4 && !block)
            DumpVolume(image, linear_data, ew, eh, out_slices, mip.pitch, mip.height, tile_mode);
    }
    return true;
}

GuestTexture LoadGuestTexture(const AmdGpu::Image& image, GLenum target, bool is_depth) {
    if (!image.Valid()) return {};
    if ((target != GL_TEXTURE_2D && target != GL_TEXTURE_2D_ARRAY && target != GL_TEXTURE_3D) || image.IsGuestMsaa()) {
        Unsupported(image); /* cube maps, multisampled */
        return {};
    }
    const DataFormat dfmt = image.GetDataFmt();
    const NumberFormat nfmt = image.GetNumberFmt();
    const GlFormat fmt = FormatOf(dfmt, nfmt, is_depth);
    if (!fmt.internal) {
        Unsupported(image);
        return {};
    }
    const uint32_t width = uint32_t(image.width) + 1, height = uint32_t(image.height) + 1;
    const bool volume = image.GetType() == AmdGpu::ImageType::Color3D;
    const uint32_t layers = volume ? 1 : image.NumLayers();
    const uint32_t levels = std::max(1u, image.NumLevels());
    const uint64_t desc = uint64_t(dfmt) | uint64_t(nfmt) << 6 | uint64_t(width) << 10 | uint64_t(height) << 24 |
                          uint64_t(levels) << 38 | uint64_t(image.tiling_index) << 42 | uint64_t(layers & 0xff) << 47 |
                          uint64_t(target & 0xff) << 55 | uint64_t(is_depth) << 63;
    const Key key{image.Address(), desc};
    if (auto it = g_cache.find(key); it != g_cache.end()) {
        Entry& e = it->second;
        bool stale = false;
        if (e.checked != g_frame) { /* once a frame: the guest may have rewritten it */
            e.checked = g_frame;
            stale = SampleHash(image.Address(), e.span) != e.hash;
        }
        if (!stale || g_frame_loads >= MaxLoadsPerFrame) {
            e.last_used = g_frame;
            g_lru.splice(g_lru.begin(), g_lru, e.lru);
            return {e.texture, e.integer, e.scale};
        }
        glDeleteTextures(1, &e.texture);
        g_bytes -= e.bytes;
        g_lru.erase(e.lru);
        g_cache.erase(it);
        g_stats.reloaded++;
    }
    if (g_frame_loads >= MaxLoadsPerFrame) return {};

    static DecodedImage decoded; /* kept: reallocating megabytes per load fragments the heap */
    if (!DecodeGuestImage(image, target != GL_TEXTURE_2D, g_max_dim, decoded)) return {};
    const uint32_t gl_w = decoded.width, gl_h = decoded.height;
    const uint32_t gl_d = target == GL_TEXTURE_2D ? 1 : decoded.slices;
    const uint32_t load = decoded.levels, elem = decoded.elem;

    /* GL texture */
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < load; i++) bytes += decoded.data[i].size();
    Evict(bytes);
    g_frame_loads++;
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(target, tex);
    if (target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D)
        glTexStorage3D(target, load, fmt.internal, gl_w, gl_h, gl_d);
    else
        glTexStorage2D(target, load, fmt.internal, gl_w, gl_h);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (uint32_t i = 0; i < load; i++) {
        const std::vector<uint8_t>& linear_data = decoded.data[i];
        const uint32_t lw = std::max(gl_w >> i, 1u), lh = std::max(gl_h >> i, 1u);
        const uint32_t gl_slices = target == GL_TEXTURE_2D ? 1 : uint32_t(linear_data.size() / std::max<size_t>(1, size_t(decoded.block ? ((lw + 3) / 4) * ((lh + 3) / 4) : lw * lh) * elem));
        if (fmt.compressed) {
            const GLsizei size = GLsizei(linear_data.size() / std::max(1u, gl_slices));
            if (target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D)
                glCompressedTexSubImage3D(target, i, 0, 0, 0, lw, lh, gl_slices, fmt.internal, size * gl_slices, linear_data.data());
            else
                glCompressedTexSubImage2D(target, i, 0, 0, lw, lh, fmt.internal, size, linear_data.data());
        } else if (target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D) {
            glTexSubImage3D(target, i, 0, 0, 0, lw, lh, gl_slices, fmt.format, fmt.type, linear_data.data());
        } else {
            glTexSubImage2D(target, i, 0, 0, lw, lh, fmt.format, fmt.type, linear_data.data());
        }
    }
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, GLint(load - 1));
    const auto sw = image.DstSelect();
    const GLint swizzle[4] = {SwizzleGl(sw.r), SwizzleGl(sw.g), SwizzleGl(sw.b), SwizzleGl(sw.a)};
    if (!is_depth) glTexParameteriv(target, GL_TEXTURE_SWIZZLE_RGBA, swizzle);

    g_lru.push_front(key);
    const bool integer = fmt.format == GL_RED_INTEGER || fmt.format == GL_RGBA_INTEGER;
    g_cache[key] = Entry{tex, bytes, g_frame, integer, decoded.scale, g_lru.begin(), decoded.span,
                         SampleHash(image.Address(), decoded.span), g_frame};
    g_bytes += bytes;
    g_stats.loaded++;
    return {tex, integer, decoded.scale};
}

/* ------------------------------------------------------------------------------------------
 * Samplers
 * ---------------------------------------------------------------------------------------- */

GLuint GetSampler(const AmdGpu::Sampler& s, bool shadow, bool integer) {
    static std::unordered_map<uint64_t, GLuint> samplers;
    const uint64_t key = (s.raw0 & 0xffffffffull) ^ (s.raw1 << 30) ^ (uint64_t(shadow) << 63) ^ (uint64_t(integer) << 62);
    auto& obj = samplers[key];
    if (obj) return obj;
    glGenSamplers(1, &obj);
    auto wrap = [](AmdGpu::ClampMode m) -> GLint {
        switch (m) {
        case AmdGpu::ClampMode::Wrap: return GL_REPEAT;
        case AmdGpu::ClampMode::Mirror: return GL_MIRRORED_REPEAT;
        case AmdGpu::ClampMode::ClampBorder:
        case AmdGpu::ClampMode::ClampHalfBorder: return GL_CLAMP_TO_BORDER;
        default: return GL_CLAMP_TO_EDGE;
        }
    };
    glSamplerParameteri(obj, GL_TEXTURE_WRAP_S, wrap(s.clamp_x));
    glSamplerParameteri(obj, GL_TEXTURE_WRAP_T, wrap(s.clamp_y));
    glSamplerParameteri(obj, GL_TEXTURE_WRAP_R, wrap(s.clamp_z));
    /* integer textures are incomplete with linear filtering */
    const bool mag_linear = !integer && (s.xy_mag_filter == AmdGpu::Filter::Bilinear || s.xy_mag_filter == AmdGpu::Filter::AnisoLinear);
    const bool min_linear = !integer && (s.xy_min_filter == AmdGpu::Filter::Bilinear || s.xy_min_filter == AmdGpu::Filter::AnisoLinear);
    GLint min = min_linear ? GL_LINEAR : GL_NEAREST;
    if (s.mip_filter == AmdGpu::MipFilter::Point) min = min_linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else if (s.mip_filter == AmdGpu::MipFilter::Linear && !integer) min = min_linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    glSamplerParameteri(obj, GL_TEXTURE_MAG_FILTER, mag_linear ? GL_LINEAR : GL_NEAREST);
    glSamplerParameteri(obj, GL_TEXTURE_MIN_FILTER, min);
    if (shadow) {
        glSamplerParameteri(obj, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glSamplerParameteri(obj, GL_TEXTURE_COMPARE_FUNC, GL_NEVER + GLint(s.depth_compare_func.Value()));
    }
    if (s.border_color_type == AmdGpu::BorderColor::White) {
        const float white[4] = {1, 1, 1, 1};
        glSamplerParameterfv(obj, GL_TEXTURE_BORDER_COLOR, white);
    } else if (s.border_color_type == AmdGpu::BorderColor::OpaqueBlack) {
        const float black[4] = {0, 0, 0, 1};
        glSamplerParameterfv(obj, GL_TEXTURE_BORDER_COLOR, black);
    }
    return obj;
}

} // namespace Gow3
