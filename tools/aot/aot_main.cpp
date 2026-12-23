// Pre-loading tool (session 218, step 2): builds the console's translation cache records on the PC from the game's WADs.
//
//   gow3_aot validar <WAD dir> <hashmap.tsv> <ingredientes.tsv> <console tcache> <recipes> [max]
//
// "validar": every program the console logged (A174's ingredientes.tsv: its registers and descriptors) is laid out
// again here from the WADs alone (code and Gnmx stage headers) plus those ingredients, translated by the console's own
// PrepareProgram (host build), and compared with the record the console stored for the same key (spec and UAM module
// hashes). Local tool: what it reads and writes is derived from the game and stays on the PC.
#if defined(GOW3_AOT_CONSOLE) && !defined(GOW3_AOT_CONSOLE_IO)
#define GOW3_AOT_CONSOLE_IO /* the console's file access; alone on the PC to test it (A204) */
#endif
#if defined(GOW3_AOT_CONSOLE) && !defined(GOW3_AOT_ASYNC)
#define GOW3_AOT_ASYNC /* UAM on its own thread (A205) */
#endif
#ifdef GOW3_AOT_CONSOLE
extern "C" void gow3_sys_pin_current_thread(int core); /* gow3_dk_sys.cpp (libnx stays there: its u128 is not shadPS4's) */
extern "C" void gow3_rp_thread_done(void);          /* switch/source/precomp/alloc_wrap.cpp (A216) */
#endif
#ifndef GOW3_AOT_CONSOLE_IO
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <chrono>
#include <functional>
#include <algorithm>
#include <optional>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <deque>
#include <mutex>
#include <atomic>
#include <pthread.h>
#include <condition_variable>
#ifndef GOW3_AOT_CONSOLE
#include <malloc.h>
#endif
#include "gow3_aot.h"
#include "gow3_fx_patches.h" /* 2026-12-14: the fixed programs' salted cache key */
#include "contrato.h" /* A274: the configurations of the game's own data */
#include "../../switch/include/wadz.h" /* A306: compressed WADs on the SD card */
#ifdef __linux__
#include <sys/statvfs.h>
#endif
/* A300: free bytes of the SD card (main.c, fsFsGetFreeSpace); absent in the PC tools, which ask statvfs */
extern "C" __attribute__((weak)) long long gow3_sd_free_bytes(void);
static long long FreeBytesAt(const std::string& path) {
    if (gow3_sd_free_bytes) return gow3_sd_free_bytes();
#ifdef __linux__
    struct statvfs v;
    if (statvfs(path.c_str(), &v) == 0) return (long long)v.f_bavail * (long long)v.f_frsize;
#endif
    (void)path;
    return -1;
}
namespace Shader {
extern bool gow3_walker_tool_memory; /* xbyak_interp.cpp (A274): the SRT walker reads the tool's own memory */
size_t gow3_walker_code_blocks();     /* xbyak_interp.cpp (A274c) */
void gow3_walker_rewind();
}
namespace {
/* A274c: every translation appends its SRT walker to one generator that never shrank, and each walker got a plan: the
 * console's [Y] lost ~29 MB of heap per 1000 programs (3086 -> 1867 MB free at 41k of 97k programs; the whole list
 * would not have fit). A program needs its walkers only while it is translated, so each program holds the walkers
 * for its duration and, once the generator has grown past a few blocks, the next program waits for the ones in flight
 * and forgets them all. */
struct WalkerEpoch {
    std::mutex m;
    std::condition_variable cv;
    int active = 0;
    bool want = false;
    unsigned rewinds = 0;
} g_walker_epoch;
constexpr size_t WalkerBlocksMax = 3; /* 4 MB blocks on the console, 32 MB on the PC */
struct WalkerHold {
    WalkerHold() {
        auto& e = g_walker_epoch;
        std::unique_lock<std::mutex> lk(e.m);
        if (!e.want && Shader::gow3_walker_code_blocks() >= WalkerBlocksMax) e.want = true;
        if (e.want) {
            e.cv.wait(lk, [&] { return e.active == 0 || !e.want; });
            if (e.want) {
                Shader::gow3_walker_rewind();
                e.want = false;
                e.rewinds++;
                e.cv.notify_all();
            }
        }
        e.active++;
    }
    ~WalkerHold() {
        auto& e = g_walker_epoch;
        std::lock_guard<std::mutex> lk(e.m);
        if (--e.active == 0) e.cv.notify_all();
    }
    WalkerHold(const WalkerHold&) = delete;
    WalkerHold& operator=(const WalkerHold&) = delete;
};
} // namespace
#include <dirent.h>
#ifndef GOW3_AOT_CONSOLE
#include <spawn.h>
#include <sys/wait.h>
#endif
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif
#define XXH_INLINE_ALL
#include "xxhash.h" /* xxHash 0.8.3, BSD-2-Clause: GOW3rehooked's recipe Ids */
extern char** environ;
#include "video_core/amdgpu/gow3_msaa.h"

#if defined(GOW3_AOT_CONSOLE_IO)
#define AOT_PRINTF(...) (g_tool_log ? std::fprintf(g_tool_log, __VA_ARGS__) : std::printf(__VA_ARGS__))
#else
#define AOT_PRINTF(...) std::printf(__VA_ARGS__)
#endif
namespace {
using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;

std::vector<std::string> Split(const std::string& s, char c) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == c) out.push_back(cur), cur.clear();
        else cur += ch;
    }
    out.push_back(cur);
    return out;
}
u64 Hex(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 16); }
/* the console's progress (A204): programs tried of the total, WADs scanned of the total; false to stop */
bool (*g_progress)(int done, int total) = nullptr;
bool (*g_scan_progress)(int done, int total) = nullptr;
std::atomic<bool> g_cancelled{false}; /* the console's [+] (read by the worker threads) */
/* the tool's own messages: the console writes them to work/saida.txt (A211: several threads printing on its screen) */
FILE* g_tool_log = nullptr;
/* the console's long steps without a program count (A207): its screen and the system kept alive (HOME answered); false
 * to stop */
bool (*g_keepalive)(const char* what, int done, int total) = nullptr;
/* a file written in large pieces (A207: lines.tsv line by line in the default small buffer was tens of thousands of SD
 * writes, minutes with the screen still, and a run stopped there left it cut) */
FILE* OpenBig(const std::string& path, const char* mode) {
    FILE* f = std::fopen(path.c_str(), mode);
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
    return f;
}
int g_block_first = 0;    /* programs before the current block (the progress counts the whole run) */
int g_progress_total = 0; /* the run's programs (the console's screen) */
std::atomic<int> g_programs_done{0};                   /* programs made, the blocks done before included (A211) */
bool (*g_ui_progress)(int done, int total) = nullptr; /* the console's screen, from the thread that started the run */

/* --- the WADs, mapped ------------------------------------------------------------------------------------------ */
struct Mapped {
    const u8* data = nullptr;
    size_t size = 0;
};
std::string g_wad_dir;
std::map<std::string, Mapped> g_maps;
const Mapped& Map(const std::string& name) {
    auto it = g_maps.find(name);
    if (it != g_maps.end()) return it->second;
    Mapped m;
    const std::string path = g_wad_dir + "/" + name;
#ifdef GOW3_AOT_CONSOLE_IO
    /* the console (A204): no mmap; the whole file read (the largest WAD is 455 MB), for the scan only, dropped after
     * it (UnmapWad); a translation reads its two shaders' bytes alone (FindShader) */
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        if (WadZ* z = wadz_attach(f)) {
            /* A306: a compressed WAD (switch/source/wadz.c), unpacked whole */
            const uint64_t size = wadz_size(z);
            if (size)
                if (u8* buf = static_cast<u8*>(std::malloc(size_t(size)))) {
                    if (wadz_pread(z, buf, size_t(size), 0) == size_t(size)) m.data = buf, m.size = size_t(size);
                    else std::free(buf);
                }
            wadz_free(z);
        } else {
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (size > 0)
                if (u8* buf = static_cast<u8*>(std::malloc(size_t(size)))) {
                    if (std::fread(buf, 1, size_t(size), f) == size_t(size)) m.data = buf, m.size = size_t(size);
                    else std::free(buf);
                }
        }
        std::fclose(f);
    }
#else
    const int fd = open(path.c_str(), O_RDONLY);
    struct stat st {};
    if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0) {
        m.size = size_t(st.st_size);
        m.data = static_cast<const u8*>(mmap(nullptr, m.size, PROT_READ, MAP_PRIVATE, fd, 0));
    }
    if (fd >= 0) close(fd);
#endif
    return g_maps[name] = m;
}
#ifdef GOW3_AOT_CONSOLE_IO
void UnmapWad(const std::string& name) {
    auto it = g_maps.find(name);
    if (it == g_maps.end()) return;
    std::free(const_cast<u8*>(it->second.data));
    g_maps.erase(it);
}
/* A shader's bytes read from its WAD: its Gnmx header (up to 4 KB before the code) to the end of the footer; a few
 * kept (a translation asks for its VS and PS, then copies them) */
struct ShaderBytes {
    u64 hash = 0;
    size_t first = 0; /* file offset of data[0] */
    std::vector<u8> data;
};
thread_local ShaderBytes g_shader_bytes[4];
thread_local unsigned g_shader_bytes_next;
thread_local std::string g_open_wad_name;
thread_local FILE* g_open_wad = nullptr;
thread_local WadZ* g_open_wadz = nullptr; /* A306: the open WAD when it is compressed */
/* the thread's open WAD closed (at the end of a worker; it stayed open before A306) */
void CloseOpenWad() {
    wadz_free(g_open_wadz);
    g_open_wadz = nullptr;
    if (g_open_wad) std::fclose(g_open_wad);
    g_open_wad = nullptr;
    g_open_wad_name.clear();
}
/* n bytes at `at` of the open WAD, plain or compressed */
bool ReadOpenWad(void* dst, size_t n, size_t at) {
    if (g_open_wadz) return wadz_pread(g_open_wadz, dst, n, at) == n;
    return !std::fseek(g_open_wad, long(at), SEEK_SET) && std::fread(dst, 1, n, g_open_wad) == n;
}
thread_local unsigned g_shader_bytes_last = 99; /* the slot returned last: never the next one written (A205: a VS found in the ring,
                                     * then its PS read over it before the copy: 28 programs of 2000 translated wrong) */
const ShaderBytes* ReadShaderBytes(u64 code_hash, const std::string& wad, size_t offset) {
    for (unsigned i = 0; i < 4; i++)
        if (g_shader_bytes[i].hash == code_hash && !g_shader_bytes[i].data.empty()) return g_shader_bytes_last = i, &g_shader_bytes[i];
    if (g_open_wad_name != wad) {
        wadz_free(g_open_wadz);
        g_open_wadz = nullptr;
        if (g_open_wad) std::fclose(g_open_wad);
        g_open_wad = std::fopen((g_wad_dir + "/" + wad).c_str(), "rb");
        if (g_open_wad) g_open_wadz = wadz_attach(g_open_wad);
        g_open_wad_name = wad;
    }
    if (!g_open_wad) return nullptr;
    if ((g_shader_bytes_next & 3) == g_shader_bytes_last) g_shader_bytes_next++;
    g_shader_bytes_last = g_shader_bytes_next & 3;
    ShaderBytes& b = g_shader_bytes[g_shader_bytes_next++ & 3];
    b.hash = code_hash;
    b.first = offset >= 0x1000 ? offset - 0x1000 : 0;
    /* the code's length is in its second word: the header part and 16 bytes of code first */
    b.data.assign(offset - b.first + 16, 0);
    if (!ReadOpenWad(b.data.data(), b.data.size(), b.first)) return b.data.clear(), b.hash = 0, nullptr;
    u32 words;
    std::memcpy(&words, b.data.data() + (offset - b.first) + 4, 4);
    const size_t end = offset + (u64(words) + 1) * 8 + 28;
    if (end - offset > (8u << 20)) return b.data.clear(), b.hash = 0, nullptr;
    const size_t have = b.data.size();
    b.data.resize(end - b.first);
    if (!ReadOpenWad(b.data.data() + have, b.data.size() - have, b.first + have)) return b.data.clear(), b.hash = 0, nullptr;
    return &b;
}
#endif
u32 R32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return v;
}

/* A linked shader: its Gnmx header (GOW3rehooked's shader_catalog.cpp Header() layout) and code */
struct Usage {
    u8 kind, slot, reg, flags;
};
struct WadShader {
    bool ok = false;
    u32 stage = 0; /* 0 PS, 1 VS */
    const u8* header = nullptr;
    const u8* code = nullptr;
    size_t code_bytes = 0; /* up to the end of the OrbShdr footer */
    u32 regs[10] = {};
    std::vector<Usage> usage;
};
struct Where {
    std::string wad;
    size_t offset;
    u32 type;
};
std::unordered_map<u64, Where> g_where; /* our code hash -> its first occurrence */

WadShader FindShader(u64 code_hash) {
    WadShader s;
    auto it = g_where.find(code_hash);
    if (it == g_where.end()) return s;
#ifdef GOW3_AOT_CONSOLE_IO
    const ShaderBytes* sb = ReadShaderBytes(code_hash, it->second.wad, it->second.offset);
    if (!sb) return s;
    Mapped m; /* the same arithmetic below, on file offsets relative to sb->first */
    m.data = sb->data.data() - sb->first;
    m.size = sb->first + sb->data.size();
#else
    const Mapped& m = Map(it->second.wad);
    if (!m.data) return s;
#endif
    const size_t o = it->second.offset;
    for (size_t p = o - 4; p + 0x1000 > o && p >= 4; p -= 4) {
        if (R32(m.data + p + 12) == 0xffffffffu && p + R32(m.data + p + 8) == o) {
            s.header = m.data + p;
            break;
        }
    }
    if (!s.header) return s;
    s.stage = it->second.type;
    s.code = m.data + o;
    const size_t footer = o + (u64(R32(s.code + 4)) + 1) * 8;
    s.code_bytes = footer + 28 - o;
    const size_t fixed = s.stage == 0 ? 60 : 40;
    for (u32 i = 0; i < (s.stage == 0 ? 10u : 5u); i++) s.regs[i] = R32(s.header + 16 + i * 4);
    for (u32 i = 0; i < s.header[3]; i++) {
        const u8* u = s.header + fixed + i * 4;
        s.usage.push_back({u[0], u[1], u[2], u[3]});
    }
    s.ok = true;
    return s;
}

/* Memory the translator reads: 256-byte aligned blocks that live as long as the tool */
thread_local std::vector<std::unique_ptr<u8[]>> g_blocks; /* per thread (A211: blocks translated in parallel) */
u8* Alloc(size_t bytes) {
    g_blocks.emplace_back(new u8[bytes + 512]());
    return reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(g_blocks.back().get()) + 255) & ~uintptr_t(255));
}

/* --- descriptors ------------------------------------------------------------------------------------------------- */
/* a V# from a buffer token "stride/swz[f]/dfmt/nfmt/dst/conv/ubo" (A174 VSBUF/PSBUF) */
AmdGpu::Buffer BufferFrom(const std::string& tok) {
    AmdGpu::Buffer b{};
    const auto f = Split(tok, '/');
    if (f.size() < 7) return b;
    const u32 stride = u32(std::atoi(f[0].c_str()));
    b.base_address = 0x10000;
    b.stride = stride;
    b.swizzle_enable = f[1].size() && f[1][0] == '1';
    b.data_format = u32(std::atoi(f[2].c_str()));
    b.num_format = u32(std::atoi(f[3].c_str()));
    const std::string& d = f[4];
    if (d.size() == 4) b.dst_sel_x = d[0] - '0', b.dst_sel_y = d[1] - '0', b.dst_sel_z = d[2] - '0', b.dst_sel_w = d[3] - '0';
    const bool ubo = f[6] == "1";
    const u64 want = ubo ? 4096 : (1u << 20); /* bytes: a uniform buffer or not (UboMask: <= 64 KB) */
    b.num_records = stride ? u32(want / stride) : u32(want);
    return b;
}
/* a V# of a vertex attribute from a FETCH token "sem:dfmt/nfmt/dst/step/stN" */
AmdGpu::Buffer VertexFrom(const std::string& tok, u32& semantic) {
    AmdGpu::Buffer b{};
    const auto colon = Split(tok, ':');
    semantic = u32(std::atoi(colon[0].c_str()));
    const auto f = Split(colon.size() > 1 ? colon[1] : "", '/');
    if (f.size() < 5) return b;
    b.base_address = 0x20000;
    b.data_format = u32(std::atoi(f[0].c_str()));
    b.num_format = u32(std::atoi(f[1].c_str()));
    const std::string& d = f[2];
    if (d.size() == 4) b.dst_sel_x = d[0] - '0', b.dst_sel_y = d[1] - '0', b.dst_sel_z = d[2] - '0', b.dst_sel_w = d[3] - '0';
    b.stride = u32(std::atoi(f[4].c_str() + 2));
    b.num_records = 65536;
    return b;
}
/* a T# from an image token "view/int" (A174 VSIMG/PSIMG: GetViewType(is_array), IsInteger): the raw type found back */
AmdGpu::Image ImageFrom(const std::string& tok, bool is_array = false) {
    AmdGpu::Image t{};
    const auto f = Split(tok, '/');
    t.base_address = 0x300;
    const u32 view = f.size() ? u32(std::atoi(f[0].c_str())) : 9;
    t.type = 9;
    for (u32 type = 8; type < 16; type++) {
        t.type = type;
        if (u32(t.GetViewType(is_array)) == view) break;
    }
    t.data_format = std::getenv("AOT_TFMT") ? u32(std::atoi(std::getenv("AOT_TFMT"))) : 10; /* 8_8_8_8 */
    t.num_format = f.size() > 1 && f[1] == "1" ? 4 : (std::getenv("AOT_TNFMT") ? u32(std::atoi(std::getenv("AOT_TNFMT"))) : 0);
    t.width = 63;
    t.height = 63;
    t.dst_sel_x = 4, t.dst_sel_y = 5, t.dst_sel_z = 6, t.dst_sel_w = 7;
    if (const char* d = std::getenv("AOT_TDST"); d && std::strlen(d) == 4)
        t.dst_sel_x = d[0] - '0', t.dst_sel_y = d[1] - '0', t.dst_sel_z = d[2] - '0', t.dst_sel_w = d[3] - '0';
    t.pitch = 63;
    return t;
}

template <typename T>
void WriteSharp(std::vector<u32>& flat, const Gow3AotSharp& s, const T& value) {
    u32 w[8] = {};
    std::memcpy(w, &value, sizeof(T));
    for (u32 i = 0; i < s.dwords; i++)
        if ((s.load_mask >> i & 1) && s.offset[i] < flat.size()) flat[s.offset[i]] = w[i];
}

/* --- the registers ------------------------------------------------------------------------------------------------ */
/* A stage's user data and tables, laid out from its input usage slots (Gnm conventions): immediates in the registers
 * (or the extended user data past register 15), pointers to tables of default descriptors */
struct StageMemory {
    u32 user_data[16] = {};
};
/* A274: every default T# and S# carries its API slot (the T# in its address, the S# in its border colour pointer, neither
 * read by the translation nor the specialization), so ApplyContract finds which slot each resource of the translation is */
constexpr u64 SlotMarkBase = 0x7A0000;
void DefaultImage(u32* w, u32 slot = 0) {
    AmdGpu::Image t = ImageFrom("9/0");
    t.base_address = SlotMarkBase | (slot & 0xff);
    std::memcpy(w, &t, 32);
}
void DefaultSampler(u32* w, u32 slot) {
    w[0] = w[1] = w[2] = 0;
    w[3] = 0xA00u | (slot & 0xff);
}
/* A274: an immediate V#'s base address carries its kind and API slot (0x7B0000 | kind << 8 | slot; the address reaches
 * neither the translation nor the specialization) for the contract's analysis (AOT_CONTRACT_DEBUG) */
void DefaultBuffer(u32* w, u32 kind = 0xff, u32 slot = 0) {
    AmdGpu::Buffer b = BufferFrom("16/0/14/7/4567/0/1");
    if (kind != 0xff) b.base_address = 0x7B0000 | (kind & 0xf) << 8 | (slot & 0xff);
    std::memcpy(w, &b, 16);
}
void PutPointer(u32* ud, u32* eud, u32 reg, const void* p) {
    const u64 a = reinterpret_cast<uintptr_t>(p);
    u32* at = reg < 16 ? ud + reg : eud + (reg - 16);
    at[0] = u32(a), at[1] = u32(a >> 32);
}
StageMemory LayOut(const WadShader& sh, const std::vector<u32>& fetch_code) {
    StageMemory m;
    u32* eud = reinterpret_cast<u32*>(Alloc(4096));
    for (const Usage& u : sh.usage) {
        u32* at = u.reg < 16 ? m.user_data + u.reg : eud + (u.reg - 16);
        switch (u.kind) {
        case 0x00:                                    /* ImmResource: a T# (8 dwords) or a typed buffer's V# (4) */
            if (u.flags & 1) DefaultImage(at, u.slot);
            else DefaultBuffer(at, 0, u.slot);
            break;
        case 0x01: DefaultSampler(at, u.slot); break; /* ImmSampler: zeros, its slot in the border colour pointer */
        case 0x02: DefaultBuffer(at, 2, u.slot); break; /* ImmConstBuffer */
        case 0x13: {                                  /* PtrResourceTable */
            u32* table = reinterpret_cast<u32*>(Alloc(64 * 32));
            for (int i = 0; i < 64; i++) DefaultImage(table + i * 8, u32(u.slot + i));
            PutPointer(m.user_data, eud, u.reg, table);
            break;
        }
        case 0x17: {                                  /* PtrVertexBufferTable */
            u32* table = reinterpret_cast<u32*>(Alloc(32 * 16));
            for (int i = 0; i < 32; i++) DefaultBuffer(table + i * 4);
            PutPointer(m.user_data, eud, u.reg, table);
            break;
        }
        case 0x12: {                                  /* SubPtrFetchShader */
            u8* code = Alloc(fetch_code.size() * 4 + 64);
            if (!fetch_code.empty()) std::memcpy(code, fetch_code.data(), fetch_code.size() * 4);
            PutPointer(m.user_data, eud, u.reg, code);
            break;
        }
        case 0x1b: PutPointer(m.user_data, eud, u.reg, eud); break; /* PtrExtendedUserData */
        default: break;
        }
    }
    return m;
}

/* the color target `cb` with the formats of a COL token "cb:dfmt/nfmt/conv/export/swizzle" (A174) */
bool SetTarget(AmdGpu::Regs& regs, const std::string& tok) {
    const auto colon = Split(tok, ':');
    const u32 cb = u32(std::atoi(colon[0].c_str()));
    const auto f = Split(colon.size() > 1 ? colon[1] : "", '/');
    if (cb >= 8 || f.size() < 5) return false;
    const u32 dfmt = u32(std::atoi(f[0].c_str())), nfmt = u32(std::atoi(f[1].c_str())), conv = u32(std::atoi(f[2].c_str()));
    const u32 exp = u32(std::atoi(f[3].c_str()));
    auto& col = regs.color_buffers[cb];
    col.base_address = 0x1000;
    regs.color_export_format.raw = (regs.color_export_format.raw & ~(0xfu << (cb * 4))) | (exp << (cb * 4));
    regs.color_target_mask.SetMask(cb, 0xf);
    for (u32 fmt = 1; fmt < 32; fmt++)
        for (u32 nt = 0; nt < 8; nt++)
            for (u32 swap = 0; swap < 4; swap++) {
                col.info.format = fmt;
                col.info.number_type = nt;
                col.info.comp_swap = AmdGpu::ColorBuffer::SwapMode(swap);
                const auto sw = col.Swizzle();
                char s[8];
                std::snprintf(s, sizeof(s), "%u%u%u%u", unsigned(sw.r), unsigned(sw.g), unsigned(sw.b), unsigned(sw.a));
                if (u32(col.GetDataFmt()) == dfmt && u32(col.GetNumberFmt()) == nfmt && u32(col.GetNumberConversion()) == conv && f[4] == s)
                    return true;
            }
    return false;
}

/* --- the console's records ------------------------------------------------------------------------------------- */
struct ConsoleRecord {
    u64 spec;
    u64 module[3];
    std::string raw; /* the record without its size word */
};
struct Key {
    u64 vs, ps, targets;
    bool rect;
    bool operator<(const Key& o) const { return std::tie(vs, ps, targets, rect) < std::tie(o.vs, o.ps, o.targets, o.rect); }
};
std::map<Key, std::vector<ConsoleRecord>> LoadConsoleCache(const std::string& path, u64& version) {
    std::map<Key, std::vector<ConsoleRecord>> out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    std::vector<u8> d;
    std::fseek(f, 0, SEEK_END);
    d.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    std::fclose(f);
    if (d.size() < 12) return out;
    std::memcpy(&version, d.data() + 4, 8);
    for (size_t at = 12; at + 4 <= d.size();) {
        u32 size;
        std::memcpy(&size, d.data() + at, 4);
        if (size < 32 + 8 + 24 || at + 4 + size > d.size()) break;
        const u8* r = d.data() + at + 4;
        Key k{};
        std::memcpy(&k.vs, r, 8), std::memcpy(&k.ps, r + 8, 8), std::memcpy(&k.targets, r + 16, 8);
        k.rect = r[24] != 0;
        ConsoleRecord c{};
        std::memcpy(&c.spec, r + 32, 8);
        std::memcpy(c.module, r + size - 24, 24);
        c.raw.assign(reinterpret_cast<const char*>(r), size);
        out[k].push_back(c);
        at += 4 + size;
    }
    return out;
}

/* --- GOW3rehooked's recipes (third_party/_ext/GOW3rehooked/assets/shader_cache/recipes-hash2-aes.bin, GPL-2.0+):
 * for now only the VS fetch shaders the engine generated, by their code's AES hash ------------------------------------ */
struct RecipeFetch {
    std::multiset<std::string> formats; /* "dfmt/nfmt/dst" of its formatted (vertex) slots */
    std::vector<u32> words;
};
std::unordered_map<u64, std::vector<RecipeFetch>> g_recipe_fetch;
std::unordered_map<u64, u64> g_fnv_to_aes;
int g_fetch_rechosen = 0;
void LoadRecipes(const std::string& path) {
    /* once (A211: it ran at every block, the fetch shaders appended again each time) */
    static std::mutex once_lock;
    static bool loaded;
    std::lock_guard<std::mutex> once(once_lock);
    if (loaded) return;
    loaded = true;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::vector<u8> d;
    std::fseek(f, 0, SEEK_END);
    d.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    if (std::fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    std::fclose(f);
    for (size_t at = 8; at + 8 <= d.size();) {
        u32 type, size;
        std::memcpy(&type, d.data() + at, 4), std::memcpy(&size, d.data() + at + 4, 4);
        const u8* b = d.data() + at + 8;
        at += 8 + size;
        if (type != 3 || size < 200) continue;
        u64 code;
        std::memcpy(&code, b, 8);
        u16 nspec;
        std::memcpy(&nspec, b + 192, 2);
        if (b[194] != 0) continue; /* the vertex stage */
        RecipeFetch rf;
        for (u32 i = 0; i < nspec; i++) {
            u64 w;
            std::memcpy(&w, b + 200 + i * 8, 8);
            if (!(w >> 11 & 1)) continue;
            const u32 dst = u32(w >> 32 & 0xffff);
            char t[32];
            std::snprintf(t, sizeof(t), "%u/%u/%u%u%u%u", unsigned(w >> 16 & 0xff), unsigned(w >> 24 & 0xff), dst & 7, dst >> 3 & 7, dst >> 6 & 7, dst >> 9 & 7);
            rf.formats.insert(t);
        }
        const size_t words = (size - 200 - nspec * 8) / 4;
        rf.words.resize(words);
        std::memcpy(rf.words.data(), b + 200 + nspec * 8, words * 4);
        g_recipe_fetch[code].push_back(std::move(rf));
    }
}
std::vector<const std::vector<u32>*> FetchCandidates(u64 code) {
    std::vector<const std::vector<u32>*> out;
    auto a = g_fnv_to_aes.find(code);
    if (a == g_fnv_to_aes.end()) return out;
    auto r = g_recipe_fetch.find(a->second);
    if (r == g_recipe_fetch.end()) return out;
    std::set<std::vector<u32>> seen;
    for (const auto& rf : r->second)
        if (seen.insert(rf.words).second) out.push_back(&rf.words);
    return out;
}
/* the fetch shader of VS `code` whose vertex formats are A174's FETCH tokens */
std::vector<u32> FetchFor(u64 code, const std::vector<std::string>& tokens) {
    std::multiset<std::string> want;
    for (const auto& t : tokens) {
        const auto colon = Split(t, ':');
        const auto f = Split(colon.size() > 1 ? colon[1] : "", '/');
        if (f.size() >= 3) want.insert(f[0] + "/" + f[1] + "/" + f[2]);
    }
    auto a = g_fnv_to_aes.find(code);
    if (a == g_fnv_to_aes.end()) return {};
    auto r = g_recipe_fetch.find(a->second);
    if (r == g_recipe_fetch.end()) return {};
    for (const auto& rf : r->second)
        if (rf.formats == want) return rf.words;
    return r->second.front().words;
}

/* --- validation ------------------------------------------------------------------------------------------------- */
std::map<std::string, std::string> Fields(const std::vector<std::string>& f) {
    std::map<std::string, std::string> m;
    for (size_t i = 8; i < f.size(); i++) {
        const size_t sp = f[i].find(' ');
        m[sp == std::string::npos ? f[i] : f[i].substr(0, sp)] = sp == std::string::npos ? "" : f[i].substr(sp + 1);
    }
    return m;
}
std::vector<std::string> Tokens(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string t; in >> t;) out.push_back(t);
    return out;
}

/* "gerar": the pre-loading cache the console reads (A176, gow3_render_dk.cpp OpenAotCache): tcache_aot.bin ("GTA1",
 * version, then per program u32 size + record) with its index tcache_aot.idx ("GTI1", version, count, then per record
 * {vs, ps, targets u64, rect u8 + 7, offset u64 of the record, size u32 + 4}), and the module pack (OpenModulePack:
 * dksh_pack.idx "GDKX" 1 + {hash u64, offset u32, size u32}, dksh_pack.bin the modules back to back) */
/* A351 (2026-12-21): the modules the installed pack already holds are copied from it instead of compiled again. A
 * module's hash is its source's (SourceHash: the GLSL, the stage, UamVersion and the scheduler level), the key the game
 * itself loads it by, so the same hash is the same module. After a change that touches one stage (A349: the pixel
 * stages) the [Y] compiles only what changed (UAM was the longest part of the [Y]: one compile at a time until A352).
 * sdmc:/switch/gow3/precompilar_sem_reuso: everything compiled (a flag file starting with '0' is off).
 * A352: sdmc:/switch/gow3/precompilar_verificar: everything compiled and each module compared with the installed
 * pack's (the same hash must give the same bytes: the check of UAM compiling on several threads, at full scale). */
/* A355: one saved light check, as the game's luzes_verificadas*.bin holds it (gow3_render_dk.cpp LcRecord; the file starts
 * with "LCV1" and Gow3LightCull::kCacheVersion) */
struct LightRecord {
    u64 vs, fast;
    int8_t state, block, lights, pad;
    int32_t flag;
};
static_assert(sizeof(LightRecord) == 24, "luzes_verificadas.bin records");
struct ReusePack {
    std::mutex lock;
    FILE* bin = nullptr;
    std::unordered_map<u64, std::pair<u32, u32>> index; /* hash -> offset, size in dksh_pack.bin */
    std::atomic<int> hits{0};
    bool verify = false; /* A352: compile anyway, compare with the stored module */
    std::atomic<int> same{0}, differ{0};
    void Open(const std::string& dir) {
        Close();
        hits = 0, same = 0, differ = 0;
        FILE* idx = std::fopen((dir + "/dksh_pack.idx").c_str(), "rb");
        if (!idx) return;
        u32 header[2] = {};
        if (std::fread(header, 4, 2, idx) == 2 && header[0] == 0x584b4447 && header[1] == 1) { /* "GDKX" 1 */
            struct {
                u64 hash;
                u32 offset, size;
            } e;
            while (std::fread(&e, sizeof(e), 1, idx) == 1)
                if (e.size >= 64) index.emplace(e.hash, std::make_pair(e.offset, e.size));
        }
        std::fclose(idx);
        if (!index.empty()) bin = std::fopen((dir + "/dksh_pack.bin").c_str(), "rb");
        if (!bin) index.clear();
    }
    /* the module stored under hash, when it reads back whole and starts as a DKSH module */
    bool Get(u64 hash, std::vector<u8>& m) {
        if (!bin) return false;
        const auto it = index.find(hash);
        if (it == index.end()) return false;
        m.resize(it->second.second);
        {
            std::lock_guard<std::mutex> lk(lock);
            if (std::fseek(bin, long(it->second.first), SEEK_SET) != 0 || std::fread(m.data(), 1, m.size(), bin) != m.size()) return false;
        }
        if (std::memcmp(m.data(), "DKSH", 4) != 0) return false;
        hits++;
        return true;
    }
    void Close() {
        if (bin) std::fclose(bin);
        bin = nullptr;
        index.clear();
    }
};
ReusePack g_reuse;
/* A355: the faster light VS made in this run, shared by the blocks (the same VS is in ~10 of them: 8068 checks for 848
 * VS in the whole game, 2026-12-23). Each block still writes the module into its own pack */
std::mutex g_fast_made_lock;
std::unordered_map<u64, std::vector<u8>> g_fast_made;

struct Generated {
    FILE* tcache = nullptr;
    FILE* pack_bin = nullptr;
    FILE* pack_idx = nullptr;
    std::string dir;
    std::set<u64> modules;
    std::set<std::tuple<u64, u64, u64, bool, u64>> programs; /* key and spec: one record each */
    struct IndexEntry {
        u64 vs, ps, targets;
        u8 rect, pad[7];
        u64 offset;
        u32 size, pad2;
    };
    std::vector<IndexEntry> index;
    u64 pack_bytes = 0, tcache_bytes = 12;
    int records = 0, compiled = 0, failed = 0, repeated = 0, reused = 0;
    double uam_s = 0;
    /* A355: the light checks, in a file of the game's own name and format (luzes_verificadas*.bin); JoinLights joins them */
    FILE* lights = nullptr;
    std::set<u64> light_checked; /* VS module hashes */
    int light_ok = 0, light_fast = 0, light_failed = 0, light_shared = 0;
    double light_s = 0;
    bool Open(const std::string& out_dir) {
        dir = out_dir;
        tcache = OpenBig(dir + "/tcache_aot.bin", "wb");
        pack_bin = OpenBig(dir + "/dksh_pack.bin", "wb");
        pack_idx = OpenBig(dir + "/dksh_pack.idx", "wb");
        if (!tcache || !pack_bin || !pack_idx) return false;
        if (const std::string name = Gow3AotLightFile(); !name.empty()) {
            if (!(lights = OpenBig(dir + "/" + name, "wb"))) return false;
            const u32 version = Gow3AotLightVersion();
            std::fwrite("LCV1", 1, 4, lights);
            std::fwrite(&version, 4, 1, lights);
        }
        const u32 magic = 0x31415447; /* "GTA1" */
        const u64 version = Gow3AotTCacheVersion();
        std::fwrite(&magic, 4, 1, tcache);
        std::fwrite(&version, 8, 1, tcache);
        const u32 header[2] = {0x584b4447, 1}; /* "GDKX" */
        std::fwrite(header, 4, 2, pack_idx);
        Gow3AotUamInit();
        return true;
    }
#ifdef GOW3_AOT_ASYNC
    /* The console (A205): UAM and the writes on a thread of their own (core 1), the translation going on meanwhile on
     * the caller's (UAM has its own lock, the translator its globals: one of each at a time, as in the game) */
    std::mutex q_lock;
    std::condition_variable q_cv;
    std::deque<std::pair<Key, Gow3AotResult>> queue;
    bool q_done = false;
    std::thread worker;
    bool async = false;
    void StartAsync() {
        async = true;
        worker = std::thread([this] {
#ifdef GOW3_AOT_CONSOLE
            gow3_sys_pin_current_thread(1); /* core 1: the translation stays on the caller's (0) */
#endif
            for (;;) {
                std::unique_lock<std::mutex> lk(q_lock);
                q_cv.wait(lk, [this] { return q_done || !queue.empty(); });
                if (queue.empty()) return;
                auto item = std::move(queue.front());
                queue.pop_front();
                q_cv.notify_all();
                lk.unlock();
                AddNow(item.first, item.second);
            }
        });
    }
    bool Add(const Key& key, const Gow3AotResult& r) {
        if (!async) return AddNow(key, r);
        std::unique_lock<std::mutex> lk(q_lock);
        q_cv.wait(lk, [this] { return queue.size() < 16; }); /* each holds its GLSL: a bounded queue */
        queue.emplace_back(key, r);
        q_cv.notify_all();
        return true;
    }
    void StopAsync() {
        if (!async) return;
        {
            std::lock_guard<std::mutex> lk(q_lock);
            q_done = true;
        }
        q_cv.notify_all();
        worker.join();
        async = false;
    }
#else
    bool Add(const Key& key, const Gow3AotResult& r) { return AddNow(key, r); }
#endif
    /* a module into the pack: the installed pack's copy (A351) or compiled now (A352: compared with it). false: UAM refused */
    bool PutModule(int st, u64 hash, const std::string& src, std::string& error, bool shared = false) {
        if (modules.count(hash)) return true;
        std::vector<u8> m;
        bool made = false;
        if (shared) { /* A355 */
            std::lock_guard<std::mutex> lk(g_fast_made_lock);
            const auto it = g_fast_made.find(hash);
            if (it != g_fast_made.end()) m = it->second, made = true;
        }
        if (made) {
            light_shared++;
        } else if (!g_reuse.verify && g_reuse.Get(hash, m)) { /* A351 */
            reused++;
        } else {
            const auto t0 = std::chrono::steady_clock::now();
#ifndef GOW3_AOT_CONSOLE
            static const bool no_uam = std::getenv("AOT_SEM_UAM") != nullptr; /* A274c: memory measurement only */
            const bool ok = no_uam ? (m.assign(16, 0), true) : Gow3AotCompile(st, src, m, error);
#else
            const bool ok = Gow3AotCompile(st, src, m, error);
#endif
            uam_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (!ok) return false;
            compiled++;
            if (g_reuse.verify) { /* A352 */
                std::vector<u8> old;
                if (g_reuse.Get(hash, old)) {
                    if (old == m) g_reuse.same++;
                    else if (g_reuse.differ++ < 5) {
                        AOT_PRINTF("A352: o modulo %016llx (estagio %d) difere do pacote instalado: %zu bytes, antes %zu\n",
                                   (unsigned long long)hash, st, m.size(), old.size());
                        if (g_tool_log) std::fflush(g_tool_log);
                    }
                }
            }
            if (shared) {
                std::lock_guard<std::mutex> lk(g_fast_made_lock);
                g_fast_made.emplace(hash, m);
            }
        }
        std::fwrite(m.data(), 1, m.size(), pack_bin);
        struct {
            u64 hash;
            u32 offset, size;
        } e{hash, u32(pack_bytes), u32(m.size())};
        std::fwrite(&e, sizeof(e), 1, pack_idx);
        pack_bytes += m.size();
        modules.insert(hash);
        return true;
    }
    /* A355: the program's VS checked for the per-object lights as the game checks it, and its faster VS compiled into
     * the pack: in the game, each program with the light loops waited for that check (a translation again, 0.1-1.4 s
     * on the translation thread) and then for UAM (0.2-2.7 s) at its first draws in every new area (2026-12-21) */
    void AddLight(const std::string& vs) {
        const auto t0 = std::chrono::steady_clock::now();
        const Gow3AotLight l = Gow3AotLightCheck(vs);
        light_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (!l.ok) return; /* refused: the game does not keep those either */
        if (l.fast) {
            std::string error;
            if (!PutModule(0, l.fast, l.fast_src, error, true)) {
                /* no record: the game checks it again and logs UAM's error */
                if (light_failed++ < 3) AOT_PRINTF("A355: UAM recusou o VS rapido %016llx: %s\n", (unsigned long long)l.fast, error.substr(0, 200).c_str());
                return;
            }
            light_fast++;
        }
        const LightRecord rec{l.vs, l.fast, 2, l.block, l.lights, 0, l.flag};
        std::fwrite(&rec, sizeof(rec), 1, lights);
        light_ok++;
    }
    /* false: a stage UAM refused (the program is left out: the console translates it again) */
    bool AddNow(const Key& key, const Gow3AotResult& r) {
        if (!programs.insert({key.vs, key.ps, key.targets, key.rect, r.spec}).second) {
            repeated++;
            return true;
        }
        for (int st = 0; st < 3; st++) {
            if (r.src[st].empty()) continue;
            std::string error;
            if (!PutModule(st, r.module_hash[st], r.src[st], error)) {
                if (failed++ < 5) AOT_PRINTF("UAM recusou o estagio %d de %016llx: %s\n", st, (unsigned long long)r.module_hash[st], error.substr(0, 200).c_str());
                return false;
            }
        }
        if (lights && !r.src[0].empty() && light_checked.insert(r.module_hash[0]).second) AddLight(r.src[0]);
        const u32 size = u32(r.record.size());
        std::fwrite(&size, 4, 1, tcache);
        std::fwrite(r.record.data(), 1, r.record.size(), tcache);
        IndexEntry e{};
        /* the fixed programs (gow3_fx_patches.h) under their salted key, as CachedProgramRecord writes it */
        e.vs = key.vs, e.ps = Gow3Fx::CacheCode(key.ps), e.targets = key.targets, e.rect = key.rect, e.offset = tcache_bytes + 4, e.size = size;
        index.push_back(e);
        tcache_bytes += 4 + size;
        records++;
        return true;
    }
    void Close() {
#ifdef GOW3_AOT_ASYNC
        StopAsync();
#endif
        for (FILE* f : {tcache, pack_bin, pack_idx, lights})
            if (f) std::fclose(f);
        if (FILE* f = std::fopen((dir + "/tcache_aot.idx").c_str(), "wb")) {
            const u32 magic = 0x31495447; /* "GTI1" */
            const u64 version = Gow3AotTCacheVersion();
            const u32 count = u32(index.size());
            std::fwrite(&magic, 4, 1, f);
            std::fwrite(&version, 8, 1, f);
            std::fwrite(&count, 4, 1, f);
            std::fwrite(index.data(), sizeof(IndexEntry), index.size(), f);
            std::fclose(f);
        }
        AOT_PRINTF("gerado: %d programas (%.1f MB) no cache AOT, %d repetidos, %d modulos (%.1f MB) no pacote, %d deles reaproveitados, UAM %.1f s, "
                   "%d recusados\n", records, tcache_bytes / 1048576.0, repeated, compiled + reused, pack_bytes / 1048576.0, reused, uam_s, failed);
        if (lights)
            AOT_PRINTF("A355: %zu VS verificados para as luzes (%.1f s), %d aceitos, %d com o VS rapido no pacote (%d feitos por outro bloco), "
                       "%d recusados pelo UAM\n", light_checked.size(), light_s, light_ok, light_fast, light_shared, light_failed);
    }
};

/* --- Recipe lines (tools/aot/receitas.py): a program made from GOW3rehooked's recipes instead of a console log. RVS/RPS
 * hold the words of each stage's Gcn::SlotSpec Pack (their shader_recipes.cpp, GPL-2.0+): one per slot of the program
 * (texture, storage or sampler, in the order the code first uses them: a texture before its sampler), then one per
 * format load (the fetch shader's vertex loads first, then the stage's own buffer_load_format). Mapped on the
 * resources of this translation (pass 1): the textures and samplers keep their own order, so the slots are a merge
 * of the two lists; every merge whose words fit (a sampler's word holds only its two modes) is tried, and when they
 * disagree the image,sampler interleave is taken (97.7% of the console's programs, session 218). ----------------- */
struct RecipeStats {
    int unmapped = 0, ambiguous = 0, mapped = 0;
} g_recipe;
bool SamplerLike(u64 w) { return (w & ~u64(0x300)) == 1; }                 /* dim D2, class Float, only the two modes */
bool ImageLike(u64 w) { return !(w >> 8 & 3) && !(w >> 11 & 1); }          /* no sampler modes, no vertex format */
u32 ImageTypeOfDim(u64 w) {
    static const u32 type[8] = {8, 9, 12, 13, 10, 11, 14, 15}; /* their Dim: D1 D2 D1Array D2Array D3 Cube D2Ms D2MsArray */
    return type[w & 7];
}
bool ApplyRecipe(const Gow3AotResult& r1, std::map<std::string, std::string>& ing, std::vector<u32> flat[2], std::vector<Shader::Gcn::Gow3FetchWord>& fetch) {
    bool ambiguous = false;
    for (int s = 0; s < 2; s++) {
        std::vector<u64> w;
        for (const auto& t : Tokens(ing[s ? "RPS" : "RVS"])) w.push_back(Hex(t));
        const auto& L = r1.layout[s];
        std::vector<size_t> formatted;
        for (size_t i = 0; i < L.buffers.size(); i++)
            if (L.buffers[i].formatted && !L.buffers[i].special) formatted.push_back(i);
        const size_t n = L.images.size(), m = L.samplers.size(), fa = s == 0 ? r1.layout[0].fetch.size() : 0;
        /* every other buffer: a constant buffer that fits a uniform block (A175: all of them), with the V# the game gives
         * that place (its stride is in the specialization, not in their recipes): VS buffer 2 the 48-byte rows (892 of
         * 892), every other one 16 (2025 of 2037) */
        for (size_t i = 0; i < L.buffers.size(); i++)
            if (!L.buffers[i].special && !L.buffers[i].formatted)
                WriteSharp(flat[s], L.buffers[i], BufferFrom(s == 0 && i == 2 ? "48/0/4/7/4001/0/1" : "16/0/14/7/4567/0/1"));
        /* formatted buffers theirs does not count (their translator takes the format elsewhere) but ours specializes on:
         * the format the game gives that place (A175: buffer 0 64-byte 32 float .x 1000 times, 1 16-byte xyzw 6, 2 48-byte .x 5) */
        if (w.size() == n + m + fa) {
            for (size_t i : formatted)
                WriteSharp(flat[s], L.buffers[i], BufferFrom(i == 1 ? "16/0f/14/7/4567/0/1" : i == 2 ? "48/0f/4/7/4001/0/1" : "64/0f/4/7/4001/0/1"));
            formatted.clear();
        }
        if (w.size() != n + m + fa + formatted.size()) {
            static int shown;
            if (shown++ < 6) {
                AOT_PRINTF("  estagio %d: %zu palavras; nossas imagens %zu samplers %zu vertices %zu formatados %zu:", s, w.size(), n, m, fa, formatted.size());
                for (u64 x : w) AOT_PRINTF(" %llx", (unsigned long long)x);
                AOT_PRINTF("\n");
            }
            return false;
        }
        /* the merges of images and samplers that fit the words */
        std::set<std::pair<std::vector<u64>, std::vector<u64>>> results;
        std::vector<u64> im, sm;
        size_t nodes = 0;
        std::function<void(size_t, size_t)> merge = [&](size_t i, size_t j) {
            if (++nodes > 200000 || results.size() > 16) return;
            const size_t k = i + j;
            if (k == n + m) {
                results.insert({im, sm});
                return;
            }
            if (i < n && ImageLike(w[k])) {
                im.push_back(w[k]);
                merge(i + 1, j);
                im.pop_back();
            }
            if (j < m && i > 0 && SamplerLike(w[k])) {
                sm.push_back(w[k]);
                merge(i, j + 1);
                sm.pop_back();
            }
        };
        merge(0, 0);
        std::pair<std::vector<u64>, std::vector<u64>> zip;
        bool zip_ok = true;
        for (size_t k = 0, i = 0, j = 0; k < n + m; k++) {
            const bool take_image = i < n && (j >= m || i <= j);
            if (take_image) {
                zip_ok &= ImageLike(w[k]);
                zip.first.push_back(w[k]), i++;
            } else {
                zip_ok &= SamplerLike(w[k]);
                zip.second.push_back(w[k]), j++;
            }
        }
        std::pair<std::vector<u64>, std::vector<u64>> pick;
        if (results.size() == 1) pick = *results.begin();
        else if (zip_ok) pick = zip, ambiguous |= results.size() > 1;
        else if (!results.empty()) pick = *results.begin(), ambiguous = true;
        else return false;
        for (size_t i = 0; i < n; i++) {
            const u64 x = pick.first[i];
            AmdGpu::Image t = ImageFrom("9/0");
            t.type = ImageTypeOfDim(x);
            const u32 cls = u32(x >> 4 & 15);
            t.num_format = cls == 1 ? 4 : cls == 2 ? 5 : (x >> 10 & 1) ? 9 : 0;
            WriteSharp(flat[s], L.images[i], t);
        }
        for (size_t j = 0; j < m; j++) {
            const auto& sh = L.samplers[j];
            if ((sh.load_mask & 1) && sh.offset[0] < flat[s].size())
                flat[s][sh.offset[0]] = u32((pick.second[j] >> 8 & 1) << 15 | (pick.second[j] >> 9 & 1) << 20);
        }
        auto format = [](u64 x) {
            const u32 dst = u32(x >> 32);
            char tok[64];
            std::snprintf(tok, sizeof(tok), "%u/%u/%u%u%u%u", u32(x >> 16 & 255), u32(x >> 24 & 255), dst & 7, dst >> 3 & 7, dst >> 6 & 7, dst >> 9 & 7);
            return std::string(tok);
        };
        for (size_t a = 0; a < fa; a++) {
            const auto& attr = r1.layout[0].fetch[a];
            u32 sem = 0;
            const AmdGpu::Buffer b = VertexFrom("0:" + format(w[n + m + a]) + "/0/st16", sem);
            Shader::Gcn::Gow3FetchWord fw{attr.sgpr_base, attr.dword_offset, {}};
            std::memcpy(fw.words, &b, 16);
            fetch.push_back(fw);
        }
        for (size_t q = 0; q < formatted.size(); q++) {
            const auto f3 = Split(format(w[n + m + fa + q]), '/');
            WriteSharp(flat[s], L.buffers[formatted[q]], BufferFrom("16/0f/" + f3[0] + "/" + f3[1] + "/" + f3[2] + "/0/1"));
        }
    }
    g_recipe.mapped++;
    g_recipe.ambiguous += ambiguous;
    return true;
}

/* A274: a line of the game's own data (tools/aot/contrato.cpp): the textures and samplers by API slot (CTEX
 * "slot:type/dfmt/nfmt/flags", flags bit 0 degamma, bit 1 unnormalized), the vertex buffers by slot (CVTX "slot:word3",
 * absent slots on the engine's null V#). Pass 1 laid every default T# and S# out with its slot (DefaultImage,
 * DefaultSampler): the slot of each of this translation's resources is read back from its own words. The constant
 * buffers as ApplyRecipe lays them. */
struct ContractStats {
    int lines = 0, images = 0, images_unmapped = 0, samplers = 0, samplers_unmapped = 0, attributes = 0;
} g_contract;
bool ApplyContract(const Gow3AotResult& r1, std::map<std::string, std::string>& ing, std::vector<u32> flat[2], std::vector<Shader::Gcn::Gow3FetchWord>& fetch) {
    g_contract.lines++;
    struct Tex {
        u32 type, dfmt, nfmt, flags;
    };
    std::map<u32, Tex> tex;
    for (const auto& t : Tokens(ing["CTEX"])) {
        const auto c = Split(t, ':');
        if (c.size() < 2) continue;
        const auto f = Split(c[1], '/');
        if (f.size() < 4) continue;
        tex[u32(std::atoi(c[0].c_str()))] = {u32(std::atoi(f[0].c_str())), u32(std::atoi(f[1].c_str())), u32(std::atoi(f[2].c_str())), u32(std::atoi(f[3].c_str()))};
    }
    std::map<u32, u32> vtx;
    for (const auto& t : Tokens(ing["CVTX"])) {
        const auto c = Split(t, ':');
        if (c.size() >= 2) vtx[u32(std::atoi(c[0].c_str()))] = u32(Hex(c[1]));
    }
    for (int s = 0; s < 2; s++) {
        const auto& L = r1.layout[s];
        const auto& pass1 = L.flat;
        auto word = [&](const Gow3AotSharp& sh, u32 k) -> std::optional<u32> {
            if (k >= sh.dwords || !(sh.load_mask >> k & 1) || sh.offset[k] >= pass1.size()) return std::nullopt;
            return pass1[sh.offset[k]];
        };
        /* the V# by its API slot (the mark DefaultBuffer left): constant buffers 16-byte rows, the vertex stage's
         * resource 1 64-byte and resource 0 48-byte rows, formatted or not (A274: the console's recipe book, 3170
         * programs; the place in the translation's list moves with the shader: "c0 r1 s" as well as "r1 c0 r0 s") */
        for (size_t i = 0; i < L.buffers.size(); i++) {
            if (L.buffers[i].special) continue;
            const bool fmt = L.buffers[i].formatted;
            const auto w0 = word(L.buffers[i], 0);
            const char* tok = nullptr;
            if (w0 && (*w0 & 0xFFF000u) == 0x7B0000u) {
                const u32 kind = *w0 >> 8 & 0xf, slot = *w0 & 0xff;
                if (kind == 2) tok = fmt ? "16/0f/14/7/4567/0/1" : "16/0/14/7/4567/0/1";
                else if (s == 0 && slot == 1) tok = fmt ? "64/0f/4/7/4001/0/1" : "64/0/4/7/4001/0/1";
                else if (s == 0 && slot == 0) tok = fmt ? "48/0f/4/7/4001/0/1" : "48/0/4/7/4001/0/1";
            }
            if (!tok) /* as ApplyRecipe lays them */
                tok = !fmt ? (s == 0 && i == 2 ? "48/0/4/7/4001/0/1" : "16/0/14/7/4567/0/1")
                           : (i == 1 ? "16/0f/14/7/4567/0/1" : i == 2 ? "48/0f/4/7/4001/0/1" : "64/0f/4/7/4001/0/1");
            WriteSharp(flat[s], L.buffers[i], BufferFrom(tok));
        }
        for (size_t i = 0; i < L.images.size(); i++) {
            g_contract.images++;
            AmdGpu::Image t = ImageFrom("9/0");
            const auto w0 = word(L.images[i], 0), w1 = word(L.images[i], 1);
            AmdGpu::Image marked{};
            u32 raw[8] = {};
            if (w0) raw[0] = *w0;
            if (w1) raw[1] = *w1;
            std::memcpy(&marked, raw, sizeof(marked));
            const u64 base = marked.base_address;
            if (w0 && (base & ~u64(0xff)) == SlotMarkBase) {
                if (auto it = tex.find(u32(base & 0xff)); s == 1 && it != tex.end()) {
                    t.type = it->second.type;
                    t.data_format = it->second.dfmt;
                    t.num_format = it->second.nfmt;
                }
            } else if (g_contract.images_unmapped++ < 6) {
                AOT_PRINTF("contrato: imagem %zu do estagio %d sem slot: dwords %u mascara %x off", i, s, L.images[i].dwords, L.images[i].load_mask);
                for (u32 k = 0; k < L.images[i].dwords; k++) {
                    const auto w = word(L.images[i], k);
                    AOT_PRINTF(" %u=%x", L.images[i].offset[k], w ? *w : 0xdeadu);
                }
                AOT_PRINTF(" (flat %zu)\n", pass1.size());
            }
            WriteSharp(flat[s], L.images[i], t);
        }
        static const bool debug = std::getenv("AOT_CONTRACT_DEBUG") != nullptr;
        std::string trace;
        for (const auto& sm : L.samplers) {
            g_contract.samplers++;
            const auto w3 = word(sm, 3);
            u32 bits = 0;
            if (w3 && (*w3 & 0xF00u) == 0xA00u) {
                if (auto it = tex.find(*w3 & 0xff); s == 1 && it != tex.end())
                    bits = (it->second.flags & 1 ? 1u << 20 : 0) | (it->second.flags & 2 ? 1u << 15 : 0);
                if (debug) trace += " " + std::to_string(*w3 & 0xff) + (bits >> 20 & 1 ? "g" : "") + (bits >> 15 & 1 ? "u" : "");
            } else g_contract.samplers_unmapped++, trace += " ?";
            if ((sm.load_mask & 1) && sm.offset[0] < flat[s].size()) flat[s][sm.offset[0]] = bits;
        }
        if (debug) {
            std::string bt;
            for (const auto& b : L.buffers) {
                const auto w0 = word(b, 0);
                char t[32];
                if (b.special) std::snprintf(t, sizeof(t), " s");
                else if (w0 && (*w0 & 0xFFF000u) == 0x7B0000u) std::snprintf(t, sizeof(t), " %c%u", (*w0 >> 8 & 0xf) == 2 ? 'c' : 'r', *w0 & 0xff);
                else std::snprintf(t, sizeof(t), " ?");
                bt += t;
            }
            AOT_PRINTF("CSLOTS %s %s samplers%s buffers%s\n", ing["@key"].c_str(), s ? "PS" : "VS", trace.c_str(), bt.c_str());
        }
    }
    for (const auto& attr : r1.layout[0].fetch) {
        g_contract.attributes++;
        const u32 slot = attr.dword_offset / 4;
        const auto it = vtx.find(slot);
        const u32 w[4] = {0x20000u, 16u << 16, 65536u, it != vtx.end() ? it->second : 0x77200u};
        Shader::Gcn::Gow3FetchWord fw{attr.sgpr_base, attr.dword_offset, {}};
        std::memcpy(fw.words, w, 16);
        fetch.push_back(fw);
    }
    return true;
}

/* AOT_ABLATE (with AOT_EXACT): for a program whose exact replay matches the console, each descriptor the tool would lay
 * out itself put in place of the console's one, then each of its dwords, then each bit: which ones change the
 * specialization or the GLSL (out/aot_build/ablacao.tsv: stage kind index dword bit console_word tool_word effect) */
using FetchList = std::vector<Shader::Gcn::Gow3FetchWord>;
void Ablate(const Key& key, const AmdGpu::Regs& regs, const Gow3AotResult& r, const std::vector<u32> exact[2], const std::vector<u32> synth[2],
            const FetchList& exact_fetch, const FetchList& synth_fetch, const Gow3AotResult& r1) {
    static FILE* out = std::fopen("out/aot_build/ablacao.tsv", "w");
    /* 0 same, 1 the specialization changes, 2 only the GLSL, 3 no translation */
    auto effect = [&](const std::vector<u32> fl[2], const FetchList& fe) {
        AmdGpu::Regs rg = regs;
        for (int s = 0; s < 2; s++) {
            auto& ud = s ? rg.ps_program.user_data : rg.vs_program.user_data;
            for (size_t i = 0; i < 16 && i < fl[s].size(); i++) ud[i] = fl[s][i];
        }
        const Gow3AotResult t = Gow3AotTranslate(rg, key.rect, key.vs, key.ps, key.targets, &fl[0], &fl[1], fe.empty() ? nullptr : &fe);
        if (!t.ok) return 3;
        if (t.spec != r.spec) return 1;
        return std::memcmp(t.module_hash, r.module_hash, 24) ? 2 : 0;
    };
    if (effect(exact, exact_fetch) != 0) {
        std::fprintf(out, "%016llx\t%016llx\tBASE_DIFERE\n", (unsigned long long)key.vs, (unsigned long long)key.ps);
        return;
    }
    /* positions[i] = flat index of dword i (or -1); a change of the words at those positions, narrowed to dwords and bits */
    auto narrow = [&](int stage, const char* kind, size_t index, const std::vector<int>& pos, auto&& apply) {
        std::vector<u32> base[2] = {exact[0], exact[1]};
        FetchList fe = exact_fetch;
        std::vector<int> differ;
        for (size_t d = 0; d < pos.size(); d++)
            if (pos[d] >= 0 && apply(base, fe, d, ~0u, true)) differ.push_back(int(d));
        if (differ.empty()) return;
        {
            std::vector<u32> fl[2] = {exact[0], exact[1]};
            FetchList f2 = exact_fetch;
            for (int d : differ) apply(fl, f2, size_t(d), ~0u, false);
            if (effect(fl, f2) == 0) {
                std::fprintf(out, "%016llx\t%016llx\t%d\t%s\t%zu\t-\t-\t-\t-\t0\n", (unsigned long long)key.vs, (unsigned long long)key.ps, stage, kind, index);
                return;
            }
        }
        for (int d : differ) {
            u32 ew = 0, sw = 0;
            apply(base, fe, size_t(d), 0, true, &ew, &sw);
            for (int bit = 0; bit < 32; bit++) {
                if (!((ew ^ sw) >> bit & 1)) continue;
                std::vector<u32> fl[2] = {exact[0], exact[1]};
                FetchList f2 = exact_fetch;
                apply(fl, f2, size_t(d), 1u << bit, false);
                const int e = effect(fl, f2);
                if (e) std::fprintf(out, "%016llx\t%016llx\t%d\t%s\t%zu\t%d\t%d\t%08x\t%08x\t%d\n", (unsigned long long)key.vs, (unsigned long long)key.ps, stage,
                                    kind, index, d, bit, ew, sw, e);
            }
        }
    };
    for (int s = 0; s < 2; s++) {
        const auto& L = r1.layout[s];
        auto resources = [&](const std::vector<Gow3AotSharp>& list, const char* kind) {
            for (size_t i = 0; i < list.size(); i++) {
                const auto& sh = list[i];
                std::vector<int> pos(sh.dwords, -1);
                for (u32 k = 0; k < sh.dwords; k++)
                    if ((sh.load_mask >> k & 1) && sh.offset[k] < exact[s].size() && sh.offset[k] < synth[s].size()) pos[k] = sh.offset[k];
                /* apply: with `probe` only report whether dword d differs (and its two words); else put the tool's bits `mask` */
                narrow(s, kind, i, pos, [&](std::vector<u32>* fl, FetchList&, size_t d, u32 mask, bool probe, u32* ew = nullptr, u32* sw = nullptr) {
                    const u32 e = exact[s][pos[d]], t = synth[s][pos[d]];
                    if (ew) *ew = e, *sw = t;
                    if (probe) return e != t;
                    fl[s][pos[d]] = (e & ~mask) | (t & mask);
                    return true;
                });
            }
        };
        resources(L.buffers, "V#");
        resources(L.images, "T#");
        resources(L.samplers, "S#");
    }
    for (size_t j = 0; j < exact_fetch.size(); j++) {
        const auto& a = exact_fetch[j];
        const Shader::Gcn::Gow3FetchWord* t = nullptr;
        for (const auto& b : synth_fetch)
            if (b.sgpr_base == a.sgpr_base && b.dword_offset == a.dword_offset) t = &b;
        if (!t) continue;
        std::vector<int> pos{0, 1, 2, 3};
        narrow(0, "vertice", j, pos, [&](std::vector<u32>*, FetchList& fe, size_t d, u32 mask, bool probe, u32* ew = nullptr, u32* sw = nullptr) {
            const u32 e = a.words[d], tw = t->words[d];
            if (ew) *ew = e, *sw = tw;
            if (probe) return e != tw;
            fe[j].words[d] = (e & ~mask) | (tw & mask);
            return true;
        });
    }
    std::fflush(out);
}

int Validate(int argc, char** argv, Generated* gen) {
    /* A274: pass 1's flattened words read from the tool's memory (the slot marks ApplyContract looks for); off again on the
     * way out (the console's [Y] runs before the game, in its process) */
    struct ToolMemory {
        ToolMemory() { Shader::gow3_walker_tool_memory = true; }
        ~ToolMemory() { Shader::gow3_walker_tool_memory = false; }
    } tool_memory;
    /* the WAD folder and the shaders' places once (A211c: every block set them again, the console's 3 threads at once:
     * a std::string rewritten under the others' feet, the heap corrupted after ~50 thousand programs; ThreadSanitizer) */
    if (g_where.empty()) {
        g_wad_dir = argv[2];
        FILE* f = std::fopen(argv[3], "r");
        char line[512];
        while (f && std::fgets(line, sizeof(line), f)) {
            const auto p = Split(std::string(line, std::strcspn(line, "\n")), '\t');
            if (p.size() < 6) continue;
            const u64 h = Hex(p[0]);
            if (!g_where.count(h)) g_where[h] = {p[4], size_t(std::strtoull(p[5].c_str(), nullptr, 10)), u32(std::atoi(p[2].c_str()))};
            g_fnv_to_aes[h] = Hex(p[1]);
        }
        if (f) std::fclose(f);
    }
    LoadRecipes(argv[6]);
    u64 version = 0;
    const auto console = LoadConsoleCache(argv[5], version);
    AOT_PRINTF("versao do cache: console %016llx, ferramenta %016llx%s\n", (unsigned long long)version,
                (unsigned long long)Gow3AotTCacheVersion(), version == Gow3AotTCacheVersion() ? "" : " (DIFERENTE)");
    const int max_arg = gen ? 8 : 7;
    const int max = argc > max_arg ? std::atoi(argv[max_arg]) : 1 << 30;
    /* the programs before this one already made (A205: the console resumes in blocks) */
    const int skip = argc > max_arg + 1 ? std::atoi(argv[max_arg + 1]) : 0;
    /* the translator's memory of each program freed before the next (A205: kept for the whole run, ~50 KB a program,
     * 55 thousand programs did not fit the console); AOT_KEEP_BLOCKS keeps it (comparison) */
    static const bool free_blocks = !std::getenv("AOT_KEEP_BLOCKS");
    int bytes_same = 0, ingredients_same = 0;
    std::set<std::pair<Key, u64>> covered; /* the console's records an input line made exactly */
    std::set<Key> keys_tried;
    FILE* in = std::fopen(argv[4], "r");
    if (!in) return 1;
    std::set<std::pair<Key, std::string>> done; /* a program and its specialization: each variant the console logged */
    int tried = 0, translated = 0, same = 0, spec_only = 0, no_record = 0, missing = 0, bad_target = 0;
    std::vector<char> line_buffer(1 << 16); /* per call (A211: a static shared by the threads) */
    char* buf = line_buffer.data();
    const size_t buf_size = line_buffer.size();
    /* a byte range of the lines (A211: a block's lines alone, found by the console's count pass, instead of reading
     * and skipping every line before them) */
    const long range_end = argc > max_arg + 3 ? std::atol(argv[max_arg + 3]) : -1;
    if (argc > max_arg + 2) std::fseek(in, std::atol(argv[max_arg + 2]), SEEK_SET);
    while ((range_end < 0 || std::ftell(in) < range_end) && std::fgets(buf, int(buf_size), in) && tried < max) {
        if (buf[0] == '#') continue;
        const auto f = Split(std::string(buf, std::strcspn(buf, "\n")), '\t');
        if (f.size() < 9) continue;
        const Key key{Hex(f[1]), Hex(f[2]), Hex(f[3]), f[4] == "1"};
        if (!done.insert({key, f[5]}).second) continue;
        tried++;
        if (tried <= skip) continue;
        if (free_blocks) g_blocks.clear();
        WalkerHold walker_hold; /* A274c: this program's walkers live until the end of this iteration */
        if (static const char* progress = std::getenv("AOT_PROGRESS"); progress && !(tried % 25))
            if (FILE* pf = std::fopen(progress, "w")) std::fprintf(pf, "%d\n", tried), std::fclose(pf);
        if (g_progress && !g_progress(tried, max)) { /* the console's screen (A204; each program since A208); false: stop */
            g_cancelled = true;
            break;
        }
        auto ing = Fields(f);
        WadShader vs = FindShader(key.vs), ps = FindShader(key.ps);
        if (!vs.ok || !ps.ok) {
            missing++;
            continue;
        }
        /* the fetch shader: not in the WADs (the engine makes it), from the recipes */
        std::vector<u32> fetch_code;
        /* a recipe line (theirs: RPS, ours: A179 receitas_proprias.tsv) carries its fetch shader (empty: the VS has none);
         * a console log line (A174/A175) takes it from their recipes */
        if (ing.count("RFETCH"))
            for (const auto& t : Tokens(ing["RFETCH"])) fetch_code.push_back(u32(Hex(t)));
        else fetch_code = FetchFor(key.vs, Tokens(ing["FETCH"]));
        AmdGpu::Regs regs{};
        u8* vs_code = Alloc(vs.code_bytes);
        std::memcpy(vs_code, vs.code, vs.code_bytes);
        u8* ps_code = Alloc(ps.code_bytes);
        std::memcpy(ps_code, ps.code, ps.code_bytes);
        regs.vs_program.address = reinterpret_cast<uintptr_t>(vs_code) >> 8;
        regs.ps_program.address = reinterpret_cast<uintptr_t>(ps_code) >> 8;
        std::memcpy(&regs.vs_program.settings, vs.regs, 8);
        std::memcpy(&regs.ps_program.settings, ps.regs, 8);
        const StageMemory vm = LayOut(vs, fetch_code), pm = LayOut(ps, {});
        std::memcpy(regs.vs_program.user_data.data(), vm.user_data, 64);
        std::memcpy(regs.ps_program.user_data.data(), pm.user_data, 64);
        std::memcpy(&regs.vs_output_control, &vs.regs[4], 4);
        std::memcpy(&regs.z_export_format, &ps.regs[2], 4);
        std::memcpy(&regs.ps_input_ena, &ps.regs[4], 4);
        std::memcpy(&regs.ps_input_addr, &ps.regs[5], 4);
        regs.num_interp = ps.regs[6] & 0x3f;
        std::memcpy(&regs.barycentric_control, &ps.regs[7], 4);
        std::memcpy(&regs.depth_shader_control, &ps.regs[8], 4);
        const auto psin = Tokens(ing["PSIN"]);
        for (size_t i = 0; i < psin.size() && i < 32; i++) {
            const u32 w = u32(Hex(psin[i]));
            std::memcpy(&regs.ps_inputs[i], &w, 4);
        }
        bool targets_ok = true;
        for (const auto& t : Tokens(ing["COL"])) targets_ok &= SetTarget(regs, t);
        if (!targets_ok) bad_target++;
        /* pass 1: where each descriptor sits */
        Gow3AotResult r1 = Gow3AotTranslate(regs, key.rect, key.vs, key.ps, key.targets);
        /* A175: among the recipes' fetch shaders of this VS, the one whose attributes read the V#s the console read */
        if (std::getenv("AOT_EXACT") && ing.count("FETCHV") && !Tokens(ing["FETCHV"]).empty()) {
            std::multiset<std::string> want;
            for (const auto& t : Tokens(ing["FETCHV"])) {
                const auto f4 = Split(t, ':');
                if (f4.size() >= 2) want.insert(f4[0] + ":" + f4[1]);
            }
            auto have = [](const Gow3AotResult& r) {
                std::multiset<std::string> h;
                for (const auto& a : r.layout[0].fetch) h.insert(std::to_string(a.sgpr_base) + ":" + std::to_string(a.dword_offset));
                return h;
            };
            if (have(r1) != want) {
                for (const auto* cand : FetchCandidates(key.vs)) {
                    const StageMemory cm = LayOut(vs, *cand);
                    AmdGpu::Regs alt = regs;
                    std::memcpy(alt.vs_program.user_data.data(), cm.user_data, 64);
                    Gow3AotResult rc = Gow3AotTranslate(alt, key.rect, key.vs, key.ps, key.targets);
                    if (rc.ok && have(rc) == want) {
                        regs = alt;
                        r1 = std::move(rc);
                        g_fetch_rechosen++;
                        break;
                    }
                }
            }
        }
        if (std::getenv("AOT_LAYOUT_OUT")) { /* each resource's place in the flat buffer with what the console logged for it */
            static FILE* lo = std::fopen("out/aot_build/layout.tsv", "w");
            std::fprintf(lo, "%016llx\t%016llx\t%s", (unsigned long long)key.vs, (unsigned long long)key.ps, f[5].c_str());
            for (int s = 0; s < 2; s++) {
                const auto& L = r1.layout[s];
                const auto imgs = Tokens(ing[s ? "PSIMG" : "VSIMG"]), smps = Tokens(ing[s ? "PSSMP" : "VSSMP"]), bufs = Tokens(ing[s ? "PSBUF" : "VSBUF"]);
                std::fprintf(lo, "\t%s", s ? "PS" : "VS");
                for (size_t i = 0; i < L.images.size(); i++)
                    std::fprintf(lo, " I%u:%s", L.images[i].offset[0], i < imgs.size() ? imgs[i].c_str() : "?");
                for (size_t i = 0; i < L.samplers.size(); i++)
                    std::fprintf(lo, " S%u:%s", L.samplers[i].offset[0], i < smps.size() ? Split(smps[i], ':')[0].c_str() : "?");
                for (size_t i = 0; i < L.buffers.size(); i++)
                    if (L.buffers[i].formatted) std::fprintf(lo, " B%u:%s", L.buffers[i].offset[0], i < bufs.size() ? bufs[i].c_str() : "?");
            }
            std::fprintf(lo, "\n");
            std::fflush(lo);
        }
        if (std::getenv("AOT_DEBUG") && key.vs == Hex(std::getenv("AOT_DEBUG"))) {
            for (int s = 0; s < 2; s++) {
                const auto& L = r1.layout[s];
                AOT_PRINTF("estagio %d: flat %zu dwords; ok1 %d err [%s]\n", s, L.flat.size(), int(r1.ok), r1.error.substr(0, 100).c_str());
                for (size_t i = 0; i < L.buffers.size(); i++) {
                    const auto& b = L.buffers[i];
                    AOT_PRINTF("  buf %zu special %d fmt %d mask %x off", i, int(b.special), int(b.formatted), b.load_mask);
                    for (u32 k = 0; k < b.dwords; k++) AOT_PRINTF(" %u", b.offset[k]);
                    AOT_PRINTF("\n");
                }
                for (size_t i = 0; i < L.images.size(); i++) {
                    const auto& b = L.images[i];
                    AOT_PRINTF("  img %zu arr %d mask %x off", i, int(b.is_array), b.load_mask);
                    for (u32 k = 0; k < b.dwords; k++) AOT_PRINTF(" %u", b.offset[k]);
                    AOT_PRINTF("\n");
                }
            }
            for (const auto& u : vs.usage) AOT_PRINTF("  uso VS tipo %02x slot %u reg %u flags %x\n", u.kind, u.slot, u.reg, u.flags);
        }
        std::vector<u32> flat[2] = {r1.layout[0].flat, r1.layout[1].flat};
        std::vector<Shader::Gcn::Gow3FetchWord> fetch;
        static const char* names[2][2] = {{"VSBUF", "VSIMG"}, {"PSBUF", "PSIMG"}};
        for (int s = 0; s < 2; s++) {
            const auto bufs = Tokens(ing[names[s][0]]), imgs = Tokens(ing[names[s][1]]);
            const auto& L = r1.layout[s];
            /* the token's last field is "size <= 64 KB", true for an empty buffer too; the stage's uniform buffer mask
             * (UboMask: size && size <= 64 KB) tells the two apart: a buffer that fits and is not in it was empty */
            const u32 ubo_mask = u32(Hex(f[6 + s]));
            for (size_t i = 0; i < L.buffers.size() && i < bufs.size(); i++)
                if (bufs[i] != "s" && !L.buffers[i].special) {
                    AmdGpu::Buffer b = BufferFrom(bufs[i]);
                    const auto parts = Split(bufs[i], '/');
                    if (parts.size() >= 7 && parts[6] == "1" && !(ubo_mask >> i & 1)) b.num_records = 0;
                    WriteSharp(flat[s], L.buffers[i], b);
                }
            for (size_t i = 0; i < L.images.size() && i < imgs.size(); i++)
                WriteSharp(flat[s], L.images[i], ImageFrom(imgs[i], L.images[i].is_array));
            /* S# dword 0 bits from the console's samplers (A175 lines and our own recipes): FORCE_UNNORMALIZED and
             * FORCE_DEGAMMA, the only S# bits that change the GLSL (AOT_SMP_MASK: others, 0: none) */
            if (ing.count(s ? "PSSMP" : "VSSMP")) {
                const char* sm_mask = std::getenv("AOT_SMP_MASK");
                const u32 mask = sm_mask ? u32(Hex(sm_mask)) : 0x108000u;
                const auto logged = Tokens(ing[s ? "PSSMP" : "VSSMP"]);
                for (size_t i = 0; i < L.samplers.size() && i < logged.size(); i++) {
                    const auto w = Split(logged[i], ':');
                    const auto& sm = L.samplers[i];
                    if (w.size() >= 1 && (sm.load_mask & 1) && sm.offset[0] < flat[s].size()) flat[s][sm.offset[0]] = u32(Hex(w[0])) & mask;
                }
            }
            if (const char* sw = std::getenv("AOT_SWORDS")) { /* "w0,w1,w2,w3" hex: every S# */
                const auto ws = Split(sw, ',');
                u32 w[4] = {};
                for (size_t k = 0; k < 4 && k < ws.size(); k++) w[k] = u32(Hex(ws[k]));
                for (const auto& sm : L.samplers)
                    for (u32 k = 0; k < sm.dwords; k++)
                        if ((sm.load_mask >> k & 1) && sm.offset[k] < flat[s].size()) flat[s][sm.offset[k]] = w[k];
            }
        }
        /* A175 lines: the console's own flattened user data and vertex V#s (exact replay); the fetch shader's pointer
         * goes to the tool's copy of its code */
        if (ing.count("CTEX")) {
            char id[64];
            std::snprintf(id, sizeof(id), "%016llx %016llx", (unsigned long long)key.ps, (unsigned long long)key.targets);
            ing["@key"] = id;
            ApplyContract(r1, ing, flat, fetch);
        }
        else if (ing.count("RPS") && !ApplyRecipe(r1, ing, flat, fetch)) {
            if (g_recipe.unmapped++ < 8)
                AOT_PRINTF("receita sem encaixe %016llx/%016llx: imagens %zu/%zu samplers %zu/%zu buffers %zu/%zu vertices %zu\n", (unsigned long long)key.vs,
                            (unsigned long long)key.ps, r1.layout[0].images.size(), r1.layout[1].images.size(), r1.layout[0].samplers.size(),
                            r1.layout[1].samplers.size(), r1.layout[0].buffers.size(), r1.layout[1].buffers.size(), r1.layout[0].fetch.size());
            continue;
        }
        const std::vector<u32> synth[2] = {flat[0], flat[1]}; /* the tool's own descriptors (ablation) */
        const bool exact_mode = std::getenv("AOT_EXACT") && ing.count("VSFLAT");
        if (exact_mode) {
            for (int s = 0; s < 2; s++) {
                const auto words = Tokens(ing[s ? "PSFLAT" : "VSFLAT"]);
                std::vector<u32> w;
                for (const auto& t : words) w.push_back(u32(Hex(t)));
                if (w.size() == flat[s].size()) flat[s] = w;
                else if (tried <= 5) AOT_PRINTF("tamanho do buffer achatado: console %zu aqui %zu\n", w.size(), flat[s].size());
            }
            for (const Usage& u : vs.usage)
                if (u.kind == 0x12 && u.reg + 1 < 16 && flat[0].size() > u.reg + 1u) {
                    flat[0][u.reg] = regs.vs_program.user_data[u.reg];
                    flat[0][u.reg + 1] = regs.vs_program.user_data[u.reg + 1];
                }
            fetch.clear();
            for (const auto& t : Tokens(ing["FETCHV"])) {
                const auto f4 = Split(t, ':');
                if (f4.size() < 6) continue;
                Shader::Gcn::Gow3FetchWord w{u8(std::atoi(f4[0].c_str())), u8(std::atoi(f4[1].c_str())), {}};
                for (int k = 0; k < 4; k++) w.words[k] = u32(Hex(f4[2 + k]));
                fetch.push_back(w);
            }
        }
        const std::vector<Shader::Gcn::Gow3FetchWord> exact_fetch = fetch;
        /* the first 16 dwords are the user data registers: the snapshot is taken only when they agree */
        for (int s = 0; s < 2; s++) {
            auto& ud = s ? regs.ps_program.user_data : regs.vs_program.user_data;
            for (size_t i = 0; i < 16 && i < flat[s].size(); i++) ud[i] = flat[s][i];
        }
        for (const auto& t : Tokens(ing["FETCH"])) {
            u32 sem = 0;
            const AmdGpu::Buffer b = VertexFrom(t, sem);
            for (const auto& a : r1.layout[0].fetch)
                if (a.semantic == sem) {
                    Shader::Gcn::Gow3FetchWord w{a.sgpr_base, a.dword_offset, {}};
                    std::memcpy(w.words, &b, 16);
                    fetch.push_back(w);
                }
        }
        /* pass 2: with the console's descriptors */
        Gow3AotResult r = Gow3AotTranslate(regs, key.rect, key.vs, key.ps, key.targets, &flat[0], &flat[1], fetch.empty() ? nullptr : &fetch);
        if (!r.ok) {
            if (tried <= 20) AOT_PRINTF("falhou %016llx/%016llx: %s %s\n", (unsigned long long)key.vs, (unsigned long long)key.ps, r.stage.c_str(), r.error.substr(0, 120).c_str());
            continue;
        }
        translated++;
        if (const char* dbg = std::getenv("AOT_CONTRACT_DEBUG"); dbg && (ing.count("CTEX") || dbg[0] == '2'))
            AOT_PRINTF("CINGR %016llx %016llx %s\n", (unsigned long long)key.ps, (unsigned long long)key.targets, r.ingredients.c_str());
        if (gen) gen->Add(key, r);
        if (std::getenv("AOT_ING_OUT")) { /* the console's ingredients line of what was made (comparison with a console log) */
            static FILE* io = std::fopen(std::getenv("AOT_ING_OUT"), "w");
            std::fputs(r.ingredients.c_str(), io);
        }
        if (const char* d = std::getenv("AOT_DUMP"); d && key.vs == Hex(d)) {
            static const char* n[3] = {"vs", "gs", "ps"};
            for (int st = 0; st < 3; st++) {
                if (r.src[st].empty()) continue;
                char path[128];
                std::snprintf(path, sizeof(path), "out/aot_build/dump_%016llx_%016llx_%s.glsl", (unsigned long long)key.vs, (unsigned long long)key.ps, n[st]);
                if (FILE* o = std::fopen(path, "w")) std::fputs(r.src[st].c_str(), o), std::fclose(o);
            }
        }
        auto c = console.find(key);
        if (c == console.end()) {
            no_record++;
            continue;
        }
        if (const char* dv = std::getenv("AOT_SHOW"); dv && key.ps == Hex(dv)) {
            AOT_PRINTF("aqui: %s", r.ingredients.c_str());
            AOT_PRINTF("flat PS: console %zu, pass1 %zu\n", Tokens(ing["PSFLAT"]).size(), r1.layout[1].flat.size());
        }
        if (const char* gd = std::getenv("AOT_GLSL_DIR")) {
            static const char* n[3] = {"vs", "gs", "ps"};
            for (int st = 0; st < 3; st += 2) {
                char path[512];
                std::snprintf(path, sizeof(path), "%s/%016llx_%016llx_%016llx_%s.glsl", gd, (unsigned long long)key.vs, (unsigned long long)key.ps,
                              (unsigned long long)key.targets, n[st]);
                FILE* g = std::fopen(path, "rb");
                if (!g) continue;
                std::string console_src;
                char tmp[65536];
                for (size_t k; (k = std::fread(tmp, 1, sizeof(tmp), g)) > 0;) console_src.append(tmp, k);
                std::fclose(g);
                if (console_src == r.src[st]) {
                    AOT_PRINTF("GLSL %s igual: %016llx/%016llx\n", n[st], (unsigned long long)key.vs, (unsigned long long)key.ps);
                    continue;
                }
                size_t i = 0;
                while (i < console_src.size() && i < r.src[st].size() && console_src[i] == r.src[st][i]) i++;
                const size_t from = console_src.rfind('\n', i) == std::string::npos ? 0 : console_src.rfind('\n', i) + 1;
                AOT_PRINTF("GLSL %s DIFERE %016llx/%016llx (console %zu bytes, aqui %zu) no byte %zu:\n  console: %s\n  aqui:    %s\n", n[st],
                            (unsigned long long)key.vs, (unsigned long long)key.ps, console_src.size(), r.src[st].size(), i,
                            console_src.substr(from, 160).c_str(), r.src[st].substr(from, 160).c_str());
            }
        }
        bool exact = false, spec = false;
        for (const auto& rec : c->second) {
            if (rec.spec == r.spec) spec = true;
            if (rec.spec == r.spec && std::memcmp(rec.module, r.module_hash, 24) == 0) exact = true;
        }
        if (std::getenv("AOT_CLASSES")) {
            static FILE* cl = std::fopen("out/aot_build/classes.tsv", "w");
            std::fprintf(cl, "%d\t%d\t%zu\t%zu\t%zu\t%s\t%s\t%d\t%016llx\t%016llx\n", int(exact), int(spec),
                         Tokens(ing["FETCH"]).size(), Tokens(ing["PSIMG"]).size(), Tokens(ing["PSIN"]).size(), ing["VSREG"].c_str(),
                         ing["PSREG"].c_str(), int(key.rect), (unsigned long long)key.vs, (unsigned long long)key.ps);
            std::fflush(cl);
        }
        if (exact && exact_mode && std::getenv("AOT_ABLATE")) Ablate(key, regs, r, flat, synth, exact_fetch,
                                                                    std::vector<Shader::Gcn::Gow3FetchWord>(fetch.begin() + exact_fetch.size(), fetch.end()), r1);
        if (exact) {
            same++;
            covered.insert({key, r.spec});
        } else if (spec) spec_only++;
        keys_tried.insert(key);
        /* what the console uses at the draw (resources, masks, registers, descriptors): the whole ingredients line, but the
         * fetch shader's address (the console's guest memory there, the tool's copy here) */
        if (exact) {
            auto mine = Split(std::string(r.ingredients, 0, r.ingredients.find('\n')), '\t');
            auto theirs = f;
            for (auto* v : {&mine, &theirs})
                for (auto& x : *v)
                    if (x.rfind("VSFLAT ", 0) == 0) {
                        auto w = Split(x, ' ');
                        if (w.size() > 2) w[1] = w[2] = "-";
                        x.clear();
                        for (auto& t : w) x += t + " ";
                    }
            bool all = mine.size() == theirs.size();
            for (size_t i = 1; all && i < mine.size(); i++) all = mine[i] == theirs[i];
            if (all) ingredients_same++;
            else {
                static int shown;
                for (size_t i = 1; i < mine.size() && i < theirs.size(); i++)
                    if (mine[i] != theirs[i] && shown++ < 8)
                        AOT_PRINTF("ingredientes %016llx/%016llx campo %zu: console [%s] aqui [%s]\n", (unsigned long long)key.vs, (unsigned long long)key.ps, i,
                                    theirs[i].substr(0, 160).c_str(), mine[i].substr(0, 160).c_str());
            }
        }
        /* the whole record, byte for byte (but TKey's padding after `rect`, never read) */
        for (const auto& rec : c->second) {
            if (rec.raw.size() != r.record.size()) continue;
            if (std::memcmp(rec.raw.data(), r.record.data(), 25) == 0 && std::memcmp(rec.raw.data() + 32, r.record.data() + 32, rec.raw.size() - 32) == 0) {
                bytes_same++;
                break;
            }
            static int shown;
            if (exact && shown++ < 4) {
                size_t i = 32;
                while (i < rec.raw.size() && rec.raw[i] == r.record[i]) i++;
                AOT_PRINTF("registro %016llx/%016llx: %zu bytes, o primeiro diferente em +%zu\n", (unsigned long long)key.vs, (unsigned long long)key.ps,
                            rec.raw.size(), i);
            }
        }
        if (!exact && std::getenv("AOT_TALLY")) {
            static FILE* tf = std::fopen("out/aot_build/tally.tsv", "w");
            const ConsoleRecord& c0 = c->second[0];
            std::fprintf(tf, "%d\t%d\t%d\t%zu\t%zu\n", int(spec), int(c0.module[0] == r.module_hash[0]), int(c0.module[2] == r.module_hash[2]),
                         Tokens(ing["FETCHV"]).size(), r.layout[0].fetch.size());
            std::fflush(tf);
        }
        if (!exact && tried - same <= 12) {
            /* what differs between the console's line and the one laid out here */
            const auto mine = Split(std::string(r.ingredients, 0, r.ingredients.find('\n')), '\t');
            for (size_t i = 1; i < f.size() && i < mine.size(); i++)
                if (f[i] != mine[i]) AOT_PRINTF("   campo %zu: console [%s] aqui [%s]\n", i, f[i].substr(0, 140).c_str(), mine[i].substr(0, 140).c_str());
        }
        if (!exact && tried - same <= 12)
            AOT_PRINTF("difere %016llx/%016llx: spec %016llx (console %016llx), modulos VS %016llx PS %016llx (console %016llx %016llx)\n",
                        (unsigned long long)key.vs, (unsigned long long)key.ps, (unsigned long long)r.spec,
                        (unsigned long long)c->second[0].spec, (unsigned long long)r.module_hash[0], (unsigned long long)r.module_hash[2],
                        (unsigned long long)c->second[0].module[0], (unsigned long long)c->second[0].module[2]);
    }
    std::fclose(in);
    AOT_PRINTF("programas %d: traduzidos %d; IGUAIS ao console (spec e modulos) %d; so a spec igual %d; sem registro no console %d; "
                "shader ausente nos WADs %d; alvo nao montado %d\n",
                tried, translated, same, spec_only, no_record, missing, bad_target);
    AOT_PRINTF("fetch shaders escolhidos de novo pelo layout: %d; registros identicos byte a byte: %d; ingredientes identicos: %d\n", g_fetch_rechosen,
                bytes_same, ingredients_same);
    {
        size_t console_records = 0;
        std::set<std::pair<Key, u64>> distinct;
        for (const Key& k : keys_tried)
            if (auto c = console.find(k); c != console.end())
                for (const auto& rec : c->second) distinct.insert({k, rec.spec});
        console_records = distinct.size();
        AOT_PRINTF("registros do console (chave+spec) refeitos exatamente: %zu de %zu nas chaves da entrada\n", covered.size(), console_records);
    }
    if (g_recipe.mapped || g_recipe.unmapped)
        AOT_PRINTF("receitas: %d encaixadas (%d ambiguas), %d sem encaixe\n", g_recipe.mapped, g_recipe.ambiguous, g_recipe.unmapped);
    if (g_contract.lines)
        AOT_PRINTF("contrato: %d linhas; imagens %d (%d sem slot), samplers %d (%d sem slot), atributos %d\n", g_contract.lines, g_contract.images,
                   g_contract.images_unmapped, g_contract.samplers, g_contract.samplers_unmapped, g_contract.attributes);
    return 0;
}

/* =====================================================================================================================
 * "preload" (A179, the community's tool): the whole pre-loading cache from the user's own copy of the game, one run:
 *   gow3_aot preload <WAD folder (PS4_LE)> <recipes-hash2-aes.bin> <output folder> [own_recipes.tsv ...] [-j N]
 * 1. scan: every PS4 shader in the WADs (its code found from the OrbShdr footer) with our code hash (FNV, the
 *    renderer's ShaderCode) and GOW3rehooked's (AES PieceHash), and the VS->PS pairs next to each other in a WAD;
 * 2. program lines (tools/aot/receitas.py): each pair's recipe variants with their colour targets, plus the
 *    console's own recipes (A179 receitas_proprias.tsv) when given;
 * 3. the lines translated and compiled by N copies of this program ("gerar"), each on its share;
 * 4. their output joined (tools/aot/juntar.py): tcache_aot.bin/.idx and dksh_pack.bin/.idx for sdmc:/switch/gow3/.
 * Nothing of the game leaves the user's PC: the game files are read where they are, the work files stay in the
 * output folder's "work" folder. The cache matches the NRO built from the same sources (its version is checked).
 * ================================================================================================================== */
#if defined(__x86_64__)
u64 Mix64(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}
/* GOW3rehooked's PieceHash::ShaderCode with AES-NI (src/gpu/piece_hash.cpp, GPL-2.0-or-later) */
__attribute__((target("aes,sse4.1"))) void AesBlock(const u8* p, __m128i& a, __m128i& b, __m128i& c, __m128i& d) {
    const auto w = _mm_loadu_si128((const __m128i*)p), x = _mm_loadu_si128((const __m128i*)(p + 16));
    const auto y = _mm_loadu_si128((const __m128i*)(p + 32)), z = _mm_loadu_si128((const __m128i*)(p + 48));
    a = _mm_aesenc_si128(a, w), b = _mm_aesenc_si128(b, x), c = _mm_aesenc_si128(c, y), d = _mm_aesenc_si128(d, z);
}
__attribute__((target("aes,sse4.1"))) u64 AesCodeHash(const u8* src, size_t size) {
    __m128i a = _mm_set_epi64x(0x123456789abcdef0ull, 0xfedcba9876543210ull);
    __m128i b = _mm_set_epi64x(0x243f6a8885a308d3ull, 0x13198a2e03707344ull);
    __m128i c = _mm_set_epi64x(0xa4093822299f31d0ull, 0x082efa98ec4e6c89ull);
    __m128i d = _mm_set_epi64x(0x452821e638d01377ull, 0xbe5466cf34e90c6cull);
    size_t i = 0;
    for (; size - i >= 64; i += 64) AesBlock(src + i, a, b, c, d);
    if (i != size) {
        alignas(16) u8 tail[64]{};
        std::memcpy(tail, src + i, size - i);
        AesBlock(tail, a, b, c, d);
    }
    a = _mm_aesenc_si128(a, b), c = _mm_aesenc_si128(c, d), a = _mm_aesenc_si128(a, c);
    const u64 x = u64(_mm_cvtsi128_si64(a)) ^ u64(_mm_extract_epi64(a, 1)) ^ size;
    return Mix64(x) | 1;
}
#elif defined(__aarch64__)
/* The same hash with the ARMv8 crypto extension (A204: the console's own pre-loading). x86 AESENC(a, k) is
 * MixColumns(SubBytes(ShiftRows(a))) xor k; ARM AESE(a, 0) is SubBytes(ShiftRows(a)), AESMC MixColumns. Checked
 * against AES-NI on 541 inputs of every length and alignment (same hash). */
u64 Mix64(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}
__attribute__((target("+crypto"))) inline uint8x16_t AesEnc(uint8x16_t a, uint8x16_t k) { return veorq_u8(vaesmcq_u8(vaeseq_u8(a, vdupq_n_u8(0))), k); }
inline uint8x16_t AesSet(u64 hi, u64 lo) { return vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(lo), vcreate_u64(hi))); }
__attribute__((target("+crypto"))) void AesBlock(const u8* p, uint8x16_t& a, uint8x16_t& b, uint8x16_t& c, uint8x16_t& d) {
    a = AesEnc(a, vld1q_u8(p)), b = AesEnc(b, vld1q_u8(p + 16)), c = AesEnc(c, vld1q_u8(p + 32)), d = AesEnc(d, vld1q_u8(p + 48));
}
__attribute__((target("+crypto"))) u64 AesCodeHash(const u8* src, size_t size) {
    uint8x16_t a = AesSet(0x123456789abcdef0ull, 0xfedcba9876543210ull);
    uint8x16_t b = AesSet(0x243f6a8885a308d3ull, 0x13198a2e03707344ull);
    uint8x16_t c = AesSet(0xa4093822299f31d0ull, 0x082efa98ec4e6c89ull);
    uint8x16_t d = AesSet(0x452821e638d01377ull, 0xbe5466cf34e90c6cull);
    size_t i = 0;
    for (; size - i >= 64; i += 64) AesBlock(src + i, a, b, c, d);
    if (i != size) {
        alignas(16) u8 tail[64]{};
        std::memcpy(tail, src + i, size - i);
        AesBlock(tail, a, b, c, d);
    }
    a = AesEnc(a, b), c = AesEnc(c, d), a = AesEnc(a, c);
    const uint64x2_t q = vreinterpretq_u64_u8(a);
    return Mix64(vgetq_lane_u64(q, 0) ^ vgetq_lane_u64(q, 1) ^ size) | 1;
}
#else
u64 AesCodeHash(const u8*, size_t) { return 0; }
#endif

/* A274: the game's own data read during the scan (tools/aot/contrato.cpp): the EBOOT's tables first, from the dump's
 * eboot.bin at the game's root (<game>/eboot.bin beside <game>/EXEC/WAD/PS4_LE, as main.c finds it); without it the scan
 * goes on with recipes alone */
bool g_contract_on = false;
std::string g_contract_note;
bool ContractBegin(const std::string& wads) {
    g_contract_on = false;
    /* the game's root three folders up (no ".." in the path: the console's sdmc does not resolve it) */
    std::string root = wads;
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    for (int up = 0; up < 3; up++) {
        const size_t cut = root.find_last_of('/');
        root = cut == std::string::npos ? std::string(".") : root.substr(0, cut);
    }
    const std::string path = root + "/eboot.bin";
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        g_contract_note = "sem eboot.bin em " + path + ": so as receitas";
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    std::vector<u8> d(size_t(std::max(0L, std::ftell(f))));
    std::fseek(f, 0, SEEK_SET);
    const bool read = !d.empty() && std::fread(d.data(), 1, d.size(), f) == d.size();
    std::fclose(f);
    std::string error;
    if (!read || !Contrato::LoadEboot(d.data(), d.size(), error)) {
        g_contract_note = "eboot.bin: " + (read ? error : std::string("nao lido")) + " (so as receitas)";
        return false;
    }
    g_contract_on = true;
    return true;
}

/* 1. the shaders of every WAD: g_where and g_fnv_to_aes as hashmap.tsv gives them, and the adjacent VS -> PS pairs */
std::vector<std::pair<u64, u64>> ScanWads(const std::string& dir, size_t& shaders, size_t& wads) {
    g_wad_dir = dir;
    std::vector<std::string> files;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() > 4 && (n.substr(n.size() - 4) == ".WAD" || n.substr(n.size() - 4) == ".wad")) files.push_back(n);
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    std::vector<std::pair<u64, u64>> pairs;
    std::set<std::pair<u64, u64>> seen_pairs;
    shaders = 0, wads = files.size();
    for (const auto& name : files) {
        const Mapped& m = Map(name);
        if (!m.data || m.size < 64) continue;
        if (g_contract_on) Contrato::ScanWad(name, m.data, m.size); /* A274 */
        const u8* data = m.data;
        const size_t size = m.size;
        struct Prev {
            size_t code;
            u32 type;
            u64 fnv;
        };
        std::optional<Prev> prev;
        for (size_t cur = 0; cur + 28 <= size;) {
            const auto* f = static_cast<const u8*>(memmem(data + cur, size - cur, "OrbShdr", 7));
            if (!f) break;
            const size_t footer = size_t(f - data);
            cur = footer + 1;
            if (footer + 12 > size) break;
            const u32 flags = R32(f + 8), length = flags >> 8, type = (flags >> 2) & 15;
            if (!length || length % 4 || length > footer) continue;
            const size_t latest = footer - length, earliest = latest > 4096 ? latest - 4096 : 0;
            size_t start = latest;
            bool ok = false;
            for (;;) {
                if (start + 8 <= footer && R32(data + start) == 0xbeeb03ffu && start + (u64(R32(data + start + 4)) + 1) * 8 == footer) {
                    ok = true;
                    break;
                }
                if (start == earliest) break;
                --start;
            }
            if (!ok) continue;
            u64 fnv = 1469598103934665603ull;
            for (size_t w = 0; w < 16384 && start + w * 4 + 4 <= size; w++) {
                const u32 x = R32(data + start + w * 4);
                fnv = (fnv ^ x) * 1099511628211ull;
                if (x == 0xbf810000u) break;
            }
            shaders++;
            if (!g_where.count(fnv)) g_where[fnv] = {name, start, type};
            g_fnv_to_aes[fnv] = AesCodeHash(data + start, footer - start);
            if (prev && prev->type == 1 && type == 0 && start - prev->code < (1u << 16) && seen_pairs.insert({prev->fnv, fnv}).second)
                pairs.push_back({prev->fnv, fnv});
            prev = Prev{start, type, fnv};
        }
#ifdef GOW3_AOT_CONSOLE_IO
        UnmapWad(name);
        static size_t scanned;
        if (g_scan_progress && !g_scan_progress(int(++scanned), int(files.size()))) break;
#endif
    }
    return pairs;
}

/* 2. GOW3rehooked's recipes (shader_recipes.h/.cpp: G3RP 1; RecipeHead 200 bytes, then the slots' Pack words, then the
 * fetch shader's words for type 3; type 4 a PipelineRecipe of 144 bytes) */
struct RecipeHead {
    u64 code, fetch;
    u32 rsrc1, rsrc2, ena, addr, col_format, threads[3], cntl[32];
    u8 mrt_class[8], mrt_map[8];
    u16 nspec;
    u8 stage, rect;
    u32 reserved;
};
static_assert(sizeof(RecipeHead) == 200);
struct FullRecipe {
    RecipeHead h;
    u64 id;
    std::vector<u64> spec;
    std::vector<u32> fetch;
};
struct RecipeBook {
    std::unordered_map<u64, std::vector<FullRecipe>> by_code; /* AES code hash */
    std::map<std::pair<u64, u64>, std::set<std::vector<u32>>> pipelines; /* (VS Id, PS Id) -> colour VkFormats */
};
RecipeBook ReadRecipeBook(const std::string& path, bool& ok) {
    RecipeBook book;
    ok = false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return book;
    std::vector<u8> d;
    std::fseek(f, 0, SEEK_END);
    d.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    const bool read = std::fread(d.data(), 1, d.size(), f) == d.size();
    std::fclose(f);
    if (!read || d.size() < 8 || R32(d.data()) != 0x50523347u || R32(d.data() + 4) != 1) return book;
    for (size_t at = 8; at + 8 <= d.size();) {
        const u32 type = R32(&d[at]), size = R32(&d[at + 4]);
        const u8* b = &d[at + 8];
        if (at + 8 + size > d.size()) break;
        at += 8 + size;
        if ((type == 1 || type == 3) && size >= sizeof(RecipeHead)) {
            FullRecipe r;
            std::memcpy(&r.h, b, sizeof(r.h));
            const size_t spec_end = sizeof(RecipeHead) + r.h.nspec * 8ull;
            if (size < spec_end || (r.h.fetch && type == 1)) continue; /* the engine's fetch shader not kept: cannot be built */
            r.spec.resize(r.h.nspec);
            std::memcpy(r.spec.data(), b + sizeof(RecipeHead), r.h.nspec * 8ull);
            r.fetch.resize((size - spec_end) / 4);
            std::memcpy(r.fetch.data(), b + spec_end, r.fetch.size() * 4);
            RecipeHead k = r.h;
            k.reserved &= ~(1u << 16);
            r.id = XXH3_64bits_withSeed(b + sizeof(RecipeHead), r.h.nspec * 8ull, XXH3_64bits(&k, sizeof(k)));
            book.by_code[r.h.code].push_back(std::move(r));
        } else if (type == 4 && size >= 144) {
            u64 vs, ps;
            std::memcpy(&vs, b, 8), std::memcpy(&ps, b + 8, 8);
            const u8* st = b + 24;
            u32 colors[8];
            std::memcpy(colors, st, 32);
            const u32 n = std::min<u32>(st[40], 8);
            book.pipelines[{vs, ps}].insert(std::vector<u32>(colors, colors + n));
        }
    }
    ok = true;
    return book;
}

/* the colour targets of a line: CB data format and number type from their pipelines' VkFormats, the conversion and
 * swizzle the console logs with them; without a pipeline, the formats the game uses for each export format */
struct CbFormat {
    u32 dfmt, nfmt;
};
bool VkToCb(u32 vk, CbFormat& f) {
    static const std::map<u32, CbFormat> table = {{43, {10, 9}}, {37, {10, 0}}, {50, {10, 9}}, {44, {10, 0}}, {83, {5, 7}},  {100, {4, 7}},
                                                  {97, {12, 7}}, {76, {2, 7}},  {103, {11, 7}}, {109, {14, 7}}, {9, {1, 0}}, {16, {3, 0}},
                                                  {64, {9, 0}},  {91, {12, 0}}, {77, {5, 0}}};
    auto it = table.find(vk);
    if (it == table.end()) return false;
    f = it->second;
    return true;
}
const char* CbExtra(const CbFormat& f) {
    if (f.dfmt == 10 && (f.nfmt == 9 || f.nfmt == 0)) return "0/%u/6547";
    if (f.dfmt == 5 && f.nfmt == 7) return "0/%u/5400";
    if (f.dfmt == 4 && f.nfmt == 7) return "0/%u/4000";
    return nullptr;
}
struct Target {
    u32 cb;
    CbFormat fmt;
    u32 exp;
};
std::vector<std::string> RecipeLines(const std::vector<std::pair<u64, u64>>& pairs, const RecipeBook& book, size_t& pair_count) {
    std::vector<std::string> lines;
    std::set<std::tuple<u64, u64, u64, u8, u64, u64>> seen;
    pair_count = 0;
    size_t pair_index = 0;
    for (const auto& [vs, ps] : pairs) {
        if (g_keepalive && !(++pair_index % 500) && !g_keepalive("receitas", int(pair_index), int(pairs.size()))) break;
        auto va = g_fnv_to_aes.find(vs), pa = g_fnv_to_aes.find(ps);
        if (va == g_fnv_to_aes.end() || pa == g_fnv_to_aes.end()) continue;
        auto vr_it = book.by_code.find(va->second), pr_it = book.by_code.find(pa->second);
        if (vr_it == book.by_code.end() || pr_it == book.by_code.end()) continue;
        std::vector<const FullRecipe*> vrs, prs;
        for (const auto& r : vr_it->second)
            if (r.h.stage == 0) vrs.push_back(&r);
        for (const auto& r : pr_it->second)
            if (r.h.stage == 1) prs.push_back(&r);
        if (vrs.empty() || prs.empty()) continue;
        pair_count++;
        std::vector<std::pair<const FullRecipe*, const FullRecipe*>> combos, drawn;
        for (auto* v : vrs)
            for (auto* p : prs) {
                combos.push_back({v, p});
                if (book.pipelines.count({v->id, p->id})) drawn.push_back({v, p});
            }
        if (!drawn.empty()) combos = drawn; /* the variants drawn together in their runs */
        for (const auto& [vr, pr] : combos) {
            u32 exports[8];
            for (u32 cb = 0; cb < 8; cb++) exports[cb] = pr->h.col_format >> (4 * cb) & 15;
            std::vector<std::vector<Target>> sets;
            if (auto pl = book.pipelines.find({vr->id, pr->id}); pl != book.pipelines.end()) {
                for (const auto& formats : pl->second) {
                    std::vector<Target> t;
                    bool known = true;
                    for (u32 cb = 0; cb < formats.size(); cb++) {
                        if (!formats[cb]) continue;
                        CbFormat f;
                        if (!VkToCb(formats[cb], f)) {
                            known = false;
                            break;
                        }
                        t.push_back({cb, f, exports[cb]});
                    }
                    if (known) sets.push_back(t);
                }
            }
            if (sets.empty()) {
                /* without a pipeline: per exported MRT, the CB formats the game draws to with that export format */
                std::vector<std::vector<Target>> choices;
                bool known = true;
                for (u32 cb = 0; cb < 8 && known; cb++) {
                    if (!exports[cb]) continue;
                    std::vector<Target> c;
                    if (exports[cb] == 4) c = {{cb, {10, 9}, 4}, {cb, {10, 0}, 4}};
                    else if (exports[cb] == 9) c = {{cb, {10, 9}, 9}, {cb, {4, 7}, 9}};
                    known = !c.empty();
                    choices.push_back(c);
                }
                if (!known) continue;
                sets.push_back({});
                for (const auto& c : choices) {
                    std::vector<std::vector<Target>> next;
                    for (const auto& s : sets)
                        for (const auto& t : c)
                            if (next.size() < 4) {
                                auto n = s;
                                n.push_back(t);
                                next.push_back(n);
                            }
                    sets = next;
                }
            }
            for (const auto& t : sets) {
                std::string col;
                u64 targets = 0;
                bool ok = true;
                for (const auto& x : t) {
                    const char* extra = CbExtra(x.fmt);
                    if (!extra) {
                        ok = false;
                        break;
                    }
                    char e[32], b[64];
                    std::snprintf(e, sizeof(e), extra, x.exp);
                    std::snprintf(b, sizeof(b), "%s%u:%u/%u/%s", col.empty() ? "" : " ", x.cb, x.fmt.dfmt, x.fmt.nfmt, e);
                    col += b;
                    targets ^= u64((x.fmt.dfmt << 8) | (x.fmt.nfmt << 4) | x.exp) << (x.cb * 8);
                }
                if (!ok || !seen.insert({vs, ps, targets, vr->h.rect, vr->id, pr->id}).second) continue;
                char head[160];
                std::snprintf(head, sizeof(head), "0\t%016llx\t%016llx\t%016llx\t%u\tR%08llx%08llx\t3fff\t3fff\tPSIN", (unsigned long long)vs,
                              (unsigned long long)ps, (unsigned long long)targets, unsigned(vr->h.rect), (unsigned long long)(vr->id >> 32),
                              (unsigned long long)(pr->id >> 32));
                std::string l = head;
                char b[24];
                for (u32 i = 0; i < 32; i++) std::snprintf(b, sizeof(b), " %x", pr->h.cntl[i]), l += b;
                l += "\tCOL " + col + "\tRVS";
                for (u64 w : vr->spec) std::snprintf(b, sizeof(b), " %llx", (unsigned long long)w), l += b;
                l += "\tRPS";
                for (u64 w : pr->spec) std::snprintf(b, sizeof(b), " %llx", (unsigned long long)w), l += b;
                l += "\tRFETCH";
                for (u32 w : vr->fetch) std::snprintf(b, sizeof(b), " %x", w), l += b;
                lines.push_back(l + "\n");
            }
        }
    }
    return lines;
}

/* 4. the workers' output joined (tools/aot/juntar.py): one record per program and specialization, one copy of each
 * module, the index rebuilt */
/* A355: the light checks of a file in the game's format ("LCV1", Gow3LightCull::kCacheVersion, LightRecords); false when
 * it is missing or of another version */
bool ReadLights(const std::string& path, std::vector<LightRecord>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char head[4] = {};
    u32 version = 0;
    const bool ok = std::fread(head, 1, 4, f) == 4 && !std::memcmp(head, "LCV1", 4) && std::fread(&version, 4, 1, f) == 1 &&
                    version == Gow3AotLightVersion();
    LightRecord r;
    while (ok && std::fread(&r, sizeof(r), 1, f) == 1)
        if (r.vs && (r.state == 2 || r.state == -1)) out.push_back(r);
    std::fclose(f);
    return ok;
}
bool WriteLights(const std::string& path, const std::vector<LightRecord>& records) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const u32 version = Gow3AotLightVersion();
    std::fwrite("LCV1", 1, 4, f);
    std::fwrite(&version, 4, 1, f);
    std::fwrite(records.data(), sizeof(LightRecord), records.size(), f);
    const bool ok = !std::ferror(f);
    return std::fclose(f) == 0 && ok;
}
/* the blocks' light checks into out/<the game's file>, one per VS; -1: not written */
long JoinLights(const std::string& out, const std::vector<std::string>& parts) {
    const std::string name = Gow3AotLightFile();
    if (name.empty()) return 0;
    std::vector<LightRecord> all, part;
    std::set<u64> seen;
    for (const auto& dir : parts) {
        part.clear();
        ReadLights(dir + "/" + name, part);
        for (const auto& r : part)
            if (seen.insert(r.vs).second) all.push_back(r);
    }
    return WriteLights(out + "/" + name, all) ? long(all.size()) : -1;
}
/* at the install: the checks the game itself kept that the [Y] did not make (programs only the game met), then the
 * [Y]'s; the file in use kept as .antigo like the packs */
long InstallLights(const std::string& out, const std::string& install) {
    const std::string name = Gow3AotLightFile();
    if (name.empty()) return 0;
    std::vector<LightRecord> made, old, all;
    if (!ReadLights(out + "/" + name, made)) return -1;
    std::set<u64> seen;
    for (const auto& r : made) seen.insert(r.vs);
    ReadLights(install + "/" + name, old);
    long kept = 0;
    for (const auto& r : old)
        if (seen.insert(r.vs).second) all.push_back(r), kept++;
    all.insert(all.end(), made.begin(), made.end());
    const std::string cur = install + "/" + name, now = out + "/" + name;
    if (!WriteLights(now, all)) return -1;
    std::remove((cur + ".antigo").c_str());
    std::rename(cur.c_str(), (cur + ".antigo").c_str());
    return std::rename(now.c_str(), cur.c_str()) == 0 ? kept : -1;
}
bool JoinParts(const std::string& out, const std::vector<std::string>& parts, size_t& programs, size_t& modules, u64& bytes) {
    struct Entry {
        u64 vs, ps, targets;
        u8 rect, pad[7];
        u64 offset;
        u32 size, pad2;
    };
    static_assert(sizeof(Entry) == 48);
    FILE* tc = OpenBig(out + "/tcache_aot.bin", "wb");
    FILE* pk = OpenBig(out + "/dksh_pack.bin", "wb");
    if (!tc || !pk) return false;
    const u64 version = Gow3AotTCacheVersion();
    const u32 magic = 0x31415447;
    std::fwrite(&magic, 4, 1, tc), std::fwrite(&version, 8, 1, tc);
    u64 tc_at = 12, pk_at = 0;
    std::set<std::tuple<u64, u64, u64, u8, u64>> seen;
    std::set<u64> seen_modules;
    std::vector<Entry> entries;
    struct PackEntry {
        u64 hash;
        u32 offset, size;
    };
    std::vector<PackEntry> pack;
    auto read_all = [](const std::string& path) {
        std::vector<u8> d;
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            d.resize(size_t(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
            std::fclose(f);
        }
        return d;
    };
    size_t part_index = 0;
    for (const auto& dir : parts) {
        if (g_keepalive) g_keepalive("juntando", int(++part_index), int(parts.size()));
        const auto idx = read_all(dir + "/tcache_aot.idx"), bin = read_all(dir + "/tcache_aot.bin");
        if (idx.size() >= 16 && R32(idx.data()) == 0x31495447u) {
            u64 v;
            std::memcpy(&v, idx.data() + 4, 8);
            const u32 count = R32(idx.data() + 12);
            for (u32 i = 0; v == version && i < count && 16 + (i + 1) * sizeof(Entry) <= idx.size(); i++) {
                Entry e;
                std::memcpy(&e, idx.data() + 16 + i * sizeof(Entry), sizeof(e));
                if (e.offset + e.size > bin.size() || e.size < 40) continue;
                u64 spec;
                std::memcpy(&spec, bin.data() + e.offset + 32, 8);
                if (!seen.insert({e.vs, e.ps, e.targets, e.rect, spec}).second) continue;
                std::fwrite(&e.size, 4, 1, tc);
                std::fwrite(bin.data() + e.offset, 1, e.size, tc);
                e.offset = tc_at + 4;
                entries.push_back(e);
                tc_at += 4 + e.size;
            }
        }
        const auto pidx = read_all(dir + "/dksh_pack.idx"), pbin = read_all(dir + "/dksh_pack.bin");
        for (size_t at = 8; at + sizeof(PackEntry) <= pidx.size(); at += sizeof(PackEntry)) {
            PackEntry e;
            std::memcpy(&e, pidx.data() + at, sizeof(e));
            if (u64(e.offset) + e.size > pbin.size() || !seen_modules.insert(e.hash).second) continue;
            std::fwrite(pbin.data() + e.offset, 1, e.size, pk);
            pack.push_back({e.hash, u32(pk_at), e.size});
            pk_at += e.size;
        }
    }
    const bool written = !std::ferror(tc) && !std::ferror(pk);
    std::fclose(tc), std::fclose(pk);
    if (FILE* f = std::fopen((out + "/tcache_aot.idx").c_str(), "wb")) {
        const u32 imagic = 0x31495447, count = u32(entries.size());
        std::fwrite(&imagic, 4, 1, f), std::fwrite(&version, 8, 1, f), std::fwrite(&count, 4, 1, f);
        std::fwrite(entries.data(), sizeof(Entry), entries.size(), f);
        std::fclose(f);
    }
    if (FILE* f = std::fopen((out + "/dksh_pack.idx").c_str(), "wb")) {
        const u32 header[2] = {0x584b4447, 1};
        std::fwrite(header, 4, 2, f);
        std::fwrite(pack.data(), sizeof(PackEntry), pack.size(), f);
        std::fclose(f);
    }
    programs = entries.size(), modules = pack.size(), bytes = tc_at + pk_at;
    return written;
}

std::string SelfPath(const char* argv0) {
    char b[4096];
    const ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
    if (n > 0) return std::string(b, size_t(n));
    return argv0;
}

#ifndef GOW3_AOT_CONSOLE
int Preload(int argc, char** argv) {
    std::vector<std::string> args, own;
    int jobs = int(std::max(1u, std::thread::hardware_concurrency()));
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-j" && i + 1 < argc) jobs = std::max(1, std::atoi(argv[++i]));
        else args.push_back(a);
    }
    if (args.size() < 3) {
        std::fprintf(stderr, "usage: gow3_preload <game WAD folder> <recipes-hash2-aes.bin> <output folder> [own recipes .tsv ...] [-j jobs]\n"
                             "       (or: gow3_aot preload ...)\n");
        return 1;
    }
    const std::string wads = args[0], recipes = args[1], out = args[2];
    for (size_t i = 3; i < args.size(); i++) own.push_back(args[i]);
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    mkdir(out.c_str(), 0755);
    const std::string work = out + "/work";
    mkdir(work.c_str(), 0755);
    AOT_PRINTF("[1/4] scanning the game's WAD files in %s\n", wads.c_str());
    std::fflush(stdout);
    size_t shaders = 0, wad_count = 0;
    ContractBegin(wads); /* A274: the game's own data, read in the same scan */
    const auto pairs = ScanWads(wads, shaders, wad_count);
    if (!shaders) {
        std::fprintf(stderr, "no shaders found: the folder must hold the game's .WAD files (CUSA01623 .../EXEC/WAD/PS4_LE)\n");
        return 1;
    }
    std::vector<std::string> contract;
    if (g_contract_on) {
        Contrato::Finish(contract);
        AOT_PRINTF("      %s\n", Contrato::Report().c_str());
    } else AOT_PRINTF("      contract: %s\n", g_contract_note.c_str());
    AOT_PRINTF("      %zu WAD files, %zu shaders, %zu VS/PS pairs (%.0f s)\n", wad_count, shaders, pairs.size(), elapsed());
    if (FILE* f = std::fopen((work + "/hashmap.tsv").c_str(), "w")) {
        for (const auto& [h, w] : g_where)
            std::fprintf(f, "%016llx\t%016llx\t%u\t0\t%s\t%zu\n", (unsigned long long)h, (unsigned long long)g_fnv_to_aes[h], w.type, w.wad.c_str(), w.offset);
        std::fclose(f);
    }
    AOT_PRINTF("[2/4] reading the recipes %s\n", recipes.c_str());
    std::fflush(stdout);
    bool ok = false;
    const RecipeBook book = ReadRecipeBook(recipes, ok);
    if (!ok && contract.empty()) {
        std::fprintf(stderr, "cannot read the recipes file (GOW3rehooked's recipes-hash2-aes.bin, G3RP format 1) and no eboot.bin for the contract\n");
        return 1;
    }
    if (!ok) AOT_PRINTF("      no recipes file: the game's own data alone\n");
    size_t pair_count = 0;
    auto lines = ok ? RecipeLines(pairs, book, pair_count) : std::vector<std::string>{};
    for (const auto& l : contract) lines.push_back(l + "\n");
    size_t own_lines = 0;
    for (const auto& path : own)
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            static char b[1 << 16];
            while (std::fgets(b, sizeof(b), f))
                if (b[0] != '#' && std::strchr(b, '\t')) lines.push_back(b), own_lines++;
            std::fclose(f);
        } else std::fprintf(stderr, "      cannot read %s (skipped)\n", path.c_str());
    AOT_PRINTF("      %zu programs to build: %zu pairs with recipes, %zu lines of the console's own recipes\n", lines.size(), pair_count, own_lines);
    /* a pair's lines go to one worker (its variants share modules) */
    std::vector<FILE*> shards(size_t(jobs), nullptr);
    std::vector<size_t> shard_lines(size_t(jobs), 0);
    for (int i = 0; i < jobs; i++) shards[size_t(i)] = std::fopen((work + "/lines_" + std::to_string(i) + ".tsv").c_str(), "w");
    for (const auto& l : lines) {
        const size_t t1 = l.find('\t'), t2 = l.find('\t', t1 + 1), t3 = l.find('\t', t2 + 1);
        const u64 h = (Hex(l.substr(t1 + 1, t2 - t1 - 1)) * 31 + Hex(l.substr(t2 + 1, t3 - t2 - 1))) * 0x9E3779B97F4A7C15ull;
        const size_t s = size_t(h >> 33) % size_t(jobs);
        std::fputs(l.c_str(), shards[s]);
        shard_lines[s]++;
    }
    for (FILE* f : shards) std::fclose(f);
    AOT_PRINTF("[3/4] translating and compiling with %d processes (this takes a while)\n", jobs);
    std::fflush(stdout);
    const std::string self = SelfPath(argv[0]);
    std::vector<pid_t> pids;
    std::vector<std::string> parts;
    for (int i = 0; i < jobs; i++) {
        if (!shard_lines[size_t(i)]) continue;
        const std::string part = work + "/part_" + std::to_string(i), lines_path = work + "/lines_" + std::to_string(i) + ".tsv",
                          log = work + "/log_" + std::to_string(i) + ".txt", hashmap = work + "/hashmap.tsv";
        mkdir(part.c_str(), 0755);
        parts.push_back(part);
        std::vector<std::string> a = {self, "gerar", wads, hashmap, lines_path, "/dev/null", recipes, part};
        std::vector<char*> av;
        for (auto& x : a) av.push_back(x.data());
        av.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        setenv("AOT_PROGRESS", (part + "/progress").c_str(), 1);
        pid_t pid = 0;
        if (posix_spawn(&pid, self.c_str(), &fa, nullptr, av.data(), environ) == 0) pids.push_back(pid);
        else std::fprintf(stderr, "      could not start worker %d\n", i);
        posix_spawn_file_actions_destroy(&fa);
    }
    unsetenv("AOT_PROGRESS");
    size_t running = pids.size();
    double last = 0;
    while (running) {
        int status = 0;
        const pid_t done = waitpid(-1, &status, WNOHANG);
        if (done > 0) {
            running--;
            continue;
        }
        if (elapsed() - last >= 15) {
            last = elapsed();
            size_t made = 0;
            for (const auto& part : parts)
                if (FILE* f = std::fopen((part + "/progress").c_str(), "r")) {
                    unsigned long n = 0;
                    if (std::fscanf(f, "%lu", &n) == 1) made += n;
                    std::fclose(f);
                }
            AOT_PRINTF("      %zu of %zu programs (%.0f%%), %.0f min\n", made, lines.size(), 100.0 * made / std::max<size_t>(1, lines.size()), last / 60);
            std::fflush(stdout);
        }
        usleep(200000);
    }
    AOT_PRINTF("[4/4] joining into %s\n", out.c_str());
    size_t programs = 0, modules = 0;
    u64 bytes = 0;
    if (!JoinParts(out, parts, programs, modules, bytes)) {
        std::fprintf(stderr, "writing the output failed (disk full?)\n");
        return 1;
    }
    const long light_checks = JoinLights(out, parts); /* A355 */
    const std::string light_file = Gow3AotLightFile();
    AOT_PRINTF("done in %.0f min: %zu programs, %zu shader modules, %ld light VS checked, %.0f MB.\n"
                "Copy tcache_aot.bin, tcache_aot.idx, dksh_pack.bin, dksh_pack.idx%s%s to sdmc:/switch/gow3/ (replace the old\n"
                "files). The \"work\" folder can be deleted.\n",
                elapsed() / 60, programs, modules, light_checks, bytes / 1048576.0, light_file.empty() || light_checks < 0 ? "" : " and ",
                light_checks < 0 ? "" : light_file.c_str());
    return 0;
}
#endif /* !GOW3_AOT_CONSOLE */
#if defined(GOW3_AOT_CONSOLE) || defined(GOW3_AOT_PARALLEL_TEST)
/* Our own recipes (A213): the programs this console translated in game (receitas_proprias.tsv, A179), the book of the
 * programs it used (livro_proprio.tsv, A209) and the older logs that are not among the recipe lines yet (key and specialization), into
 * `path`, with the byte where each one starts. Whole lines only (a session cut short can leave half of one at the end). */
long OwnRecipeLines(const std::string& from_dir, const std::string& path, std::set<std::pair<std::string, std::string>>& seen,
                    std::vector<long>& at) {
    FILE* o = OpenBig(path, "w");
    if (!o) return 0;
    long bytes = 0;
    std::string line;
    static char b[1 << 16];
    /* (receitas_proprias_antigas.tsv: older rounds taken off the console; ingredientes.tsv: A174's log of every program) */
    for (const char* name : {"receitas_proprias.tsv", "receitas_proprias_antigas.tsv", "livro_proprio.tsv", "ingredientes.tsv"}) {
        FILE* f = std::fopen((from_dir + "/" + name).c_str(), "r");
        if (!f) continue;
        line.clear();
        while (std::fgets(b, sizeof(b), f)) {
            line += b;
            if (line.back() != '\n') continue; /* longer than the buffer: the rest comes next */
            const auto fields = Split(line.substr(0, line.size() - 1), '\t');
            if (line[0] != '#' && fields.size() >= 9 && seen.insert({fields[1] + fields[2] + fields[3] + fields[4], fields[5]}).second) {
                at.push_back(bytes);
                std::fputs(line.c_str(), o);
                bytes += long(line.size());
            }
            line.clear();
        }
        std::fclose(f);
    }
    if (std::fclose(o) != 0) at.clear(), bytes = 0;
    return bytes;
}

/* The console's own pre-loading (A204): the community tool's steps in this process, on one thread (the translator's
 * snapshots are globals). base: sdmc:/switch/gow3; out: the folder written (tcache_aot.* and dksh_pack.*, then the
 * work folder); max: programs to build (0: all). The scan (hashmap.tsv, pairs.tsv in work/) is kept and reused. */
int ConsolePreload(const std::string& wads, const std::string& recipes, const std::string& out, int max, void (*say)(const char*),
                   const std::string& install) {
    char msg[256];
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    mkdir(out.c_str(), 0755);
    const std::string work = out + "/work";
    mkdir(work.c_str(), 0755);
    std::vector<std::pair<u64, u64>> pairs;
    g_wad_dir = wads;
    /* A274: a scan from before the contract (no contrato.tsv) is made again, and the program list with it */
    if (FILE* c = std::fopen((work + "/contrato.tsv").c_str(), "r")) std::fclose(c);
    else std::remove((work + "/pairs.tsv").c_str()), std::remove((work + "/lines.feito").c_str());
    if (FILE* f = std::fopen((work + "/pairs.tsv").c_str(), "r")) {
        /* a scan done before: hashmap.tsv and the pairs */
        unsigned long long a, b;
        while (std::fscanf(f, "%llx %llx", &a, &b) == 2) pairs.push_back({a, b});
        std::fclose(f);
        if (FILE* h = std::fopen((work + "/hashmap.tsv").c_str(), "r")) {
            char line[512];
            while (std::fgets(line, sizeof(line), h)) {
                const auto p = Split(std::string(line, std::strcspn(line, "\n")), '\t');
                if (p.size() < 6) continue;
                const u64 k = Hex(p[0]);
                g_where[k] = {p[4], size_t(std::strtoull(p[5].c_str(), nullptr, 10)), u32(std::atoi(p[2].c_str()))};
                g_fnv_to_aes[k] = Hex(p[1]);
            }
            std::fclose(h);
        }
        std::snprintf(msg, sizeof(msg), "[1/4] varredura anterior: %zu shaders, %zu pares VS/PS", g_where.size(), pairs.size());
        say(msg);
    } else {
        say("[1/4] varrendo os WADs do jogo (22 GB: alguns minutos)...");
        size_t shaders = 0, wad_count = 0;
        ContractBegin(wads); /* A274: os dados do proprio jogo, na mesma varredura */
        pairs = ScanWads(wads, shaders, wad_count);
        if (!shaders) {
            say("nenhum shader encontrado: os .WAD do jogo precisam estar em EXEC/WAD/PS4_LE");
            return 1;
        }
        std::vector<std::string> contract;
        if (g_contract_on) {
            Contrato::Finish(contract);
            const std::string report = Contrato::Report();
            say(report.substr(0, report.find('\n')).c_str());
        } else say(("      contrato: " + g_contract_note).c_str());
        if (FILE* f = OpenBig(work + "/contrato.tsv", "w")) { /* empty without the EBOOT: the scan is still this version's */
            for (const auto& l : contract) std::fputs((l + "\n").c_str(), f);
            std::fclose(f);
        }
        if (FILE* f = OpenBig(work + "/hashmap.tsv", "w")) {
            for (const auto& [h, w] : g_where)
                std::fprintf(f, "%016llx\t%016llx\t%u\t0\t%s\t%zu\n", (unsigned long long)h, (unsigned long long)g_fnv_to_aes[h], w.type,
                             w.wad.c_str(), w.offset);
            std::fclose(f);
        }
        if (FILE* f = OpenBig(work + "/pairs.tsv", "w")) {
            for (const auto& [a, b] : pairs) std::fprintf(f, "%016llx %016llx\n", (unsigned long long)a, (unsigned long long)b);
            std::fclose(f);
        }
        std::snprintf(msg, sizeof(msg), "      %zu WADs, %zu shaders, %zu pares VS/PS (%.0f s)", wad_count, shaders, pairs.size(), elapsed());
        say(msg);
    }
    /* the program lines: made once (the recipes, ~1 min on the console) and kept with a mark holding their count; a
     * run resumed reads them back (A207) */
    const std::string lines_path = work + "/lines.tsv", lines_mark = work + "/lines.feito";
    std::vector<std::string> lines;
    size_t pair_count = 0;
    long marked = -1;
    if (FILE* m = std::fopen(lines_mark.c_str(), "r")) {
        if (std::fscanf(m, "%ld %zu", &marked, &pair_count) != 2) marked = -1;
        std::fclose(m);
    }
    if (marked > 0)
        if (FILE* f = OpenBig(lines_path, "r")) {
            static char b[1 << 16];
            while (std::fgets(b, sizeof(b), f)) {
                lines.push_back(b);
                if (g_keepalive && !(lines.size() % 5000) && !g_keepalive("lista de programas", int(lines.size()), int(marked))) break;
            }
            std::fclose(f);
            if (long(lines.size()) != marked) lines.clear(); /* cut: made again */
        }
    if (!lines.empty()) {
        std::snprintf(msg, sizeof(msg), "[2/4] lista de programas anterior: %zu", lines.size());
        say(msg);
    } else {
        say("[2/4] lendo as receitas (recipes-hash2-aes.bin, opcional) e o contrato do jogo...");
        bool ok = false;
        const RecipeBook book = ReadRecipeBook(recipes, ok);
        std::vector<std::string> contract;
        if (FILE* f = OpenBig(work + "/contrato.tsv", "r")) {
            static char b[1 << 16];
            while (std::fgets(b, sizeof(b), f)) contract.push_back(b);
            std::fclose(f);
        }
        if (!ok && contract.empty()) {
            say("sem receitas e sem contrato: falta o eboot.bin da dump em game/CUSA01623/");
            return 1;
        }
        if (ok) lines = RecipeLines(pairs, book, pair_count);
        if (g_cancelled) return 2;
        for (auto& l : contract) lines.push_back(std::move(l));
        std::remove(lines_mark.c_str());
        /* A274: a new list makes the blocks of the old one meaningless (their marks would skip its blocks and join the
         * old programs): every block made again */
        for (int k = 0, missing = 0; k < 4096 && missing < 16; k++) {
            const std::string part = work + "/parte_" + std::to_string(k);
            if (DIR* d = opendir(part.c_str())) {
                closedir(d);
                missing = 0;
                std::remove((part + "/feito").c_str());
                std::remove((part + "/tcache_aot.idx").c_str());
            } else missing++;
        }
        FILE* f = OpenBig(lines_path, "w");
        if (!f) {
            say("nao gravou a lista de programas (SD cheio?)");
            return 1;
        }
        size_t written = 0;
        for (const auto& l : lines) {
            std::fputs(l.c_str(), f);
            if (g_keepalive && !(++written % 5000)) g_keepalive("gravando a lista", int(written), int(lines.size()));
        }
        const bool fine = std::fclose(f) == 0;
        if (fine)
            if (FILE* m = std::fopen(lines_mark.c_str(), "w")) std::fprintf(m, "%zu %zu\n", lines.size(), pair_count), std::fclose(m);
    }
    std::snprintf(msg, sizeof(msg), "      %zu programas (%zu pares com receita)%s", lines.size(), pair_count,
                  max > 0 ? "; desta vez so os primeiros" : "");
    say(msg);
    /* the distinct programs (as Validate counts them: key and specialization) and the byte where each one's line starts:
     * a block is the byte range of its programs' lines (A211) */
    std::vector<long> program_at;
    long file_bytes = 0;
    std::set<std::pair<std::string, std::string>> seen;
    {
        size_t counted = 0;
        for (const auto& l : lines) {
            if (g_keepalive && !(++counted % 5000)) g_keepalive("contando", int(counted), int(lines.size()));
            const auto f = Split(l.substr(0, l.find('\n')), '\t');
            if (f.size() >= 9 && seen.insert({f[1] + f[2] + f[3] + f[4], f[5]}).second) program_at.push_back(file_bytes);
            file_bytes += long(l.size());
        }
    }
    int total = int(program_at.size());
    if (max > 0 && max < total) total = max;
    /* the console's own recipes after them (A213: without them the PC's cache had programs this one lacked, ~60 shaders
     * compiled in the first minutes of play), in blocks of their own made again every run (the files grow as one plays) */
    const std::string own_path = work + "/proprias.tsv";
    std::vector<long> own_at;
    long own_bytes = 0;
    if (max <= 0 && !install.empty()) {
        own_bytes = OwnRecipeLines(install, own_path, seen, own_at);
        std::snprintf(msg, sizeof(msg), "      receitas proprias: %zu programas a mais", own_at.size());
        say(msg);
    }
    g_progress_total = total + int(own_at.size());
    LoadRecipes(recipes); /* once, before the threads */
    /* blocks of Block programs, each in its own folder with a "feito" mark: a run stopped ([+], power) goes on from the
     * blocks not marked */
    constexpr int Block = 500;
    const int blocks = (total + Block - 1) / Block;
    auto block_from = [&](int k) { return program_at[size_t(k) * Block]; };
    auto block_to = [&](int k) { return (k + 1) * Block < int(program_at.size()) ? program_at[size_t(k + 1) * Block] : file_bytes; };
    struct Job {
        std::string part, lines;
        long from, to;
    };
    std::vector<Job> jobs;
    for (int k = 0; k < blocks; k++) jobs.push_back({work + "/parte_" + std::to_string(k), lines_path, block_from(k), block_to(k)});
    for (size_t j = 0; j * Block < own_at.size(); j++)
        jobs.push_back({work + "/proprias_" + std::to_string(j), own_path, own_at[j * Block],
                        (j + 1) * Block < own_at.size() ? own_at[(j + 1) * Block] : own_bytes});
    const int all_blocks = int(jobs.size());
    const int all_programs = total + int(own_at.size());
    int already = 0, programs_before = 0;
    std::vector<bool> done_blocks(size_t(all_blocks), false); /* the own recipes' blocks: never (made every run) */
    /* a block counts as done when marked and made by this translator (A220: after an update its records would have
     * been left out of the join for their version, and the block never made again) */
    const u64 version_now = Gow3AotTCacheVersion();
    for (int k = 0; k < blocks; k++) {
        const std::string part = work + "/parte_" + std::to_string(k);
        FILE* d = std::fopen((part + "/feito").c_str(), "r");
        if (!d) continue;
        std::fclose(d);
        bool same = false;
        if (FILE* ix = std::fopen((part + "/tcache_aot.idx").c_str(), "rb")) {
            u32 magic = 0;
            u64 v = 0;
            same = std::fread(&magic, 4, 1, ix) == 1 && std::fread(&v, 8, 1, ix) == 1 && v == version_now;
            std::fclose(ix);
        }
        /* A355: and with the light checks of these light flags (a block made before them is made again: its modules
         * come from the installed pack, only the faster VS are compiled) */
        if (const std::string name = Gow3AotLightFile(); same && !name.empty()) {
            std::vector<LightRecord> unused;
            same = ReadLights(part + "/" + name, unused);
        }
        if (!same) continue;
        done_blocks[size_t(k)] = true;
        already++;
        programs_before += std::min(Block, total - k * Block);
    }
    /* threads: sdmc:/switch/gow3/precompilar_threads holds their number (default 3: cores 0, 1, 2) */
    int threads = 3;
    if (FILE* t = std::fopen((install + "/precompilar_threads").c_str(), "r")) {
        if (std::fscanf(t, "%d", &threads) != 1) threads = 3;
        std::fclose(t);
    }
    if (const char* t = std::getenv("AOT_THREADS")) threads = std::atoi(t); /* the PC test */
    threads = std::max(1, std::min(threads, 3));
    /* A300: room on the card before the hour of work (2026-12-08: no check; a full card showed only as a failed write,
     * at the end). Still to write: the blocks not done (their old files are written over) and the joined output (about
     * the parts' size; at the install the cache in use is renamed to .antigo, not copied). Per program: the size of the
     * blocks done, else 10 KB (A274b: 713 MB for 81222 programs; a block of 500 here 4.7 MB) */
    if (!install.empty()) {
        auto size_of = [](const std::string& p) -> u64 {
            struct stat st;
            return stat(p.c_str(), &st) == 0 ? u64(st.st_size) : 0;
        };
        u64 done_bytes = 0, stale_bytes = 0;
        int done_programs = 0;
        for (int k = 0; k < all_blocks; k++) {
            u64 b = 0;
            for (const char* n : {"tcache_aot.bin", "tcache_aot.idx", "dksh_pack.bin", "dksh_pack.idx"}) b += size_of(jobs[size_t(k)].part + "/" + n);
            if (k < blocks && done_blocks[size_t(k)]) done_bytes += b, done_programs += std::min(Block, total - k * Block);
            else stale_bytes += b;
        }
        const double per = done_programs >= 2000 ? double(done_bytes) / done_programs : 10240.0;
        const u64 parts = u64(per * double(all_programs - programs_before));
        const u64 need = (parts > stale_bytes ? parts - stale_bytes : 0) + u64(per * all_programs) + (64ull << 20);
        const long long free_bytes = FreeBytesAt(out);
        if (free_bytes >= 0) {
            std::snprintf(msg, sizeof(msg), "      SD: %.0f MB livres, a pre-compilacao precisa de ~%.0f MB", free_bytes / 1048576.0, need / 1048576.0);
            say(msg);
            if (u64(free_bytes) < need) {
                std::snprintf(msg, sizeof(msg), "espaco insuficiente no SD: libere ~%.0f MB e tente de novo (o que ja foi feito fica)",
                              (need - u64(free_bytes)) / 1048576.0 + 1);
                say(msg);
                return 1;
            }
        }
    }
#ifdef GOW3_AOT_CONSOLE
    g_tool_log = OpenBig(work + "/saida.txt", "a");
#endif
    std::snprintf(msg, sizeof(msg), "[3/4] traduzindo e compilando %d programas em %d blocos (%d ja feitos), %d threads", all_programs, all_blocks,
                  already, threads);
    say(msg);
    /* A351: the pack in use, read only (installing renames it to .antigo after the join) */
    /* a flag file on unless it starts with '0' (A352: written over to turn it off; the console tools cannot delete) */
    const auto flag_on = [&](const char* name) {
        FILE* f = install.empty() ? nullptr : std::fopen((install + "/" + name).c_str(), "r");
        if (!f) return false;
        const int c = std::fgetc(f);
        std::fclose(f);
        return c != '0';
    };
    const bool reuse_off = install.empty() || std::getenv("AOT_SEM_REUSO") != nullptr || flag_on("precompilar_sem_reuso");
    /* A352: compare instead of reusing */
    const bool verify = !install.empty() && (std::getenv("AOT_VERIFICAR") != nullptr || flag_on("precompilar_verificar"));
    if (!reuse_off || verify) {
        g_reuse.Open(install);
        g_reuse.verify = verify;
        std::snprintf(msg, sizeof(msg),
                      verify ? "      verificacao: tudo compilado e comparado com os %zu modulos do pacote instalado"
                             : "      %zu modulos do pacote instalado podem ser reaproveitados (mesmo GLSL)",
                      g_reuse.index.size());
        say(msg);
    }
    std::vector<std::string> parts;
    for (const auto& j : jobs) parts.push_back(j.part);
    std::atomic<int> next_block{0}, worked{0}, failed{0};
    std::atomic<double> uam_total{0};
    std::mutex report_lock;
    std::vector<std::string> reports;
    g_progress = [](int, int) { g_programs_done.fetch_add(1, std::memory_order_relaxed); return !g_cancelled; };
    struct Worker {
        int core;
        std::function<void()> run;
    };
    auto work_fn = [&](int core) {
#ifdef GOW3_AOT_CONSOLE
        gow3_sys_pin_current_thread(core);
        /* A352c: this thread's stdout and stderr (newlib keeps them per thread) into saida.txt: the translator prints from
         * here (the interpolated integer fix) and the screen's console is not safe from several threads; with UAM no
         * longer one at a time the workers wrote to it more often, and the [Y] crashed in ConsoleSwRenderer_drawChar
         * under the main thread's progress line (2026-12-21) */
        if (g_tool_log) stdout = g_tool_log, stderr = g_tool_log;
#else
        (void)core;
#endif
        for (;;) {
            const int k = next_block.fetch_add(1);
            if (k >= all_blocks || g_cancelled) break;
            if (done_blocks[size_t(k)]) continue;
            const Job& job = jobs[size_t(k)];
            const std::string& part = job.part;
            mkdir(part.c_str(), 0755);
            Generated gen;
            if (!gen.Open(part.c_str())) {
                failed++;
                g_cancelled = true;
                break;
            }
            std::string max_s = std::to_string(1 << 30), skip_s = "0", from_s = std::to_string(job.from), to_s = std::to_string(job.to),
                        hashmap = work + "/hashmap.tsv", none = "", lines_s = job.lines;
            std::vector<std::string> a = {"gow3_aot", "gerar", wads, hashmap, lines_s, none, recipes, part, max_s, skip_s, from_s, to_s};
            std::vector<char*> av;
            for (auto& x : a) av.push_back(x.data());
            av.push_back(nullptr);
            const int rc = Validate(int(a.size()), av.data(), &gen);
            gen.Close();
            if (g_tool_log) std::fflush(g_tool_log); /* A352c: a block's lines kept even if the run dies later */
            double u = uam_total.load();
            while (!uam_total.compare_exchange_weak(u, u + gen.uam_s)) {
            }
            if (rc) {
                failed++;
                g_cancelled = true;
                break;
            }
            if (g_cancelled) break; /* this block stopped in the middle: made again next time */
            if (FILE* d = std::fopen((part + "/feito").c_str(), "w")) std::fclose(d);
            worked++;
            std::lock_guard<std::mutex> lk(report_lock);
            char r[160];
            std::snprintf(r, sizeof(r), "      bloco %d de %d: %d programas, %d modulos novos, %d reaproveitados", k + 1, all_blocks, gen.records, gen.compiled,
                          gen.reused);
#ifndef GOW3_AOT_CONSOLE
            if (std::getenv("AOT_MEMLOG")) { /* A274c: the heap in use after each block (the PC test) */
                const auto mi = mallinfo2();
                std::fprintf(stderr, "MEMLOG bloco %d vivos %zu KB arena %zu KB mmap %zu KB walkers %zu\n", k + 1, mi.uordblks >> 10,
                             mi.arena >> 10, mi.hblkhd >> 10, Shader::gow3_walker_code_blocks());
            }
#endif
            reports.push_back(r);
        }
#ifdef GOW3_AOT_CONSOLE
        gow3_rp_thread_done(); /* this thread's cached memory back to the heap (A216) */
#endif
    };
    g_programs_done = programs_before;
    std::vector<pthread_t> pool(static_cast<size_t>(threads));
    struct Start {
        std::function<void(int)>* fn;
        int core;
    };
    std::function<void(int)> fn = work_fn;
    std::vector<Start> starts(static_cast<size_t>(threads));
    for (int i = 0; i < threads; i++) {
        starts[size_t(i)] = {&fn, i};
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        size_t stack = 4u << 20; /* SPIRV-Cross and Mesa recurse deeply (the GPU thread has 4 MB too) */
#ifdef GOW3_AOT_HOST
        /* the PC test under AddressSanitizer (its frames are larger: 108 levels of emit_block_chain overflowed 4 MB) */
        if (const char* mb = getenv("AOT_STACK_MB")) stack = size_t(std::max(1, atoi(mb))) << 20;
#endif
        pthread_attr_setstacksize(&attr, stack);
        pthread_create(&pool[size_t(i)], &attr, [](void* p) -> void* {
            auto* st = static_cast<Start*>(p);
            (*st->fn)(st->core);
#ifdef GOW3_AOT_CONSOLE_IO
            CloseOpenWad();
#endif
            return nullptr;
        }, &starts[size_t(i)]);
        pthread_attr_destroy(&attr);
    }
    /* this thread: the screen, [+] and HOME, a few times a second */
    for (;;) {
        bool any = false;
        for (int i = 0; i < threads; i++) any |= next_block.load() <= all_blocks + threads; /* (joined below) */
        if (g_ui_progress && !g_ui_progress(g_programs_done.load(), all_programs)) g_cancelled = true;
        {
            std::lock_guard<std::mutex> lk(report_lock);
            for (const auto& r : reports) say(r.c_str());
            reports.clear();
        }
        if (next_block.load() >= all_blocks + threads || g_cancelled) break;
        usleep(250000);
        (void)any;
    }
    for (auto& t : pool) pthread_join(t, nullptr);
    if (g_tool_log) std::fclose(g_tool_log), g_tool_log = nullptr;
    const int reused_total = g_reuse.hits.load(), verified_same = g_reuse.same.load(), verified_differ = g_reuse.differ.load();
    const bool reuse_was_on = g_reuse.bin != nullptr && !g_reuse.verify, verify_was_on = g_reuse.bin != nullptr && g_reuse.verify;
    g_reuse.Close(); /* A351: before the install renames the pack, and on every way out */
    {
        std::lock_guard<std::mutex> lk(g_fast_made_lock);
        std::unordered_map<u64, std::vector<u8>>().swap(g_fast_made); /* A355: the game starts next in this process */
    }
    Shader::gow3_walker_rewind(); /* A274c: no translation left; the game starts next in this process */
    {
        std::lock_guard<std::mutex> lk(report_lock);
        for (const auto& r : reports) say(r.c_str());
    }
    std::snprintf(msg, sizeof(msg), "      traducao: %.0f min ate aqui, UAM %.0f s no total, walkers esquecidos %u vezes", elapsed() / 60,
                  uam_total.load(), g_walker_epoch.rewinds);
    say(msg);
    if (failed) {
        say("a traducao falhou (veja o log)");
        return 1;
    }
    if (g_cancelled) {
        say("parado: os blocos sem \"feito\" recomecam na proxima vez");
        return 2;
    }
    if (reuse_was_on) {
        std::snprintf(msg, sizeof(msg), "      modulos reaproveitados do pacote anterior: %d", reused_total);
        say(msg);
    }
    if (verify_was_on) {
        std::snprintf(msg, sizeof(msg), "      verificacao: %d modulos iguais ao pacote anterior, %d diferentes", verified_same, verified_differ);
        say(msg);
    }
    say("[4/4] juntando a saida...");
    size_t programs = 0, modules = 0;
    u64 bytes = 0;
    if (!JoinParts(out, parts, programs, modules, bytes)) {
        say("a gravacao da saida falhou (SD cheio?)");
        return 1;
    }
    const long light_checks = JoinLights(out, parts); /* A355 */
    if (light_checks < 0) {
        say("a gravacao das verificacoes de luzes falhou (SD cheio?)");
        return 1;
    }
    std::snprintf(msg, sizeof(msg), "pronto em %.1f min: %zu programas, %zu modulos, %ld VS de luzes verificados, %.0f MB em %s", elapsed() / 60,
                  programs, modules, light_checks, bytes / 1048576.0, out.c_str());
    if (max <= 0 && !install.empty()) {
        /* the whole game: in place of the pre-loading cache the game reads (the old one kept as .antigo) */
        say(msg);
        bool moved = true;
        for (const char* n : {"tcache_aot.bin", "tcache_aot.idx", "dksh_pack.bin", "dksh_pack.idx"}) {
            const std::string cur = install + "/" + n, old = cur + ".antigo", now = out + "/" + n;
            std::remove(old.c_str());
            std::rename(cur.c_str(), old.c_str());
            if (std::rename(now.c_str(), cur.c_str()) != 0) moved = false;
        }
        /* the console's own translation cache aside too (A217: its records named modules of the packs before, some
         * only as loose files of older sessions; with the new pack the first draw of the game faulted the GPU). The
         * programs it held are in the new cache (the own recipes); the game starts a new one */
        if (moved)
            for (const char* n : {"tcache_r2.bin", "tcache.bin", "tcache_vsnp.bin", "tcache_vsnp_wqm.bin"}) {
                const std::string cur = install + "/" + n, old = cur + ".antigo";
                std::remove(old.c_str());
                std::rename(cur.c_str(), old.c_str());
            }
        /* the PC's extra cache (A182, made from these same recipes, its modules next to the PC's pack) aside: the own
         * recipes are in the new cache now (A213) */
        if (moved && !own_at.empty())
            for (const char* n : {"tcache_aot_extra.bin", "tcache_aot_extra.idx", "dksh_extra.bin", "dksh_extra.idx"}) {
                const std::string cur = install + "/" + n, old = cur + ".antigo";
                std::remove(old.c_str());
                std::rename(cur.c_str(), old.c_str());
            }
        /* A355: the light checks with the pack they name (the game's own checks kept after them) */
        if (moved) {
            const long kept = InstallLights(out, install);
            if (kept < 0) say("as verificacoes de luzes nao foram instaladas (o jogo as refaz)");
            else if (kept > 0) {
                std::snprintf(msg, sizeof(msg), "      %ld verificacoes de luzes do proprio jogo mantidas", kept);
                say(msg);
            }
        }
        std::snprintf(msg, sizeof(msg), moved ? "instalado em %s (os anteriores ficaram como .antigo)" : "a instalacao em %s falhou: os arquivos estao em precompilado",
                      install.c_str());
    }
    say(msg);
    return 0;
}
#endif

} // namespace

#ifdef GOW3_AOT_CONSOLE
/* main.c's menu (A204): [Y] pre-compilar. AmdGpu::no_msaa and UAM as gow3_dk_init sets them */
extern "C" int gow3_precompilar(const char* wads, const char* recipes, const char* out, int max, void (*say)(const char*),
                                int (*progress)(int done, int total), int (*keepalive)(const char* what, int done, int total)) {
    AmdGpu::no_msaa = true;
    Gow3AotUamInit();
    Gow3AotLightInit(); /* A355 */
    static int (*s_progress)(int, int);
    static int (*s_keepalive)(const char*, int, int);
    s_progress = progress;
    s_keepalive = keepalive;
    g_keepalive = [](const char* w, int d, int t) {
        if (s_keepalive && !s_keepalive(w, d, t)) return g_cancelled = true, false;
        return true;
    };
    g_progress = [](int d, int t) { return s_progress ? s_progress(d, g_progress_total ? g_progress_total : t) != 0 : true; };
    g_ui_progress = [](int d, int t) { return s_progress ? s_progress(d, t) != 0 : true; };
    g_scan_progress = [](int d, int t) { return s_progress ? s_progress(-d, t) != 0 : true; };
    /* a whole run goes in place of the cache the game reads (out's parent: sdmc:/switch/gow3) */
    std::string install = out;
    install = install.substr(0, install.find_last_of('/'));
    return ConsolePreload(wads, recipes, out, max, say, install);
}
#else
int main(int argc, char** argv) {
    /* as gow3_dk_init sets it on the console: the game's multisampled images read as single-sampled ones */
    AmdGpu::no_msaa = true;
    Gow3AotLightInit(); /* A355: the game's default light flags (no SD card here) */
#ifdef GOW3_AOT_PARALLEL_TEST
    /* the console's driver on the PC (A211): gow3_aot paralelo <WADs> <recipes> <out> <max>; AOT_THREADS */
    if (argc >= 6 && std::string(argv[1]) == "paralelo") {
        Gow3AotUamInit();
        return ConsolePreload(argv[2], argv[3], argv[4], std::atoi(argv[5]), [](const char* m) { std::printf("%s\n", m); }, argc > 6 ? argv[6] : "");
    }
#endif
    if (std::getenv("AOT_OLD_SPEC")) Gow3AotSamplerModesInSpec(false); /* comparing with a cache made before A176 */
    if (argc >= 2 && std::string(argv[1]) == "preload") return Preload(argc, argv);
    /* the community's binary, gow3_preload: its arguments are the preload ones */
    if (const std::string self = argv[0]; self.size() >= 12 && self.compare(self.size() - 12, 12, "gow3_preload") == 0 &&
                                          (argc < 2 || (std::string(argv[1]) != "gerar" && std::string(argv[1]) != "validar"))) {
        std::vector<char*> a = {argv[0], const_cast<char*>("preload")};
        for (int i = 1; i < argc; i++) a.push_back(argv[i]);
        a.push_back(nullptr);
        return Preload(int(a.size()) - 1, a.data());
    }
    /* A274: gow3_aot contrato <eboot.bin> <WAD dir> <saida.tsv>: the recipe lines of the game's own data */
    if (argc >= 5 && std::string(argv[1]) == "contrato") {
        auto read_all = [](const std::string& path, std::vector<u8>& d) {
            FILE* f = std::fopen(path.c_str(), "rb");
            if (!f) return false;
            std::fseek(f, 0, SEEK_END);
            d.resize(size_t(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            const bool ok = std::fread(d.data(), 1, d.size(), f) == d.size();
            std::fclose(f);
            return ok;
        };
        std::vector<u8> data;
        std::string error;
        if (!read_all(argv[2], data) || !Contrato::LoadEboot(data.data(), data.size(), error)) {
            std::fprintf(stderr, "EBOOT: %s\n", error.empty() ? "nao lido" : error.c_str());
            return 1;
        }
        std::vector<std::string> names;
        if (DIR* d = opendir(argv[3])) {
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n.size() > 4 && (n.substr(n.size() - 4) == ".WAD" || n.substr(n.size() - 4) == ".wad")) names.push_back(n);
            }
            closedir(d);
        }
        std::sort(names.begin(), names.end());
        for (const auto& n : names)
            if (read_all(std::string(argv[3]) + "/" + n, data)) Contrato::ScanWad(n, data.data(), data.size());
        std::vector<std::string> lines;
        Contrato::Finish(lines);
        FILE* out = std::fopen(argv[4], "w");
        if (!out) return 1;
        for (const auto& l : lines) std::fprintf(out, "%s\n", l.c_str());
        std::fclose(out);
        std::printf("%s\n", Contrato::Report().c_str());
        return 0;
    }
    if (argc >= 7 && std::string(argv[1]) == "validar") return Validate(argc, argv, nullptr);
    if (argc >= 8 && std::string(argv[1]) == "gerar") {
        Generated gen;
        if (!gen.Open(argv[7])) {
            std::fprintf(stderr, "nao abriu a saida em %s\n", argv[7]);
            return 1;
        }
#ifdef GOW3_AOT_ASYNC
        if (std::getenv("AOT_ASYNC")) gen.StartAsync(); /* the console's pipeline, tested on the PC (A205) */
#endif
        const int rc = Validate(argc, argv, &gen);
        gen.Close();
        return rc;
    }
    std::fprintf(stderr, "uso: gow3_aot validar <WADs> <hashmap.tsv> <ingredientes.tsv> <tcache do console> <receitas> [max]\n"
                         "     gow3_aot gerar   <WADs> <hashmap.tsv> <ingredientes.tsv> <tcache do console> <receitas> <saida> [max]\n");
    return 1;
}
#endif
