// gow3 (Switch): deko3d renderer for the GNM command stream (docs/switch/DEKO3D.md, step 2).
//
// The same work as the OpenGL renderer (gow3_render.cpp), with deko3d instead of Mesa: per draw
// the command buffer gets the state the registers ask for, at ~0.15 us per draw on the console
// (step 1) against ~30 us through Mesa. Shared with the GL renderer through gow3_render_common.h:
// the GLSL rewrites, specialization, fast clears and guest memory checks.
//
//  - shaders: each stage translated with its own bindings from 0 (deko3d binds per stage), the
//    GLSL adapted for UAM (loose uniforms into the Gow3Draw UBO at binding 1, coarse derivatives)
//    and compiled by UAM (switch/uam) on a compile thread; modules cached on the SD card;
//  - one command list per frame, submitted at present; per frame slot (two) the command memory
//    and an upload ring, reused after the slot's fence;
//  - render targets as DkImages keyed by guest address (other formats of a size class as views),
//    sampled through image descriptors; guest textures: placeholders for now;
//  - vertex and index data in a persistent GPU ring kept between frames (as the GL renderer's
//    vertex cache).
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "gow3_ubo_residue.h"
#include "gow3_dk_ext.h"
#include "../../include/ui_choice.h"
#include "../../include/gow3_settings.h"
extern "C" volatile int g_gow3_videos_opened; /* hle_file.c: cinematic videos opened so far (A229) */
extern "C" volatile uint64_t g_gow3_video_pictures; /* hle_thread.c: video decode calls so far (A231) */
#include <deko3d.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "../../uam/gow3_uam.h"
#include "gow3_render_common.h"
#include "gow3_render_dk.h"
#include "gow3_dk_sys.h"
#include "gow3_fx_patches.h"
#include "gow3_shader_internal.h"
#include "gow3_texture_decode.h"
#include "gow3_lightcull.h"
#include "gow3_psorder.h"
#include "gow3_translator_hash.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/resource.h"
#include "video_core/amdgpu/regs.h"

const char* gow3_shader_last_message();

extern bool g_gow3_wqm;          /* scalar_alu.cpp: S_WQM_B64 translated (log 214) */
/* bumped whenever a stage Info is made (gow3_shader.cpp, the translation cache): ProgramSpec's memo
 * is keyed by Info addresses, which a new Info can reuse (log 216) */
extern std::atomic<uint64_t> g_gow3_info_epoch;
extern unsigned g_gow3_wqm_grown;
namespace Shader {
void SrtWalkerTrace(const u8* code, const u32* user_data, u32* flat_dst, uint64_t* src, size_t n);
extern uint64_t g_walker_plan_runs, g_walker_interp_runs, g_walker_plan_rejects; /* xbyak_interp.cpp */
}

namespace {

using AmdGpu::Regs;
using Shader::HwStage;

void (*g_log)(const char*) = nullptr;
const char* volatile g_stage = "init";
Gow3RenderStats g_stats{};
int g_window_w = 1280, g_window_h = 720;
float g_scale = 0.5f;             /* render targets reduced, as in the GL renderer */
constexpr uint32_t ScaledMin = 960;
float g_draw_scale = 0.5f;
bool g_flip_winding = false;      /* sdmc:/switch/gow3/flip_winding (debug) */
bool g_no_cull = false;           /* sdmc:/switch/gow3/dk_no_cull (debug) */
/* bisection of the draws culled wrongly: no culling only for the draws that cull front faces
 * (dk_nocull_front), whose front face is clockwise (dk_nocull_cw), or whose winding is mirrored
 * (dk_nocull_flip) or not (dk_nocull_noflip) */
bool g_nocull_front = false, g_nocull_cw = false, g_nocull_flip = false, g_nocull_noflip = false;
/* Debug, log 102 (Kratos's face was the depth clamp of log 103, not culling): dk_nocull_ccw,
 * no culling for the draws whose front face comes out counter-clockwise; dk_cull_swap, those
 * culled with CW front and the opposite face (the same faces) */
bool g_nocull_ccw = false, g_cull_swap = false;
bool g_depth_01 = false; /* sdmc:/switch/gow3/dk_depth_01: the old 0..1 depth range (debug, ApplyViewport) */
bool g_no_depth = false;          /* sdmc:/switch/gow3/no_depth (debug) */
/* depth bias (units) of the EQUAL-over-pre-pass draws: sdmc:/switch/gow3/dk_bias_equal (a number, 0 = none) */
float g_equal_bias = 16.f;
/* A281: its slope factor (was always 1). 1 = a whole pixel's depth step: on surfaces seen edge-on
 * (floors far away) that is centimetres, and what lies just behind the pre-pass's surface showed
 * through (the green box 2.8 mm under the floor by the lecterns, 2026-12-07). Live: live_cmd
 * "eqbias N" (units), "eqslope N" (thousandths); sdmc:/switch/gow3/dk_bias_equal "units [slope]".
 * The two VS of an object differ by an ulp in depth (the units cover it) and at most by the
 * rasterizer's 1/256 px snap on screen: 1/256 of a pixel's slope. At the lectern eqslope 0 and 16
 * left no hole with every EQUAL draw white (still and walking), 16 and below no box */
float g_equal_slope = 0.004f;
uint64_t g_equal_bias_draws = 0;
/* A353 (issue #7, the white floor): a draw with DB_RENDER_CONTROL.DEPTH_CLEAR_ENABLE writes the clear value
 * (DB_DEPTH_CLEAR) to the depth it covers, not its own z. ApplyClears clears the depth to that value; the draw
 * itself then must not write its z over it (the clear rects' VS writes z = 0: the half-resolution reflection
 * pass, cleared colour + depth in one draw, kept depth 0.5 and every reflected draw failed its LEQUAL: the
 * reflection stayed the clear colour, the floor's shader took it for "nothing reflected" and used its cube map
 * x 147.7, white). Live: "zlimpa 0|1" */
bool g_clear_draw_keeps_depth = true;
uint64_t g_clear_draw_depth_draws = 0;
bool g_no_loop_guard = false;     /* sdmc:/switch/gow3/no_loop_guard (debug) */
bool g_disk_cache = true;         /* sdmc:/switch/gow3/no_shader_cache: no DKSH cache */
/* sdmc:/switch/gow3/dk_debug: every draw submitted and waited for, so the first one that puts the
 * GPU channel in error is logged (slow) */
bool g_dk_debug = false;
/* the GPU channel is in error: nothing more is submitted (deko3d aborts the process otherwise) */
bool g_dead = false;
bool g_no_ubo = false;        /* sdmc:/switch/gow3/dk_no_ubo: constant buffers stay storage buffers (ConvertToUbo) */
bool g_no_bounds = false;     /* sdmc:/switch/gow3/dk_no_bounds: storage accesses unchecked (debug) */
bool g_dump_glsl = false;     /* sdmc:/switch/gow3/dump_glsl: the UAM sources of every program */
bool g_skip_ssbo = false;     /* sdmc:/switch/gow3/dk_skip_ssbo: storage buffers all a 16-byte zero buffer (debug) */
bool g_skip_textures = false; /* sdmc:/switch/gow3/dk_skip_textures: every texture a placeholder (debug) */
bool g_skip_ssbo_vs = false, g_skip_ssbo_ps = false; /* dk_skip_ssbo_vs / dk_skip_ssbo_ps: one stage only (debug) */
bool g_ps_white = false;  /* sdmc:/switch/gow3/dk_ps_white: every pixel shader writes white, reads nothing (debug) */
bool g_no_zcull = false;      /* sdmc:/switch/gow3/dk_no_zcull: queue without Zcull (debug) */
bool g_ps_notex = false;   /* sdmc:/switch/gow3/dk_ps_notex: texture() calls of pixel shaders replaced by a constant (debug) */
/* sdmc:/switch/gow3/dk_push_constants: per draw data written inline into fixed UBOs
 * (dkCmdBufPushConstants) instead of an upload ring range bound per draw (the default since the
 * page faults of logs 63-71, which followed every pixel shader that reads memory) */
bool g_push_constants = false;
bool g_no_tex_guard = false; /* sdmc:/switch/gow3/dk_no_tex_guard: texture coordinates unguarded (debug) */
bool g_ps_const_inputs = false; /* sdmc:/switch/gow3/dk_ps_const_inputs: pixel shader inputs replaced by constants (debug) */
bool g_vs_finite = false;       /* sdmc:/switch/gow3/dk_vs_finite: position and outputs of vertex shaders clamped to +-1e5 (debug) */
bool g_ps_nomem = false;          /* sdmc:/switch/gow3/dk_ps_nomem: no memory read in pixel shaders (textures, fetches, sizes, storage) (debug) */
bool g_tex_const_coords = false;  /* sdmc:/switch/gow3/dk_tex_const_coords: texture coordinates of pixel shaders constant (debug) */
bool g_no_uv_scale = false; /* sdmc:/switch/gow3/dk_no_uv_scale: targets sampled over their whole surface (debug) */
bool g_no_target_swizzle = false; /* sdmc:/switch/gow3/dk_no_target_swizzle: targets sampled without the T#'s channel selection (debug) */
bool g_ps_nossbo = false;    /* sdmc:/switch/gow3/dk_ps_nossbo: storage reads of pixel shaders replaced by zero (debug) */
std::string g_last_draw;   /* dk_debug: what the last draw was */
std::string g_draw_detail; /* dk_debug: GPU addresses the draw being recorded reads */
/* sdmc:/switch/gow3/dk_trace_frame (debug): the frames listed in the file (default 1200) have
 * every draw in the log, with its state and textures (the missing menu items, log 104) */
std::vector<uint64_t> g_trace_frames;
bool g_tracing = false;
bool g_burst_tracing = false; /* a burst's traces skip the texture dumps (log 193: 29 frames with them took the console down) */
/* A298: live_cmd "tracelog N [prog...]": the next N frames traced in the log only (no dumps), only the draws of the
 * programs given when there are any, each buffer a draw reads with a hash of what it held (Kratos' tattoo white in
 * single frames of the menu, 2026-12-08: what differs in the bad frame) */
std::atomic<int> g_tracelog_request{0};
uint32_t g_tracelog_progs[8];
std::atomic<int> g_tracelog_prog_count{0};
std::vector<uint32_t> g_trace_progs; /* empty: every program */
bool TraceWanted(uint32_t number) {
    if (g_trace_progs.empty()) return true;
    for (uint32_t n : g_trace_progs)
        if (n == number) return true;
    return false;
}
uint32_t TraceHash(const void* data, uint32_t bytes) {
    const uint8_t* b = static_cast<const uint8_t*>(data);
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < bytes; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
/* A275: the videos' own traces (VideoDrawSeen) */
uint64_t g_video_last_draw = 0, g_video_trace_at = 0;
int g_video_seq = 0, g_video_traced = 0;
bool g_video_trace_on = true, g_video_trace_burst_before = false, g_video_trace_active = false;
/* one frame in 600 stamped draw by draw (no barriers), for the per-program GPU report */
bool g_auto_stamp = false;
/* the frame measured draw by draw every 600 (a counter report per draw: the GPU serialized, ~0.8-1 s for that frame
 * in the fights, A202: the "drops to 5-7 fps" every ~25 s since session ~149); off unless asked:
 * sdmc:/switch/gow3/dk_quadro_medido or live_cmd "quadromedido 1" */
bool g_auto_stamp_on = false;
/* sdmc:/switch/gow3/dk_sync_variants: program variants translated on the GPU thread (as before) */
bool g_sync_variants = false;
uint32_t g_variant_retries = 0;
/* the graphics shaders bound last (dkCmdBufBindShaders was called for every draw: 1900 a
 * frame, log 149); cleared where the bindings may change outside the draws */
const DkShader* g_bound_shaders[4] = {}; /* StageCount (declared further down) at most */
uint32_t g_bound_shader_count = 0;
uint64_t g_traced_draws = 0; /* in the trace going on: it lasts until a present with draws */
std::atomic<bool> g_capture_request{false}; /* gow3_dk_capture */
bool g_video_diag = false;    /* sdmc:/switch/gow3/dk_video_diag: a capture during video N (the digit in the file; A222/A229) */
bool g_tex_recreate = false;  /* sdmc:/switch/gow3/dk_tex_recreate: rewritten large textures made anew (A232) */
/* sdmc:/switch/gow3/dk_video_fresh (A240): each reload of a large texture (a video picture) into a NEW memory block of
 * its own (the old one destroyed 8 frames later): the sampler kept reading an old picture of reloads in place, while
 * the copy engine read the new one at the same address */
bool g_video_fresh = false, g_force_own_block = false;
bool g_video_pattern = false; /* sdmc:/switch/gow3/dk_video_pattern (A238): see VideoPattern */
/* sdmc:/switch/gow3/dk_video_poison (A243): 60 frames after the first video luma is made, its descriptor becomes the white
 * placeholder's. The draws bind other lumas: a white screen = the sampler reads the FIRST luma's descriptor anyway */
bool g_video_clear = false; /* sdmc:/switch/gow3/dk_video_clear (A245) */
bool g_video_vofs0 = false; /* sdmc:/switch/gow3/dk_video_vofs0 (A246) */
bool g_video_nodepth = false; /* sdmc:/switch/gow3/dk_video_nodepth (A247) */
bool g_video_keep_depth = false; /* sdmc:/switch/gow3/dk_video_keep_depth: the video's draw keeps the game's depth test (A248) */
bool g_htile_first = true;       /* A252: a HTILE whose memory says "cleared" at first sight clears its depth (dk_htile_old: off) */
/* A255: the depth of field (gow3_nx.ini depth_of_field, the menu's "Profundidade de campo", live_cmd "dof 0|1"). It costs
 * ~6 ms of GPU a frame in the fights, shown or not: the 25-tap blur of the scene at 480x270 (PS 226 registers, 3.3 ms),
 * the same at 240x135 (0.84 ms) and the composite (1.9 ms). Off: the two blurs are skipped and the composite's CB0 (80
 * bytes) gets words 0, 1, 4-7 zeroed when they hold the focus setup (f[4..6] < 0, f[7] > 0, f[8] ~ 1), GOW3rehooked's
 * "Depth of Field" toggle (SpartanPort's research): the composite then shows the sharp scene */
enum : uint8_t { EffectNone = 0, EffectDofBlur = 1, EffectDofComposite = 2,
                 /* 2026-12-14: the shaders gow3_fx_patches.h fixes, by their code hash (live_cmd "skipfx" leaves them out) */
                 EffectParticleDistortion = 3, EffectParticleSoft = 4, EffectParticleDiffuse = 5, EffectDropShadow = 6 };
bool g_dof_on = true;
/* live_cmd "skipfx N" (2026-12-14, a measurement): the draws of these programs left out, bit 0 the particles'
 * distortion, 1 the soft particles, 2 the diffuse ones, 3 the drop shadow (what they cost the GPU, in an A/B) */
int g_skip_fx = 0;
uint64_t g_fx_skipped = 0;
bool g_bind_dof = false; /* the draw being recorded is the depth of field's composite */
bool g_dof_neutral = false; /* ... and its focus words were zeroed (BindStageBuffers, before its textures are bound) */
uint64_t g_dof_skipped = 0, g_dof_zeroed = 0, g_dof_kept = 0;
/* Who sampled each render target (bit 0: the neutralized composite, bit 1: anything else), this frame and the last. The
 * blurs are not the depth of field's alone: skipping them by their shader whitened the main menu (another composite reads
 * them there). A blur is skipped only when, in the last frame, its target was read by the neutralized composite only */
/* A261: a direct-mapped front for the per-address memos read on every draw (their unordered_map lookups were ~6% of
 * the GPU thread in the fights, Pos050): an entry holds for the generation it was written in; Clear() drops all */
template <unsigned Bits>
struct AddrFront {
    struct Slot {
        uint64_t key, value;
        uint32_t gen;
    };
    std::unique_ptr<Slot[]> slots{new Slot[size_t(1) << Bits]()};
    uint32_t gen = 1;
    Slot& At(uint64_t key) { return slots[size_t((key * 0x9E3779B97F4A7C15ull) >> (64 - Bits))]; }
    bool Find(uint64_t key, uint64_t& value) {
        const Slot& sl = At(key);
        if (sl.gen != gen || sl.key != key) return false;
        value = sl.value;
        return true;
    }
    void Put(uint64_t key, uint64_t value) { At(key) = {key, value, gen}; }
    void Clear() {
        if (++gen == 0) std::fill(slots.get(), slots.get() + (size_t(1) << Bits), Slot{}), gen = 1;
    }
};
bool g_addr_fronts = true; /* live_cmd "afront 0|1" (A261) */
std::unordered_map<uint64_t, uint8_t> g_readers_now, g_readers_last;
AddrFront<10> g_reader_front; /* A261: the reads below already recorded this frame (address: bit and program) */
std::unordered_map<uint64_t, unsigned> g_other_reader_now, g_other_reader_last; /* a reader other than the composite (log) */
std::unordered_set<uint64_t> g_htile_seen; /* A252: here, not in gow3_render_common (its sources version the shader cache) */
int g_video_poison = 0; /* 1: the first luma's descriptor; 2: every bound luma's descriptor (A244) */
uint32_t g_first_luma_desc = 0;
uint64_t g_first_luma_frame = 0;
bool g_tex_descfix = false;   /* sdmc:/switch/gow3/dk_tex_descfix: descriptors rewritten and invalidated mid-frame (A233) */
uint32_t g_tex_recreated = 0;
int g_video_diag_n = 1;
int g_video_test = 0;         /* sdmc:/switch/gow3/dk_video_test: 1 or 2 (A225, PrepareProgram) */
uint64_t g_video_diag_at = 0; /* the frame of that capture (1: done) */
/* In-game A/B of the GPU cost (L3+R3 cycles it, log 170): 0 normal, 1 pixel stages replaced by one
 * that writes white, 2 vertex stages too (by one that puts every vertex off screen: no raster),
 * 3 no draw issued (state, bindings and uploads only). Latched per frame; "[A/B]" lines every
 * 30 measured frames give the GPU time per frame and per draw of the mode. */
std::atomic<int> g_ab_request{0};
bool g_end_barrier = true;
int g_ab_scope = 0;          /* live_cmd.txt "abscope N" */
/* live_cmd.txt "abprog N [N...]" (log 216): the A/B modes only on these programs ("abprog 0": all) */
unsigned g_ab_programs[8] = {};
int g_ab_program_count = 0;
bool g_sync_frame = false;   /* live_cmd.txt "syncframe 0|1" */
/* live_cmd.txt "tileflush N" (log 194: traced frames, with a tiled cache flush after each draw,
 * never lost the face): 0 none, 1 TiledCacheFlush when the targets change, 2 a Tiles barrier when
 * they change, 3 TiledCacheFlush after every draw, 4 after draws exporting depth or writing it */
int g_tile_flush = 0;
int g_slowmo_ms = 0;         /* live_cmd.txt "slowmo <ms>" */
bool g_ab_skip_draw = false; /* mode 3 for the draw being recorded */
/* The frame's commands sent to the GPU every N draws and at the end of its main list, not only at
 * the present (log 178, Hades: 6.9 fps -> 10.7 with 200, 10.3 with 50; the GPU worked on the frame
 * only after the CPU had recorded all of it). live_cmd.txt "flush N" changes it, 0 = only at the
 * present; sdmc:/switch/gow3/dk_no_flush starts with 0 */
int g_flush_draws = 200, g_draws_since_flush = 0;
uint64_t g_partial_kicks = 0;
/* live_cmd.txt "farcut T" (log 178, a measure): the main pass (EQUAL over the depth pre-pass)
 * shades only pixels whose stored depth is in [0, T] (T < 0: [-T, 1]) through the depth bounds
 * test, so the far scenery is not shaded at all; its cost is the fps gained. 0 = off */
float g_far_cut = 0.f;
/* live_cmd.txt "topcut F" (log 179: the depth bounds test changed nothing, not even with every
 * pixel out of bounds): the main pass's draws scissored to skip the top fraction F of the target,
 * where the far scenery is in the Hades view; the fps gained is its pixel cost. 0 = off */
float g_top_cut = 0.f;
int g_top_cut_mode = 0;
int g_scissor_cut = 0; /* the scissor set by it, until the targets are bound again */
int g_bounds_state = -1; /* what the GPU has: -1 unknown, 0 off, 1 on */
int g_ab_mode = 0;
int g_ab_slot_mode[2] = {};
uint64_t g_ab_ns = 0, g_ab_frames = 0, g_ab_draws = 0;
int g_ab_window_mode = -1;
uint64_t g_frame = 0;             /* frames presented */

void Log(const std::string& message) {
    if (g_log) g_log(message.c_str());
}

std::string Hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
    return b;
}

/* sdmc:/switch/gow3/<name> exists and does not start with '0' (A217: a flag set to "0" is off, so it can be turned off
 * remotely, where files cannot be deleted) */
bool FlagFile(const char* name) {
    char path[96];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/%s", name);
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    const int c = std::fgetc(f);
    std::fclose(f);
    return c != '0';
}

int MsSince(std::chrono::steady_clock::time_point t) {
    return int(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count());
}

/* --------------------------------------------------------------------------------------------
 * Device and memory
 * ------------------------------------------------------------------------------------------ */

DkDevice g_device;
DkQueue g_queue;
DkQueueMaker g_queue_maker;
DkCmdBuf g_cmd;

uint64_t g_fault_address = 0; /* of the last GPU page fault reported */

void DebugCallback(void*, const char* context, DkResult result, const char* message) {
    static int reports;
    if (message) {
        if (const char* at = std::strstr(message, "Address: 0x")) g_fault_address = std::strtoull(at + 9, nullptr, 16);
    }
    if (reports++ < 400) Log(std::string("[deko3d] ") + context + ": resultado " + std::to_string(int(result)) + ": " + (message ? message : ""));
}

/* the storage given to each memory block (MakeBlock), freed with it (DestroyBlock) */
std::unordered_map<DkMemBlock, void*> g_block_storage;
uint64_t g_block_bytes = 0; /* A257: the storage of every block made here (MakeBlock), all of it from the heap */
extern "C" size_t gow3_heap_free_mb();
extern "C" uint64_t gow3_guest_heap_bytes(void); /* x64ctx.c (A257) */
extern "C" void gow3_query_memory(uint64_t address, uint64_t out[5]);
/* A264: which of the game's memory pools an address is in (x64ctx.c: the type of its sceKernelAllocateDirectMemory):
 * 0 Onion (WB_ONION, the CPU's), 1 Garlic (WC/WB_GARLIC, the GPU's), 2 any other. The PS4 port's hint of what the CPU
 * rewrites: counted where the texture and vertex checks find changes ("reescritas por pool" every 300 frames) */
extern "C" int gow3_memory_type_at(uint64_t addr);
int PoolOf(uint64_t address) {
    const int t = gow3_memory_type_at(address);
    return t == 0 ? 0 : (t == 3 || t == 10) ? 1 : 2;
}
uint64_t g_pool_tex_checks[3], g_pool_tex_changes[3], g_pool_range_checks[3], g_pool_range_changes[3];
extern "C" uint64_t gow3_video_arena(uint64_t* size);
extern "C" bool lazy_mem_contains(const void* ptr);
extern "C" int gow3_guest_data_at(uint64_t addr, uint64_t size);
extern "C" int gow3_guest_readable(uint64_t address, uint64_t size); /* lazy_mem.c */
extern "C" int gpu_sync_lag(void);                      /* gpu_gl.c (log 216) */
extern "C" void gpu_sync_info(char* out, size_t size);
extern "C" int gow3_direct_map_at(uint64_t addr, uint64_t size);
extern "C" bool lazy_mem_contains(const void* ptr);
extern "C" bool lazy_mem_near_region(uintptr_t* base, size_t* size);
extern "C" void gpu_sd_write(FILE* file, const void* data, size_t size, int flush);
/* A283 (switch/source/precomp/alloc_wrap.cpp): the calling thread's mallocs on rpmalloc (per-thread heaps) */
extern "C" void gow3_rp_thread_use(void);
extern "C" void gow3_rp_threads_set(int on);
extern "C" uint32_t gow3_direct_map_generation(void);
void EvictTexturesForMemory(uint64_t bytes);
void EvictTextures(uint64_t needed);

DkMemBlock MakeBlock(uint32_t size, uint32_t flags) {
    DkMemBlockMaker maker;
    /* render targets and placeholders get whole 128 KB (big GPU pages; a guess of logs 63-70,
     * whose faults were UAM's schedule); guest textures, many and small, ask for 4 KB */
    const bool small = flags & (1u << 31);
    flags &= ~(1u << 31);
    const uint32_t align = (flags & DkMemBlockFlags_Image) && !small ? (128u << 10) : DK_MEMBLOCK_ALIGNMENT;
    const uint32_t bytes = (size + align - 1) & ~(align - 1);
    dkMemBlockMakerDefaults(&maker, g_device, bytes);
    maker.flags = flags;
    /* The storage is ours: zeroed, as the PS4 hands out its GPU memory (the rows of a target the
     * game never draws, 405 of 408 at scale 0.375, held stale bytes; blur and exposure passes
     * read them: a white or blue strip at the bottom and the screen washed out, log 157), and a
     * failed allocation frees textures or returns null instead of deko3d's fatal error
     * ("dkMemBlockCreate initialization failure", log 157) */
    void* storage = aligned_alloc(align, bytes);
    if (!storage) {
        EvictTexturesForMemory(uint64_t(bytes) + (16u << 20));
        storage = aligned_alloc(align, bytes);
    }
    if (!storage) {
        static int reports;
        if (reports++ < 16)
            Log("[deko3d] sem memoria para um bloco de " + std::to_string(bytes >> 10) + " KB (heap livre " +
                std::to_string(gow3_heap_free_mb()) + " MB)");
        return nullptr;
    }
    std::memset(storage, 0, bytes);
    gow3_sys_dcache_flush(storage, bytes);
    maker.storage = storage;
    DkMemBlock block = dkMemBlockCreate(&maker);
    if (!block) {
        std::free(storage);
        return nullptr;
    }
    g_block_storage[block] = storage;
    g_block_bytes += bytes;
    if (g_video_pattern && bytes >= (1u << 20)) {
        static int reports;
        if (reports++ < 400) {
            char b[160];
            std::snprintf(b, sizeof(b), "[PADRAO] bloco criado: pitch 0x%llx, %u KB, flags 0x%x, storage %p, frame %llu",
                          (unsigned long long)dkMemBlockGetGpuAddr(block), bytes >> 10, flags, storage, (unsigned long long)g_frame);
            Log(b);
        }
    }
    return block;
}

void DestroyBlock(DkMemBlock block) {
    if (!block) return;
    if (g_video_pattern && dkMemBlockGetSize(block) >= (1u << 20)) {
        static int reports;
        if (reports++ < 400) {
            char b[160];
            std::snprintf(b, sizeof(b), "[PADRAO] bloco destruido: pitch 0x%llx, %u KB, frame %llu",
                          (unsigned long long)dkMemBlockGetGpuAddr(block), unsigned(dkMemBlockGetSize(block) >> 10), (unsigned long long)g_frame);
            Log(b);
        }
    }
    const uint32_t size = dkMemBlockGetSize(block);
    dkMemBlockDestroy(block);
    auto it = g_block_storage.find(block);
    if (it != g_block_storage.end()) {
        std::free(it->second);
        g_block_storage.erase(it);
        g_block_bytes -= size;
    }
}

/* Per frame slot: command memory and an upload ring, reused once the GPU passed the slot's fence.
 * The CPU writes the slot while recording the frame and the GPU reads it after the submit at
 * present, so the L2 cache is invalidated at the start of each frame's commands. */
constexpr uint32_t CmdSlotSize = 8u << 20; /* the most seen in a frame: 5.4 MB (logs 130-138) */
constexpr uint32_t CmdChunk = 256u << 10;
/* 40 MB until log 139: filled in new areas, and the draws after it (the HUD, recorded last:
 * the chest and orb texts) were dropped (vertices and indices went through it then, before the vertex
 * cache). A275 (2026-12-06): 64 -> 40 MB a slot, 48 MB of heap back; the most used in a frame since the vertex cache:
 * 11.2 MB (two sessions, 50 min, 30 areas), textures at most 8.7 MB of it */
constexpr uint32_t UploadSlotSize = 40u << 20;
/* what fills the upload ring (per frame, by kind; the log at a full ring and every 300 frames) */
enum UploadKind { UpBuffers, UpTextures, UpVertices, UpIndices, UpPush, UpOther, UpKinds };
const char* const UploadKindNames[UpKinds] = {"buffers", "texturas", "vertices", "indices", "push", "outros"};
uint64_t g_upload_kind[UpKinds] = {}, g_upload_kind_max[UpKinds] = {};
uint32_t g_upload_peak = 0;
struct FrameSlot {
    DkMemBlock cmd_mem = nullptr;
    uint32_t cmd_used = 0;
    DkMemBlock upload = nullptr;
    uint8_t* upload_cpu = nullptr;
    DkGpuAddr upload_gpu = 0;
    uint32_t upload_used = 0;
    DkFence fence{};
    bool fenced = false;
    bool stamped = false; /* the frame's start and end timestamps were recorded */
    uint64_t submit_tick = 0; /* CPU ticks (19.2 MHz) when the frame was submitted */
    uint64_t record_tick = 0; /* when its main list was submitted (the recording done) */
    uint64_t flush_tick = 0;  /* when it went to the GPU (dkQueuePresentImage flushes the queue) */
};
FrameSlot g_slots[2];
/* Readbacks: the game's CPU reads some GPU results from its memory, the 1x1 R16G16F exposure
 * above all (SpartanPort docs/upscaler.md: "read by the CPU every frame"). Our targets live in
 * deko3d memory only: the CPU read a stale value, the exposure ran away and dark areas came out
 * white (logs 155-158). The color targets drawn with a viewport of 2x2 texels or less get their
 * texels copied back: on the GPU into the slot's buffer at the frame's end, into guest memory
 * once the slot's fence passed. Texel (0, 0) is at offset 0 in every tiling mode, so up to 1x1
 * the copy is exact; larger ones only write their first texel. sdmc:/switch/gow3/dk_no_readback
 * turns it off. */
struct Readback {
    uint64_t address;
    uint32_t bytes, offset;
};
std::vector<Readback> g_readbacks[2];
DkMemBlock g_readback_mem[2] = {};
std::set<uint64_t> g_readback_targets; /* this frame's */
bool g_no_readback = false;
/* sdmc:/switch/gow3/dk_readback_sync (test): the frame waited for at its end and its readbacks
 * applied at once (one frame less of latency, no CPU/GPU overlap) */
bool g_readback_sync = false;
/* DkCounter_Timestamp gives the GPU timer's raw count; on the Tegra X1 nanoseconds are
 * count * 625 / 384 (what nvnDeviceGetTimestampInNanoseconds does). Reported as is before, every
 * GPU time since log 128 was 39% short: "GPU 49 ms" was ~80 ms, the CPU's wait at present (log 147) */
inline uint64_t GpuNs(uint64_t count) { return count * 625 / 384; }
/* where the present's time goes (ticks): acquiring the image, waiting for the slot's previous
 * frame, the present call itself (log 146: present 78-92 ms with 55 ms of GPU work) */
uint64_t g_present_acquire = 0, g_present_fence = 0, g_present_call = 0;
/* per-draw GPU costs that do not scale with the resolution (log 148: the main pass took 44 ms at
 * 960x544 and at 720x408): counted over the report period */
struct GpuWork {
    uint64_t draws = 0, vertices = 0, target_copies = 0, texture_loads = 0, shader_binds = 0, code_barriers = 0;
} g_work;
/* GPU time per frame (log 125: "GPU 0.0 ms, 0 measured"): DkCounter_Timestamp reports (16 bytes,
 * the counter then the nanosecond timer) at the start and the end of each slot's commands */
DkMemBlock g_stamp_mem = nullptr;
uint64_t g_gpu_ns = 0, g_gpu_frames = 0;
double g_fps_gpu_ms = 0; /* the last measured frame's GPU time (fps.csv) */
/* GPU time per pass (stage 2 of the plan, log 128): a timestamp each time the render targets
 * change and around each dispatch; a pass is credited with the time to the next stamp */
constexpr uint32_t StampSlotBytes = 131072, MaxPassStamps = 8000; /* a captured frame has ~1700 draws (log 132) */
struct PassStamp {
    uint64_t key;
    uint32_t draws;
    uint32_t vertices; /* captured frame: the draw's vertex count */
    uint8_t kind = 0xff; /* captured frame, a draw: DrawKind */
    uint16_t light_turns = 0; /* captured frame, a draw: light loop turns per vertex (LightCullApply), 0 none */
};
/* A draw by its depth state (log 179: is the far scenery drawn over the pre-pass or by itself?) */
enum DrawKind : uint8_t { KindEqual, KindDepthWrite, KindDepthTest, KindNoDepth, DrawKinds };
std::vector<PassStamp> g_pass[2];                       /* per frame slot */
std::unordered_map<uint64_t, std::string> g_pass_names; /* key -> what it renders */
struct PassTotal {
    uint64_t ns = 0, draws = 0, frames = 0;
};
std::unordered_map<uint64_t, PassTotal> g_pass_total;
/* the frame captured with L+R+ZL+ZR has a stamp before every draw: its GPU time per program goes
 * to the log on its own (log 129: the main pass costs ~50 us a draw whatever the resolution) */
bool g_draw_stamps[2] = {};
/* live_cmd "gpuperfil N" (2026-12-14): N frames, one every 30, measured draw by draw with a barrier (wait for idle)
 * before each stamp, so a draw's time is its own work and not the command processor running ahead; the GPU time summed
 * by program, by kind of draw and by light loops, in the log and in sdmc:/switch/gow3/gpuperfil.tsv (tools/gpu_perfil.py).
 * The barriers serialize the frame: the sum of the draws is more than the frame takes normally, the shares are what
 * counts. Only those frames carry the barriers, and they go to the GPU whole at the present (no partial kick: the GPU
 * waiting for the CPU's next kick fell in some draw's time). Their GPU time against the normal frames' tells whether
 * the GPU is the limit: in the Helios fight (2026-12-14) the GPU thread's recording was (28-34 ms of submit). */
int g_perfil_target = 0, g_perfil_done = 0;
std::atomic<int> g_perfil_request{-1}; /* set by the command (the watchdog's thread), taken at the frame's start */
bool g_perfil_capture = false;   /* the frame being recorded is one of them */
bool g_perfil_slot[2] = {};      /* the slot's frame is one of them */
uint16_t g_draw_light_turns = 0; /* the current draw's, from LightCullApply */
constexpr uint64_t PerfilCalibKey = 0xb0000000000000c1ull;
constexpr int PerfilCalibStamps = 16;
struct PerfilProg {
    double ns = 0, zero_ns = 0, kind_ns[4] = {};
    uint64_t draws = 0, vertices = 0, samples = 0, turns = 0, zero = 0, kind_draws[4] = {};
};
std::unordered_map<uint32_t, PerfilProg> g_perfil_prog;
double g_perfil_other_ns = 0, g_perfil_frame_ns = 0, g_perfil_calib_ns = 0;
uint64_t g_perfil_calib_n = 0;
/* sdmc:/switch/gow3/dk_gpu_prof: a full barrier before every stamp, so a stamp waits for the work
 * before it to finish. Without it a timestamp is written when the command processor reaches it
 * (log 135: ~60 ms "of GPU" while the CPU waited ~85 ms for the frame's fence). Slower. */
bool g_gpu_prof = false;
bool g_ps_precise = false; /* dk_ps_precise: pixel stages keep "precise" */
/* Vertex stages without "precise" too (log 200): UAM may fuse multiply-add (the scenery VS had 0
 * FFMA of ~300 FMUL+FADD); the EQUAL pass relies on its depth bias (g_equal_bias) for positions that
 * differ by an ulp. Hades: main pass 64.1 -> 56.8 ms, 11.1 -> 12.0 fps, no holes seen. The default
 * since; sdmc:/switch/gow3/dk_vs_precise keeps it (and the old tcache.bin). Its translation cache
 * is tcache_vsnp.bin */
bool g_vs_noprecise = true;
/* A299 (2026-12-08): without "precise" UAM fused multiply-add in one program's VS and not in the other's, so the
 * depth pre-pass and the EQUAL pass placed a vertex up to a fraction of a pixel apart. The slope bias of 1 covered
 * it until A281 made it 1/256 px (the green box): the skinned face in the new game's close-ups then let the pre-pass
 * through in polygon-shaped patches ("bubbling", video of 2026-12-08). SPIRV-Cross's "invariant" inside the
 * gl_PerVertex block does not reach UAM's propagate_invariance (0 precise instructions); a global
 * "invariant gl_Position;" does: only what the position depends on stays precise (a skinned VS: 286 precise TGSI
 * instructions, the rest still fused, 6336 -> 6528 bytes). sdmc:/switch/gow3/dk_vs_no_invariant: without it */
bool g_vs_invariant = true;
uint32_t g_vs_invariant_missing = 0;
bool g_ps_trivial = false; /* sdmc:/switch/gow3/dk_ps_trivial (debug) */

uint8_t* StampCpu(int slot) { return static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_stamp_mem)) + slot * StampSlotBytes; }
DkGpuAddr StampGpu(int slot) { return dkMemBlockGetGpuAddr(g_stamp_mem) + slot * StampSlotBytes; }

/* Occlusion by the depth pre-pass (log 182: in Hades 946 of 2472 main pass draws, EQUAL over the
 * pre-pass, left no sample). Each pre-pass draw (depth written) is measured by SamplesPassed
 * reports right before and after it; the main pass draw of the same object (same guest index
 * range, count, vertex and instance offsets) is recorded under render enable "the two reports
 * differ" (gow3_dk_ext.cpp), so the GPU skips it when the pre-pass left nothing of it. An object
 * drawn twice in the pre-pass, or twice in the main pass, is not conditioned. Reports start each
 * frame at distinct values: one not written yet reads as "differ" and the draw is made.
 * live_cmd.txt "occl N": 0 off, 1 the reports only (their cost), 2 reports and skipping. */
int g_occl_mode = 2; /* the default since log 184 (Hades 10.3 -> 11.8 fps, nothing missing); dk_no_occl: 0 */
constexpr uint32_t OcclReports = 8192; /* per region, 16 bytes each */
/* A271: the reports of a frame are read up to 2 frames later (the game's pre-pass starts before the
 * present of the frame before it: POS400, ~455 of its ~500 draws). A ring of 4 regions, one a
 * renderer frame: a region is written again 4 frames on, past the last frame that reads it */
constexpr uint32_t OcclRegions = 4;
DkMemBlock g_occl_mem = nullptr;
uint32_t g_occl_used[OcclRegions] = {};
uint32_t g_occl_serial = 0; /* renderer frames (BeginFrame): the region is serial % OcclRegions */
uint32_t g_occl_next = 0;
bool g_occl_open = false; /* the last report follows the last draw: the next measure starts there */
/* An open-addressing table emptied in O(1) at each frame (a generation per slot): no allocation
 * per insert and no free per clear (session 218: the node-based per-frame maps cost ~10% of the
 * GPU thread in malloc/free and the malloc lock, plus the cache misses of their lookups). At 3/4
 * full an insert fails: the callers then behave as for a key not seen. */
template <typename K, typename V, unsigned Bits>
struct FrameTable {
    struct Slot {
        K key;
        V value;
        uint32_t gen;
    };
    static constexpr size_t Size = size_t(1) << Bits;
    std::unique_ptr<Slot[]> slots{new Slot[Size]()};
    uint32_t gen = 1;
    size_t used = 0;
    static size_t Index(uint64_t h) { return size_t((h * 0x9E3779B97F4A7C15ull) >> (64 - Bits)); }
    void prefetch(uint64_t h) const { __builtin_prefetch(&slots[Index(h)]); } /* A363 */
    void clear() {
        used = 0;
        if (++gen == 0) {
            for (size_t i = 0; i < Size; i++) slots[i].gen = 0;
            gen = 1;
        }
    }
    V* find(const K& k, uint64_t h) {
        for (size_t i = Index(h), n = 0; n < Size; n++, i = (i + 1) & (Size - 1)) {
            Slot& sl = slots[i];
            if (sl.gen != gen) return nullptr;
            if (sl.key == k) return &sl.value;
        }
        return nullptr;
    }
    /* the value of k, set to v when new (fresh); nullptr when full */
    V* emplace(const K& k, uint64_t h, const V& v, bool& fresh) {
        fresh = false;
        for (size_t i = Index(h), n = 0; n < Size; n++, i = (i + 1) & (Size - 1)) {
            Slot& sl = slots[i];
            if (sl.gen != gen) {
                if (used * 4 >= Size * 3) return nullptr;
                sl.key = k;
                sl.value = v;
                sl.gen = gen;
                used++;
                fresh = true;
                return &sl.value;
            }
            if (sl.key == k) return &sl.value;
        }
        return nullptr;
    }
};
/* object -> its end report (-1 ambiguous), with the game frame's pre-pass it measures (gen) and the
 * renderer frame it was recorded in (serial: its region). Two tables, this renderer frame's and the
 * one before (A271): a main pass draw takes the measure of the same pre-pass (gen), 2 frames old at
 * most. gen grows at a depth writing draw that follows a main pass EQUAL draw (the next pre-pass) */
struct OcclEntry {
    int32_t end;
    uint32_t gen;
    uint32_t serial;
    uint32_t program; /* the pre-pass draw's (occlcheck examples) */
};
FrameTable<uint64_t, OcclEntry, 13> g_occl_maps[2];
int g_occl_cur = 0;
bool g_occl_active = false; /* this renderer frame measured or looked up (else the tables stay) */
uint32_t g_occl_gen = 1;
bool g_occl_after_main = false;
uint64_t g_occl_carried = 0, g_occl_stale = 0;
/* live_cmd "occlcheck 1" (A271): nothing skipped; each main pass draw that would be conditioned is
 * measured too and, at its fence, checked: the pre-pass said "no sample" (it would be skipped) but
 * it left samples = pixels only the EQUAL emulation's slack lets through (see g_occl_learn) */
bool g_occl_check = false;
struct OcclCheck {
    uint32_t pre, main; /* the pre-pass and main pass reports, region << 16 | end */
    uint32_t program, pre_program, count, voff, age;
    uint64_t index, key;
    bool carried; /* measured before the present */
    bool learn;   /* one of the frame's sixteenth drawn to learn (occllearn), not counted by occlcheck */
};
int g_occl_chk_examples = 0;
/* live_cmd "occllearn 0|1" (A271, experiment, default 0): each frame a sixteenth of the keys (by hash, in
 * turn) is drawn and measured instead of conditioned; a key whose pre-pass said "none" while its main pass
 * drew is never conditioned again. Not needed: such pixels (POS400: ~3% of the skipped draws, 1-33 pixels
 * each) are the EQUAL emulation's slack, LEQUAL with g_equal_bias (with bias 0: ~0.5%, the main VS landing
 * an ulp ahead of the depth VS). On the PS4, EQUAL with the same position, a draw hidden in the pre-pass
 * leaves no pixel: skipping it is the original image */
bool g_occl_learn = false;
std::unordered_set<uint64_t> g_occl_unsafe;
uint64_t g_occl_blocked = 0, g_occl_learned = 0;
std::vector<OcclCheck> g_occl_check_list[2];
uint64_t g_occl_chk_draws = 0, g_occl_chk_skip = 0, g_occl_chk_false = 0, g_occl_chk_false_samples = 0;
uint64_t g_occl_chk_skip_carried = 0, g_occl_chk_false_carried = 0;
std::unordered_map<uint32_t, uint32_t> g_occl_chk_progs; /* program -> draws that would be missing */
FrameTable<uint64_t, uint8_t, 13> g_occl_main;
std::vector<uint32_t> g_occl_cond[2]; /* the conditioned draws' reports (region << 16 | end), per slot */
uint64_t g_occl_measured = 0, g_occl_conditioned = 0, g_occl_skipped = 0, g_occl_frames = 0;
/* log 215: main pass EQUAL draws not conditioned, by cause; occlkey: the depth target in the key (a
 * mesh also drawn into a shadow map made its key ambiguous); occlrep: the same mesh drawn again in the
 * main pass (another material pass) conditioned on the same report */
uint64_t g_occl_nokey = 0, g_occl_ambiguous = 0, g_occl_repeat = 0, g_occl_equal = 0;
/* live_cmd "occldump 1" (A271): the next frame's indexed draws with what makes their occlusion key
 * (P pre-pass, E main pass EQUAL, O other depth test, N no depth), written to sdmc:/switch/gow3/occldump.txt */
std::atomic<int> g_occl_dump_req{0};
int g_occl_dump_frame = 0; /* frames still to dump */
std::string g_occl_dump;
uint64_t g_rep_draws = 0, g_rep_program = 0, g_rep_vs = 0, g_rep_ps = 0, g_rep_both = 0;
/* drawfast (live_cmd, log 215): a draw with the previous draw's program, user data of both stages and
 * viewport, with nothing in between that rebinds (g_bind_epoch: frame start, partial submission,
 * present, compute), keeps the previous draw's buffers, textures and vertex inputs (61% of the ~2500
 * draws a frame in Hades) */
bool g_draw_fast = true; /* A266: on by default (A265: with the ATRAC9 queue on core 1, +6.4% in the Pos050 fight) */
uint64_t g_bind_epoch = 1, g_fast_draws = 0, g_fast_vtx_rebinds = 0;
/* psrapido (A342, live_cmd "psrapido 0|1"): drawfast for the pixel stage alone. In the Olympia fight 54% of the
 * ~2070 draws a frame repeat the previous draw's program and pixel user data, but only 27% both stages (14% went
 * fast): the others rebound the pixel stage's buffers and textures to the same thing (the GPU thread at 31.6 ms a
 * frame, the limit there). The pixel stage keeps its bindings when the program, its user data, the viewport, the
 * draw scale, the bind epoch, the texture cache's generations and the number of targets are those of the last
 * draw that bound it, that bind was pure (no target, compute image or texture not loaded yet: what the texture
 * memo calls storable) and the stage writes no buffer. The same data as bound: UploadShared keys a frame's
 * copies by address and size, so the same V#s already gave the same copies. */
bool g_ps_fast = true;
uint64_t g_ps_fast_draws = 0;
bool g_last_tex_pure = false; /* the last BindStageTextures bound nothing that changes between draws */
struct PsBound {
    const void* program = nullptr;
    const void* info = nullptr; /* the program's pixel stage, and its number: not another program at the same address */
    unsigned number = 0;
    uint32_t ud[16] = {};
    uint32_t n = 0;
    uint64_t epoch = 0, tex_gen = 0, front_gen = 0, map_gen = 0;
    size_t targets = 0;
    float vp[4] = {};
    float scale = 0.f;
    bool valid = false;
};
PsBound g_ps_bound;
/* progrep (A343, live_cmd "progrep 0|1"): the previous draw's program when its key (the stages' addresses, rect, the
 * pixel stage's output formats) and the user data of both stages are the same, in the same bind epoch (a frame at
 * most) with the same flags of the specialization: GetProgram's FindProgram and ProgramSpec skipped, with the latter
 * the SRT walk of both stages (RefreshFlatBuf; BindStageBuffers walks a stage it binds, drawfast and psrapido bind
 * none). The specialization reads descriptor words through the user data, which a frame reads once per address
 * (UploadShared). Programs are never deleted. */
bool g_prog_repeat = true;
uint64_t g_prog_repeats = 0;
struct ProgRepeat {
    void* p = nullptr;
    uint64_t vs = 0, ps = 0, targets = 0, epoch = 0, info_epoch = 0;
    uint32_t ud[2][16] = {}, n[2] = {}, flags = 0;
    bool rect = false;
};
ProgRepeat g_prog_last;
bool g_occl_key_depth = true, g_occl_repeat_ok = true;
/* live_cmd.txt "occlgroup 0|1" (log 216): a mesh drawn more than once in the pre-pass (copies placed
 * in the scene) was "ambiguous" and its main pass draws never conditioned (253 of 828 EQUAL draws a
 * frame in Hades). Each key now gets its own pair of reports: the first before its first pre-pass
 * draw, the second written again after each of its draws. The pair's difference holds the samples of
 * every copy and of whatever was drawn in between: zero means no copy passed (all hidden), so the
 * main pass may skip it; never wrong, at worst conservative. */
bool g_occl_group = false; /* no gain in Hades (log 216): off by default */
uint64_t g_occl_regrouped = 0;
/* live_cmd.txt "occlwait 0|1" (log 216): the render enable (3D method 0x554) is read by the front
 * end when it reaches the draw, which runs well ahead of the pipeline: the pre-pass reports were
 * often not written yet (their reset values differ: drawn anyway). One full barrier where measured
 * pre-pass draws give way to a conditioned draw makes every report final before the main pass. */
bool g_occl_wait = false; /* no gain in Hades (log 216): off by default */
bool g_occl_pending = false; /* measured draws recorded since the last wait */
uint64_t g_occl_waits = 0;
uint64_t* OcclCpu(uint32_t region) {
    return reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_occl_mem)) + region * OcclReports * 16);
}
DkGpuAddr OcclGpu(uint32_t region) { return dkMemBlockGetGpuAddr(g_occl_mem) + region * OcclReports * 16; }
uint32_t OcclRegion() { return g_occl_serial % OcclRegions; }
/* the measure of this pre-pass for key: this renderer frame's table, then the last one's */
const OcclEntry* OcclFind(uint64_t key, bool& carried) {
    bool stale = false;
    carried = false;
    for (const int t : {g_occl_cur, g_occl_cur ^ 1}) {
        const OcclEntry* e = g_occl_maps[t].find(key, key);
        if (!e) continue;
        if (e->gen == g_occl_gen && g_occl_serial - e->serial <= 2) {
            if (t != g_occl_cur) g_occl_carried++, carried = true;
            return e;
        }
        stale = true;
    }
    if (stale) g_occl_stale++;
    return nullptr;
}

void MarkPass(uint64_t key, const char* name, uint32_t vertices = 0, uint8_t kind = 0xff, uint16_t light_turns = 0);
uint64_t g_render_pass_key = 0; /* the targets bound: draws after a dispatch go back to it */
int g_slot = 0;
bool g_upload_full_reported = false, g_cmd_full_reported = false;

/* A318 (issue #2, the Skorpius fight): deko3d 0.5.0's dkCmdBufBindVtxBuffers reserves 5 command words a buffer and
 * writes 6. With 3 buffers and exactly 16 words left in a chunk, its last 2 words went past the chunk's end, where
 * the next chunk started, and the next command overwrote them before the GPU read them: the upper half of vertex
 * stream 2's limit got a "bind uniform buffer" header (method error [b197:7c4] = 0x200308e0, the queue in error,
 * the game closed by the system). The vertex buffers are now bound one a call (5 reserved leaves 6 free at least);
 * live_cmd "vtxum 0" goes back to one call for all. This gap after each chunk keeps any other short reservation
 * from reaching the next one. */
constexpr uint32_t CmdGuard = 256;
bool g_vtx_one = true;
/* live_cmd "cmdborda 1" (A318): the next vertex buffers bind (made 3 at least) finds exactly 16 words left in its
 * chunk and the next chunk right after them, as by chance in issue #2 (tests the fix: with "vtxum 0" the GPU fails).
 * Reads deko3d 0.5.0's CmdBuf: m_cmdPos at +112, m_cmdEnd at +120 (dkCmdBufBindVtxBuffers' disassembly). */
std::atomic<int> g_cmd_edge{0};

void AddCmdMemory(void*, DkCmdBuf cmdbuf, size_t min) {
    FrameSlot& s = g_slots[g_slot];
    const uint32_t chunk = std::max<uint32_t>(CmdChunk, uint32_t((min + CmdGuard + 0xfff) & ~size_t(0xfff)));
    if (s.cmd_used + chunk > CmdSlotSize) {
        /* out of command memory this frame: wrap (corrupts this frame's commands at worst) */
        if (!g_cmd_full_reported) Log("[deko3d] falha: memoria de comandos do frame esgotada no frame " + std::to_string(g_frame));
        g_cmd_full_reported = true;
        s.cmd_used = 0;
    }
    dkCmdBufAddMemory(cmdbuf, s.cmd_mem, s.cmd_used, chunk - CmdGuard);
    s.cmd_used += chunk;
}

void CmdEdgeInject(uint32_t nbuf) {
    FrameSlot& s = g_slots[g_slot];
    uint8_t* const base = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s.cmd_mem));
    uint32_t** const pos = reinterpret_cast<uint32_t**>(reinterpret_cast<uint8_t*>(g_cmd) + 112);
    uint32_t** const end = pos + 1;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(*pos);
    const uint8_t* e = reinterpret_cast<const uint8_t*>(*end);
    if (p < base || e > base + s.cmd_used || p > e) {
        g_cmd_edge.store(0);
        Log("[deko3d] cmdborda: o CmdBuf do deko3d nao e o esperado; nada feito");
        return;
    }
    if (e - p < 16 * 4) return; /* the chunk's last words: the next bind */
    g_cmd_edge.store(0);
    *end = *pos + 16;
    s.cmd_used = uint32_t(reinterpret_cast<uint8_t*>(*end) - base);
    char b[200];
    std::snprintf(b, sizeof(b), "[deko3d] cmdborda: %u buffers de vertices com 16 palavras no fim do bloco (comandos em +%u, vtxum %d)", nbuf,
                  s.cmd_used, int(g_vtx_one));
    Log(b);
}

/* Copies `bytes` into this frame's upload ring: its GPU address, 0 when the ring is full */
/* Set when an upload of the draw being recorded did not fit: the draw is dropped rather than
 * reading through address 0 (log 94: GPU page fault at 0 after the ring filled) */
bool g_upload_failed = false;

uint64_t g_upload_dropped = 0, g_upload_full_frames = 0;
/* CPU time inside the draw phases (log 181: 67 ms of recording a frame in Hades, ~28 us a draw),
 * by function, for the [GPU TEMPO] report; nested ones overlap */
enum SubPhase { SubShaderCode, SubSpec, SubUboMask, SubStageBuffers, SubFlatBuf, SubUpload, SubTextures, SubVertexInputs, SubRange, SubResolve, SubSettled, SubCount };
uint64_t g_sub[SubCount], g_upload_bytes = 0;
/* the stage infos whose flattened user data this draw already refreshed (ProgramSpec does both
 * stages; BindStageBuffers did it again: log 182) */
uint64_t g_draw_serial = 0;
/* ProgramSpec kept per flattened user data (log 186); live_cmd.txt "specmemo 0" turns it off */
bool g_spec_memo = true;
uint64_t g_spec_hits = 0, g_spec_misses = 0;
struct FlatDone {
    const void* info = nullptr;
    uint64_t serial = ~0ull;
} g_flat_done[2];
struct SubTimer {
    int id;
    uint64_t t0;
    explicit SubTimer(int i) : id(i), t0(gow3_sys_ticks()) {}
    ~SubTimer() { g_sub[id] += gow3_sys_ticks() - t0; }
};

/* A363 (2026-12-23, the Helios fight's GPU thread profile, no part over ~3%): small cuts per draw, live_cmd "cortes 0|1"
 * for all of them. caudaleve: the zeroed tail to 256 bytes only for what may be bound as a uniform buffer (vertex and
 * index copies are bound to their own size; a vertex copy found later for a uniform buffer gets its tail then). codrodape:
 * a program's per-frame check by the code's first words and its OrbShdr footer (the compiler's hash; 2 cache lines)
 * instead of 8 words spread over it (8 misses). preup: the frame ranges' slots of a stage's buffers prefetched before
 * they are looked up one after the other (UploadShared's table, 1 MB, was 2.5% of the thread on one load) */
bool g_tail_lite = true, g_code_footer = true, g_range_prefetch = true;
/* A364: what a draw will look up asked from memory early, where its key is known before the lookup (the GPU thread's
 * profile after A363: its largest parts are misses on these tables): the index range's front slot at the draw's start and
 * its cache entry after the program phase; the vertex groups' front slots all at once; ProgramSpec's mask slots of both
 * stages at its start and their arrays between the two SRT walks. Same lookups, same order. live_cmd "prefcedo 0|1" */
bool g_pref_early = true;
/* A365: Upload's copy and zeroed tail in one pass of aligned 16-byte stores (the ring is CPU-uncached, write-combined:
 * memcpy's overlapping small stores and a memset from an unaligned start were ~3% of the GPU thread together). A
 * destination not 16-aligned (some index copies) keeps memcpy + memset. live_cmd "copiafundida 0|1" */
bool g_fused_copy = true;
inline void CopyPadded(uint8_t* dst, const void* src_v, uint32_t bytes, uint32_t total) {
    const uint8_t* src = static_cast<const uint8_t*>(src_v);
    uint32_t i = 0;
#if defined(__aarch64__)
    for (; i + 64 <= bytes; i += 64) {
        const uint8x16_t a = vld1q_u8(src + i), b = vld1q_u8(src + i + 16), c = vld1q_u8(src + i + 32), d = vld1q_u8(src + i + 48);
        vst1q_u8(dst + i, a), vst1q_u8(dst + i + 16, b), vst1q_u8(dst + i + 32, c), vst1q_u8(dst + i + 48, d);
    }
    for (; i + 16 <= bytes; i += 16) vst1q_u8(dst + i, vld1q_u8(src + i));
    if (i < bytes) { /* the last partial 16 bytes, zero after the data (the source not read past its end) */
        alignas(16) uint8_t t[16] = {};
        std::memcpy(t, src + i, bytes - i);
        vst1q_u8(dst + i, vld1q_u8(t));
        i += 16;
    }
    const uint8x16_t z = vdupq_n_u8(0);
    for (; i < total; i += 16) vst1q_u8(dst + i, z);
#else
    std::memcpy(dst, src, bytes);
    if (total > bytes) std::memset(dst + bytes, 0, total - bytes);
#endif
}

DkGpuAddr Upload(const void* data, uint32_t bytes, uint32_t align = DK_UNIFORM_BUF_ALIGNMENT, int kind = UpOther) {
    SubTimer timer(SubUpload);
    g_upload_bytes += bytes;
    FrameSlot& s = g_slots[g_slot];
    const uint32_t at = (s.upload_used + align - 1) & ~(align - 1);
    if (at + ((bytes + 255) & ~255u) > UploadSlotSize) { /* the tail to 256: uniform buffers are bound whole */
        g_upload_failed = true;
        g_upload_dropped++;
        if (!g_upload_full_reported) {
            g_upload_full_frames++;
            char msg[320];
            int n = std::snprintf(msg, sizeof(msg), "[deko3d] anel de upload do frame %llu cheio (%u KB, pedido %u KB de %s): buffers omitidos; por tipo:",
                                  (unsigned long long)g_frame, s.upload_used >> 10, bytes >> 10, UploadKindNames[kind]);
            for (int k = 0; k < UpKinds && n > 0 && n < int(sizeof(msg)); k++)
                n += std::snprintf(msg + n, sizeof(msg) - n, " %s %llu KB", UploadKindNames[k], (unsigned long long)(g_upload_kind[k] >> 10));
            Log(msg);
        }
        g_upload_full_reported = true;
        return 0;
    }
    /* the tail to 256 zeroed and kept: a uniform buffer is bound to that size, and reads past the
     * V# give 0 on GCN. Until log 164 the tail held earlier frames' data: a light count just past
     * a constant buffer's end read as garbage, and the vertex shaders' light loops ran to their
     * guard (4096) for every vertex (draws with no sample at 300-850 us, Hades' temple 6 fps) */
    const uint32_t padded = (bytes + 255) & ~255u;
    const bool zero_tail = !(g_tail_lite && (kind == UpVertices || kind == UpIndices));
    if (g_fused_copy && !(uintptr_t(s.upload_cpu + at) & 15)) {
        CopyPadded(s.upload_cpu + at, data, bytes, zero_tail ? padded : (bytes + 15) & ~15u); /* A365 */
    } else {
        std::memcpy(s.upload_cpu + at, data, bytes);
        if (padded > bytes && zero_tail) std::memset(s.upload_cpu + at + bytes, 0, padded - bytes);
    }
    s.upload_used = at + padded;
    g_upload_kind[kind] += bytes;
    return s.upload_gpu + at;
}

/* A291: every sample of these sums lies on another cache line of guest memory the GPU thread has not touched: the dense
 * check of a large texture was up to 16384 misses one after the other (Gow3Common::DenseSum ~3.3% of the GPU thread in
 * the Olympus city fights, SampleSum ~1.5%). The same values (tested against them, x86 and ARM), the loads prefetched
 * ahead. live_cmd "sumpf 0|1" */
bool g_sum_prefetch = true;
inline uint64_t FastSampleSum(const uint8_t* data, uint32_t bytes) {
    uint64_t h = 1469598103934665603ull ^ bytes;
    const uint32_t head = std::min<uint32_t>(bytes & ~7u, 256);
    const uint32_t step = bytes >= 8 ? std::max<uint32_t>((bytes - 8) / 64, 8) & ~7u : 8;
    constexpr uint32_t Ahead = 16;
    if (bytes >= 8) {
        for (uint32_t i = 0; i < head; i += 64) __builtin_prefetch(data + i);
        for (uint32_t k = 0, i = head; k < Ahead && i + 8 <= bytes; k++, i += step) __builtin_prefetch(data + i);
        __builtin_prefetch(data + bytes - 8);
    }
    for (uint32_t i = 0; i < head; i += 8) {
        uint64_t v;
        std::memcpy(&v, data + i, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    if (bytes >= 8) {
        const uint64_t ahead = uint64_t(step) * Ahead;
        for (uint32_t i = head; i + 8 <= bytes; i += step) {
            if (i + ahead + 8 <= bytes) __builtin_prefetch(data + i + ahead);
            uint64_t v;
            std::memcpy(&v, data + i, 8);
            h = (h ^ v) * 1099511628211ull;
        }
        uint64_t last;
        std::memcpy(&last, data + bytes - 8, 8);
        h = (h ^ last) * 1099511628211ull;
    }
    return h;
}
inline uint64_t FastDenseSum(const uint8_t* data, uint32_t bytes) {
    uint64_t h = 1469598103934665603ull ^ bytes;
    if (bytes < 8) return h;
    const uint32_t step = std::max<uint32_t>(bytes / 16384, 64) & ~7u;
    constexpr uint32_t Ahead = 24;
    for (uint32_t k = 0, i = 0; k < Ahead && i + 8 <= bytes; k++, i += step) __builtin_prefetch(data + i);
    __builtin_prefetch(data + bytes - 8);
    const uint64_t ahead = uint64_t(step) * Ahead;
    for (uint32_t i = 0; i + 8 <= bytes; i += step) {
        if (i + ahead + 8 <= bytes) __builtin_prefetch(data + i + ahead);
        uint64_t v;
        std::memcpy(&v, data + i, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    uint64_t last;
    std::memcpy(&last, data + bytes - 8, 8);
    return (h ^ last) * 1099511628211ull;
}
inline uint64_t RangeSampleSum(const uint8_t* data, uint32_t bytes) {
    return g_sum_prefetch ? FastSampleSum(data, bytes) : Gow3Common::SampleSum(data, bytes);
}

/* Guest ranges already copied this frame (constant buffers are shared by many draws) */
struct RangeKey {
    uint64_t address;
    uint32_t bytes;
    bool operator==(const RangeKey& o) const { return address == o.address && bytes == o.bytes; }
};
struct RangeHash {
    size_t operator()(const RangeKey& k) const { return std::hash<uint64_t>()(k.address * 31 + k.bytes); }
};
FrameTable<RangeKey, DkGpuAddr, 15> g_frame_ranges;

/* Vertex and index ranges copied this frame, by start: a range inside one of them is read from
 * that copy. The draws of one mesh each take their part of a shared buffer up to its end (log
 * 156, Hades' water: ~182 KB per draw, 57 MB of vertices a frame, the ring full and draws dropped). */
std::map<uint64_t, std::pair<uint32_t, DkGpuAddr>> g_frame_spans;

DkGpuAddr UploadShared(const void* data, uint32_t bytes, int kind = UpBuffers) {
    const RangeKey key{uint64_t(uintptr_t(data)), bytes};
    const uint64_t kh = key.address * 31 + bytes;
    const bool geometry = kind == UpVertices || kind == UpIndices;
    if (DkGpuAddr* found = g_frame_ranges.find(key, kh)) {
        if (!(*found & 1)) return *found;
        /* A363: a geometry copy without its zeroed tail */
        const DkGpuAddr addr = *found & ~DkGpuAddr(1);
        if (geometry) return addr;
        FrameSlot& s = g_slots[g_slot];
        const uint32_t padded = (bytes + 255) & ~255u;
        if (addr >= s.upload_gpu && addr - s.upload_gpu + padded <= UploadSlotSize) {
            std::memset(s.upload_cpu + (addr - s.upload_gpu) + bytes, 0, padded - bytes);
            *found = addr;
            return addr;
        }
        *found = addr; /* (not this slot's: a new copy below, this one's value no longer marked) */
    }
    if (geometry && !g_frame_spans.empty()) {
        auto it = g_frame_spans.upper_bound(key.address);
        if (it != g_frame_spans.begin()) {
            --it;
            const uint64_t off = key.address - it->first;
            if (off % 4 == 0 && off + bytes <= it->second.first) return it->second.second + off;
        }
    }
    const bool no_tail = g_tail_lite && geometry && (bytes & 255); /* as Upload decides */
    const DkGpuAddr at = Upload(data, bytes, DK_UNIFORM_BUF_ALIGNMENT, kind);
    if (at) {
        bool fresh = false;
        if (DkGpuAddr* slot = g_frame_ranges.emplace(key, kh, at | DkGpuAddr(no_tail), fresh); slot && !fresh) *slot = at | DkGpuAddr(no_tail);
        if (geometry) {
            auto& span = g_frame_spans[key.address];
            if (bytes > span.first) span = {bytes, at};
        }
    }
    return at;
}

/* --------------------------------------------------------------------------------------------
 * Vertex and index data kept on the GPU between frames (the GL renderer's vertex cache): a
 * range is keyed by guest address and size and checked each frame by a sampled sum; ranges the
 * game rewrites become dynamic and go through the upload ring. One ring of persistent memory:
 * new ranges overwrite the oldest, never one used in the last CacheKeepFrames frames.
 * ------------------------------------------------------------------------------------------ */
uint32_t g_vcache_min = 1024; /* 4096 until log 182: 5 MB a frame of smaller ranges through the ring; live_cmd "vmin N" */
/* MSAA resolves copy bits (gow3_dk_draw); live_cmd "rawresolve 0|1". Off: the dark rectangles of
 * log 202 were not this (gone with it off too), and no resolve between different formats showed up */
bool g_resolve_raw = false;
int g_resolve_logs = 0;
bool g_vcache_frame_skip = true; /* a range checked earlier in the frame not checked again (log 187); live_cmd "vskip 0|1" */
/* Ranges that stay the same are sampled less often (log 203: CachedRangeFor 7.2 ms a frame in
 * Hades, ~3300 SampleSums of scattered guest memory, ~2 us each, mostly the static scenery): after
 * 30 unchanged checks every 2nd frame, after 120 every 4th, after 480 every 8th, at most
 * g_vcache_stable_max frames apart. A range rewritten in place after that long is seen up to that
 * many frames late (renut port 145 does the opposite step: quiet dynamic streams cached again).
 * live_cmd "vstable N" (1: every frame, the old behavior) */
uint32_t g_vcache_stable_max = 8;
uint64_t g_range_stable_skips = 0;
bool g_vcache_garlic = true; /* A273 (CachedRangeFor) */
constexpr uint32_t GarlicTrust = 30;
uint64_t g_range_garlic_skips = 0;
/* 64 MB until log 157: Hades uses ~70 MB of distinct geometry in one frame, the cache could not
 * keep it (ranges used in the last frames are never overwritten) and all of it went through the
 * upload ring, full every frame (the water dropped) */
/* 192 until log 182: ~10 MB a frame found no space; A275 (2026-12-06): 320 -> 256 MB, 64 MB of heap back (the heap
 * down to 247 MB in a 24-min session; what does not fit goes through the upload ring, "pelo ring") */
constexpr uint32_t CacheSize = 256u << 20;
constexpr uint64_t CacheKeepFrames = 3;
bool g_vertex_cache = true;
DkMemBlock g_vcache_mem = nullptr;
uint8_t* g_vcache_cpu = nullptr;
DkGpuAddr g_vcache_gpu = 0;
uint32_t g_vcache_head = 0;
struct CachedRange {
    uint32_t offset = 0, bytes = 0;
    uint64_t sum = 0, frame = 0;
    uint32_t max_index = 0;
    bool dynamic = false;
    /* a dynamic range whose sum stays the same over DynamicSettleFrames frames is cached again
     * (log 181: ~30 MB of vertices and indices a frame through the ring in Hades, ranges marked
     * dynamic once stayed so for the session) */
    uint64_t last_sum = 0, checked_frame = 0;
    uint32_t stable = 0;
    uint64_t sampled = 0; /* frame of the last SampleSum of a cached (not dynamic) range */
    uint32_t same = 0;    /* SampleSums in a row that found it unchanged */
    int8_t pool = -1;     /* A264: PoolOf its address */
};
constexpr uint32_t DynamicSettleFrames = 8;
/* off since log 188 (Kratos' and Athena's cloth jumping; 0-5 ranges recovered a frame, no gain):
 * live_cmd "vrecover 1" */
bool g_vcache_recover = false;
uint64_t g_range_same_frame = 0, g_cache_recovered = 0, g_ring_dynamic_bytes = 0, g_ring_small_bytes = 0, g_ring_nospace_bytes = 0, g_ring_changed = 0;
std::unordered_map<RangeKey, CachedRange, RangeHash> g_range_cache;
/* direct-mapped in front of g_range_cache (session 218: its lookups were 5.6% of the GPU thread,
 * cache misses down the nodes): the element's address, stable while it is in the map; dropped on
 * every erase */
struct RangeFrontSlot {
    RangeKey key;
    CachedRange* entry;
};
constexpr unsigned RangeFrontBits = 16; /* A197: 13 missed into the map at the Hades view (2.8% of the GPU thread) */
std::unique_ptr<RangeFrontSlot[]> g_range_front(new RangeFrontSlot[size_t(1) << RangeFrontBits]());
RangeFrontSlot& RangeFront(const RangeKey& k) {
    return g_range_front[size_t(((k.address * 31 + k.bytes) * 0x9E3779B97F4A7C15ull) >> (64 - RangeFrontBits))];
}
CachedRange* RangeLookup(const RangeKey& k) {
    RangeFrontSlot& f = RangeFront(k);
    if (f.entry && f.key == k) return f.entry;
    auto it = g_range_cache.find(k);
    if (it == g_range_cache.end()) return nullptr;
    f.key = k;
    f.entry = &it->second;
    return f.entry;
}
void RangeErase(const RangeKey& k) {
    RangeFrontSlot& f = RangeFront(k);
    if (f.entry && f.key == k) f.entry = nullptr;
    g_range_cache.erase(k);
}
std::map<uint32_t, RangeKey> g_vcache_by_offset;
uint64_t g_cache_hits = 0, g_cache_uploads = 0, g_cache_bypass = 0;

bool CacheAllocate(uint32_t bytes, uint32_t& at) {
    bytes = (bytes + 255) & ~255u;
    if (g_vcache_head + bytes > CacheSize) g_vcache_head = 0;
    at = g_vcache_head;
    const uint32_t end = at + bytes;
    auto it = g_vcache_by_offset.lower_bound(at);
    if (it != g_vcache_by_offset.begin()) {
        auto prev = std::prev(it);
        const auto found = g_range_cache.find(prev->second);
        if (found != g_range_cache.end() && prev->first + found->second.bytes > at) it = prev;
    }
    for (auto check = it; check != g_vcache_by_offset.end() && check->first < end; ++check) {
        const auto found = g_range_cache.find(check->second);
        if (found != g_range_cache.end() && found->second.frame + CacheKeepFrames > g_frame) {
            g_vcache_head = (check->first + found->second.bytes + 255) & ~255u;
            return false;
        }
    }
    while (it != g_vcache_by_offset.end() && it->first < end) {
        RangeErase(it->second);
        it = g_vcache_by_offset.erase(it);
    }
    g_vcache_head = end;
    return true;
}

/* GPU address of the cached copy of [data, data + bytes), 0 when it goes through the upload
 * ring. index_size: the largest index is kept (no scan per draw). */
DkGpuAddr CachedRangeFor(const void* data, uint32_t bytes, uint32_t index_size, uint32_t* max_index) {
    SubTimer timer(SubRange);
    if (!g_vertex_cache || bytes < g_vcache_min || bytes > CacheSize / 8) {
        g_ring_small_bytes += bytes;
        return 0;
    }
    const RangeKey key{uint64_t(uintptr_t(data)), bytes};
    const uint8_t* src = static_cast<const uint8_t*>(data);
    CachedRange* found = RangeLookup(key);
    /* checked already this frame (the pre-pass and the main pass draw the same objects): the
     * game does not rewrite geometry between two draws of one frame */
    if (g_vcache_frame_skip && found && found->frame == g_frame && !found->dynamic) {
        g_cache_hits++;
        g_range_same_frame++;
        if (max_index) *max_index = found->max_index;
        return g_vcache_gpu + found->offset;
    }
    /* A273: a range in the Garlic pool (the GPU's memory), unchanged over its first GarlicTrust checks and drawn without a
     * gap (in this frame or one of the last 2), is not sampled again: 0 changes in 10.8 million checks of those ranges
     * in a 34-minute session (A264). After a gap (a loading screen, an area left and come back to) it goes back to the
     * sampling below. live_cmd "vgarlic 0|1" */
    if (found && !found->dynamic && g_vcache_garlic && found->pool == 1 && found->same >= GarlicTrust && g_frame - found->frame <= 2) {
        found->frame = g_frame;
        g_cache_hits++;
        g_range_garlic_skips++;
        if (max_index) *max_index = found->max_index;
        return g_vcache_gpu + found->offset;
    }
    if (found && !found->dynamic && g_vcache_stable_max > 1) {
        CachedRange& e = *found;
        const uint32_t interval = std::min<uint32_t>(g_vcache_stable_max, e.same >= 480 ? 8 : e.same >= 120 ? 4 : e.same >= 30 ? 2 : 1);
        if (g_frame - e.sampled < interval) {
            e.frame = g_frame;
            g_cache_hits++;
            g_range_stable_skips++;
            if (max_index) *max_index = e.max_index;
            return g_vcache_gpu + e.offset;
        }
    }
    const uint64_t sum = RangeSampleSum(src, bytes);
    if (found) {
        CachedRange& e = *found;
        if (e.pool >= 0) {
            g_pool_range_checks[e.pool]++;
            if (e.dynamic ? sum != e.last_sum : sum != e.sum) g_pool_range_changes[e.pool]++;
        }
        if (e.dynamic || e.sum != sum) {
            if (!e.dynamic) e.last_sum = sum, e.stable = 0, e.checked_frame = g_frame;
            e.dynamic = true; /* rewritten: the GPU may still read the old copy */
            if (e.checked_frame != g_frame) {
                e.checked_frame = g_frame;
                if (sum == e.last_sum) e.stable++;
                else e.last_sum = sum, e.stable = 0, g_ring_changed++;
            }
            if (!(g_vcache_recover && e.stable >= DynamicSettleFrames)) {
                g_cache_bypass++;
                g_ring_dynamic_bytes += bytes;
                return 0;
            }
            /* unchanged for DynamicSettleFrames frames: a fresh copy (the old one has not been
             * read since it went dynamic, so its space can go) */
            g_vcache_by_offset.erase(e.offset);
            RangeErase(key);
            g_cache_recovered++;
        } else {
            e.frame = g_frame;
            if (e.sampled != g_frame) e.same++;
            e.sampled = g_frame;
            g_cache_hits++;
            if (max_index) *max_index = e.max_index;
            return g_vcache_gpu + e.offset;
        }
    }
    uint32_t at = 0;
    if (!CacheAllocate(bytes, at)) {
        g_cache_bypass++;
        g_ring_nospace_bytes += bytes;
        return 0;
    }
    CachedRange e;
    e.offset = at;
    e.bytes = bytes;
    e.sum = sum;
    e.pool = int8_t(PoolOf(key.address));
    e.frame = g_frame;
    e.sampled = g_frame;
    std::memcpy(g_vcache_cpu + at, data, bytes);
    if (index_size == 4) {
        const uint32_t* ix = reinterpret_cast<const uint32_t*>(src);
        for (uint32_t i = 0; i < bytes / 4; i++) e.max_index = std::max(e.max_index, ix[i]);
    } else if (index_size == 2) {
        const uint16_t* ix = reinterpret_cast<const uint16_t*>(src);
        for (uint32_t i = 0; i < bytes / 2; i++) e.max_index = std::max<uint32_t>(e.max_index, ix[i]);
    }
    g_range_cache[key] = e;
    g_vcache_by_offset[at] = key;
    g_cache_uploads++;
    if (max_index) *max_index = e.max_index;
    return g_vcache_gpu + at;
}

/* --------------------------------------------------------------------------------------------
 * Descriptors: one image table and one sampler table, bound once per frame. Ids are never
 * reused (no target is destroyed while a frame may still read its descriptor).
 * ------------------------------------------------------------------------------------------ */
constexpr uint32_t MaxImageDescriptors = 4096, MaxSamplerDescriptors = 512;
DkMemBlock g_desc_mem = nullptr;
DkImageDescriptor* g_image_desc = nullptr;
DkSamplerDescriptor* g_sampler_desc = nullptr;
DkGpuAddr g_image_desc_gpu = 0, g_sampler_desc_gpu = 0;
uint32_t g_image_desc_used = 0, g_sampler_desc_used = 0;
/* dk_debug: what the tables should hold, to catch writes into them from elsewhere */
std::vector<DkImageDescriptor> g_image_shadow;
std::vector<DkSamplerDescriptor> g_sampler_shadow;

/* An image descriptor for `view`: its id, 0 (the white placeholder) when the table is full */
/* Ids of image descriptors no longer used, with the frame they were freed in (reused two frames
 * later, when no frame in flight reads them) */
std::deque<std::pair<uint64_t, uint32_t>> g_free_image_desc;
extern uint64_t g_frame;

uint32_t AddImageDescriptor(const DkImageView& view, bool load_store = false) {
    if (!g_free_image_desc.empty() && g_free_image_desc.front().first + 2 <= g_frame) {
        const uint32_t id = g_free_image_desc.front().second;
        g_free_image_desc.pop_front();
        dkImageDescriptorInitialize(&g_image_desc[id], &view, load_store, false);
        if (g_dk_debug) g_image_shadow[id] = g_image_desc[id];
        return id;
    }
    if (g_image_desc_used >= MaxImageDescriptors) {
        static bool reported;
        if (!reported) Log("[deko3d] tabela de descritores de imagem cheia");
        reported = true;
        return 0;
    }
    const uint32_t id = g_image_desc_used++;
    dkImageDescriptorInitialize(&g_image_desc[id], &view, load_store, false);
    if (g_dk_debug) g_image_shadow[id] = g_image_desc[id];
    return id;
}

uint32_t AddSamplerDescriptor(const DkSampler& sampler) {
    if (g_sampler_desc_used >= MaxSamplerDescriptors) return 0;
    const uint32_t id = g_sampler_desc_used++;
    dkSamplerDescriptorInitialize(&g_sampler_desc[id], &sampler);
    if (g_dk_debug) g_sampler_shadow[id] = g_sampler_desc[id];
    return id;
}

/* The sampler of an S# (as gow3_texture.cpp's GetSampler) */
/* The S#'s mip range and bias (log 203: the Omega chests drawn as a flat red block from afar and
 * right up close; their glow's sampler limits the mip levels and the far ones are a single colour).
 * shadPS4 sets them too (texture_cache/sampler.cpp). live_cmd "samplerlod 0|1" (new samplers only) */
bool g_sampler_lod = true;

uint32_t SamplerFor(const AmdGpu::Sampler& s, bool shadow, bool integer) {
    static std::unordered_map<uint64_t, uint32_t> made;
    /* the whole S# (min_lod/max_lod sit in raw0's upper half) */
    const uint64_t key = (s.raw0 * 0x9E3779B97F4A7C15ull) ^ (s.raw1 * 0xC2B2AE3D27D4EB4Full) ^ (uint64_t(shadow) << 63) ^
                         (uint64_t(integer) << 62) ^ (uint64_t(g_sampler_lod) << 61);
    /* A292: a direct-mapped front (made is never emptied; its map lookup was ~1.2% of the GPU thread in the Olympus
     * city fights, a few S# a draw) */
    struct Front {
        uint64_t key;
        uint32_t id;
        bool set;
    };
    static Front front[1u << 10];
    Front& f = front[(key * 0x9E3779B97F4A7C15ull) >> 54];
    if (f.set && f.key == key) return f.id;
    auto found = made.find(key);
    if (found != made.end()) {
        f = Front{key, found->second, true};
        return found->second;
    }
    auto wrap = [](AmdGpu::ClampMode m) {
        switch (m) {
        case AmdGpu::ClampMode::Wrap: return DkWrapMode_Repeat;
        case AmdGpu::ClampMode::Mirror: return DkWrapMode_MirroredRepeat;
        case AmdGpu::ClampMode::ClampBorder:
        case AmdGpu::ClampMode::ClampHalfBorder: return DkWrapMode_ClampToBorder;
        default: return DkWrapMode_ClampToEdge;
        }
    };
    DkSampler d;
    dkSamplerDefaults(&d);
    d.wrapMode[0] = wrap(s.clamp_x);
    d.wrapMode[1] = wrap(s.clamp_y);
    d.wrapMode[2] = wrap(s.clamp_z);
    const auto linear = [&](AmdGpu::Filter f) { return !integer && (f == AmdGpu::Filter::Bilinear || f == AmdGpu::Filter::AnisoLinear); };
    d.magFilter = linear(s.xy_mag_filter) ? DkFilter_Linear : DkFilter_Nearest;
    d.minFilter = linear(s.xy_min_filter) ? DkFilter_Linear : DkFilter_Nearest;
    d.mipFilter = s.mip_filter == AmdGpu::MipFilter::Point ? DkMipFilter_Nearest
                  : s.mip_filter == AmdGpu::MipFilter::Linear && !integer ? DkMipFilter_Linear
                                                                          : DkMipFilter_None;
    if (shadow) {
        d.compareEnable = true;
        d.compareOp = DkCompareOp(1 + int(s.depth_compare_func.Value()));
    }
    if (g_sampler_lod) {
        d.lodClampMin = s.MinLod();
        d.lodClampMax = std::max(s.MaxLod(), d.lodClampMin);
        d.lodBias = std::clamp(s.LodBias(), -15.99f, 15.99f);
    }
    if (s.border_color_type == AmdGpu::BorderColor::White)
        for (auto& c : d.borderColor) c.value_f = 1.f;
    else if (s.border_color_type == AmdGpu::BorderColor::OpaqueBlack)
        d.borderColor[3].value_f = 1.f;
    const uint32_t id = AddSamplerDescriptor(d);
    made[key] = id;
    return id;
}

/* --------------------------------------------------------------------------------------------
 * Render targets
 * ------------------------------------------------------------------------------------------ */

DkImageFormat ColorFormat(AmdGpu::DataFormat d, AmdGpu::NumberFormat n) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    const bool flt = n == NF::Float;
    switch (d) {
    case DF::Format8: return DkImageFormat_R8_Unorm;
    case DF::Format8_8: return DkImageFormat_RG8_Unorm;
    case DF::Format8_8_8_8: return n == NF::Srgb ? DkImageFormat_RGBA8_Unorm_sRGB : DkImageFormat_RGBA8_Unorm;
    case DF::Format16: return flt ? DkImageFormat_R16_Float : DkImageFormat_R16_Unorm;
    case DF::Format16_16: return flt ? DkImageFormat_RG16_Float : DkImageFormat_RG16_Unorm;
    case DF::Format16_16_16_16: return flt ? DkImageFormat_RGBA16_Float : DkImageFormat_RGBA16_Unorm;
    case DF::Format32: return DkImageFormat_R32_Float;
    case DF::Format32_32: return DkImageFormat_RG32_Float;
    case DF::Format32_32_32_32: return DkImageFormat_RGBA32_Float;
    case DF::Format2_10_10_10: return DkImageFormat_RGB10A2_Unorm;
    case DF::Format10_11_11:
    case DF::Format11_11_10: return DkImageFormat_RG11B10_Float;
    default: return DkImageFormat_RGBA8_Unorm;
    }
}

/* Bytes per texel: formats of one size may view each other's storage */
uint32_t TexelBytes(DkImageFormat f) {
    switch (f) {
    case DkImageFormat_R8_Unorm: return 1;
    case DkImageFormat_RG8_Unorm: case DkImageFormat_R16_Float: case DkImageFormat_R16_Unorm: return 2;
    case DkImageFormat_RGBA16_Float: case DkImageFormat_RGBA16_Unorm: case DkImageFormat_RG32_Float: return 8;
    case DkImageFormat_RGBA32_Float: return 16;
    default: return 4;
    }
}

struct Target {
    DkMemBlock mem = nullptr;
    DkImage image{};
    DkImageFormat format = DkImageFormat_None;
    uint32_t width = 0, height = 0;
    float scale = 1.f;
    bool depth = false;
    std::map<int, uint32_t> descriptors; /* by view format and swizzle: image descriptor id */
    /* last rendered through a color buffer whose COMP_SWAP reorders the channels (BGRA, the
     * PS4's scan-out order): the translated pixel shader wrote them in memory order */
    bool swapped = false;
    bool loadstore = false; /* made for image stores (a compute target, log 117) */
    uint64_t written = 0;   /* g_tex_epoch of its last draw */
    uint64_t used_frame = 0; /* the frame it was last drawn to or copied into (GetTarget; A192, dynamic resolution) */
    uint64_t address = 0;    /* its key in g_targets (GetTarget; A273) */
};
std::unordered_map<uint64_t, Target> g_targets;
/* direct-mapped front of g_targets for the texture binds (A184): nothing is ever erased from it, so an entry, or a
 * miss, holds while its size has not changed */
struct TargetFront {
    uint64_t address;
    Target* target;
    size_t size;
};
constexpr unsigned TargetFrontBits = 13; /* A197 */
std::unique_ptr<TargetFront[]> g_target_front(new TargetFront[size_t(1) << TargetFrontBits]());
Target* TargetLookup(uint64_t address) {
    TargetFront& f = g_target_front[size_t((address * 0x9E3779B97F4A7C15ull) >> (64 - TargetFrontBits))];
    if (f.address == address && f.size == g_targets.size() && address) return f.target;
    auto it = g_targets.find(address);
    f = TargetFront{address, it == g_targets.end() ? nullptr : &it->second, g_targets.size()};
    return f.target;
}
/* Render targets sampled by a later draw of the same frame: the draws that wrote them may still be
 * in flight, their tiles partly written, and the texture cache may hold the old texels (log 188:
 * Kratos' face in the menu with blocks missing, a staircase of tiles showing what was there
 * before). The PS4 game flushes and waits there itself (PM4 events we do not translate); here a
 * target written since the last fragment barrier gets one (and the texture cache invalidated)
 * before it is read. The epoch moves on at each such barrier and at each frame (whose end has one). */
uint64_t g_tex_epoch = 1, g_target_barriers = 0;
void TargetReadBarrier() {
    dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    g_tex_epoch++;
    g_target_barriers++;
}
bool g_target_loadstore = false; /* GetTarget makes images usable for image stores */
uint64_t g_target_bytes = 0;

/* Destroyed at the end of the frame after the next (the GPU may still render into them) */
std::vector<std::pair<uint64_t, DkMemBlock>> g_dead_blocks;

void FreeDeadBlocks() {
    for (auto it = g_dead_blocks.begin(); it != g_dead_blocks.end();) {
        if (it->first + 2 <= g_frame) {
            DestroyBlock(it->second);
            it = g_dead_blocks.erase(it);
        } else {
            ++it;
        }
    }
}

void MakeTargetImage(Target& t, uint32_t width, uint32_t height, DkImageFormat format, bool depth) {
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, g_device);
    maker.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine | (g_target_loadstore && !depth ? DkImageFlags_UsageLoadStore : 0);
    maker.format = format;
    maker.dimensions[0] = width;
    maker.dimensions[1] = height;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    t.loadstore = g_target_loadstore && !depth;
    const uint64_t size = dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    t.mem = MakeBlock(uint32_t((size + align - 1) & ~uint64_t(align - 1)), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    dkImageInitialize(&t.image, &layout, t.mem, 0);
    t.format = format;
    t.width = width;
    t.height = height;
    t.depth = depth;
    g_target_bytes += size;
}

/* An RGBA8 target of exactly width x height for the gaps between color targets (deko3d binds
 * the first n; their writes are masked off) */
Target* DummyTarget(uint32_t width, uint32_t height) {
    static std::unordered_map<uint64_t, Target> dummies;
    Target& t = dummies[uint64_t(width) << 32 | height];
    if (!t.mem) MakeTargetImage(t, width, height, DkImageFormat_RGBA8_Unorm, false);
    return &t;
}

bool g_rebind_targets = false; /* a target was made again: BindTargets binds even the "same" ones */

/* RG16F targets at full size: the exposure's chain (1920x1080 scene -> 960x540 -> 320x270 ->
 * 40x45 -> 8x9 -> the 1x1 the CPU reads) averages taps a source texel apart; on reduced
 * targets the taps fell within a texel or two, each level a point sample: the 40x45 level
 * spiky (0.006 next to 1.3), the 8x9 one ~10x under the mean, the exposure far too high and
 * jumping with the camera (log 140: white scenes, the "pulsing"). sdmc:/switch/gow3/dk_lum_escalada: reduced as before. */
bool g_scale_rg16f = false;

Target* GetTarget(uint64_t address, uint32_t width, uint32_t height, DkImageFormat format, bool depth) {
    const bool full = !depth && format == DkImageFormat_RG16_Float && !g_scale_rg16f;
    /* A292: through the front first (the draws' map lookups of their targets were ~1% of the GPU thread, Olympus city) */
    Target* known = TargetLookup(address);
    Target& t = known ? *known : g_targets[address];
    /* a target keeps the scale it was made with (A192): the dynamic resolution remakes only the targets drawn every
     * frame; one the game draws now and then (lighting it accumulates, A191: the scene went dark for good when its
     * contents went) stays as it is, drawn and read at its own scale */
    const bool scaled = std::max(width, height) >= ScaledMin && !full;
    const float scale = !scaled ? 1.f : t.mem && t.scale != 1.f ? t.scale : g_scale;
    width = std::max<uint32_t>(1, uint32_t(width * scale + 0.5f));
    height = std::max<uint32_t>(1, uint32_t(height * scale + 0.5f));
    /* only a larger size or another format makes a new image (a smaller pass keeps the larger) */
    if (t.mem && (t.width < width || t.height < height || t.depth != depth || (g_target_loadstore && !t.loadstore) ||
                  (!depth && TexelBytes(t.format) != TexelBytes(format)))) {
        /* the union with the old size: no flipping between sizes (log 97) */
        if (t.depth == depth) width = std::max(width, t.width), height = std::max(height, t.height);
        g_dead_blocks.emplace_back(g_frame, t.mem);
        g_target_bytes -= dkImageLayoutGetSize(dkImageGetLayout(&t.image));
        t = Target{};
        /* the new image has the same DkImage address: what is bound must be bound again, or the
         * GPU keeps drawing into the freed block (log 97, page fault in it) */
        g_rebind_targets = true;
    }
    if (!t.mem) {
        MakeTargetImage(t, width, height, format, depth);
        t.scale = scale;
        g_stats.targets++;
        if (g_stats.targets <= 64) {
            char msg[192];
            std::snprintf(msg, sizeof(msg), "alvo %u: 0x%llx %ux%u formato dk %d (GPU 0x%llx+%llu)", g_stats.targets,
                          (unsigned long long)address, width, height, int(format), (unsigned long long)dkImageGetGpuAddr(&t.image),
                          (unsigned long long)dkImageLayoutGetSize(dkImageGetLayout(&t.image)));
            Log(msg);
        }
    }
    t.used_frame = g_frame; /* after a remake too (A192) */
    t.address = address;
    return &t;
}

/* Dynamic resolution (A191; the controller of renut-nx's deko3d renderers, banjo-nx/sasrt-nx): the scaled targets'
 * height moves between steps of 36 lines, from the fixed scale (dk_scale, 405 lines at 0.375: never lower) up to a
 * maximum. A moving average of the GPU's time a frame (6 % a frame) against a budget: the 30 fps frame or, when longer,
 * the frame the game actually takes (a frame the CPU holds is not made faster by fewer pixels, and has room for more),
 * less 1.5 ms. Up one step when the next one's predicted time (the average times the pixel ratio, an overestimate:
 * here most of the cost is per draw) fits for 1 s in a row; down to the highest step that fits when the average is
 * over the budget, 3 s at least after a change. A change remakes the scaled targets at the new size at the next frame
 * (one frame without their earlier contents). sdmc:/switch/gow3/dk_dinamica, optional "min max" lines (default the
 * fixed scale's and 540); live_cmd "dinamica 0|1". The FPS overlay shows the lines. */
double g_last_fence_wait_ms = 0; /* the GPU thread's wait for the GPU at the last frame's end (EndFrame) */
struct DynRes {
    double wait = 0; /* moving average of g_last_fence_wait_ms: the GPU holding the frame (A193) */
    bool on = false;
    std::vector<int> lines;  /* the steps, low to high */
    int step = 0, pending = -1;
    double gpu = 0, frame = 0; /* moving averages (ms) */
    std::chrono::steady_clock::time_point last_change{}, fits_since{}, last_present{};
    bool fitting = false;
    uint32_t changes = 0;
} g_dyn;
std::atomic<int> g_dyn_request{-1};

void DynResSetup(int low, int high) {
    g_dyn.lines.clear();
    low = std::max(180, low - low % 9), high = std::min(1080, std::max(low, high - high % 9));
    for (int l = low; l < high; l += 36) g_dyn.lines.push_back(l);
    if (g_dyn.lines.empty() || g_dyn.lines.back() != high) g_dyn.lines.push_back(high);
    g_dyn.step = 0;
    g_scale = float(g_dyn.lines[0]) / 1080.f;
}

/* the scaled targets made again at g_scale (their next GetTarget); at a frame's start */
void RemakeScaledTargets() {
    for (auto& [address, t] : g_targets) {
        /* only the ones drawn in the last frames (the scene's): the others keep their contents (A192) */
        if (!t.mem || t.scale == 1.f || g_frame - t.used_frame > 2) continue;
        g_dead_blocks.emplace_back(g_frame, t.mem);
        g_target_bytes -= dkImageLayoutGetSize(dkImageGetLayout(&t.image));
        t = Target{};
    }
    g_rebind_targets = true;
}

/* at each present: the averages and the decision (applied at the next frame's start) */
void DynResFrame() {
    if (const int want = g_dyn_request.exchange(-1); want >= 0) {
        g_dyn.on = want != 0 && g_dyn.lines.size() > 1;
        if (!g_dyn.on && g_dyn.step != 0) g_dyn.pending = 0;
        Log(std::string("[deko3d] resolucao dinamica ") + (g_dyn.on ? "ligada" : "desligada"));
    }
    const auto now = std::chrono::steady_clock::now();
    const double period = g_dyn.last_present.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(now - g_dyn.last_present).count() : 0;
    g_dyn.last_present = now;
    if (!g_dyn.on || g_fps_gpu_ms <= 0 || period <= 0 || period > 500) return;
    g_dyn.gpu = g_dyn.gpu > 0 ? g_dyn.gpu * 0.94 + g_fps_gpu_ms * 0.06 : g_fps_gpu_ms;
    g_dyn.frame = g_dyn.frame > 0 ? g_dyn.frame * 0.94 + period * 0.06 : period;
    g_dyn.wait = g_dyn.wait * 0.94 + g_last_fence_wait_ms * 0.06;
    if (g_dyn.pending >= 0) return;
    const double budget = std::max(1000.0 / 30.0, g_dyn.frame) - 1.5;
    const double since = std::chrono::duration<double>(now - g_dyn.last_change).count();
    const auto predicted = [&](int s) {
        const double r = double(g_dyn.lines[s]) / double(g_dyn.lines[g_dyn.step]);
        return g_dyn.gpu * r * r;
    };
    const int count = int(g_dyn.lines.size());
    /* A193: the frame's length is no measure of the CPU side when the pixels themselves lengthen it (A192 in the fight:
     * up to 540, 16.6 fps against 19.8 at 405, the budget growing with the frame); the GPU thread waiting for the GPU
     * at a frame's end is: down a step while it waits (the GPU holds the frame), up only while it hardly waits */
    if (g_dyn.step > 0 && since >= 3.0 && (g_dyn.wait > 1.5 || g_dyn.gpu > budget + 6.0)) {
        g_dyn.pending = g_dyn.step - 1;
    } else if (g_dyn.step + 1 < count && g_dyn.wait < 0.5 && predicted(g_dyn.step + 1) <= budget - 1.0) {
        if (!g_dyn.fitting) g_dyn.fitting = true, g_dyn.fits_since = now;
        if (since >= 1.0 && std::chrono::duration<double>(now - g_dyn.fits_since).count() >= 1.0) g_dyn.pending = g_dyn.step + 1;
    } else {
        g_dyn.fitting = false;
    }
}

void DynResApply() {
    if (g_dyn.pending < 0 || g_dyn.pending == g_dyn.step || g_dyn.lines.empty()) {
        g_dyn.pending = -1;
        return;
    }
    char b[200];
    std::snprintf(b, sizeof(b), "[deko3d] resolucao dinamica: %d -> %d linhas (GPU %.1f ms, quadro %.1f ms, espera da GPU %.1f ms)",
                  g_dyn.lines[g_dyn.step], g_dyn.lines[g_dyn.pending], g_dyn.gpu, g_dyn.frame, g_dyn.wait);
    if (g_dyn.changes++ < 200) Log(b);
    g_dyn.step = g_dyn.pending;
    g_dyn.pending = -1;
    g_dyn.fitting = false;
    g_dyn.last_change = std::chrono::steady_clock::now();
    g_scale = float(g_dyn.lines[g_dyn.step]) / 1080.f;
    RemakeScaledTargets();
}

/* A view of the target in `format` (none: its own) */
DkImageView TargetView(const Target& t, DkImageFormat format) {
    DkImageView view;
    dkImageViewDefaults(&view, &t.image);
    if (format != DkImageFormat_None && format != t.format) view.format = format;
    return view;
}

DkImageSwizzle SwizzleOf(AmdGpu::CompSwizzle c);

/* A descriptor of the target sampled with a T#'s channel selection (its contents are in the
 * guest's memory order, see Target::swapped) */
uint32_t TargetDescriptor(Target& t, DkImageFormat format, const AmdGpu::CompMapping* swizzle = nullptr) {
    const int key = int(format) | (swizzle ? (1 + (int(swizzle->r) | int(swizzle->g) << 3 | int(swizzle->b) << 6 | int(swizzle->a) << 9)) << 8 : 0);
    auto found = t.descriptors.find(key);
    if (found != t.descriptors.end()) return found->second;
    DkImageView view = TargetView(t, format);
    if (swizzle && !t.depth) {
        view.swizzle[0] = SwizzleOf(swizzle->r);
        view.swizzle[1] = SwizzleOf(swizzle->g);
        view.swizzle[2] = SwizzleOf(swizzle->b);
        view.swizzle[3] = SwizzleOf(swizzle->a);
    }
    const uint32_t id = AddImageDescriptor(view);
    t.descriptors[key] = id;
    return id;
}

/* --------------------------------------------------------------------------------------------
 * Placeholder textures (guest textures are not loaded yet): white 2D, 2D array, 3D and cube,
 * and a depth one (1.0) for shadow samplers
 * ------------------------------------------------------------------------------------------ */
using Kind = Gow3Common::SamplerKind;
struct Placeholder {
    DkMemBlock mem = nullptr;
    DkImage image{};
    uint32_t descriptor = 0;
};
Placeholder g_placeholders[7]; /* by SamplerKind */
uint32_t g_default_sampler = 0, g_shadow_sampler = 0;

/* --------------------------------------------------------------------------------------------
 * Programs: GLSL of each stage adapted for UAM, compiled on the compile thread
 * ------------------------------------------------------------------------------------------ */

enum class InputKind : uint8_t { Float, Int, Uint };
enum DkStageIndex { StageVs = 0, StageGs = 1, StagePs = 2, StageCount = 3 };
const DkStage StageOf[StageCount] = {DkStage_Vertex, DkStage_Geometry, DkStage_Fragment};
/* StageCompute: the compute programs' modules (BuildModule) */
constexpr int StageCompute = StageCount;
const int UamStageOf[StageCount + 1] = {Gow3UamVertex, Gow3UamGeometry, Gow3UamFragment, Gow3UamCompute};

/* The Gow3Draw block (UBO 1 of the vertex and pixel stages): texture scales per unit and the
 * base instance, the loose uniforms of the GL renderer (UAM rejects those) */
constexpr const char* DrawBlock =
    "layout(binding = 1, std140) uniform Gow3Draw { vec4 gow3_tex_scale4[32]; int gow3_base_instance; };\n";
constexpr uint32_t DrawBlockBaseInstance = 32 * 16;
constexpr uint32_t DrawBlockSize = 32 * 16 + 16;

void ReplaceAll(std::string& s, const std::string& from, const std::string& to) {
    for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
}

/* The GL stage made acceptable to UAM: loose uniforms into the Gow3Draw block, coarse
 * derivatives (UAM has no ARB_derivative_control). True when the stage reads the block. */
bool AdaptForUam(std::string& glsl) {
    /* SPIRV-Cross emulates subgroup ballots (shadPS4's VCC/EXEC masks) through extensions UAM
     * lacks, and #errors otherwise (log 119). Here each invocation is its own subgroup: a ballot
     * is the invocation's own bit, which is what branching on the mask does per thread. */
    ReplaceAll(glsl, "#error No extensions available to emulate requested subgroup feature.",
               "#ifndef GOW3_SUBGROUP_FALLBACK\n#define GOW3_SUBGROUP_FALLBACK\n"
               "#define gl_SubgroupEqMask uvec4(1u, 0u, 0u, 0u)\n#define gl_SubgroupGeMask uvec4(1u, 0u, 0u, 0u)\n"
               "#define gl_SubgroupGtMask uvec4(0u)\n#define gl_SubgroupLeMask uvec4(1u, 0u, 0u, 0u)\n"
               "#define gl_SubgroupLtMask uvec4(0u)\n#define subgroupBallot(v) uvec4((v) ? 1u : 0u, 0u, 0u, 0u)\n#endif");
    /* UAM announces ARB_shader_ballot without int64: its blocks would define them again */
    if (glsl.find("GOW3_SUBGROUP_FALLBACK") != std::string::npos)
        ReplaceAll(glsl, "#elif defined(GL_ARB_shader_ballot)\n", "#elif defined(GL_ARB_shader_ballot) && !defined(GOW3_SUBGROUP_FALLBACK)\n");
    /* unpackUint2x32(packUint2x32(x)) is x, and needs int64 (which UAM lacks) */
    const std::string pair = "unpackUint2x32(packUint2x32(";
    for (size_t at = glsl.find(pair); at != std::string::npos; at = glsl.find(pair, at)) {
        const size_t inner = at + pair.size();
        size_t i = inner;
        for (int depth = 1; i < glsl.size() && depth; i++) depth += glsl[i] == '(' ? 1 : glsl[i] == ')' ? -1 : 0;
        if (i + 1 > glsl.size() || glsl[i] != ')') break; /* not the expected shape: left alone */
        glsl.replace(at, i + 1 - at, glsl.substr(inner, i - 1 - inner));
    }
    bool block = false;
    const std::string scale_decl = "uniform vec2 gow3_tex_scale[32];\n";
    if (glsl.find(scale_decl) != std::string::npos) {
        ReplaceAll(glsl, scale_decl, DrawBlock);
        /* textureSize reports the T#'s size: the stored size / scale is the whole surface
         * (1024x576 for a 960x540 target), and coordinates divided by it (unnormalized
         * samplers, shadPS4 divides by the size) came out short; .zw is the part the T# covers */
        ReplaceAll(glsl, "vec2(s) / gow3_tex_scale[u]", "vec2(s) * gow3_tex_scale4[u].zw / gow3_tex_scale4[u].xy");
        ReplaceAll(glsl, "vec2(s.xy) / gow3_tex_scale[u]", "vec2(s.xy) * gow3_tex_scale4[u].zw / gow3_tex_scale4[u].xy");
        ReplaceAll(glsl, "float(s) / gow3_tex_scale[u].x", "float(s) * gow3_tex_scale4[u].z / gow3_tex_scale4[u].x");
        ReplaceAll(glsl, "gow3_tex_scale[u]", "gow3_tex_scale4[u].xy");
        block = true;
    }
    const std::string base_decl = "uniform int SPIRV_Cross_BaseInstance;\n";
    if (glsl.find(base_decl) != std::string::npos) {
        ReplaceAll(glsl, base_decl, std::string(block ? "" : DrawBlock) + "#define SPIRV_Cross_BaseInstance gow3_base_instance\n");
        block = true;
    }
    for (const char* ext : {"#extension GL_ARB_derivative_control : require\n", "#extension GL_ARB_derivative_control : enable\n"})
        ReplaceAll(glsl, ext, "");
    for (const char* fn : {"dFdx", "dFdy", "fwidth"}) {
        ReplaceAll(glsl, std::string(fn) + "Fine(", std::string(fn) + "(");
        ReplaceAll(glsl, std::string(fn) + "Coarse(", std::string(fn) + "(");
    }
    return block;
}

/* Normalized coordinates of 2D samplers scaled by gow3_tex_scale4[unit].zw: a render target is
 * as large as its surface (2048x1152) while the T# that samples it may cover only the part drawn
 * to (1920x1080); the ratio is set per draw (1 for textures). Without it the frame showed shrunk
 * in a corner ("a smaller screen on top", logs 94-96). Adds the Gow3Draw block when missing;
 * returns whether the stage now reads it. */
bool ScaleTargetCoords(std::string& glsl, bool block) {
    /* binding of every 2D-like sampler, by name */
    std::map<std::string, int> units;
    for (size_t at = glsl.find("layout(binding = "); at != std::string::npos; at = glsl.find("layout(binding = ", at + 1)) {
        const int unit = std::atoi(glsl.c_str() + at + 17);
        const size_t line_end = glsl.find('\n', at);
        const std::string line = glsl.substr(at, line_end - at);
        for (const char* type : {" uniform sampler2D ", " uniform sampler2DShadow ", " uniform sampler2DArray "}) {
            const size_t t = line.find(type);
            if (t == std::string::npos) continue;
            const size_t name = t + std::strlen(type), semi = line.find(';', name);
            units[line.substr(name, semi - name)] = unit;
        }
    }
    if (units.empty()) return block;
    int scaled = 0;
    for (const char* fn : {"texture(", "textureLod(", "textureGrad("}) {
        const size_t len = std::strlen(fn);
        for (size_t at = glsl.find(fn); at != std::string::npos; at = glsl.find(fn, at + 1)) {
            if (at && (isalnum((unsigned char)glsl[at - 1]) || glsl[at - 1] == '_')) continue;
            const size_t comma = glsl.find(',', at + len);
            if (comma == std::string::npos) continue;
            const auto found = units.find(glsl.substr(at + len, comma - at - len));
            if (found == units.end()) continue;
            /* the coordinate argument: up to the next comma or the closing parenthesis at depth 1 */
            int depth = 1;
            size_t end = comma + 1;
            for (; end < glsl.size(); end++) {
                const char c = glsl[end];
                if (c == '(' || c == '[') depth++;
                else if ((c == ')' || c == ']') && --depth == 0) break;
                else if (c == ',' && depth == 1) break;
            }
            if (end >= glsl.size()) continue;
            const std::string unit = std::to_string(found->second);
            glsl.insert(end, ", " + unit + ")");
            glsl.insert(comma + 1, "gow3_uv(");
            scaled++;
        }
    }
    if (!scaled) return block;
    const size_t main_at = glsl.find("void main()");
    if (main_at == std::string::npos) return block;
    glsl.insert(main_at, std::string(block ? "" : DrawBlock) +
                             "vec2 gow3_uv(vec2 c, int u) { return c * gow3_tex_scale4[u].zw; }\n"
                             "vec3 gow3_uv(vec3 c, int u) { return vec3(c.xy * gow3_tex_scale4[u].zw, c.z); }\n"
                             "vec4 gow3_uv(vec4 c, int u) { return vec4(c.xy * gow3_tex_scale4[u].zw, c.zw); }\n");
    return true;
}

/* Storage buffer accesses kept inside the binding. GL ran with a robust context (a read past a
 * buffer gives zero); UAM drops the bound checks, and log 63 showed what a stray index does: a
 * GPU page fault, the channel in error, the game gone. Every `<buffer>.data[i]` (shadPS4's
 * storage buffers have that single member) becomes data[gow3_bi(i, length)], the length being
 * the size bound in DkBufExtents. */
constexpr const char* BoundHelpers =
    "uint gow3_bi(uint i, int n) { return min(i, uint(max(n, 1) - 1)); }\n"
    "int gow3_bi(int i, int n) { return clamp(i, 0, max(n, 1) - 1); }\n";

int BoundStorageAccesses(std::string& glsl) {
    int bounded = 0;
    for (size_t at = glsl.find(".data["); at != std::string::npos; at = glsl.find(".data[", at + 1)) {
        /* the instance name before ".data[" */
        size_t begin = at;
        while (begin > 0 && (isalnum((unsigned char)glsl[begin - 1]) || glsl[begin - 1] == '_')) begin--;
        const std::string name = glsl.substr(begin, at - begin);
        if (name.find("buf") == std::string::npos || name.rfind("gow3u_", 0) == 0) continue;
        const size_t open = at + 5; /* '[' */
        int depth = 0;
        size_t close = std::string::npos;
        for (size_t i = open; i < glsl.size(); i++) {
            if (glsl[i] == '[') depth++;
            else if (glsl[i] == ']' && --depth == 0) {
                close = i;
                break;
            }
        }
        if (close == std::string::npos) continue;
        const std::string index = glsl.substr(open + 1, close - open - 1);
        const std::string bounded_index = "gow3_bi(" + index + ", " + name + ".data.length())";
        glsl.replace(open + 1, close - open - 1, bounded_index);
        bounded++;
    }
    if (!bounded) return 0;
    const size_t main_at = glsl.find("void main()");
    if (main_at != std::string::npos) glsl.insert(main_at, BoundHelpers);
    return bounded;
}

/* Texture coordinates kept finite. The faults of logs 63-72 followed the texture instructions of
 * pixel shaders, at addresses that stay the same between runs whatever was bound (placeholders,
 * buffers moved): a NaN coordinate gives a NaN LOD, which slips past the level clamps on Maxwell
 * and sends the fetch outside the image. clamp() with a NaN returns a bound on NVIDIA hardware
 * (FMNMX keeps the non-NaN operand), so coordinates, biases and LODs go through it. */
constexpr const char* TexGuardHelpers =
    "float gow3_fin(float v) { return clamp(v, -1.0e6, 1.0e6); }\n"
    "vec2 gow3_fin(vec2 v) { return clamp(v, vec2(-1.0e6), vec2(1.0e6)); }\n"
    "vec3 gow3_fin(vec3 v) { return clamp(v, vec3(-1.0e6), vec3(1.0e6)); }\n"
    "vec4 gow3_fin(vec4 v) { return clamp(v, vec4(-1.0e6), vec4(1.0e6)); }\n"
    "float gow3_lod(float l) { return clamp(l, 0.0, 16.0); }\n";

int GuardTextureCoords(std::string& glsl) {
    int guarded = 0;
    for (const char* fn : {"texture(", "textureLod("}) {
        const bool lod = std::strcmp(fn, "textureLod(") == 0;
        const size_t len = std::strlen(fn);
        for (size_t at = glsl.find(fn); at != std::string::npos; at = glsl.find(fn, at + 1)) {
            if (at && (isalnum((unsigned char)glsl[at - 1]) || glsl[at - 1] == '_')) continue;
            /* argument spans of the call */
            std::vector<std::pair<size_t, size_t>> args;
            int depth = 0;
            size_t start = at + len;
            size_t close = std::string::npos;
            for (size_t i = at + len - 1; i < glsl.size(); i++) {
                const char c = glsl[i];
                if (c == '(' || c == '[') depth++;
                else if (c == ')' || c == ']') {
                    if (--depth == 0) {
                        args.emplace_back(start, i);
                        close = i;
                        break;
                    }
                } else if (c == ',' && depth == 1) {
                    args.emplace_back(start, i);
                    start = i + 1;
                }
            }
            if (close == std::string::npos || args.size() < 2) continue;
            /* from the last argument backwards, so earlier spans stay valid */
            for (size_t k = args.size(); k-- > 1;) {
                const auto [a, b] = args[k];
                const char* wrap = k == 1 ? "gow3_fin(" : (lod ? "gow3_lod(" : "gow3_fin(");
                glsl.insert(b, ")");
                glsl.insert(a, wrap);
            }
            guarded++;
        }
    }
    if (!guarded) return 0;
    const size_t main_at = glsl.find("void main()");
    if (main_at != std::string::npos) glsl.insert(main_at, TexGuardHelpers);
    return guarded;
}

/* Debug: every `fn(...)` call (balanced parentheses) replaced by `with` */
void StripCalls(std::string& glsl, const char* fn, const char* with) {
    const size_t len = std::strlen(fn);
    for (size_t at = glsl.find(fn); at != std::string::npos; at = glsl.find(fn, at + 1)) {
        if (at && (isalnum((unsigned char)glsl[at - 1]) || glsl[at - 1] == '_')) continue;
        int depth = 0;
        size_t close = std::string::npos;
        for (size_t i = at + len - 1; i < glsl.size(); i++) {
            if (glsl[i] == '(') depth++;
            else if (glsl[i] == ')' && --depth == 0) {
                close = i;
                break;
            }
        }
        if (close == std::string::npos) continue;
        glsl.replace(at, close + 1 - at, with);
    }
}

/* Debug: every `<buf>.data[...]` read replaced by zero of the member's type */
void StripStorageReads(std::string& glsl) {
    for (size_t at = glsl.find(".data["); at != std::string::npos; at = glsl.find(".data[", at + 1)) {
        size_t begin = at;
        while (begin > 0 && (isalnum((unsigned char)glsl[begin - 1]) || glsl[begin - 1] == '_')) begin--;
        const std::string name = glsl.substr(begin, at - begin);
        if (name.find("buf") == std::string::npos || name.rfind("gow3u_", 0) == 0) continue;
        int depth = 0;
        size_t close = std::string::npos;
        for (size_t i = at + 5; i < glsl.size(); i++) {
            if (glsl[i] == '[') depth++;
            else if (glsl[i] == ']' && --depth == 0) {
                close = i;
                break;
            }
        }
        if (close == std::string::npos) continue;
        /* the member's type from the declaration "} <name>;" preceded by "<type> data[];" */
        const size_t decl = glsl.find("} " + name + ";");
        const size_t member = decl == std::string::npos ? std::string::npos : glsl.rfind("data[];", decl);
        const bool is_float = member != std::string::npos && glsl.compare(member - 6, 5, "float") == 0;
        glsl.replace(begin, close + 1 - begin, is_float ? "0.0" : "0u");
        at = begin;
    }
}

/* Debug: every `<type> fs_in_attrN` input read in main() replaced by a constant of its type */
void ConstInputs(std::string& glsl) {
    const size_t body = glsl.find("void main()");
    if (body == std::string::npos) return;
    for (size_t at = glsl.find("fs_in_attr", body); at != std::string::npos; at = glsl.find("fs_in_attr", at + 1)) {
        size_t end = at + 10;
        while (end < glsl.size() && isdigit((unsigned char)glsl[end])) end++;
        const std::string name = glsl.substr(at, end - at);
        const size_t decl = glsl.rfind(" " + name + ";", body);
        if (decl == std::string::npos) continue;
        const size_t type_end = decl, type_begin = glsl.rfind(' ', type_end - 1) + 1;
        const std::string type = glsl.substr(type_begin, type_end - type_begin);
        const bool integer = type[0] == 'i' || type[0] == 'u';
        const std::string value = type + (integer ? "(0)" : "(0.5)");
        glsl.replace(at, end - at, value);
        at += value.size() - 1;
    }
}

/* Debug: gl_Position and the vec4 outputs clamped (NaN gives a bound on Maxwell) before main()
 * ends and before each return */
void FiniteOutputs(std::string& glsl) {
    std::string block = "    gl_Position = clamp(gl_Position, vec4(-1.0e5), vec4(1.0e5));\n";
    for (size_t at = glsl.find(") out vec4 "); at != std::string::npos; at = glsl.find(") out vec4 ", at + 1)) {
        const size_t name = at + 11, semi = glsl.find(';', name);
        const std::string out = glsl.substr(name, semi - name);
        block += "    " + out + " = clamp(" + out + ", vec4(-1.0e5), vec4(1.0e5));\n";
    }
    const size_t body = glsl.find("void main()");
    if (body == std::string::npos) return;
    for (size_t at = glsl.find("return;", body); at != std::string::npos; at = glsl.find("return;", at + block.size() + 8)) {
        glsl.insert(at, "{\n" + block);
        glsl.insert(glsl.find("return;", at) + 7, "}");
    }
    const size_t last = glsl.rfind('}');
    if (last != std::string::npos && last > body) glsl.insert(last, block);
}

struct DkProgram;

/* A program translated (first translations: on the compile thread, from a copy of the
 * registers) and compiled there; the GPU thread leaves the program alone until `done` */
struct CompileJob {
    DkProgram* p = nullptr;
    std::unique_ptr<Regs> regs;
    bool rect = false;
    std::string src[StageCount];
    std::vector<uint8_t> dksh[StageCount];
    uint64_t module_hash[StageCount] = {}; /* SourceHash of each stage's module (translation cache) */
    std::string error, stage;
    uint64_t expected_spec = 0; /* a variant translated on the compile thread: the spec it was asked for */
    bool miss_snapshot = false; /* A268: a first program translated with a refused record's walk of its draw */
    int retries = 0;            /* translations redone because the descriptors changed meanwhile */
    /* a variant's descriptors as its draw read them on the GPU thread (log 216): the family's first
     * program walked this draw's packet; the translation takes these words and the fetch V#s
     * instead of reading guest memory later, when the packet's slot may hold another object */
    bool snapshot = false;
    std::vector<uint32_t> flat[2];
    std::vector<Shader::Gcn::Gow3FetchWord> fetch_words;
    std::chrono::steady_clock::time_point queued;
    int wait_ms = 0, translate_ms = 0, compile_ms = 0, from_disk = 0;
    std::atomic<bool> done{false};
    /* the UAM queue's order (log 139: 34 programs in a FIFO, ~1.2 s each, 40 s of missing
     * scenery and HUD): the frame a draw last asked for it, the size of its sources */
    std::atomic<uint64_t> wanted{0};
    uint64_t asked = 0, src_bytes = 0;
    int uam_wait_ms = 0;
    std::chrono::steady_clock::time_point translated;
};

struct LightCullJob;
struct FastVsJob;

struct DkProgram {
    DkShader shader[StageCount]{};
    bool has[StageCount] = {};
    bool failed = false;
    std::shared_ptr<CompileJob> job;
    unsigned number = 0;
    std::chrono::steady_clock::time_point created;
    Gow3::TranslatedStage vs, ps;
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    uint64_t spec = 0;
    /* the translation cache's key: the stages' code, rect, color targets */
    uint64_t vs_code = 0, ps_code = 0, ps_targets = 0;
    bool rect = false;
    uint32_t gprs[StageCount] = {}, scratch[StageCount] = {}; /* from the DKSH headers (GPU cost) */
    DkShader ps_early{};   /* the pixel stage with early fragment tests forced (LoadEarlyVariant) */
    bool has_early = false;
    int variants = 0;
    InputKind inputs[32] = {};
    std::vector<std::pair<int, Kind>> units[2]; /* texture units of the vertex / pixel stage */
    bool draw_block[2] = {};                    /* the stage reads Gow3Draw */
    uint16_t ubo_mask[2] = {};                  /* storage buffers read as uniform buffers (ConvertToUbo) */
    uint64_t module[StageCount] = {};           /* the DKSH modules (sdmc:/switch/gow3/dksh/<hash>.dksh) */
    bool faulted = false; /* dk_debug: put the GPU channel in error; its draws are skipped since */
    uint32_t draws = 0;   /* recorded (dk_debug: completed) since the last report */
    uint16_t cull_seen = 0; /* culling states drawn with: bit cull_front | cull_back << 1 | cw << 2 | flipped << 3 */
    /* lights per object (session 218, LightCullApply): 0 not checked, 1 checking, 2 its VS passed
     * Gow3LightCull::CheckShader, -1 refused; the VS buffers of the counts block and of the lights,
     * the block's word that selects the skinned position (-1 none) */
    int8_t lc_state = 0;
    bool lc_no_saved = false; /* its saved check named a faster VS missing on the SD: checked again (2026-12-14) */
    uint8_t lc_tries = 0;
    int lc_block = -1, lc_lights = -1, lc_flag = -1;
    uint64_t lc_retry_frame = 0;
    std::shared_ptr<LightCullJob> lc_job;
    /* A277 (plan A): its VS with the light loops of Gow3LightCull::FastLoops (same result, cheaper), compiled on the
     * compile thread after the program passed the light check; bound instead of shader[StageVs] once loaded */
    std::shared_ptr<FastVsJob> fast_job;
    DkShader vs_fast{};
    bool has_fast = false;
    bool ingredients_logged = false; /* dk_ingredients (pre-loading investigation), or its own recipe written */
    bool book_logged = false;        /* its line in livro_proprio.tsv (dk_receitas_todas, A209) */
    bool translated = false;         /* translated in this session (in neither cache): its recipe is written */
    const void* saved_job = nullptr; /* the compile job whose record went to tcache_r2.bin (A203: maybe before a draw) */
    bool video = false;              /* the cutscenes' YUV->RGB pixel stage (IsVideoPixelShader, A248) */
    uint8_t effect = 0;              /* EffectDof*: a depth of field pass, by its pixel stage's OrbShdr hash (A255) */
};

struct ProgramKey {
    uint64_t vs_addr, ps_addr;
    bool rect;
    uint64_t ps_targets;
    uint64_t spec;
    uint64_t code = 0; /* hash of both stages' code (ShaderCode) */
    bool operator<(const ProgramKey& o) const {
        return std::tie(vs_addr, ps_addr, rect, ps_targets, spec, code) <
               std::tie(o.vs_addr, o.ps_addr, o.rect, o.ps_targets, o.spec, o.code);
    }
};
std::map<ProgramKey, std::unique_ptr<DkProgram>> g_programs;

/* The cutscenes' pixel stage (A248): its GCN code carries the BT.709 YUV->RGB factors as literals (1.1644, 2.1124, 1.7927,
 * -0.2133, -0.5329). Its draw (a full-screen quad at z 0, LEQUAL with depth writes) failed the depth test against a depth
 * buffer the PS4 had cleared and we had not: the video's target was never written, the screen stayed on the first black
 * picture (A245: painted magenta before the draw, magenta on screen; A247: without the depth test, the video). */
bool IsVideoPixelShader(uint64_t address) {
    if (!address) return false;
    const uint32_t* code = reinterpret_cast<const uint32_t*>(uintptr_t(address));
    static const uint32_t factors[] = {0x3f950b0fu, 0x40073190u, 0x3fe57732u, 0xbe5a6b51u, 0xbf086c22u};
    bool found[5] = {};
    for (uint32_t i = 0; i < 4096; i++) {
        const uint32_t w = code[i];
        if (w == 0xbf810000u) break;
        for (int f = 0; f < 5; f++) found[f] |= w == factors[f];
    }
    int n = 0;
    for (bool f : found) n += f;
    return n >= 4;
}

/* The hash Sony's shader compiler left after a shader's code (the "OrbShdr" footer: s_mov_b32 vcc_hi, <code size / 8 - 1>
 * opens the code; the footer follows it, its hash at +16). GOW3rehooked (same EBOOT) names effects by it: the motion
 * blur pass 0x107d87f9d56574cf and composite 0xabd418f2b4587d5d, the depth of field composite 0x1b4f84d1cc5f5f9e (A254) */
uint64_t OrbHash(uint64_t address) {
    if (!address || !gow3_guest_readable(address, 8)) return 0;
    const uint32_t* h = reinterpret_cast<const uint32_t*>(uintptr_t(address));
    if (h[0] != 0xBEEB03FFu) return 0;
    const uint64_t bytes = (uint64_t(h[1]) + 1) * 8;
    if (bytes > (1u << 20) || !gow3_guest_readable(address + bytes, 24)) return 0;
    const uint8_t* f = reinterpret_cast<const uint8_t*>(uintptr_t(address + bytes));
    if (std::memcmp(f, "OrbShdr", 7)) return 0;
    uint64_t hash;
    std::memcpy(&hash, f + 16, 8);
    return hash;
}

/* Hash of the GCN code at `address` up to its s_endpgm (0xbf810000), once a frame per address.
 * The game moves its shaders: on a language change it compacts memory, another shader lands
 * where Kratos's was, and a program keyed by address alone ran the wrong translation (textures
 * sideways, log 112). */
uint64_t ShaderCode(uint64_t address) {
    SubTimer timer(SubShaderCode);
    /* direct mapped (A184: the per-frame hash of every program's whole code, behind an unordered_map, was 2.7% of the
     * GPU thread at the Hades view). A program's hash is kept while 8 words spread over its code read the same, and
     * taken again from all of it every 64 frames (new code at the same address changes its length word or those) */
    struct Seen {
        uint64_t address, frame, full, hash;
        uint32_t probe[8];
    };
    constexpr unsigned SeenBits = 12;
    static std::unique_ptr<Seen[]> seen(new Seen[size_t(1) << SeenBits]());
    Seen& e = seen[size_t((address * 0x9E3779B97F4A7C15ull) >> (64 - SeenBits))];
    if (e.address == address && e.hash && e.frame == g_frame) return e.hash; /* seen this frame already */
    uint32_t probe[8] = {};
    const bool probed = address && Gow3Common::GuestReadable(address, 8);
    bool footer = false;
    if (probed && g_code_footer && reinterpret_cast<const uint32_t*>(uintptr_t(address))[0] == 0xbeeb03ffu) {
        /* A363: the first words and the OrbShdr footer (its magic and the compiler's hash) */
        const uint32_t* code = reinterpret_cast<const uint32_t*>(uintptr_t(address));
        const uint64_t bytes = (uint64_t(code[1]) + 1) * 8;
        if (bytes <= (1u << 20) && Gow3Common::GuestReadable(address + bytes, 24)) {
            const uint32_t* f = reinterpret_cast<const uint32_t*>(uintptr_t(address + bytes));
            probe[0] = code[0], probe[1] = code[1], probe[2] = f[0], probe[3] = f[1], probe[4] = f[4], probe[5] = f[5];
            probe[7] = 0xA363u; /* (not equal to a probe of the 8 words: a change of mode takes the hash again) */
            footer = true;
        }
    }
    if (probed && !footer) {
        const uint32_t* code = reinterpret_cast<const uint32_t*>(uintptr_t(address));
        /* s_mov_b32 vcc_hi, imm: code + (imm + 1) * 8 is the footer (the code's length) */
        const uint64_t words = code[0] == 0xbeeb03ffu ? std::min<uint64_t>((uint64_t(code[1]) + 1) * 2, 16384) : 4;
        for (int k = 0; k < 8; k++) {
            const uint64_t at = words * uint64_t(k) / 8;
            probe[k] = Gow3Common::GuestReadable(address + at * 4, 4) ? code[at] : 0;
        }
    }
    if (e.address == address && e.hash && g_frame - e.full < 64 && std::memcmp(e.probe, probe, sizeof(probe)) == 0) {
        e.frame = g_frame;
        return e.hash;
    }
    uint64_t h = 1469598103934665603ull;
    constexpr uint32_t MaxWords = 16384;
    if (address && Gow3Common::GuestReadable(address, 4)) {
        const uint32_t* code = reinterpret_cast<const uint32_t*>(uintptr_t(address));
        for (uint32_t i = 0; i < MaxWords; i++) {
            if ((i & 1023) == 0 && !Gow3Common::GuestReadable(address + i * 4, 4096)) break;
            h = (h ^ code[i]) * 1099511628211ull;
            if (code[i] == 0xbf810000u) break;
        }
    }
    e.address = address;
    e.frame = e.full = g_frame;
    e.hash = h;
    std::memcpy(e.probe, probe, sizeof(probe));
    return h;
}

/* --- Constant buffers as uniform buffers --------------------------------------------------------
 * The translated shaders read the game's constants one 32-bit word at a time from storage
 * buffers: generic global loads through L2, each with its bound clamp (a scenery vertex shader,
 * p154, makes 91 of them per vertex). Maxwell reads uniform buffers through its constant cache
 * (LDC). A read-only buffer of at most 64 KB (DK_UNIFORM_BUF_MAX_SIZE) is declared as a std140
 * block of vec4 at binding 2 + its index (0: PushData, 1: Gow3Draw) and indexed by word; a read
 * past the bound size gives zero, as on GCN, so these go unclamped. Which buffers qualify depends
 * on the draw's V# sizes: the mask is part of the program's specialization (ProgramSpec). */
constexpr uint32_t UboFirstBinding = 2;
constexpr uint32_t UboBuffers = DK_NUM_UNIFORM_BUFS - UboFirstBinding;

bool g_ubo_empty = true; /* A274: empty buffers as uniform buffers (live_cmd "uboempty 0|1") */
uint16_t UboMask(Gow3::TranslatedStage& st, const Shader::ShaderParams& params) {
    if (g_no_ubo || !st.info) return 0;
    auto& info = *st.info;
    info.pgm_base = params.Base();
    info.user_data = params.user_data;
    uint16_t mask = 0;
    for (u32 i = 0; i < info.buffers.size() && i < UboBuffers && i < DK_NUM_STORAGE_BUFS; i++) {
        const auto& desc = info.buffers[i];
        if (desc.is_written || desc.IsSpecial() || desc.buffer_type == Shader::BufferType::Flatbuf) continue;
        const uint32_t size = desc.GetSharp(info).GetSize();
        /* A274: an empty buffer too (BindStageBuffers binds the zero block; every read gives zero, as the empty
         * storage buffer did): the game leaves VS buffer 2 (48-byte rows) empty in ~4% of the draws of the same
         * programs (39 of 281 vertex shaders both ways), and each was another variant no pre-loading predicts */
        if (size <= DK_UNIFORM_BUF_MAX_SIZE && (size || g_ubo_empty)) mask |= uint16_t(1u << i);
    }
    return mask;
}

/* S# FORCE_UNNORMALIZED (word 0 bit 15) and FORCE_DEGAMMA (bit 20) change the GLSL (the sampling coordinates, the sRGB
 * decode) and were not in the specialization: a program met again with other modes took the first one's (A176; found
 * by the pre-loading tool's ablation, session 218). Two bits per sampler, in the stage's sampler order. */
bool g_spec_sampler_modes = true; /* false: the specialization of before A176 (tools/aot validating older caches) */
uint64_t SamplerModes(const Gow3::TranslatedStage& st) {
    if (!st.info) return 0;
    const auto& info = *st.info;
    uint64_t modes = 0;
    unsigned k = 0;
    for (const auto& sm : info.samplers) {
        AmdGpu::Sampler sampler{};
        sm.sharp_fetch.Fetch(info.FlatUserData().data(), &sampler);
        uint32_t w0;
        std::memcpy(&w0, &sampler, 4);
        modes |= uint64_t((w0 >> 15 & 1) | (w0 >> 19 & 2)) << (2 * (k++ & 31));
    }
    return modes;
}

/* The specialization's last steps, shared by ProgramSpec and SpecOfInfos (the variant check). A177 and before:
 * SpecOfInfos lacked the sampler modes, so at the variant check every program whose samplers set them (the menu's
 * text, scenery with sRGB decode) looked like another variant that did not exist, and its draws were dropped:
 * ~8 a frame in the menu, the flicker of letters and objects (A178). */
uint64_t MixSpec(uint64_t spec, const uint16_t ubo[2], const Gow3::TranslatedStage& vs, const Gow3::TranslatedStage& ps) {
    if (ubo[0] || ubo[1]) spec = ((spec ^ (uint64_t(ubo[0]) | uint64_t(ubo[1]) << 16)) * 1099511628211ull) | 1;
    if (g_spec_sampler_modes)
        if (const uint64_t modes = SamplerModes(vs) ^ SamplerModes(ps) * 0x9E3779B97F4A7C15ull)
            spec = ((spec ^ modes) * 1099511628211ull) | 1;
    return spec;
}

/* Gow3Common::Specialization with the stages' uniform buffer masks (ubo[0] vertex, ubo[1] pixel) */
/* ProgramSpec runs on the GPU thread (draws) and on the translation thread (PrepareProgram): its
 * memo was a static unordered_map both threads read and wrote with no lock, and a rehash on one
 * while the other walked it corrupted the heap (logs 202 and 206: crashes in free/malloc, the last
 * one on the translation thread inside PrepareProgram, both while new shaders were compiling) */
std::mutex g_spec_memo_lock;
extern "C" void* gow3_sys_thread_self(void);
void* g_gpu_thread_self = nullptr; /* the GPU thread's libnx Thread, set at its first draw */

/* A273: the memo's key from the bits of the flattened words the specialization reads, not every word. Its misses were
 * ~70% of the draws in the POS400 fight (894 of 1277 a frame): the V#s of the per-object constants move every frame,
 * and their addresses were in the key though no part of the specialization reads them. The words of each stage's
 * descriptors (non-special V#s: Specialization and UboMask; T#s: Specialization; S#s: SamplerModes), as the sharps'
 * fetches read them, with the address bits of the V#s (dword 0, dword 1 bits 0-7) and T#s (dword 0, dword 1 bits 0-5)
 * left out; words no descriptor reads are left out too (the user data pointers). Only on the GPU thread (the table
 * below has no lock). Every 32nd hit is checked against the specialization made in full; a mismatch turns this off
 * for the session ("[deko3d] A273: ..."). live_cmd "specmask 0|1". */
bool g_spec_masked = true;
uint64_t g_spec_mask_hits = 0, g_spec_mask_checks = 0, g_spec_mask_bad = 0;
struct SpecWords {
    const void* info = nullptr;
    uint64_t epoch = ~0ull;
    uint32_t flat_size = 0;
    bool usable = false;
    std::vector<uint32_t> index, keep; /* flat word, its bits the specialization reads */
};
template <typename Fetch>
void AddSharpWords(std::vector<uint32_t>& keep, const Fetch& f, uint32_t n, const uint32_t* masks, bool& usable) {
    for (uint32_t j = 0; j < n; j++)
        if (f.offsets[j] == Shader::UNKNOWN_LOCATION) return; /* never fetched: the null sharp, the same in every draw */
    for (uint32_t j = 0; j < n; j++) {
        if (!(f.load_mask >> j & 1)) continue; /* an immediate */
        if (f.offsets[j] >= keep.size()) {
            usable = false;
            return;
        }
        keep[f.offsets[j]] |= masks[j];
    }
}
uint64_t g_spec_words_made = 0; /* A284: SpecWordsOf's slots (re)made */
/* A284: 2^13 slots (were 2^10 for ~3000 stages in Olympus: Bas510 1508 programs; a collision redid the slot and
 * allocated `keep` at every draw of either stage). The GPU thread's only (ProgramSpec with masked) */
constexpr unsigned SpecWordsBits = 13;
std::unique_ptr<SpecWords[]> g_spec_words_table(new SpecWords[size_t(1) << SpecWordsBits]());
inline SpecWords& SpecSlot(const void* info) {
    return g_spec_words_table[size_t((uint64_t(uintptr_t(info)) * 0x9E3779B97F4A7C15ull) >> (64 - SpecWordsBits))];
}
const SpecWords* SpecWordsOf(const Shader::Info& info, uint32_t flat_size, uint64_t epoch) {
    SpecWords& s = SpecSlot(&info);
    if (s.info == &info && s.epoch == epoch && s.flat_size == flat_size) return &s;
    g_spec_words_made++;
    s.info = &info;
    s.epoch = epoch;
    s.flat_size = flat_size;
    s.usable = true;
    s.index.clear();
    s.keep.clear();
    static std::vector<uint32_t> keep;
    keep.assign(flat_size, 0u);
    static const uint32_t buffer_masks[4] = {0u, 0xFFFFFF00u, ~0u, ~0u};
    static const uint32_t image_masks[8] = {0u, ~0x3Fu, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    static const uint32_t sampler_masks[4] = {~0u, ~0u, ~0u, ~0u};
    for (const auto& desc : info.buffers)
        if (!desc.IsSpecial()) AddSharpWords(keep, desc.sharp_fetch, 4, buffer_masks, s.usable);
    for (const auto& desc : info.images) AddSharpWords(keep, desc.sharp_fetch, desc.is_r128 ? 4 : 8, image_masks, s.usable);
    for (const auto& sm : info.samplers) AddSharpWords(keep, sm.sharp_fetch, 4, sampler_masks, s.usable);
    for (uint32_t i = 0; i < flat_size; i++)
        if (keep[i]) s.index.push_back(i), s.keep.push_back(keep[i]);
    return &s;
}

uint64_t ProgramSpec(Gow3::TranslatedStage& vs, Gow3::TranslatedStage& ps, const std::optional<Shader::Gcn::FetchShaderData>& fetch,
                     const Regs& regs, uint16_t ubo[2]) {
    SubTimer timer(SubSpec);
    /* the flattened user data of both stages (the SRT walker, interpreted: log 186), then the
     * specialization: a function of those words and the program bases only, so it is kept per
     * (stages, bases, words) and read back for the same object in later draws and frames */
    const bool on_gpu = g_gpu_thread_self && gow3_sys_thread_self() == g_gpu_thread_self;
    bool masked = g_spec_masked && g_spec_memo && on_gpu;
    uint64_t key = 1469598103934665603ull;
    {
        SubTimer flat_timer(SubFlatBuf);
        const uint64_t epoch = masked ? g_gow3_info_epoch.load(std::memory_order_relaxed) : 0;
        /* both stages walked first, then keyed (A364: the order does not matter, each stage's words are its own); their
         * mask slots asked for before the walks, each slot's arrays after its stage's walk */
        const bool pre = g_pref_early && masked;
        if (pre) __builtin_prefetch(&SpecSlot(vs.info.get())), __builtin_prefetch(&SpecSlot(ps.info.get()));
        for (Gow3::TranslatedStage* st : {&vs, &ps}) {
            auto& info = *st->info;
            const auto params = AmdGpu::GetParams(st == &vs ? regs.vs_program : regs.ps_program);
            info.pgm_base = params.Base();
            info.user_data = params.user_data;
            info.RefreshFlatBuf();
            if (pre) {
                const SpecWords& sl = SpecSlot(&info);
                if (sl.info == &info && sl.epoch == epoch && sl.flat_size == info.FlatUserData().size() && !sl.index.empty()) {
                    __builtin_prefetch(sl.index.data()), __builtin_prefetch(sl.keep.data());
                    if (sl.index.size() > 16) __builtin_prefetch(sl.index.data() + 16), __builtin_prefetch(sl.keep.data() + 16);
                }
            }
        }
        for (Gow3::TranslatedStage* st : {&vs, &ps}) {
            auto& info = *st->info;
            key = (key ^ uint64_t(uintptr_t(&info))) * 1099511628211ull;
            key = (key ^ info.pgm_base) * 1099511628211ull;
            const auto words = info.FlatUserData();
            const uint32_t* w = words.data();
            const size_t n = words.size();
            const SpecWords* sw = masked ? SpecWordsOf(info, uint32_t(n), epoch) : nullptr;
            if (sw && !sw->usable) masked = false; /* full words from here on (a vertex stage keyed by mask before them is still exact) */
            if (masked) {
                uint64_t h = key ^ (sw->index.size() | 0xA273ull << 32);
                const uint32_t* idx = sw->index.data();
                const uint32_t* keep = sw->keep.data();
                const size_t m = sw->index.size();
                size_t i = 0;
                for (; i + 2 <= m; i += 2) {
                    const uint64_t v = uint64_t(w[idx[i]] & keep[i]) | uint64_t(w[idx[i + 1]] & keep[i + 1]) << 32;
                    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
                    h ^= h >> 29;
                }
                if (i < m) h = (h ^ (w[idx[i]] & keep[i])) * 0x9E3779B97F4A7C15ull;
                key = h;
                continue;
            }
            uint64_t h = key ^ n;
            size_t i = 0;
            for (; i + 2 <= n; i += 2) {
                uint64_t v;
                std::memcpy(&v, w + i, 8);
                h = (h ^ v) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 29;
            }
            if (i < n) h = (h ^ w[i]) * 0x9E3779B97F4A7C15ull;
            key = h;
        }
        /* the flags the specialization reads */
        key = (key ^ (uint64_t(g_no_ubo) | uint64_t(g_spec_sampler_modes) << 1)) * 1099511628211ull;
        /* the fetch shader's V#s are read through a user-data pointer straight from guest memory,
         * not from the flattened words: two objects whose packet sits at the same address (in
         * different frames) had the same key and the memo gave one the other's variant (log 216:
         * the menu's depth pre-pass, programs 13/14 by vertex format; 40 of 40 "variantes
         * corrigidas" with no flattened word changed). Their format dword (3) goes in the key. */
        if (fetch) {
            for (const auto& attrib : fetch->attributes) {
                const AmdGpu::Buffer v = attrib.GetSharp(*vs.info);
                uint32_t w[4];
                std::memcpy(w, &v, sizeof(w));
                key = (key ^ (uint64_t(w[3]) | uint64_t(attrib.GetStepRate()) << 32)) * 0x9E3779B97F4A7C15ull;
                key ^= key >> 29;
            }
        }
    }
    /* the draw's own refresh skips this one: only for the GPU thread's draws */
    if (on_gpu) { /* (A211c: none before the renderer starts: the pre-loading's threads wrote it at once) */
        g_flat_done[0] = {vs.info.get(), g_draw_serial};
        g_flat_done[1] = {ps.info.get(), g_draw_serial};
    }
    /* direct mapped, no allocation (session 218: an unordered_map that took ~1000 new keys a frame,
     * freed whole at 65536: malloc, free and the malloc lock on the GPU thread). A slot is valid
     * for the tag it was written with; the info epoch changing moves to a new tag. */
    struct SpecMemo {
        uint64_t key, spec;
        uint16_t ubo[2];
        uint32_t tag;
    };
    constexpr unsigned MemoBits = 14;
    static std::unique_ptr<SpecMemo[]> memo(new SpecMemo[size_t(1) << MemoBits]());
    static uint64_t memo_epoch = 0;
    static uint32_t memo_tag = 1;
    SpecMemo& slot = memo[size_t((key * 0x9E3779B97F4A7C15ull) >> (64 - MemoBits))];
    bool check = false;
    SpecMemo was{};
    if (g_spec_memo) {
        std::lock_guard<std::mutex> lock(g_spec_memo_lock);
        const uint64_t epoch = g_gow3_info_epoch.load(std::memory_order_relaxed);
        if (epoch != memo_epoch) {
            memo_epoch = epoch;
            memo_tag++;
        }
        if (slot.tag == memo_tag && slot.key == key) {
            if (!(masked && (++g_spec_mask_hits & 31) == 0)) {
                g_spec_hits++;
                ubo[0] = slot.ubo[0], ubo[1] = slot.ubo[1];
                return slot.spec;
            }
            check = true; /* (A273) a hit of the masked key checked: its value and the one made in full */
            was = slot;
        }
    }
    if (!check) g_spec_misses++;
    uint64_t spec = Gow3Common::Specialization(vs, ps, fetch, regs, false);
    {
        SubTimer mask_timer(SubUboMask);
        ubo[0] = UboMask(vs, AmdGpu::GetParams(regs.vs_program));
        ubo[1] = UboMask(ps, AmdGpu::GetParams(regs.ps_program));
    }
    spec = MixSpec(spec, ubo, vs, ps);
    if (check) {
        g_spec_mask_checks++;
        g_spec_hits++;
        if (was.spec != spec || was.ubo[0] != ubo[0] || was.ubo[1] != ubo[1]) {
            g_spec_mask_bad++;
            g_spec_masked = false;
            char b[256];
            std::snprintf(b, sizeof(b), "[deko3d] A273: especializacao pela mascara diferente da completa (%016llx/%04x/%04x, certa %016llx/%04x/%04x; "
                          "%llu conferidas): chave por mascara desligada",
                          (unsigned long long)was.spec, unsigned(was.ubo[0]), unsigned(was.ubo[1]), (unsigned long long)spec, unsigned(ubo[0]),
                          unsigned(ubo[1]), (unsigned long long)g_spec_mask_checks);
            Log(b);
        }
    }
    if (g_spec_memo) {
        std::lock_guard<std::mutex> lock(g_spec_memo_lock);
        slot = {key, spec, {ubo[0], ubo[1]}, memo_tag};
    }
    return spec;
}

/* A word of a uniform vec4 by a dynamic component. Not data[i >> 2][i & 3]: UAM's TGSI path
 * addresses uniform buffers by vec4 when indexed indirectly and dropped the component (envydis:
 * `ld c4[addr & ~0xf]`, the .x of every vec4 read; log 138, characters gone). */
constexpr const char* UboPickHelpers =
    "float gow3u_pick(vec4 v, uint c) { vec2 h = mix(v.xy, v.zw, bvec2(c >= 2u)); return mix(h.x, h.y, (c & 1u) != 0u); }\n"
    "uint gow3u_pick(uvec4 v, uint c) { return floatBitsToUint(gow3u_pick(uintBitsToFloat(v), c)); }\n"
    "int gow3u_pick(ivec4 v, uint c) { return floatBitsToInt(gow3u_pick(intBitsToFloat(v), c)); }\n";

/* The storage blocks of the bindings in `mask` become uniform blocks; their accesses
 * `inst.data[i]` become `gow3u_pick(gow3u_inst.data[i >> 2], i & 3)`. Returns the blocks converted. */
/* sdmc:/switch/gow3/dk_ubo_pick: every uniform buffer read through gow3u_pick as before log 171
 * (the translation cache of then stays valid) */
bool g_ubo_pick = false;
std::atomic<uint64_t> g_ubo_reads_direct{0}, g_ubo_reads_picked{0};

int ConvertToUbo(std::string& glsl, uint16_t mask) {
    if (!mask) return 0;
    const Gow3Ubo::Env env = g_ubo_pick ? Gow3Ubo::Env() : Gow3Ubo::Residues(glsl);
    int converted = 0;
    const std::string head = "layout(binding = ", mid = ", std430) readonly buffer ";
    for (size_t at = glsl.find(head); at != std::string::npos; at = glsl.find(head, at + 1)) {
        const size_t num = at + head.size();
        size_t q = num;
        while (q < glsl.size() && isdigit((unsigned char)glsl[q])) q++;
        if (q == num || glsl.compare(q, mid.size(), mid) != 0) continue;
        const unsigned binding = unsigned(std::strtoul(glsl.c_str() + num, nullptr, 10));
        if (binding >= UboBuffers || !(mask >> binding & 1)) continue;
        const size_t name_at = q + mid.size();
        const size_t name_end = glsl.find_first_of(" \n{", name_at);
        const size_t close = glsl.find('}', name_at);
        if (name_end == std::string::npos || close == std::string::npos) continue;
        const size_t semi = glsl.find(';', close);
        if (semi == std::string::npos) continue;
        const std::string body = glsl.substr(name_end, close - name_end);
        const char* vec = body.find("float data[];") != std::string::npos  ? "vec4"
                          : body.find("uint data[];") != std::string::npos ? "uvec4"
                          : body.find("int data[];") != std::string::npos  ? "ivec4"
                                                                           : nullptr;
        if (!vec) continue;
        size_t inst_at = close + 1;
        while (inst_at < semi && isspace((unsigned char)glsl[inst_at])) inst_at++;
        const std::string inst = glsl.substr(inst_at, semi - inst_at), block = glsl.substr(name_at, name_end - name_at);
        if (inst.empty()) continue;
        const std::string decl = "layout(binding = " + std::to_string(binding + UboFirstBinding) + ", std140) uniform " + block +
                                 "_u\n{\n    " + vec + " data[" + std::to_string(DK_UNIFORM_BUF_MAX_SIZE / 16) + "];\n} gow3u_" + inst + ";";
        glsl.replace(at, semi + 1 - at, converted ? decl : decl + "\n" + UboPickHelpers);
        const std::string use = inst + ".data";
        for (size_t u = glsl.find(use, at + decl.size()); u != std::string::npos; u = glsl.find(use, u + 1)) {
            if (u && (isalnum((unsigned char)glsl[u - 1]) || glsl[u - 1] == '_')) continue;
            const size_t after = u + use.size();
            if (glsl.compare(after, 9, ".length()") == 0) {
                glsl.replace(u, use.size() + 9, std::to_string(DK_UNIFORM_BUF_MAX_SIZE / 4));
                continue;
            }
            if (after >= glsl.size() || glsl[after] != '[') continue;
            int depth = 0;
            size_t end = std::string::npos;
            for (size_t i = after; i < glsl.size(); i++) {
                if (glsl[i] == '[') depth++;
                else if (glsl[i] == ']' && --depth == 0) {
                    end = i;
                    break;
                }
            }
            if (end == std::string::npos) continue;
            const std::string index = glsl.substr(after + 1, end - after - 1);
            /* a word index known modulo 4 reads its component directly (gow3_ubo_residue.h, log 171):
             * one load instead of four and the selects of gow3u_pick */
            std::string with = g_ubo_pick ? std::string() : Gow3Ubo::DirectRead("gow3u_" + inst, index, env, DK_UNIFORM_BUF_MAX_SIZE / 4);
            if (with.empty()) {
                with = "gow3u_pick(gow3u_" + inst + ".data[uint(" + index + ") >> 2u], uint(" + index + ") & 3u)";
                if (!g_ubo_pick) g_ubo_reads_picked++;
            } else {
                g_ubo_reads_direct++;
            }
            glsl.replace(u, end + 1 - u, with);
            u += with.size() - 1;
        }
        converted++;
    }
    return converted;
}

/* ConvertToUbo remembered by its input (A206): the same stage GLSL with the same mask comes back for the programs next to
 * each other (the console's pre-loading: Residues and the rewrite were 20% of its time once the GLSL was cached) */
int ConvertToUboCached(std::string& glsl, uint16_t mask) {
    if (!mask) return 0;
    struct Entry {
        uint64_t key = 0, used = 0;
        std::string out;
        int converted = 0;
    };
    static Entry entries[64];
    static uint64_t clock;
    static std::mutex lock;
    uint64_t key = (uint64_t(std::hash<std::string>{}(glsl)) ^ (uint64_t(glsl.size()) << 40)) * 0x9E3779B97F4A7C15ull;
    key = (key ^ (uint64_t(mask) << 1) ^ (g_ubo_pick ? 1 : 0)) | 1;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (Entry& e : entries)
            if (e.key == key) {
                glsl = e.out;
                e.used = ++clock;
                return e.converted;
            }
    }
    const int converted = ConvertToUbo(glsl, mask);
    std::lock_guard<std::mutex> guard(lock);
    Entry* victim = &entries[0];
    for (Entry& e : entries)
        if (e.used < victim->used) victim = &e;
    *victim = Entry{key, ++clock, glsl, converted};
    return converted;
}

/* Translation and what the draws need from the sources (either thread); the UAM sources in src */
/* A344 (2026-12-19): UAM allocates registers in the order of the GLSL, and the translation writes a stage as the
 * original did: every texture read and its arithmetic first, the sums that use them at the end. A blur at 512x320
 * (25 reads, each decoded from sRGB: 9 values kept per read) took 226 registers, so few warps per SM and 3.3 ms
 * a frame. Each single-assignment temporary of main()'s top level (a line "    T _N = expr;") goes down to just
 * before its first user: 226 -> 103 registers there, ~50 -> ~30 in the lit stages. Lines of any other kind
 * (assignments, blocks, declarations without a value) are walls nothing crosses, so a read never moves past a
 * write or into a branch; temporaries only cross other temporaries' declarations, which write nothing else.
 * sdmc:/switch/gow3/dk_ps_sink (a number): 1 the arithmetic only, +2 the texture reads too, +4 the vertex stages,
 * +16 A350 (the VS outputs the pixel stage never reads become globals: Gow3PsOrder::StripUnreadOutputs),
 * +8 A348 (the reads of the filters with 12 or more in the order their sums take them, 4 in flight:
 * Gow3PsOrder::ScheduleReads, gow3_psorder.h) (its own translation cache). Gaia, per pixel: 1 the blur 4.5 -> 2.5 ms a frame, the
 * other full-screen passes 10-37% less; 3 (texture reads too) made two 46-register passes 21-25% slower (each read's
 * latency exposed) and the blur only 4% faster. Repeated expressions taken out too (the blur asked textureSize and
 * divided by it 25 times a pixel): UAM's backend already shares them, the same module (out/experimentos/A344_cse). */
/* A349 (2026-12-21): 9 (A344 mode 1 + A348) by default, after save 9 on the console: the blur 4.5 -> 1.2 ms, ~-3.5 ms of
 * GPU a frame. The file, when it holds a number, sets another mode (0 = off; its own cache tcache_r2_af<N>.bin) */
constexpr int kPsSinkDefault = 9;
int g_ps_sink = kPsSinkDefault;
std::atomic<uint64_t> g_sink_moved{0}, g_sink_stages{0};
std::atomic<uint64_t> g_order_stages{0}, g_order_reads{0}, g_order_split{0}, g_order_merged{0}, g_order_refused{0}; /* A348 */
std::atomic<uint64_t> g_strip_stages{0}, g_strip_outputs{0}; /* A350 */

/* SinkMovable, SinkDeclarations (A344) and Gow3PsOrder::ScheduleReads (A348): gow3_psorder.h */

bool PrepareProgram(DkProgram& p, const Regs& regs, bool rect, std::string src[StageCount], std::string& error,
                    std::string& stage) {
    stage = "traducao VS";
    try {
        /* each stage from binding 0: deko3d has separate bindings per stage */
        Shader::Backend::Bindings vs_bindings{}, ps_bindings{};
        int vs_units = 0, vs_images = 0, ps_units = 0, ps_images = 0;
        p.vs = Gow3::TranslateStage(regs, HwStage::Vertex, vs_bindings, vs_units, vs_images, "vs_");
        stage = "traducao PS";
        p.ps = Gow3::TranslateStage(regs, HwStage::Fragment, ps_bindings, ps_units, ps_images, "ps_");
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = gow3_shader_last_message();
    }
    if (!error.empty()) return false;
    Gow3Common::MatchInterpolation(p.vs.glsl, p.ps.glsl);
    Gow3Common::ScaleTexelFetches(p.vs.glsl);
    Gow3Common::ScaleTexelFetches(p.ps.glsl);
    if (!g_no_loop_guard) {
        Gow3Common::GuardLoops(p.vs.glsl);
        Gow3Common::GuardLoops(p.ps.glsl);
    }
    Gow3Common::FindSamplerUnits(p.vs.glsl, p.units[0]);
    Gow3Common::FindSamplerUnits(p.ps.glsl, p.units[1]);
    for (int loc = 0; loc < 32; loc++) {
        const std::string mark = "layout(location = " + std::to_string(loc) + ") in ";
        const size_t at = p.vs.glsl.find(mark);
        if (at == std::string::npos) continue;
        const char t = p.vs.glsl[at + mark.size()];
        p.inputs[loc] = t == 'i' ? InputKind::Int : t == 'u' ? InputKind::Uint : InputKind::Float;
    }
    try {
        p.fetch = Shader::Gcn::ParseFetchShader(*p.vs.info);
    } catch (...) {
        p.fetch.reset();
    }
    p.spec = ProgramSpec(p.vs, p.ps, p.fetch, regs, p.ubo_mask);
    src[StageVs] = std::move(p.vs.glsl);
    src[StagePs] = std::move(p.ps.glsl);
    p.draw_block[0] = AdaptForUam(src[StageVs]);
    p.draw_block[1] = AdaptForUam(src[StagePs]);
    /* the translation marks every operation precise (shadPS4: the depth pre-pass and the
     * EQUAL pass must compute the same positions); that keeps the compiler from fusing multiply
     * and add or reordering. The vertex stage keeps it; nothing needs a pixel stage to be
     * bit-exact (log 158: the main pass 45 ms a frame). sdmc:/switch/gow3/dk_ps_precise keeps it. */
    if (!g_ps_precise) ReplaceAll(src[StagePs], "precise ", "");
    if (g_vs_noprecise) ReplaceAll(src[StageVs], "precise ", "");
    if (g_vs_noprecise && g_vs_invariant) {
        const size_t block = src[StageVs].find("out gl_PerVertex");
        const size_t end = block == std::string::npos ? block : src[StageVs].find("};", block);
        if (end != std::string::npos)
            src[StageVs].insert(end + 2, "\ninvariant gl_Position;");
        else if (g_vs_invariant_missing++ < 4)
            Log("[deko3d] A299: VS sem o bloco gl_PerVertex, posicao sem invariant");
    }
    p.draw_block[1] = ScaleTargetCoords(src[StagePs], p.draw_block[1]);
    ConvertToUboCached(src[StageVs], p.ubo_mask[0]);
    ConvertToUboCached(src[StagePs], p.ubo_mask[1]);
    /* sdmc:/switch/gow3/dk_video_test (A225, debug): the cutscene's YUV->RGB pixel stage (found by its BT.709 luma
     * factor) samples by the pixel's place instead of its interpolated coordinate ('1'), or shows that coordinate as
     * its colour ('2'): whether the black cutscenes come from the coordinate or from the picture */
    if (g_video_test && src[StagePs].find("1.16439998149871826171875") != std::string::npos &&
        src[StagePs].find("vec2(fs_in_attr0.x, fs_in_attr0.y)") != std::string::npos) {
        if (g_video_test == 1) {
            ReplaceAll(src[StagePs], "vec2(fs_in_attr0.x, fs_in_attr0.y)", "(gl_FragCoord.xy / vec2(960.0, 540.0))");
        } else if (g_video_test == 5) {
            /* three measures in one picture (read back by the capture): R the image read without a sampler, G the same
             * texel through the sampler, B the interpolated coordinate */
            const size_t end = src[StagePs].rfind('}');
            if (end != std::string::npos)
                src[StagePs].insert(end, "    frag_color0 = vec4(texelFetch(ps_tex1, ivec2(gl_FragCoord.xy * 2.0), 0).x, "
                                         "texture(ps_tex1, gl_FragCoord.xy / vec2(960.0, 540.0)).x, fract(fs_in_attr0.x), 1.0);\n");
        } else if (g_video_test == 6) {
            /* (A235) four quadrants of fixed measures, independent of the coordinates: top-left the luma at a logo texel
             * (968,590 = 236 in the captured picture) and its size/2048; top-right gl_FragCoord/256 and the luma there;
             * bottom-left the Gow3Draw scales of unit 1 (zw, x); bottom-right texture() at the logo texel and the chroma */
            const size_t end = src[StagePs].rfind('}');
            if (end != std::string::npos)
                src[StagePs].insert(end,
                    "    {\n"
                    "        vec2 gq = gl_FragCoord.xy / vec2(960.0, 540.0);\n"
                    "        vec4 go;\n"
                    "        if (gq.y < 0.5) {\n"
                    "            if (gq.x < 0.5) go = vec4(texelFetch(ps_tex1, ivec2(968, 590), 0).x, float(textureSize(ps_tex1, 0).x) / 2048.0,"
                    " float(textureSize(ps_tex1, 0).y) / 2048.0, 1.0);\n"
                    "            else go = vec4(fract(gl_FragCoord.x / 256.0), fract(gl_FragCoord.y / 256.0),"
                    " texelFetch(ps_tex1, ivec2(gl_FragCoord.xy * 2.0), 0).x, 1.0);\n"
                    "        } else {\n"
                    "            if (gq.x < 0.5) go = vec4(gow3_tex_scale4[1].z, gow3_tex_scale4[1].w, gow3_tex_scale4[1].x * 0.5, 1.0);\n"
                    "            else go = vec4(texture(ps_tex1, vec2(968.5 / 1920.0, 590.5 / 1080.0)).x, texture(ps_tex0, vec2(0.5)).x,"
                    " texelFetch(ps_tex0, ivec2(484, 295), 0).x, 1.0);\n"
                    "        }\n"
                    "        frag_color0 = go;\n"
                    "    }\n");
        } else if (g_video_test == 3) {
            /* plain red: does this stage's output reach the screen at all */
            const size_t end = src[StagePs].rfind('}');
            if (end != std::string::npos) src[StagePs].insert(end, "    frag_color0 = vec4(1.0, 0.0, 0.0, 1.0);\n");
        } else {
            const size_t end = src[StagePs].rfind('}');
            if (end != std::string::npos) src[StagePs].insert(end, "    frag_color0 = vec4(fract(fs_in_attr0.x), fract(fs_in_attr0.y), 0.5, 1.0);\n");
        }
        Log("[VIDEO] dk_video_test " + std::to_string(g_video_test) + ": programa " + std::to_string(p.number) + " alterado");
    }
    if (g_ps_notex || g_ps_nomem) StripCalls(src[StagePs], "texture(", "vec4(0.5)");
    if (g_ps_nomem) {
        StripCalls(src[StagePs], "textureLod(", "vec4(0.5)");
        StripCalls(src[StagePs], "texelFetch(", "vec4(0.5)");
        StripCalls(src[StagePs], "textureSize(", "ivec2(16)");
        StripStorageReads(src[StagePs]);
    }
    if (g_ps_nossbo) StripStorageReads(src[StagePs]);
    if (g_ps_const_inputs) ConstInputs(src[StagePs]);
    if (g_vs_finite) FiniteOutputs(src[StageVs]);
    if (!g_no_tex_guard) {
        GuardTextureCoords(src[StageVs]);
        GuardTextureCoords(src[StagePs]);
        if (g_tex_const_coords) /* the guard helpers return a constant: every coordinate and bias */
            for (const char* t : {"float", "vec2", "vec3", "vec4"}) {
                const std::string type = t;
                const size_t at = src[StagePs].find(type + " gow3_fin(" + type + " v) { return ");
                if (at == std::string::npos) continue;
                const size_t body = src[StagePs].find("return ", at) + 7, end = src[StagePs].find(';', body);
                src[StagePs].replace(body, end - body, type + "(0.5)");
            }
    }
    if (!g_no_bounds) {
        BoundStorageAccesses(src[StageVs]);
        BoundStorageAccesses(src[StagePs]);
    }
    if (g_ps_sink) { /* A344 */
        const int moved = SinkDeclarations(src[StagePs], g_ps_sink & 2) + (g_ps_sink & 4 ? SinkDeclarations(src[StageVs], g_ps_sink & 2) : 0);
        g_sink_moved += moved;
        const uint64_t stages = ++g_sink_stages;
        if (stages <= 2 || stages % 200 == 0)
            Log("[deko3d] A344: " + std::to_string(stages) + " programas, " + std::to_string(g_sink_moved.load()) + " temporarios descidos");
        Gow3PsOrder::Stats st;
        if ((g_ps_sink & 8) && Gow3PsOrder::ScheduleReads(src[StagePs], 4, st)) { /* A348 */
            g_order_reads += st.reads;
            g_order_split += st.split;
            g_order_merged += st.merged;
            g_order_refused += st.refused;
            const uint64_t n = ++g_order_stages;
            if (n <= 4 || n % 50 == 0)
                Log("[deko3d] A348: " + std::to_string(n) + " filtros, " + std::to_string(g_order_reads.load()) + " leituras na ordem das somas, " +
                    std::to_string(g_order_split.load()) + " coordenadas separadas, " + std::to_string(g_order_merged.load()) + " repetidos, " +
                    std::to_string(g_order_refused.load()) + " trechos recusados");
        }
    }
    if ((g_ps_sink & 16) && !rect) { /* A350 (dk_ps_sink +16): the VS outputs the pixel stage never reads, plain globals */
        const int made = Gow3PsOrder::StripUnreadOutputs(src[StageVs], src[StagePs]);
        if (made) {
            g_strip_outputs += made;
            const uint64_t n = ++g_strip_stages;
            if (n <= 4 || n % 200 == 0)
                Log("[deko3d] A350: " + std::to_string(n) + " VS, " + std::to_string(g_strip_outputs.load()) + " saidas que o PS nao le viraram globais");
        }
    }
    if (g_dump_glsl) { /* the sources UAM gets, per program */
        mkdir("sdmc:/switch/gow3/glsl", 0777);
        static const char* names[StageCount] = {"vs", "gs", "ps"};
        for (int st = 0; st < StageCount; st++) {
            if (st == StageGs && !rect) continue;
            const std::string& text = st == StageGs ? Gow3Common::RectListGeometryShader(p.vs.outputs) : src[st];
            char path[96];
            std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/dk_p%03u_%s.glsl", p.number, names[st]);
            if (FILE* f = std::fopen(path, "w")) {
                std::fputs(text.c_str(), f);
                std::fclose(f);
            }
        }
    }
    src[StageGs] = rect ? Gow3Common::RectListGeometryShader(p.vs.outputs) : std::string();
    if (g_ps_white) {
        src[StagePs] = "#version 430\nlayout(location = 0) out vec4 o0;\nlayout(location = 1) out vec4 o1;\n"
                       "layout(location = 2) out vec4 o2;\nlayout(location = 3) out vec4 o3;\n"
                       "void main() { o0 = o1 = o2 = o3 = vec4(1.0); }\n";
        p.units[1].clear();
        p.draw_block[1] = false;
    }
    std::string().swap(p.vs.glsl);
    std::string().swap(p.ps.glsl);
    return true;
}

/* --- DKSH modules: compiled by UAM, cached on the SD card by the hash of their source -------- */

/* Bumped whenever UAM's output changes, so cached modules are rebuilt. 3: global loads and stores
 * as generic LD/ST (upstream Mesa) instead of LDG/STG (log 85). 4: no scalar TEXS/TLDS/TLD4S
 * (log 88) */
constexpr uint64_t UamVersion = 4;

/* UAM's "safe" schedules. 2, the default since log 92: every memory/texture instruction waits for
 * the instructions before it and the next one waits for it; UAM's own schedule let the GPU fault
 * (logs 62-90). sdmc:/switch/gow3/dk_safe_sched: 1 (every instruction); dk_safe_ipa: 3 (around
 * interpolation only, still faults); dk_unsafe_sched: 0 (UAM's schedule) */
int g_safe_sched = 2;
/* sdmc:/switch/gow3/dk_ldg: storage buffer loads as LDG, through the L1 (log 133); a module and
 * translation cache of their own */
bool g_ldg = false;

/* UAM's scheduler took Mesa 26's handling of block boundaries in log 128; the modules of the
 * default safe level (2) were kept, the other levels' are made again */
constexpr uint64_t SchedRevision = 1;

/* A358: UAM multiplied every vertical derivative (dFdy, and fwidth through it) and interpolateAtOffset's y by a state
 * deko3d never fills, so they came out 0. Only a module whose source has one changed: those get a hash of their own
 * (the others keep theirs, so the installed pack and the [Y] stay valid for them) */
constexpr uint64_t DerivRevision = 1;

uint64_t SourceHash(const std::string& s, int stage) {
    const bool deriv = s.find("dFdy") != std::string::npos || s.find("fwidth") != std::string::npos ||
                       s.find("interpolateAtOffset") != std::string::npos;
    uint64_t h = 1469598103934665603ull ^ uint64_t(stage) ^ (UamVersion << 8) ^ (uint64_t(g_safe_sched) << 16) ^
                 (g_safe_sched != 2 ? SchedRevision << 24 : 0) ^ (g_ldg ? 1ull << 32 : 0) ^ (deriv ? DerivRevision << 40 : 0);
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    return h;
}

std::string ModulePath(uint64_t hash) {
    char path[64];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/dksh/%016llx.dksh", (unsigned long long)hash);
    return path;
}

/* Modules read ahead from the SD card by the translation cache's warm-up (compile thread) */
std::mutex g_preloaded_lock;
std::unordered_map<uint64_t, std::vector<uint8_t>> g_preloaded;

/* The module pack (log 199: 1052 module files read one by one at start took 93.7 s, the compile
 * queue waiting behind them): sdmc:/switch/gow3/dksh_pack.bin holds the modules back to back and
 * dksh_pack.idx a header ("GDKX", version 1) and one {hash, offset, size} entry per module. Made on
 * the PC by tools/shaderpack.py from the modules kept there (out/shadercache) and copied over MTP;
 * the game appends the modules it compiles to both. Only the index is read at start. */
constexpr uint32_t PackMagic = 0x584b4447; /* "GDKX" */
struct PackEntry {
    uint64_t hash;
    uint32_t offset, size;
};
std::mutex g_pack_lock;
FILE* g_pack_bin = nullptr;
FILE* g_pack_idx = nullptr;
std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> g_pack_index;
bool g_pack_from_pc = false; /* the pack was made from every module file (then a miss is a miss) */

/* The extra pack (A182): sdmc:/switch/gow3/dksh_extra.bin/.idx, read only, the modules of the extra pre-loading cache
 * (tcache_aot_extra: the programs of the console's own recipes, made on the PC), small enough to go over the network
 * each round instead of the whole pack. Same layout as dksh_pack; looked up after it. */
FILE* g_extra_pack_bin = nullptr;
std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> g_extra_pack_index;
void OpenExtraPack() {
    long bin_size = -1;
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dksh_extra.bin", "rb")) {
        std::fseek(f, 0, SEEK_END);
        bin_size = std::ftell(f);
        std::fclose(f);
    }
    FILE* f = std::fopen("sdmc:/switch/gow3/dksh_extra.idx", "rb");
    if (!f || bin_size <= 0) {
        if (f) std::fclose(f);
        return;
    }
    uint32_t header[2] = {};
    if (std::fread(header, 4, 2, f) == 2 && header[0] == PackMagic && header[1] == 1) {
        PackEntry e;
        while (std::fread(&e, sizeof(e), 1, f) == 1)
            if (uint64_t(e.offset) + e.size <= uint64_t(bin_size)) g_extra_pack_index[e.hash] = {e.offset, e.size};
    }
    std::fclose(f);
    if (!g_extra_pack_index.empty()) g_extra_pack_bin = std::fopen("sdmc:/switch/gow3/dksh_extra.bin", "rb");
}

void OpenModulePack() {
    const char* bin_path = "sdmc:/switch/gow3/dksh_pack.bin";
    const char* idx_path = "sdmc:/switch/gow3/dksh_pack.idx";
    long bin_size = -1;
    if (FILE* f = std::fopen(bin_path, "rb")) {
        std::fseek(f, 0, SEEK_END);
        bin_size = std::ftell(f);
        std::fclose(f);
    }
    std::vector<uint8_t> idx;
    if (FILE* f = std::fopen(idx_path, "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size >= 8 && size < (64 << 20)) {
            idx.resize(size_t(size));
            if (std::fread(idx.data(), 1, idx.size(), f) != idx.size()) idx.clear();
        }
        std::fclose(f);
    }
    uint32_t magic = 0, version = 0;
    if (idx.size() >= 8) std::memcpy(&magic, idx.data(), 4), std::memcpy(&version, idx.data() + 4, 4);
    size_t good = 8;
    if (bin_size >= 0 && magic == PackMagic && version == 1) {
        for (size_t at = 8; at + sizeof(PackEntry) <= idx.size(); at += sizeof(PackEntry)) {
            PackEntry e;
            std::memcpy(&e, idx.data() + at, sizeof(e));
            if (uint64_t(e.offset) + e.size > uint64_t(bin_size)) break; /* written after its module was cut */
            g_pack_index[e.hash] = {e.offset, e.size};
            good = at + sizeof(PackEntry);
        }
    } else {
        /* none (or another version): a new empty pack */
        g_pack_index.clear();
        good = 0;
        if (FILE* f = std::fopen(bin_path, "wb")) std::fclose(f);
        if (FILE* f = std::fopen(idx_path, "wb")) {
            const uint32_t header[2] = {PackMagic, 1};
            std::fwrite(header, 4, 2, f);
            std::fclose(f);
        }
        good = 8;
    }
    if (good < idx.size() && good >= 8) {
        /* an entry cut short, or entries past the pack's end: the index rewritten without them */
        if (FILE* f = std::fopen(idx_path, "wb")) {
            std::fwrite(idx.data(), 1, good, f);
            std::fclose(f);
        }
    }
    g_pack_bin = std::fopen(bin_path, "r+b");
    g_pack_idx = std::fopen(idx_path, "ab");
    if (!g_pack_bin || !g_pack_idx) {
        if (g_pack_bin) std::fclose(g_pack_bin);
        if (g_pack_idx) std::fclose(g_pack_idx);
        g_pack_bin = g_pack_idx = nullptr;
    }
    g_pack_from_pc = g_pack_index.size() >= 1000;
    OpenExtraPack();
    Log("[deko3d] pacote de modulos: " + std::to_string(g_pack_index.size()) + " modulos indexados (" +
        std::to_string(bin_size > 0 ? bin_size >> 20 : 0) + " MB)" + (g_pack_bin ? "" : "; nao abriu") + "; extra: " +
        std::to_string(g_extra_pack_index.size()) + " modulos");
}

bool PackRead(uint64_t hash, std::vector<uint8_t>& out) {
    std::lock_guard<std::mutex> lock(g_pack_lock);
    for (int which = 0; which < 2; which++) {
        FILE* bin = which ? g_extra_pack_bin : g_pack_bin;
        const auto& index = which ? g_extra_pack_index : g_pack_index;
        if (!bin) continue;
        auto it = index.find(hash);
        if (it == index.end() || it->second.second <= 64) continue;
        out.resize(it->second.second);
        if (std::fseek(bin, long(it->second.first), SEEK_SET) == 0 && std::fread(out.data(), 1, out.size(), bin) == out.size()) return true;
        out.clear();
    }
    return false;
}

bool PackAppend(uint64_t hash, const std::vector<uint8_t>& data) {
    std::lock_guard<std::mutex> lock(g_pack_lock);
    if (!g_pack_bin || !g_pack_idx || g_pack_index.count(hash)) return g_pack_bin != nullptr;
    if (std::fseek(g_pack_bin, 0, SEEK_END) != 0) return false;
    const long offset = std::ftell(g_pack_bin);
    if (offset < 0 || uint64_t(offset) + data.size() > 0xffffffffull) return false;
    if (std::fwrite(data.data(), 1, data.size(), g_pack_bin) != data.size()) return false;
    std::fflush(g_pack_bin);
    const PackEntry e{hash, uint32_t(offset), uint32_t(data.size())};
    std::fwrite(&e, sizeof(e), 1, g_pack_idx);
    std::fflush(g_pack_idx);
    g_pack_index[hash] = {e.offset, e.size};
    return true;
}

/* A358: a pixel module UAM made before the vertical derivative fix. Its vertical derivatives were computed as
 * DDY(c[1][0x0] * x), the factor a state UAM put at the start of the module's own constant buffer (constbuf1) as 0.0;
 * a correct module never multiplies by that word when it is zero. A record of the translation cache names its modules
 * by hash, without their source: such a module counts as missing, the program is translated again and its module made
 * again under its new hash (SourceHash, DerivRevision). Fragment modules with a constbuf1 only: the scan is skipped
 * for the rest. */
std::atomic<int> g_stale_deriv_modules{0};
bool StaleDerivModule(const std::vector<uint8_t>& dksh) {
    if (dksh.size() < 24) return false;
    uint32_t control_sz, programs_off;
    std::memcpy(&control_sz, dksh.data() + 8, 4);
    std::memcpy(&programs_off, dksh.data() + 16, 4);
    if (size_t(programs_off) + 24 > dksh.size()) return false;
    uint32_t type, entry, cb1_off, cb1_sz;
    std::memcpy(&type, dksh.data() + programs_off, 4);
    std::memcpy(&entry, dksh.data() + programs_off + 4, 4);
    std::memcpy(&cb1_off, dksh.data() + programs_off + 12, 4);
    std::memcpy(&cb1_sz, dksh.data() + programs_off + 16, 4);
    if (type != 1 /* DkshProgramType_Fragment */ || cb1_sz < 4) return false;
    const size_t start = size_t(control_sz) + entry + 0x80, end = size_t(control_sz) + cb1_off;
    if (end + 4 > dksh.size() || start >= end) return false;
    uint32_t first;
    std::memcpy(&first, dksh.data() + end, 4);
    if (first != 0) return false;
    /* groups of four 64-bit words: the scheduling word, then three instructions */
    for (size_t at = start; at + 32 <= end; at += 32)
        for (size_t k = 1; k < 4; k++) {
            uint64_t w;
            std::memcpy(&w, dksh.data() + at + 8 * k, 8);
            /* FMUL with a constant buffer operand (0100110001101...): slot at bits 34-38, word offset at 20-33 */
            if ((w >> 51) == (0x4c68u >> 3) && ((w >> 34) & 0x1f) == 1 && ((w >> 20) & 0x3fff) == 0) return true;
        }
    return false;
}

bool LoadModuleData(uint64_t hash, std::vector<uint8_t>& out);
bool LoadModule(uint64_t hash, std::vector<uint8_t>& out) {
    if (!LoadModuleData(hash, out)) return false;
    if (!StaleDerivModule(out)) return true;
    if (g_stale_deriv_modules++ < 4) {
        char line[128];
        std::snprintf(line, sizeof(line), "[deko3d] A358: modulo %016llx de antes da correcao da derivada vertical: feito de novo",
                      (unsigned long long)hash);
        Log(line);
    }
    out.clear();
    return false;
}

bool LoadModuleData(uint64_t hash, std::vector<uint8_t>& out) {
    {
        std::lock_guard<std::mutex> lock(g_preloaded_lock);
        auto found = g_preloaded.find(hash);
        if (found != g_preloaded.end()) {
            out = found->second;
            return true;
        }
    }
    if (PackRead(hash, out)) return true;
    {
        /* a pack open and not holding it: no file either (the pack has every module saved
         * since it was made; an open per miss cost milliseconds on the SD) */
        std::lock_guard<std::mutex> lock(g_pack_lock);
        if (g_pack_bin && g_pack_from_pc) return false;
    }
    FILE* f = std::fopen(ModulePath(hash).c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    bool ok = size > 64 && size < (8 << 20);
    if (ok) {
        out.resize(size_t(size));
        ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    }
    std::fclose(f);
    if (!ok) out.clear();
    return ok;
}

void SaveModule(uint64_t hash, const std::vector<uint8_t>& data) {
    if (PackAppend(hash, data)) return;
    /* the temporary name per thread (A352: two threads may compile the same stage at the same time) */
    char tag[24];
    std::snprintf(tag, sizeof(tag), ".tmp%zx", std::hash<std::thread::id>{}(std::this_thread::get_id()) & 0xffffff);
    const std::string path = ModulePath(hash), temp = path + tag;
    FILE* f = std::fopen(temp.c_str(), "wb");
    if (!f) return;
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    std::fclose(f);
    if (!ok || std::rename(temp.c_str(), path.c_str()) != 0) std::remove(temp.c_str());
}

/* sdmc:/switch/gow3/dk_verify_uam: every stage compiled twice more by UAM in this process and
 * compared with the module used (from the SD card or the first compile): differences mean a
 * cached module from an older build or a compiler that depends on leftover state (debug) */
bool g_verify_uam = false;

std::mutex g_verify_lock; /* VerifyModule's counts (A352: UAM itself no longer takes a lock) */

void VerifyModule(int stage, const std::string& src, uint64_t hash, const std::vector<uint8_t>& used, bool from_disk) {
    std::lock_guard<std::mutex> verify_lock(g_verify_lock);
    char log[4096];
    std::vector<uint8_t> runs[2];
    for (auto& run : runs) {
        size_t size = 0;
        void* module = gow3_uam_compile(UamStageOf[stage], src.c_str(), &size, log, sizeof(log));
        if (!module) return;
        run.assign(static_cast<uint8_t*>(module), static_cast<uint8_t*>(module) + size);
        std::free(module);
    }
    const auto compare = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, const char* what) {
        if (a == b) return true;
        size_t first = 0, differ = 0;
        for (size_t i = 0; i < std::min(a.size(), b.size()); i++) {
            if (a[i] == b[i]) continue;
            if (!differ++) first = i;
        }
        char msg[192];
        std::snprintf(msg, sizeof(msg), "[deko3d] verificacao UAM: %s, estagio %d, modulo %016llx: %zu/%zu bytes, %zu diferem, o primeiro em +0x%zx",
                      what, stage, (unsigned long long)hash, a.size(), b.size(), differ, first);
        Log(msg);
        /* both copies kept for comparison on the PC */
        mkdir("sdmc:/switch/gow3/uamcheck", 0777);
        char path[96];
        std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/uamcheck/%016llx.glsl", (unsigned long long)hash);
        if (FILE* f = std::fopen(path, "w")) {
            std::fputs(src.c_str(), f);
            std::fclose(f);
        }
        const std::vector<uint8_t>* both[2] = {&a, &b};
        for (int k = 0; k < 2; k++) {
            std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/uamcheck/%016llx_%d.dksh", (unsigned long long)hash, k);
            if (FILE* f = std::fopen(path, "wb")) {
                std::fwrite(both[k]->data(), 1, both[k]->size(), f);
                std::fclose(f);
            }
        }
        return false;
    };
    static unsigned checked, mismatched;
    checked++;
    if (!compare(used, runs[0], from_disk ? "SD contra compilado agora" : "1a contra 2a compilacao") ||
        !compare(runs[0], runs[1], "2a contra 3a compilacao"))
        mismatched++;
    if (checked % 50 == 0 || mismatched == 1) {
        static unsigned reported_mismatched = ~0u;
        if (checked % 50 == 0 || reported_mismatched != mismatched) {
            reported_mismatched = mismatched;
            Log("[deko3d] verificacao UAM: " + std::to_string(checked) + " estagios, " + std::to_string(mismatched) + " diferentes");
        }
    }
}

/* One stage into `out` (from the SD card or UAM); false with the compiler's message */
bool BuildModule(int stage, const std::string& src, std::vector<uint8_t>& out, std::string& error, int& from_disk) {
    const uint64_t hash = SourceHash(src, stage);
    if (g_disk_cache && LoadModule(hash, out)) {
        from_disk++;
        if (g_verify_uam) VerifyModule(stage, src, hash, out, true);
        return true;
    }
    /* A352 (2026-12-21): no lock. UAM's Mesa 19 shared its GLSL types and built-in functions between compiles with
     * mutexes its threads.h made no-ops, and had one context: the compile thread and the GPU thread (compute kernels)
     * compiling together crashed in glsl_type::std140_base_alignment (log 134), and from then on g_uam_lock let one
     * compile run at a time. Now real mutexes, a context per compile and the report per thread (third_party/uam,
     * gow3_uam.cpp): modules byte for byte the same, ThreadSanitizer clean (out/experimentos/A352) */
    char log[4096];
    size_t size = 0;
    void* module = gow3_uam_compile(UamStageOf[stage], src.c_str(), &size, log, sizeof(log));
    if (!module) {
        error = log;
        if (error.size() > 2000) error.resize(2000);
        return false;
    }
    out.assign(static_cast<uint8_t*>(module), static_cast<uint8_t*>(module) + size);
    std::free(module);
    if (g_disk_cache) SaveModule(hash, out);
    if (g_verify_uam) VerifyModule(stage, src, hash, out, false);
    return true;
}

std::mutex g_jobs_lock;
std::condition_variable g_jobs_cv;
std::deque<std::shared_ptr<CompileJob>> g_jobs;
std::atomic<bool> g_async_quit{false};
std::atomic<int> g_jobs_pending{0};
/* lights per object (session 218): a lit program translated again on the translation thread, after
 * the real translations, and its VS's GLSL checked (gow3_lightcull.h) */
struct LightCullJob {
    unsigned number = 0;
    bool rect = false;
    /* the registers and, like a variant's, the draw's descriptors (SnapshotDescriptors): read later
     * from guest memory they belong to another object, and the program came out specialized without
     * its light loops (A168: 272 of 286 refused, "sem laco de luzes") */
    std::shared_ptr<CompileJob> cj;
    Gow3LightCull::Check check;
    uint64_t spec = 0;
    int ms = 0;
    bool snapshot = false;
    /* A277: the checked VS's module hash (equal to the program's own module: the same GLSL) and its faster loops */
    uint64_t vs_hash = 0;
    std::string fast_vs, fast_why;
    /* pre-loading investigation (dk_ingredients): only the GLSL written, as <dump>_vs.glsl / _gs / _ps */
    std::string dump;
    std::atomic<bool> done{false};
};
std::deque<std::shared_ptr<LightCullJob>> g_lc_jobs; /* under g_jobs_lock */
/* A277: a program's faster VS (FastLoops), compiled by the compile thread when no program waits for UAM */
struct FastVsJob {
    std::string src;
    uint64_t hash = 0; /* A282: no source, the module saved earlier (luzes_verificadas.bin) */
    std::vector<uint8_t> dksh;
    std::string error;
    int from_disk = 0, ms = 0;
    std::atomic<bool> done{false};
    /* the light check kept on the SD once this VS is compiled (2026-12-14). It was kept at the check: a session that
     * ended before the compile (it waits for an empty UAM queue) left a record without its module, and the program
     * without the faster VS in every later session (91 of 403 in the Helios fight: "nao esta no SD") */
    uint64_t save_vs = 0, save_fast = 0;
    int8_t save_block = -1, save_lights = -1;
    int32_t save_flag = -1;
};
std::deque<std::shared_ptr<FastVsJob>> g_fast_jobs; /* under g_uam_jobs_lock */
/* live_cmd "luzrapida 0|1" binds them or not; sdmc:/switch/gow3/dk_sem_luzrapida: not even made */
bool g_fast_lights = true, g_fast_lights_make = true;
/* A346 (on by default; sdmc:/switch/gow3/dk_luz_enderecos starting with '0' turns it off): the faster VS also through
 * Gow3LightCull::SimplifyLoops (the light record's index from the loop index, the loop's own bound); its own
 * luzes_verificadas_e.bin */
bool g_light_simplify = true;
std::atomic<uint32_t> g_simplify_ok{0}, g_simplify_refused{0};

/* The faster VS of a checked light VS (A277 FastLoops, then A346 SimplifyLoops unless turned off): the check job's and,
 * since A355, the [Y]'s (game false: its threads neither write the game's log nor count in the game's light line) */
std::string MakeFastVs(const std::string& vs, std::string* fast_why, bool game) {
    std::string fast = Gow3LightCull::FastLoops(vs, fast_why);
    if (g_light_simplify && !fast.empty()) { /* A346 */
        std::string why;
        std::string simpler = Gow3LightCull::SimplifyLoops(fast, &why);
        if (!simpler.empty()) {
            fast.swap(simpler);
            if (game) g_simplify_ok++;
        } else if (game && g_simplify_refused++ < 8) {
            Log("[deko3d] A346: VS de luzes sem os indices simples (" + why + ")");
        }
    }
    return fast;
}

/* The light flags from the SD card (gow3_dk_init, and the [Y] before it: A355 makes the same faster VS the game would) */
bool g_light_cull = true; /* live_cmd "lightcull 0|1"; sdmc:/switch/gow3/dk_no_lightcull: off */
void ReadLightFlags() {
    g_light_cull = !FlagFile("dk_no_lightcull");
    g_fast_lights_make = !FlagFile("dk_sem_luzrapida");
    g_light_simplify = true;
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_luz_enderecos", "rb")) { /* A346, on unless the file says '0' */
        g_light_simplify = std::fgetc(f) != '0';
        std::fclose(f);
    }
}
/* the saved checks' file of these flags (A282; A346 keeps its own: its faster VS are other modules) */
std::string LightSavedName() { return g_light_simplify ? "luzes_verificadas_e.bin" : "luzes_verificadas.bin"; }
uint32_t g_fast_ready = 0, g_fast_queued = 0, g_fast_other_hash = 0, g_fast_refused = 0, g_fast_failed = 0, g_fast_regen = 0;
/* the translation cache's modules read at start (PreloadModules), shown next to the frame rate */
std::atomic<uint32_t> g_preload_done{0}, g_preload_total{0};

/* live_cmd.txt "varsnap 0|1" (log 216); the counts for the compile line */
bool g_variant_snapshot = true;
std::atomic<uint64_t> g_snap_jobs{0}, g_snap_still_diff{0}, g_uam_skipped{0};
extern DkProgram* g_family_first; /* defined with GetProgram */

/* The draw's words for a variant of `first`: only when this draw walked first's infos (GetProgram's
 * ProgramSpec on the GPU thread) */
void SnapshotDescriptors(CompileJob& job, DkProgram& first) {
    if (!g_variant_snapshot || !first.vs.info || !first.ps.info) return;
    if (g_flat_done[0].info != first.vs.info.get() || g_flat_done[0].serial != g_draw_serial ||
        g_flat_done[1].info != first.ps.info.get() || g_flat_done[1].serial != g_draw_serial)
        return;
    job.flat[0] = first.vs.info->flattened_ud_buf;
    job.flat[1] = first.ps.info->flattened_ud_buf;
    job.fetch_words.clear();
    if (first.fetch) {
        for (const auto& a : first.fetch->attributes) {
            const AmdGpu::Buffer b = first.vs.info->ReadUdReg<AmdGpu::Buffer>(a.sgpr_base, a.dword_offset);
            Shader::Gcn::Gow3FetchWord w{a.sgpr_base, a.dword_offset, {}};
            std::memcpy(w.words, &b, sizeof(w.words));
            job.fetch_words.push_back(w);
        }
    }
    job.snapshot = true;
}

/* the snapshot in force on this thread while a job translates */
struct SnapshotScope {
    explicit SnapshotScope(const CompileJob& j) {
        if (!j.snapshot) return;
        Shader::gow3_flat_override[0] = &j.flat[0];
        Shader::gow3_flat_override[1] = &j.flat[1];
        Shader::Gcn::gow3_fetch_override = &j.fetch_words;
    }
    ~SnapshotScope() {
        Shader::gow3_flat_override[0] = Shader::gow3_flat_override[1] = nullptr;
        Shader::Gcn::gow3_fetch_override = nullptr;
    }
};

void LogOwnRecipe(DkProgram& p, const Regs& regs); /* below (A202: also called right after a translation) */

/* The translation of a program a draw asked for (translation thread), as soon as it is asked:
 * the descriptors it reads are guest memory the game rewrites. Translated by the compile thread
 * behind the UAM queue until log 139 (seconds later), nearly every new program came out with
 * other descriptors and was compiled again as a variant. */
void TranslateJob(CompileJob& job) {
    const auto t0 = std::chrono::steady_clock::now();
    job.wait_ms = MsSince(job.queued);
    bool prepared = false;
    try {
        SnapshotScope scope(job);
        prepared = PrepareProgram(*job.p, *job.regs, job.rect, job.src, job.error, job.stage);
        /* the recipe now (A202): logged at the program's first draw once compiled, a program of a short scene
         * (Hades on Olympus: ready 5-10 s later, the scene over) was never drawn again, so never logged, so never
         * in the extra cache, and stuttered on every run */
        if (prepared && job.error.empty()) LogOwnRecipe(*job.p, *job.regs);
    } catch (const std::exception& e) {
        job.error = e.what();
    } catch (...) {
        job.error = gow3_shader_last_message();
    }
    if (job.error.empty() && !prepared) job.error = "?";
    /* the register copy (~200 KB) is not needed past the translation: a queue of 30+ programs
     * held them all while UAM ran (heap down to 24 MB and an abort(), log 155) */
    job.regs.reset();
    job.translate_ms = MsSince(t0);
}

/* A program a draw asked for, translated (compile thread) */
void RunJob(CompileJob& job) {
    const bool prepared = job.error.empty();
    job.regs.reset();
    if (prepared) {
        const auto t1 = std::chrono::steady_clock::now();
        static const char* names[StageCount] = {"UAM VS", "UAM GS", "UAM PS"};
        for (int s = 0; s < StageCount && job.error.empty(); s++) {
            if (job.src[s].empty()) continue;
            job.stage = names[s];
            job.module_hash[s] = SourceHash(job.src[s], s);
            BuildModule(s, job.src[s], job.dksh[s], job.error, job.from_disk);
            std::string().swap(job.src[s]);
        }
        job.compile_ms = MsSince(t1);
    }
    job.regs.reset();
}

void* g_compile_thread = nullptr;
void* g_translate_thread = nullptr;
int g_compile_priority = 0x2E;

/* Translated programs waiting for UAM (compile thread) */
std::mutex g_uam_jobs_lock;
std::condition_variable g_uam_jobs_cv;
std::vector<std::shared_ptr<CompileJob>> g_uam_jobs;

void QueueForUam(const std::shared_ptr<CompileJob>& job) {
    job->translated = std::chrono::steady_clock::now();
    for (const auto& s : job->src) job->src_bytes += s.size();
    {
        std::lock_guard<std::mutex> lock(g_uam_jobs_lock);
        g_uam_jobs.push_back(job);
    }
    g_uam_jobs_cv.notify_one();
}

void RunLightCullJob(LightCullJob& job) {
    const auto t0 = std::chrono::steady_clock::now();
    DkProgram tmp;
    tmp.number = job.number;
    tmp.rect = job.rect;
    std::string src[StageCount], error, stage;
    bool ok = false;
    try {
        SnapshotScope scope(*job.cj);
        ok = PrepareProgram(tmp, *job.cj->regs, job.rect, src, error, stage);
    } catch (...) {
        error = gow3_shader_last_message();
    }
    job.cj.reset();
    if (!job.dump.empty()) {
        static const char* names[StageCount] = {"vs", "gs", "ps"};
        for (int st = 0; ok && st < StageCount; st++) {
            if (src[st].empty()) continue;
            if (FILE* f = std::fopen((job.dump + "_" + names[st] + ".glsl").c_str(), "w")) {
                std::fwrite(src[st].data(), 1, src[st].size(), f);
                std::fclose(f);
            }
        }
        job.done.store(true, std::memory_order_release);
        return;
    }
    if (ok && !src[StageVs].empty()) job.check = Gow3LightCull::CheckShader(src[StageVs]);
    else job.check.why = ("traducao falhou: " + stage + " " + error).substr(0, 160);
    if (job.check.ok) {
        job.vs_hash = SourceHash(src[StageVs], StageVs);
        job.fast_vs = MakeFastVs(src[StageVs], &job.fast_why, true);
    }
    job.spec = tmp.spec;
    job.ms = MsSince(t0);
    job.done.store(true, std::memory_order_release);
}

/* the translation thread: every job with a register copy, in order */
void QueueForUam(const std::shared_ptr<CompileJob>& job);
/* A program's translation, then its place in UAM's queue (the translation thread, or a burst helper) */
void TranslateOne(const std::shared_ptr<CompileJob>& job) {
    if (job->regs) TranslateJob(*job);
    else job->wait_ms = MsSince(job->queued);
    if (job->snapshot) g_snap_jobs++;
    /* a variant that came out with another spec is redone anyway (Settled): not compiled
     * first (~1 s of UAM each in Hades, log 216) */
    if (job->expected_spec && job->error.empty() && job->p->spec != job->expected_spec) {
        if (job->snapshot) g_snap_still_diff++;
        for (auto& s : job->src) std::string().swap(s);
        g_uam_skipped++;
    }
    QueueForUam(job);
}

void TranslateMain(void*) {
    gow3_rp_thread_use(); /* A283 */
    while (!g_async_quit.load()) {
        std::shared_ptr<CompileJob> job;
        std::shared_ptr<LightCullJob> lc;
        {
            std::unique_lock<std::mutex> lock(g_jobs_lock);
            g_jobs_cv.wait(lock, [] { return !g_jobs.empty() || !g_lc_jobs.empty() || g_async_quit.load(); });
            if (g_async_quit.load()) break;
            if (!g_jobs.empty()) {
                job = g_jobs.front();
                g_jobs.pop_front();
            } else {
                lc = g_lc_jobs.front();
                g_lc_jobs.pop_front();
            }
        }
        if (lc) {
            RunLightCullJob(*lc);
            continue;
        }
        TranslateOne(job);
    }
}

void PreloadModules();

/* the next job for UAM: the one a draw asked for most recently (what is on screen now), then
 * the smallest (the HUD's programs are short); a failed translation first (nothing to compile) */
std::shared_ptr<CompileJob> NextUamJob() {
    size_t best = 0;
    for (size_t i = 1; i < g_uam_jobs.size(); i++) {
        const CompileJob& a = *g_uam_jobs[i];
        const CompileJob& b = *g_uam_jobs[best];
        const bool fa = !a.error.empty(), fb = !b.error.empty();
        if (fa != fb) {
            if (fa) best = i;
            continue;
        }
        const uint64_t wa = std::max(a.wanted.load(std::memory_order_relaxed), a.asked);
        const uint64_t wb = std::max(b.wanted.load(std::memory_order_relaxed), b.asked);
        if (wa > wb + 1 || (wa + 1 >= wb && wb + 1 >= wa && a.src_bytes < b.src_bytes)) best = i;
    }
    std::shared_ptr<CompileJob> job = g_uam_jobs[best];
    g_uam_jobs.erase(g_uam_jobs.begin() + best);
    return job;
}

std::atomic<int> g_uam_running{0}; /* UAM compiles under way */
void UamOne(const std::shared_ptr<CompileJob>& job) {
    job->uam_wait_ms = MsSince(job->translated);
    g_uam_running++;
    RunJob(*job);
    g_uam_running--;
    g_jobs_pending--;
    job->done.store(true, std::memory_order_release);
}

bool BurstActive(); /* A258, below */
void CompileMain(void*) {
    gow3_rp_thread_use(); /* A283 */
    PreloadModules(); /* the translation cache's modules, while the game boots */
    while (!g_async_quit.load()) {
        std::shared_ptr<CompileJob> job;
        std::shared_ptr<FastVsJob> fast;
        {
            std::unique_lock<std::mutex> lock(g_uam_jobs_lock);
            /* A258: during a burst UAM runs on the helpers (cores 0 and 2, above the game): here, on the system's core,
             * a compile took 1-2 s (the stress test's p90), and UAM compiles one at a time */
            g_uam_jobs_cv.wait_for(lock, std::chrono::milliseconds(20), [] {
                return ((!g_uam_jobs.empty() || !g_fast_jobs.empty()) && !BurstActive()) || g_async_quit.load();
            });
            if (g_async_quit.load()) break;
            if (BurstActive()) continue;
            if (!g_uam_jobs.empty()) {
                job = NextUamJob();
            } else if (!g_fast_jobs.empty()) {
                fast = g_fast_jobs.front();
                g_fast_jobs.pop_front();
            } else {
                continue;
            }
        }
        if (job) {
            UamOne(job);
        } else {
            const auto t0 = std::chrono::steady_clock::now();
            if (fast->src.empty() && fast->hash) {
                if (LoadModule(fast->hash, fast->dksh)) fast->from_disk++;
                else fast->error = "modulo do VS rapido nao esta no SD";
            } else {
                BuildModule(StageVs, fast->src, fast->dksh, fast->error, fast->from_disk);
            }
            std::string().swap(fast->src);
            fast->ms = MsSince(t0);
            fast->done.store(true, std::memory_order_release);
        }
    }
}

/* A258: compile bursts. A new area brings 20+ programs the caches lack (a tester's entry to Hades' area: 22 queued) and
 * the two threads on core 3, at the lowest priority on the system's core, took 1-3 s a program there: 20-35 s of "SH"
 * with objects missing. While g_burst_min or more wait, helpers on cores 0 and 2 run above the game's hosts (0x2B, the
 * hosts 0x2C) and take jobs from both queues: UAM first when no UAM compile runs (until A352 UAM ran one compile at
 * a time, g_uam_lock), else a translation. The game stalls a few seconds instead (the user's goal: a burst in <= 5 s).
 * sdmc:/switch/gow3/dk_burst N helpers (default 0 = off since 2026-12-11, up to 2), live_cmd "burst N", "burstmin N" (default 3) */
int g_burst_helpers = 0, g_burst_min = 3;
std::atomic<uint64_t> g_burst_jobs{0};
bool BurstActive() { return g_burst_helpers > 0 && g_jobs_pending.load() >= g_burst_min; }
void BurstMain(void* arg) {
    gow3_rp_thread_use(); /* A283 */
    const int index = int(intptr_t(arg));
    while (!g_async_quit.load()) {
        if (index >= g_burst_helpers || g_jobs_pending.load() < g_burst_min) {
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            continue;
        }
        std::shared_ptr<CompileJob> job;
        if (g_uam_running.load() == 0) {
            std::lock_guard<std::mutex> lock(g_uam_jobs_lock);
            if (!g_uam_jobs.empty()) job = NextUamJob();
        }
        if (job) {
            UamOne(job);
            g_burst_jobs++;
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(g_jobs_lock);
            if (!g_jobs.empty()) {
                job = g_jobs.front();
                g_jobs.pop_front();
            }
        }
        if (job) {
            TranslateOne(job);
            g_burst_jobs++;
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

/* --- Code memory (GPU thread): modules are copied in when a program settles ----------------- */
constexpr uint32_t CodeSize = 48u << 20;
DkMemBlock g_code_mem = nullptr;
uint8_t* g_code_cpu = nullptr;
uint32_t g_code_used = 0;
/* Code copied in since the GPU's shader and L2 caches were last invalidated. The GPU prefetches
 * instructions past the end of the programs it runs, so it may hold stale bytes (zeros) for
 * where a new program lands; until log 78 the first draws of a program loaded mid-frame ran
 * such bytes under dk_debug and faulted at addresses built from float registers. */
bool g_code_dirty = false;

/* Registers and per-warp scratch (spills) of a DKSH module's program (uam/source/dksh.h) */
void DkshCost(const std::vector<uint8_t>& dksh, uint32_t& gprs, uint32_t& scratch) {
    gprs = scratch = 0;
    if (dksh.size() < 24) return;
    uint32_t programs_off;
    std::memcpy(&programs_off, dksh.data() + 16, 4);
    if (size_t(programs_off) + 24 > dksh.size()) return;
    std::memcpy(&gprs, dksh.data() + programs_off + 8, 4);
    std::memcpy(&scratch, dksh.data() + programs_off + 20, 4);
}

bool LoadShader(DkShader& shader, const std::vector<uint8_t>& dksh);

/* The pixel stage again, with early fragment tests forced, for the draws that test depth without
 * writing it. A shader with discard (123 of 364, the foliage's alpha tests) otherwise runs before
 * the depth test, for every hidden layer: the gameplay's main pass, EQUAL over a depth pre-pass,
 * shaded the whole forest (log 132: ~55 us a draw, ~70 Mpixels/s). With no depth write the
 * result is the same. sdmc:/switch/gow3/dk_no_early_z: not used. */
bool g_no_early_z = false;
/* live_cmd.txt "earlystencil 0|1" (session 218): the early variant also when the guest enables stencil
 * (we never test stencil: ApplyState leaves stencilTestEnable off); EQUAL draws counted by why they
 * got the early variant or not ("early-Z no EQUAL" every 300 frames) */
bool g_early_ignore_stencil = false;
uint64_t g_eqz_draws = 0, g_eqz_early = 0, g_eqz_novariant = 0, g_eqz_stencil = 0, g_eqz_other = 0;

void LoadEarlyVariant(DkShader& out, bool& has, const std::vector<uint8_t>& dksh) {
    has = false;
    if (g_no_early_z || dksh.size() < 24) return;
    uint32_t programs_off;
    std::memcpy(&programs_off, dksh.data() + 16, 4);
    const size_t flag = size_t(programs_off) + 24 + 1; /* DkshProgramHeader::frag.early_fragment_tests */
    if (flag >= dksh.size() || dksh[flag]) return;     /* already early: the shader itself is enough */
    std::vector<uint8_t> copy = dksh;
    copy[flag] = 1;
    has = LoadShader(out, copy);
}

bool LoadShader(DkShader& shader, const std::vector<uint8_t>& dksh) {
    const uint32_t at = (g_code_used + DK_SHADER_CODE_ALIGNMENT - 1) & ~(DK_SHADER_CODE_ALIGNMENT - 1);
    if (at + dksh.size() + DK_SHADER_CODE_UNUSABLE_SIZE > CodeSize) {
        static bool reported;
        if (!reported) Log("[deko3d] memoria de codigo cheia: programas novos falham");
        reported = true;
        return false;
    }
    std::memcpy(g_code_cpu + at, dksh.data(), dksh.size());
    g_code_used = at + uint32_t(dksh.size());
    g_code_dirty = true;
    DkShaderMaker maker;
    dkShaderMakerDefaults(&maker, g_code_mem, at);
    dkShaderInitialize(&shader, &maker);
    return dkShaderIsValid(&shader);
}

/* The info of a program translated on the compile thread pointed at the draw's registers */
void Rebind(DkProgram& p, const Regs& regs) {
    for (auto* st : {&p.vs, &p.ps}) {
        if (!st->info) continue;
        const auto params = AmdGpu::GetParams(st == &p.vs ? regs.vs_program : regs.ps_program);
        st->info->pgm_base = params.Base();
        st->info->user_data = params.user_data;
        st->info->RefreshFlatBuf();
    }
}

DkProgram* Finish(DkProgram& p, CompileJob& job) {
    std::string error = job.error;
    for (int s = 0; s < StageCount && error.empty(); s++) {
        if (job.dksh[s].empty()) continue;
        if (!LoadShader(p.shader[s], job.dksh[s])) error = "DKSH invalido";
        DkshCost(job.dksh[s], p.gprs[s], p.scratch[s]);
        if (s == StagePs) LoadEarlyVariant(p.ps_early, p.has_early, job.dksh[s]);
        p.has[s] = true;
        p.module[s] = job.module_hash[s];
    }
    if (!error.empty()) {
        p.failed = true;
        g_stats.program_failures++;
        if (g_stats.program_failures <= 32) {
            char head[96];
            std::snprintf(head, sizeof(head), "programa %u falhou (%s): ", p.number, job.stage.c_str());
            Log(head + error);
        }
        return nullptr;
    }
    g_stats.programs++;
    char msg[320];
    const uint64_t wanted = job.wanted.load(std::memory_order_relaxed);
    std::snprintf(msg, sizeof(msg), "programa %u pronto em %d ms (traducao %d ms apos %d ms, UAM %d ms apos %d ms na fila, %d do SD, %llu KB de GLSL; "
                  "pedido no frame %llu, ultimo pedido %llu, frame %llu; fila %d)",
                  p.number, MsSince(p.created), job.translate_ms, job.wait_ms, job.compile_ms, job.uam_wait_ms, job.from_disk,
                  (unsigned long long)(job.src_bytes >> 10), (unsigned long long)(job.asked ? job.asked - 1 : 0),
                  (unsigned long long)(wanted ? wanted - 1 : 0), (unsigned long long)g_frame, g_jobs_pending.load());
    Log(msg);
    return &p;
}

/* --------------------------------------------------------------------------------------------
 * Translation cache (sdmc:/switch/gow3/tcache.bin): what the GCN -> GLSL translation gave each
 * program (~170 ms of CPU each; gameplay waited minutes for the queue, logs 104-126), kept for
 * the next runs. A record holds the stages' info (shadPS4's persistent part, flat buffer, SRT
 * walker bytecode), runtime info, bindings, texture/image units, fetch shader data and the
 * hashes of the DKSH modules (in sdmc:/switch/gow3/dksh). It is keyed by the stages' code, not
 * their addresses (which change between runs), and taken only when the draw gives the same
 * runtime info and specialization. The modules are read ahead on the compile thread at start.
 * sdmc:/switch/gow3/no_tcache: not used nor written.
 * ------------------------------------------------------------------------------------------ */
constexpr uint32_t TCacheMagic = 0x31435447; /* "GTC1" */
/* S_WQM_B64 translated (log 214, scalar_alu.cpp); its translations live in their own cache file */
/* one file per safe level: their modules differ */
/* sdmc:/switch/gow3/dk_tcache_fresh (log 215): a translation cache made by this translator (the
 * one in use held translations of older builds); the old file is left as it is */
bool g_tcache_fresh = false;
std::string TCachePathFor() {
    if (g_ps_sink != kPsSinkDefault) return "sdmc:/switch/gow3/tcache_r2_af" + std::to_string(g_ps_sink) + ".bin"; /* A344/A349 */
    if (g_tcache_fresh) return "sdmc:/switch/gow3/tcache_r2.bin";
    if (g_vs_noprecise && g_gow3_wqm) return "sdmc:/switch/gow3/tcache_vsnp_wqm.bin";
    if (g_vs_noprecise) return "sdmc:/switch/gow3/tcache_vsnp.bin";
    if (g_safe_sched == 2 && !g_ldg) return "sdmc:/switch/gow3/tcache.bin";
    return "sdmc:/switch/gow3/tcache_s" + std::to_string(g_safe_sched) + (g_ldg ? "_ldg" : "") + ".bin";
}
bool g_tcache_enabled = true;
FILE* g_tcache_file = nullptr;
struct TKey {
    uint64_t vs, ps, targets;
    bool rect;
    bool operator<(const TKey& o) const { return std::tie(vs, ps, targets, rect) < std::tie(o.vs, o.ps, o.targets, o.rect); }
};
std::map<TKey, std::vector<std::string>> g_tcache;       /* records, without their key */
std::vector<uint64_t> g_tcache_modules;                  /* to read ahead */
uint32_t g_tcache_hits = 0, g_tcache_misses = 0, g_tcache_saved = 0;

uint64_t TCacheVersion() {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t v : std::initializer_list<uint64_t>{uint64_t(sizeof(Shader::InfoPersistent)), uint64_t(sizeof(Shader::RuntimeInfo)),
                       uint64_t(sizeof(Shader::Backend::Bindings)), uint64_t(sizeof(Shader::Gcn::VertexAttribute)),
                       uint64_t(sizeof(Gow3::TextureSlot)), UamVersion, uint64_t(g_safe_sched), uint64_t(g_ps_precise), 7ull /* format; 7: S# modes in the spec, compact records, the AOT cache (A176); 5: pixel stages without precise (log 158); 2: uniform buffer masks in the spec; 3: gow3u_pick (log 138); 4: textureSize = T# size (log 152; the cache keeps compiled modules, so a GLSL change needs a new version) */})
        h = (h ^ v) * 1099511628211ull;
    if (!g_ubo_pick) h = (h ^ 0x200) * 1099511628211ull; /* 6: uniform reads by known component (log 171); dk_ubo_pick: the format 5 cache */
    if (g_vs_noprecise) h = (h ^ 0x400) * 1099511628211ull; /* its own file anyway (TCachePathFor) */
    if (g_ps_sink) h = (h ^ (0x1000ull * uint64_t(g_ps_sink))) * 1099511628211ull; /* A344 */
    if (g_vs_noprecise && g_vs_invariant) h = (h ^ 0x800) * 1099511628211ull; /* A299: VS with invariant gl_Position */
    /* the translator's sources (translator_hash.cmake, session 218): a translation of an older
     * translator is never taken again (the blood and the water particles, gone with the cache on) */
    h = (h ^ GOW3_TRANSLATOR_HASH) * 1099511628211ull;
    return h;
}

void Put(std::string& b, const void* p, size_t n) { b.append(static_cast<const char*>(p), n); }
template <typename T>
void PutV(std::string& b, const T& v) { Put(b, &v, sizeof(T)); }
template <typename T>
void PutVec(std::string& b, const T& v) {
    const uint32_t n = uint32_t(v.size());
    PutV(b, n);
    if (n) Put(b, v.data(), n * sizeof(v[0]));
}

struct TReader {
    const uint8_t *p, *end;
    bool ok = true;
    void Get(void* d, size_t n) {
        if (!ok || size_t(end - p) < n) {
            ok = false;
            return;
        }
        std::memcpy(d, p, n);
        p += n;
    }
    template <typename T>
    T V() {
        T v{};
        Get(&v, sizeof(T));
        return v;
    }
    template <typename T>
    void Vec(T& v) {
        const uint32_t n = V<uint32_t>();
        if (n > (1u << 20)) ok = false;
        if (!ok) return;
        v.resize(n);
        if (n) Get(v.data(), n * sizeof(v[0]));
    }
};

/* InfoPersistent without its lists' free room (A176: 6.4 KB a stage, a record 17 KB, nearly all of it the unused part of
 * fixed-capacity lists): each list as its count and elements, then the fields after the lists as they are */
constexpr size_t InfoTail = offsetof(Shader::InfoPersistent, ud_mask);
template <typename L>
void PutList(std::string& b, const L& list) {
    PutV(b, uint32_t(list.size()));
    if (!list.empty()) Put(b, list.data(), list.size() * sizeof(list[0]));
}
template <typename L>
bool GetList(TReader& r, L& list) {
    const uint32_t n = r.V<uint32_t>();
    if (!r.ok || n > list.static_capacity) return r.ok = false;
    list.resize(n);
    if (n) r.Get(list.data(), n * sizeof(list[0]));
    return r.ok;
}
void PutInfo(std::string& b, const Shader::InfoPersistent& info) {
    PutList(b, info.buffers);
    PutList(b, info.images);
    PutList(b, info.samplers);
    PutList(b, info.fmasks);
    Put(b, reinterpret_cast<const char*>(&info) + InfoTail, sizeof(info) - InfoTail);
}

void PutStage(std::string& b, const Gow3::TranslatedStage& st) {
    PutV(b, st.runtime);
    PutV(b, st.start);
    PutInfo(b, *st.info);
    PutVec(b, st.info->flattened_ud_buf);
    PutV(b, st.info->srt_info.flattened_bufsize_dw);
    const uint64_t walker = st.info->srt_info.walker_func ? uint64_t(st.info->srt_info.walker_func_size) : 0;
    PutV(b, walker);
    if (walker) Put(b, st.info->srt_info.walker_func.code, walker);
    PutVec(b, st.textures);
    PutVec(b, st.images);
    PutVec(b, st.outputs);
    PutV(b, st.uses_base_instance);
}

uint32_t g_tcache_stale; /* cached records refused: walker missing */

bool GetStage(TReader& r, Gow3::TranslatedStage& st, HwStage hw, const Shader::ShaderParams& params) {
    r.Get(&st.runtime, sizeof(st.runtime));
    st.start = r.V<Shader::Backend::Bindings>();
    if (!r.ok) return false;
    st.info = std::make_unique<Shader::Info>(hw, st.runtime.sw_stage, params);
    g_gow3_info_epoch++;
    Shader::InfoPersistent& persistent = *st.info;
    if (!GetList(r, persistent.buffers) || !GetList(r, persistent.images) || !GetList(r, persistent.samplers) || !GetList(r, persistent.fmasks))
        return false;
    r.Get(reinterpret_cast<char*>(&persistent) + InfoTail, sizeof(persistent) - InfoTail);
    r.Vec(st.info->flattened_ud_buf);
    /* what the walker copied in the session that stored the cache: pointers of that session,
     * rewritten at every draw; never to be used as they are */
    for (size_t i = Shader::NUM_USER_DATA_REGS; i < st.info->flattened_ud_buf.size(); i++) st.info->flattened_ud_buf[i] = 0;
    st.info->srt_info.flattened_bufsize_dw = r.V<uint32_t>();
    const uint64_t walker = r.V<uint64_t>();
    if (!r.ok || walker > size_t(r.end - r.p)) return false;
    /* user data reached through pointers but no walker to fetch it: recorded while the walker
     * buffer was full (before d130d589). Such a record would read its descriptors from nowhere
     * (log 150: the arena and enemies with the game's null texture), so it is compiled again. */
    if (!walker && st.info->srt_info.flattened_bufsize_dw > Shader::NUM_USER_DATA_REGS) {
        g_tcache_stale++;
        return false;
    }
    if (walker) {
        st.info->srt_info.walker_func = Shader::RegisterWalkerCode(r.p, walker);
        st.info->srt_info.walker_func_size = walker;
        r.p += walker;
    } else {
        st.info->srt_info.walker_func = {};
        st.info->srt_info.walker_func_size = 0;
    }
    r.Vec(st.textures);
    r.Vec(st.images);
    r.Vec(st.outputs);
    st.uses_base_instance = r.V<bool>();
    return r.ok;
}

bool StageWalkerMissing(const Gow3::TranslatedStage& st) {
    return st.info && st.info->srt_info.flattened_bufsize_dw > Shader::NUM_USER_DATA_REGS &&
           !(st.info->srt_info.walker_func && st.info->srt_info.walker_func_size);
}

/* A translation cache record of `p` (its key, spec, stages and module hashes), without the size word;
 * also the pre-loading tool's (tools/aot, Gow3AotTranslate) */
std::string CachedProgramRecord(const DkProgram& p, const uint64_t module_hash[StageCount], const bool* has = nullptr) {
    std::string b;
    PutV(b, TKey{p.vs_code, Gow3Fx::CacheCode(p.ps_code), p.ps_targets, p.rect});
    PutV(b, p.spec);
    PutStage(b, p.vs);
    PutStage(b, p.ps);
    for (int w = 0; w < 2; w++) PutVec(b, p.units[w]);
    Put(b, p.inputs, sizeof(p.inputs));
    PutV(b, uint8_t(p.fetch.has_value()));
    if (p.fetch) {
        PutV(b, p.fetch->size);
        PutV(b, p.fetch->vertex_offset_sgpr);
        PutV(b, p.fetch->instance_offset_sgpr);
        PutVec(b, p.fetch->attributes);
    }
    Put(b, p.draw_block, sizeof(p.draw_block));
    Put(b, has ? has : p.has, sizeof(p.has));
    Put(b, module_hash, sizeof(uint64_t) * StageCount);
    return b;
}

void SaveCachedProgram(const DkProgram& p, const CompileJob& job) {
    if (!g_tcache_file || !p.vs.info || !p.ps.info) return;
    if (StageWalkerMissing(p.vs) || StageWalkerMissing(p.ps)) {
        static uint32_t s_logged;
        if (s_logged++ < 16) Log("[deko3d] programa sem SRT walker (user data por ponteiro): nao vai para o cache");
        return;
    }
    /* the stages the job compiled (A218: saved when the job is done, before Finish marks p.has, the record said "no
     * stage" and the next run drew with no shaders: the GPU fault at the game's first draw) */
    bool has[StageCount];
    bool any = false;
    for (int s = 0; s < StageCount; s++) any |= has[s] = p.has[s] || !job.dksh[s].empty();
    if (!any) return;
    std::string b = CachedProgramRecord(p, job.module_hash, has);
    const uint32_t size = uint32_t(b.size());
    b.insert(0, reinterpret_cast<const char*>(&size), 4);
    gpu_sd_write(g_tcache_file, b.data(), b.size(), 1); /* by the SD thread (log 185) */
    g_tcache_saved++;
}

/* The pre-loading cache (A176; tools/aot "gerar", made on the PC from the game's files): sdmc:/switch/gow3/tcache_aot.bin
 * holds its records (u32 size + record each, as tcache_r2.bin after its header) and tcache_aot.idx, read at start, "GTI1",
 * the cache version, the count, then one AotIndexEntry per record. Only the index stays in memory (a whole game's
 * records would not fit the translation cache's 256 MB nor the heap): a key's records are read when a draw first asks
 * for it and join g_tcache. Read only; what the console translates goes to tcache_r2.bin as before. */
constexpr uint32_t AotIndexMagic = 0x31495447; /* "GTI1" */
struct AotIndexEntry {
    uint64_t vs, ps, targets;
    uint8_t rect, pad[7];
    uint64_t offset;
    uint32_t size, pad2;
};
static_assert(sizeof(AotIndexEntry) == 48);
/* the main cache (the whole game, rebuilt rarely) and the extra one (A182: the programs of the console's own recipes,
 * rebuilt each round and small: sent over the network) */
struct AotRef {
    uint8_t file;
    uint64_t offset;
    uint32_t size;
};
std::map<TKey, std::vector<AotRef>> g_aot_index;
uint32_t g_tcache_empty_records = 0; /* records with no stage passed over (TryCachedProgram, A218) */
FILE* g_aot_files[2] = {};
uint32_t g_aot_reads = 0, g_aot_mismatch = 0;
bool g_own_recipes = true;         /* LogOwnRecipe (A179) */
uint32_t g_own_recipes_written = 0;

/* one cache's index and records (`name`.idx / `name`.bin); the number of programs it adds */
size_t OpenAotFile(int which, const char* name, uint64_t version) {
    const std::string base = std::string("sdmc:/switch/gow3/") + name;
    FILE* f = std::fopen((base + ".idx").c_str(), "rb");
    if (!f) return 0;
    uint32_t magic = 0, count = 0;
    uint64_t file_version = 0;
    bool ok = std::fread(&magic, 4, 1, f) == 1 && std::fread(&file_version, 8, 1, f) == 1 && std::fread(&count, 4, 1, f) == 1 &&
              magic == AotIndexMagic && count < (4u << 20);
    if (ok && file_version != version) {
        Log(std::string("[deko3d] cache AOT ") + name + " de outra versao do tradutor: ignorado (gerar de novo no PC)");
        ok = false;
    }
    std::vector<AotIndexEntry> entries;
    if (ok) {
        entries.resize(count);
        ok = std::fread(entries.data(), sizeof(AotIndexEntry), count, f) == count;
    }
    std::fclose(f);
    if (!ok) return 0;
    FILE* bin = std::fopen((base + ".bin").c_str(), "rb");
    if (!bin) return 0;
    /* the records' file of the same generation as the index (a copy that left one of the two behind, 2026-11-24) */
    uint32_t bin_magic = 0;
    uint64_t bin_version = 0;
    if (std::fread(&bin_magic, 4, 1, bin) != 1 || std::fread(&bin_version, 8, 1, bin) != 1 || bin_magic != 0x31415447u || bin_version != version) {
        Log(std::string("[deko3d] cache AOT: ") + name + ".bin de outra versao que o indice: ignorado");
        std::fclose(bin);
        return 0;
    }
    g_aot_files[which] = bin;
    for (const auto& e : entries) g_aot_index[TKey{e.vs, e.ps, e.targets, e.rect != 0}].push_back({uint8_t(which), e.offset, e.size});
    return entries.size();
}

void OpenAotCache(uint64_t version) {
    /* sdmc:/switch/gow3/dk_no_aot: the pre-loading cache left aside (A/B of what it changes) */
    if (FlagFile("dk_no_aot")) {
        Log("[deko3d] cache AOT desligado (dk_no_aot)");
        return;
    }
    const size_t main = OpenAotFile(0, "tcache_aot", version), extra = OpenAotFile(1, "tcache_aot_extra", version);
    if (main || extra)
        Log("[deko3d] cache AOT: " + std::to_string(main) + " programas + " + std::to_string(extra) + " do extra, em " +
            std::to_string(g_aot_index.size()) + " chaves");
}

/* the AOT records of `key` into g_tcache, the first time a draw asks for it */
void PullAotRecords(const TKey& key) {
    if (g_aot_index.empty()) return;
    auto it = g_aot_index.find(key);
    if (it == g_aot_index.end()) return;
    auto& list = g_tcache[key];
    for (const AotRef& ref : it->second) {
        FILE* file = g_aot_files[ref.file];
        const uint32_t size = ref.size;
        if (!file || size <= sizeof(TKey) || size > (4u << 20)) continue;
        std::string rec(size, '\0');
        if (std::fseek(file, long(ref.offset), SEEK_SET) != 0 || std::fread(rec.data(), 1, size, file) != size) continue;
        /* the record holds the key the index gave (an index and records from different runs: left out) */
        TKey in_record;
        std::memcpy(&in_record, rec.data(), sizeof(in_record));
        if (in_record.vs != key.vs || in_record.ps != key.ps || in_record.targets != key.targets || in_record.rect != key.rect) {
            g_aot_mismatch++;
            continue;
        }
        list.push_back(rec.substr(sizeof(TKey)));
        g_aot_reads++;
    }
    g_aot_index.erase(it);
}

/* `p` from the cache when a record fits this draw (registers and descriptors) */
/* A267: why the records of a key already in the cache were refused (the shaders compiled again in places already
 * visited: every one "descritores diferentes dos da traducao"); the first 48 such misses in the log */
uint32_t g_tcache_refused_logged = 0;
struct RefuseCount {
    int read = 0, runtime_vs = 0, runtime_ps = 0, empty = 0, spec = 0, module = 0;
    uint64_t spec_rec[4]{}, spec_now[4]{};
};
void LogRefused(const DkProgram& p, size_t records, const RefuseCount& c) {
    if (g_tcache_refused_logged >= 48) return;
    g_tcache_refused_logged++;
    char b[512];
    int n = std::snprintf(b, sizeof(b), "[deko3d] cache: programa %u (PS %016llx) com %zu registros da chave, nenhum serviu: leitura %d, runtime VS %d PS %d, "
                          "vazios %d, spec %d, modulo %d", p.number, (unsigned long long)p.ps_code, records, c.read, c.runtime_vs, c.runtime_ps,
                          c.empty, c.spec, c.module);
    for (int i = 0; i < c.spec && i < 4 && n > 0 && n < int(sizeof(b)); i++)
        n += std::snprintf(b + n, sizeof(b) - size_t(n), "%s %016llx agora %016llx", i ? "," : "; specs gravado", (unsigned long long)c.spec_rec[i],
                           (unsigned long long)c.spec_now[i]);
    Log(b);
}
/* A268: the descriptors of a draw that missed, walked with a refused record's infos (the same code: the same SRT walker),
 * for the first program's translation. Without them it read the descriptors 70 ms-2 s after the draw, from guest memory
 * the game had rewritten: its record held a spec no draw asks for, and the shader was compiled a second time as a
 * variant (the user's session on A267b: ~9 of 20 records saved that way, the "SH" in places already visited).
 * live_cmd.txt "missnap 0|1" */
struct MissSnapshot {
    bool ok = false;
    std::vector<uint32_t> flat[2];
    std::vector<Shader::Gcn::Gow3FetchWord> fetch_words;
};
bool g_miss_snapshot = true;
uint64_t g_miss_snaps = 0, g_miss_snap_ok = 0, g_miss_snap_stale = 0;
bool TryCachedProgram(DkProgram& p, const Regs& regs, MissSnapshot* snap) {
    PullAotRecords(TKey{p.vs_code, Gow3Fx::CacheCode(p.ps_code), p.ps_targets, p.rect});
    auto found = g_tcache.find(TKey{p.vs_code, Gow3Fx::CacheCode(p.ps_code), p.ps_targets, p.rect});
    if (found == g_tcache.end()) return false;
    Gow3::TranslatedStage now_vs, now_ps; /* only their runtime info, from this draw */
    Gow3::RuntimeInfoFor(now_vs.runtime, regs, HwStage::Vertex);
    Gow3::RuntimeInfoFor(now_ps.runtime, regs, HwStage::Fragment);
    RefuseCount refused;
    struct LogAtEnd {
        const DkProgram& p;
        size_t records;
        RefuseCount& c;
        bool hit = false;
        ~LogAtEnd() { if (!hit) LogRefused(p, records, c); }
    } at_end{p, found->second.size(), refused};
    for (const std::string& rec : found->second) {
        TReader r{reinterpret_cast<const uint8_t*>(rec.data()), reinterpret_cast<const uint8_t*>(rec.data()) + rec.size()};
        const uint64_t spec = r.V<uint64_t>();
        Gow3::TranslatedStage vs, ps;
        if (!GetStage(r, vs, HwStage::Vertex, AmdGpu::GetParams(regs.vs_program)) ||
            !GetStage(r, ps, HwStage::Fragment, AmdGpu::GetParams(regs.ps_program))) {
            refused.read++;
            continue;
        }
        if (std::memcmp(&vs.runtime, &now_vs.runtime, sizeof(vs.runtime))) {
            refused.runtime_vs++;
            continue;
        }
        if (std::memcmp(&ps.runtime, &now_ps.runtime, sizeof(ps.runtime))) {
            refused.runtime_ps++;
            continue;
        }
        std::vector<std::pair<int, Kind>> units[2];
        for (auto& u : units) r.Vec(u);
        InputKind inputs[32];
        r.Get(inputs, sizeof(inputs));
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        if (r.V<uint8_t>()) {
            fetch.emplace();
            fetch->size = r.V<uint32_t>();
            fetch->vertex_offset_sgpr = r.V<s8>();
            fetch->instance_offset_sgpr = r.V<s8>();
            r.Vec(fetch->attributes);
        }
        bool draw_block[2], has[StageCount];
        uint64_t hashes[StageCount];
        r.Get(draw_block, sizeof(draw_block));
        r.Get(has, sizeof(has));
        r.Get(hashes, sizeof(hashes));
        /* a record with no stage is one saved before its program was finished (A203-A217): left aside */
        if (!has[StageVs] && !has[StageGs] && !has[StagePs]) {
            g_tcache_empty_records++;
            refused.empty++;
            continue;
        }
        uint16_t ubo_mask[2];
        if (!r.ok) {
            refused.read++;
            continue;
        }
        const uint64_t spec_now = ProgramSpec(vs, ps, fetch, regs, ubo_mask);
        /* ProgramSpec walked this record's infos over this draw's user data just now */
        if (snap && !snap->ok && g_miss_snapshot && vs.info && ps.info) {
            snap->flat[0] = vs.info->flattened_ud_buf;
            snap->flat[1] = ps.info->flattened_ud_buf;
            snap->fetch_words.clear();
            if (fetch) {
                for (const auto& a : fetch->attributes) {
                    const AmdGpu::Buffer b = vs.info->ReadUdReg<AmdGpu::Buffer>(a.sgpr_base, a.dword_offset);
                    Shader::Gcn::Gow3FetchWord w{a.sgpr_base, a.dword_offset, {}};
                    std::memcpy(w.words, &b, sizeof(w.words));
                    snap->fetch_words.push_back(w);
                }
            }
            snap->ok = true;
        }
        if (spec_now != spec) {
            if (refused.spec < 4) refused.spec_rec[refused.spec] = spec, refused.spec_now[refused.spec] = spec_now;
            refused.spec++;
            continue;
        }
        DkShader shaders[StageCount]{};
        bool loaded = true;
        for (int st = 0; st < StageCount && loaded; st++) {
            if (!has[st]) continue;
            std::vector<uint8_t> dksh;
            loaded = LoadModule(hashes[st], dksh) && LoadShader(shaders[st], dksh);
            DkshCost(dksh, p.gprs[st], p.scratch[st]);
            if (loaded && st == StagePs) LoadEarlyVariant(p.ps_early, p.has_early, dksh);
        }
        if (!loaded) {
            refused.module++;
            continue;
        }
        at_end.hit = true;
        p.vs = std::move(vs);
        p.ps = std::move(ps);
        p.fetch = std::move(fetch);
        p.spec = spec;
        std::memcpy(p.ubo_mask, ubo_mask, sizeof(ubo_mask));
        for (int w = 0; w < 2; w++) p.units[w] = std::move(units[w]);
        std::memcpy(p.inputs, inputs, sizeof(inputs));
        std::memcpy(p.draw_block, draw_block, sizeof(draw_block));
        std::memcpy(p.has, has, sizeof(has));
        std::memcpy(p.shader, shaders, sizeof(shaders));
        std::memcpy(p.module, hashes, sizeof(hashes));
        Rebind(p, regs);
        return true;
    }
    return false;
}

/* At start: the records read, the file rewritten when its version is old, opened for appends */
void OpenTranslationCache() {
    if (g_disk_cache && !g_pack_bin) OpenModulePack();
    if (!g_tcache_enabled) return;
    const uint64_t version = TCacheVersion();
    std::vector<uint8_t> data;
    if (FILE* f = std::fopen(TCachePathFor().c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 12 && size < (256 << 20)) {
            data.resize(size_t(size));
            if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        }
        std::fclose(f);
    }
    bool valid = false;
    size_t records = 0, good_end = 0; /* the bytes up to the last whole record */
    if (data.size() > 12) {
        uint32_t magic;
        uint64_t file_version;
        std::memcpy(&magic, data.data(), 4);
        std::memcpy(&file_version, data.data() + 4, 8);
        valid = magic == TCacheMagic && file_version == version;
        for (size_t at = 12; valid && at + 4 <= data.size();) {
            uint32_t size;
            std::memcpy(&size, data.data() + at, 4);
            if (size < sizeof(TKey) || at + 4 + size > data.size()) break; /* cut short when the game closed: the rest goes */
            TKey key;
            std::memcpy(&key, data.data() + at + 4, sizeof(TKey));
            std::string rec(reinterpret_cast<const char*>(data.data() + at + 4 + sizeof(TKey)), size - sizeof(TKey));
            /* the module hashes end the record */
            if (rec.size() >= sizeof(uint64_t) * StageCount) {
                uint64_t hashes[StageCount];
                std::memcpy(hashes, rec.data() + rec.size() - sizeof(hashes), sizeof(hashes));
                for (uint64_t h : hashes)
                    if (h) g_tcache_modules.push_back(h);
            }
            g_tcache[key].push_back(std::move(rec));
            records++;
            at += 4 + size;
            good_end = at;
        }
        if (valid && !good_end) good_end = 12;
    }
    /* a record cut short (the game closed or the console froze while it was written, log 194):
     * the file is cut back to the last whole record, else every record appended after it in later
     * runs was never read again and those programs were translated again at each start */
    if (valid && good_end < data.size()) {
        if (FILE* f = std::fopen(TCachePathFor().c_str(), "wb")) {
            std::fwrite(data.data(), 1, good_end, f);
            std::fclose(f);
        }
        Log("[deko3d] cache de traducao: registro cortado em " + std::to_string(good_end) + " de " + std::to_string(data.size()) +
            " bytes; " + std::to_string(data.size() - good_end) + " bytes descartados");
    }
    if (!valid) {
        g_tcache.clear();
        g_tcache_modules.clear();
        records = 0;
        if (FILE* f = std::fopen(TCachePathFor().c_str(), "wb")) {
            std::fwrite(&TCacheMagic, 4, 1, f);
            std::fwrite(&version, 8, 1, f);
            std::fclose(f);
        }
    }
    g_tcache_file = std::fopen(TCachePathFor().c_str(), "ab");
    OpenAotCache(version);
    Log("[deko3d] cache de traducao: " + std::to_string(records) + " programas, " + std::to_string(g_tcache_modules.size()) +
        " modulos para ler antes" + (valid || data.empty() ? std::string() : " (arquivo de outra versao: recomecado)"));
}

/* Compile thread, before any job: the cached programs' modules into memory */
void PreloadModules() {
    const auto t0 = std::chrono::steady_clock::now();
    size_t bytes = 0, count = 0;
    g_preload_total = uint32_t(g_tcache_modules.size());
    {
        /* the pack's modules in file order: one sequential read, not one open per module */
        std::vector<std::pair<uint32_t, uint64_t>> order;
        {
            std::lock_guard<std::mutex> lock(g_pack_lock);
            for (uint64_t hash : g_tcache_modules)
                if (auto it = g_pack_index.find(hash); it != g_pack_index.end()) order.push_back({it->second.first, hash});
        }
        std::sort(order.begin(), order.end());
        for (const auto& [offset, hash] : order) {
            if (g_async_quit.load()) return;
            std::vector<uint8_t> dksh;
            if (!PackRead(hash, dksh)) continue;
            bytes += dksh.size();
            count++;
            std::lock_guard<std::mutex> lock(g_preloaded_lock);
            g_preloaded.emplace(hash, std::move(dksh));
        }
    }
    for (uint64_t hash : g_tcache_modules) {
        g_preload_done++;
        if (g_async_quit.load()) return;
        {
            std::lock_guard<std::mutex> lock(g_preloaded_lock);
            if (g_preloaded.count(hash)) continue;
        }
        /* a pack made on the PC holds every module there is: no file per module either (as LoadModule). A180: the
         * modules of the console's records missing from a new pack were looked for one by one in dksh/ (thousands
         * of files): 170 modules in 14.8 s at start, the compile queue waiting behind */
        {
            std::lock_guard<std::mutex> lock(g_pack_lock);
            if (g_pack_bin && g_pack_from_pc) continue;
        }
        std::vector<uint8_t> dksh;
        {
            /* outside the lock: LoadModule takes it first */
            FILE* f = std::fopen(ModulePath(hash).c_str(), "rb");
            if (!f) continue;
            std::fseek(f, 0, SEEK_END);
            const long size = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (size > 64 && size < (8 << 20)) {
                dksh.resize(size_t(size));
                if (std::fread(dksh.data(), 1, dksh.size(), f) != dksh.size()) dksh.clear();
            }
            std::fclose(f);
        }
        if (dksh.empty()) continue;
        bytes += dksh.size();
        count++;
        std::lock_guard<std::mutex> lock(g_preloaded_lock);
        g_preloaded.emplace(hash, std::move(dksh));
    }
    Log("[deko3d] cache de traducao: " + std::to_string(count) + " modulos lidos antes (" + std::to_string(bytes >> 10) + " KB) em " +
        std::to_string(MsSince(t0)) + " ms");
}

uint64_t g_first_stale = 0;   /* first programs whose draw asked for another spec once ready */
/* The programs with a compile job out (A203). Their record went to the console's cache (tcache_r2.bin) at their first
 * draw once compiled; a program of a short scene (Hades on Olympus: ready 5-10 s later) was not drawn again, never
 * saved, translated again on every run. Now saved when the job is done (SaveFinishedJobs, each frame): what the
 * console compiles stays compiled. */
std::vector<DkProgram*> g_open_jobs;
uint32_t g_saved_early = 0;
void SaveFinishedJobs() {
    size_t keep = 0;
    for (size_t i = 0; i < g_open_jobs.size(); i++) {
        DkProgram* p = g_open_jobs[i];
        const std::shared_ptr<CompileJob> job = p->job;
        if (!job) continue; /* settled by a draw */
        if (!job->done.load(std::memory_order_acquire)) {
            g_open_jobs[keep++] = p;
            continue;
        }
        /* as Settled: a translation that read other descriptors than its spec is redone at the next draw, not kept */
        if (job->error.empty() && !(job->expected_spec && p->spec != job->expected_spec) && p->saved_job != job.get()) {
            SaveCachedProgram(*p, *job);
            p->saved_job = job.get();
            if (++g_saved_early <= 8 || g_saved_early % 50 == 0)
                Log("[deko3d] programa " + std::to_string(p->number) + " gravado no cache ao ficar pronto, sem esperar um draw (" +
                    std::to_string(g_saved_early) + ")");
        }
    }
    g_open_jobs.resize(keep);
}
uint64_t g_waiting_draws = 0; /* draws skipped waiting for their program (this report) */
bool Settled(DkProgram& p, const Regs& regs) {
    SubTimer timer(SubSettled);
    if (!p.job) return true;
    if (!p.job->done.load(std::memory_order_acquire)) {
        p.job->wanted.store(g_frame + 1, std::memory_order_relaxed);
        g_waiting_draws++;
        return false;
    }
    const std::shared_ptr<CompileJob> job = p.job;
    p.job.reset();
    if (job->expected_spec && job->error.empty() && p.spec != job->expected_spec) {
        /* the descriptors changed before the compile thread read them: redone with this draw's */
        g_variant_retries++;
        if (g_variant_retries <= 8 || g_variant_retries % 50 == 0)
            Log("variante " + std::to_string(p.number) + " traduzida com outros descritores: refeita na thread de GPU (" +
                std::to_string(g_variant_retries) + ")");
        auto redo = std::make_shared<CompileJob>();
        redo->p = &p;
        redo->rect = job->rect;
        redo->queued = std::chrono::steady_clock::now();
        redo->asked = g_frame + 1;
        redo->retries = job->retries + 1;
        if (redo->retries <= 2) {
            /* on the translation thread again, with this draw's registers (log 207: 70-370 ms of
             * the GPU thread each time); a third miss is done here as before */
            redo->regs = std::make_unique<Regs>(regs);
            redo->expected_spec = job->expected_spec;
            /* the second try without the snapshot (a family whose words do not carry over) */
            if (redo->retries < 2 && g_family_first && g_family_first != &p) SnapshotDescriptors(*redo, *g_family_first);
            p.job = redo;
            g_open_jobs.push_back(&p);
            {
                std::lock_guard<std::mutex> lock(g_jobs_lock);
                g_jobs.push_back(redo);
            }
            g_jobs_pending++;
            g_jobs_cv.notify_one();
            return false;
        }
        std::string error, stage;
        bool prepared = false;
        try {
            prepared = PrepareProgram(p, regs, job->rect, redo->src, error, stage);
            if (prepared) LogOwnRecipe(p, regs); /* (A202) */
        } catch (...) {
            error = gow3_shader_last_message();
        }
        if (!prepared) {
            redo->error = error.empty() ? "?" : error;
            redo->stage = stage;
            Finish(p, *redo);
            return true;
        }
        p.job = redo;
        g_open_jobs.push_back(&p);
        {
            std::lock_guard<std::mutex> lock(g_jobs_lock);
            g_jobs.push_back(redo);
        }
        g_jobs_pending++;
        g_jobs_cv.notify_one();
        return false;
    }
    if (job->error.empty()) Rebind(p, regs);
    if (Finish(p, *job)) {
        if (p.saved_job != job.get()) SaveCachedProgram(p, *job), p.saved_job = job.get();
        p.translated = true;
        /* a first program whose translation read other descriptors than this draw's: the draw
         * asks for a variant next (each one a second UAM compile, log 139) */
        if (!job->expected_spec) {
            uint16_t ubo[2];
            const bool stale = ProgramSpec(p.vs, p.ps, p.fetch, regs, ubo) != p.spec;
            if (stale) {
                g_first_stale++;
                if (g_first_stale <= 16 || g_first_stale % 50 == 0)
                    Log("programa " + std::to_string(p.number) + ": descritores diferentes dos da traducao (" +
                        std::to_string(job->wait_ms) + " ms ate traduzir; " + std::to_string(g_first_stale) + " ate agora" +
                        (job->miss_snapshot ? "; com a copia do registro recusado)" : ")"));
            }
            if (job->miss_snapshot) {
                (stale ? g_miss_snap_stale : g_miss_snap_ok)++;
                const uint64_t n = g_miss_snap_ok + g_miss_snap_stale;
                if (n <= 8 || n % 25 == 0)
                    Log("[deko3d] A268: programa " + std::to_string(p.number) + " traduzido com os descritores do draw (copia do registro " +
                        "recusado): " + std::to_string(g_miss_snap_ok) + " com a spec do draw, " + std::to_string(g_miss_snap_stale) +
                        " diferentes, de " + std::to_string(g_miss_snaps) + " copias");
            }
        }
    }
    return true;
}

/* the family (first program and its key) of the last GetProgram, for ValidateVariant */
DkProgram* g_family_first = nullptr;
ProgramKey g_family_key{};

/* A261: a direct-mapped front for g_programs (its tree walk, ProgramKey::operator<, was ~3% of the GPU thread in the
 * fights). Programs are never removed from g_programs, so a slot's pointer stays valid; only found keys are kept. */
DkProgram* FindProgram(const ProgramKey& key) {
    struct Slot {
        ProgramKey key;
        DkProgram* p;
    };
    constexpr unsigned Bits = 12;
    static std::unique_ptr<Slot[]> front(new Slot[size_t(1) << Bits]());
    uint64_t h = key.vs_addr * 0x9E3779B97F4A7C15ull;
    h = (h ^ key.ps_addr ^ (key.rect ? 0x5bd1e995ull : 0)) * 0xFF51AFD7ED558CCDull;
    h = (h ^ key.ps_targets ^ key.spec * 31 ^ key.code) * 0x9E3779B97F4A7C15ull;
    Slot& sl = front[size_t(h >> (64 - Bits))];
    if (g_addr_fronts && sl.p && sl.key.vs_addr == key.vs_addr && sl.key.ps_addr == key.ps_addr && sl.key.rect == key.rect &&
        sl.key.ps_targets == key.ps_targets && sl.key.spec == key.spec && sl.key.code == key.code)
        return sl.p;
    auto it = g_programs.find(key);
    if (it == g_programs.end()) return nullptr;
    sl = {key, it->second.get()};
    return sl.p;
}

/* the pixel stage's output formats in a program's key */
uint64_t PsTargetsOf(const Regs& regs) {
    uint64_t ps_targets = 0;
    for (u32 cb = 0; cb < 8; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!col || !regs.color_target_mask.GetMask(cb)) continue;
        ps_targets ^= (uint64_t(col.GetDataFmt()) << 8 | uint64_t(col.GetNumberFmt()) << 4 |
                       uint64_t(regs.color_export_format.GetFormat(cb))) << (cb * 8);
    }
    return ps_targets;
}

DkProgram* GetProgram(const Regs& regs, uint64_t vs_addr, uint64_t ps_addr, bool rect) {
    g_family_first = nullptr;
    const uint64_t ps_targets = PsTargetsOf(regs);
    ProgramKey key{vs_addr, ps_addr, rect, ps_targets, 0, ShaderCode(vs_addr) ^ ShaderCode(ps_addr) * 31};
    if (DkProgram* found = FindProgram(key)) {
        DkProgram& first = *found;
        g_family_first = &first;
        g_family_key = key;
        if (!Settled(first, regs) || first.failed) return nullptr;
        uint16_t ubo_mask[2];
        const uint64_t spec = ProgramSpec(first.vs, first.ps, first.fetch, regs, ubo_mask);
        if (spec == first.spec) return &first;
        key.spec = spec;
        if (DkProgram* variant = FindProgram(key)) {
            DkProgram& v = *variant;
            return Settled(v, regs) && !v.failed ? &v : nullptr;
        }
        if (first.variants >= 16) return nullptr;
        first.variants++;
        Log("variante do programa VS " + Hex(vs_addr) + " PS " + Hex(ps_addr) + " para outros descritores");
    }
    auto& slot = g_programs[key];
    slot = std::make_unique<DkProgram>();
    DkProgram& p = *slot;
    p.number = unsigned(g_programs.size());
    p.created = std::chrono::steady_clock::now();
    p.vs_code = ShaderCode(vs_addr);
    p.ps_code = ShaderCode(ps_addr);
    p.effect = p.ps_code == Gow3Fx::kParticleDistortion ? EffectParticleDistortion
             : p.ps_code == Gow3Fx::kParticleSoft1      ? EffectParticleSoft
             : p.ps_code == Gow3Fx::kParticleDiffuse1   ? EffectParticleDiffuse
             : p.ps_code == Gow3Fx::kDropShadow         ? EffectDropShadow
                                                        : EffectNone;
    p.ps_targets = ps_targets;
    p.rect = rect;
    p.video = IsVideoPixelShader(ps_addr);
    if (p.video) Log("[VIDEO] programa " + std::to_string(p.number) + " e o das cutscenes (YUV->RGB): desenhado sem teste de profundidade");
    {   /* A254: which game shader each program is (the effects' toggles; the costly passes of the fights) */
        const uint64_t orb = OrbHash(ps_addr);
        if (orb == 0x2bc9925fbe43d0aaull || orb == 0x77d0d9c9be43d0aaull) p.effect = EffectDofBlur; /* 480x270, 240x135 (A255) */
        if (orb == 0x1b4f84d1cc5f5f9eull) p.effect = EffectDofComposite;
        const char* name = orb == 0x107d87f9d56574cfull ? " (motion blur)" : orb == 0xabd418f2b4587d5dull ? " (motion blur, composicao)"
                         : p.effect == EffectDofComposite ? " (depth of field, composicao)" : p.effect == EffectDofBlur ? " (depth of field, desfoque)"
                         : p.effect == EffectParticleDistortion ? " (particulas, distorcao)" : p.effect == EffectParticleSoft ? " (particulas, soft)"
                         : p.effect == EffectParticleDiffuse ? " (particulas, diffuse)" : p.effect == EffectDropShadow ? " (sombra de contato, corrigida)" : "";
        char b[128];
        std::snprintf(b, sizeof(b), "[deko3d] programa %u: PS orb %016llx VS orb %016llx%s", p.number, (unsigned long long)orb,
                      (unsigned long long)OrbHash(vs_addr), name);
        Log(b);
    }
    MissSnapshot miss;
    if (TryCachedProgram(p, regs, &miss)) {
        g_tcache_hits++;
        g_stats.programs++;
        if (g_tcache_hits <= 8 || g_tcache_hits % 50 == 0)
            Log("programa " + std::to_string(p.number) + " do cache de traducao em " + std::to_string(MsSince(p.created)) + " ms (" +
                std::to_string(g_tcache_hits) + " do cache, " + std::to_string(g_tcache_misses) + " traduzidos, " + std::to_string(g_tcache_stale) +
                " registros sem walker recusados, " + std::to_string(g_tcache_empty_records) + " registros vazios ignorados, " +
                std::to_string(g_aot_reads) + " registros AOT lidos, " + std::to_string(g_own_recipes_written) +
                " receitas proprias)");
        return &p;
    }
    g_tcache_misses++;
    char crumb[128];
    std::snprintf(crumb, sizeof(crumb), "criando programa %u: VS 0x%llx PS 0x%llx rect %d", p.number,
                  (unsigned long long)vs_addr, (unsigned long long)ps_addr, int(rect));
    Log(crumb);
    auto job = std::make_shared<CompileJob>();
    job->p = &p;
    job->rect = rect;
    job->queued = p.created;
    job->asked = g_frame + 1;
    if (key.spec && !g_sync_variants) {
        /* a variant: translated on the compile thread like a first program. Its translation
         * reads the descriptors later; a spec that came out different is redone here (Settled).
         * Translated here before, 70-370 ms each on the GPU thread: the stutter of new areas
         * ("programa" phase up to 34.6 ms a frame, log 152) */
        job->regs = std::make_unique<Regs>(regs);
        job->expected_spec = key.spec;
        if (g_family_first && g_family_first != &p) SnapshotDescriptors(*job, *g_family_first);
    } else if (key.spec) {
        /* a variant: translated here, with this draw's descriptors (later draws rewrite them) */
        std::string error, stage;
        bool prepared = false;
        try {
            prepared = PrepareProgram(p, regs, rect, job->src, error, stage);
            if (prepared) LogOwnRecipe(p, regs); /* (A202) */
        } catch (...) {
            error = gow3_shader_last_message();
        }
        if (!prepared) {
            job->error = error.empty() ? "?" : error;
            job->stage = stage;
            Finish(p, *job);
            return nullptr;
        }
        job->translate_ms = MsSince(p.created);
    } else {
        job->regs = std::make_unique<Regs>(regs);
        if (miss.ok) {
            job->flat[0] = std::move(miss.flat[0]);
            job->flat[1] = std::move(miss.flat[1]);
            job->fetch_words = std::move(miss.fetch_words);
            job->snapshot = true;
            job->miss_snapshot = true;
            g_miss_snaps++;
        }
    }
    p.job = job;
    g_open_jobs.push_back(&p);
    {
        std::lock_guard<std::mutex> lock(g_jobs_lock);
        g_jobs.push_back(job);
    }
    g_jobs_pending++;
    g_jobs_cv.notify_one();
    return nullptr;
}

/* The program chosen for a draw checked against the descriptors read again just before binding
 * (log 196: the game still writes a draw's descriptor packet while the GPU thread reads it; in the
 * menu the depth pre-pass took, now and then, the variant of the previous object for Kratos' face
 * and its skin came out with holes). For families with variants only: the stage infos are read
 * again, the specialization taken from them, and the program of that specialization used, its
 * infos holding the same words BindStageBuffers then binds. live_cmd.txt "varcheck 0|1" */
/* 0 off, 1 every draw, 2 one draw in 32 (default since log 216: the memo fixed, the full check cost
 * ~1.5 ms a frame in the menu after a fresh translation cache and corrected nothing) */
int g_variant_check = 2;
uint32_t g_variant_sample = 0;
uint64_t g_variant_checks = 0, g_variant_fixed = 0, g_variant_dropped = 0;
/* the checks and the corrections by the game's lag (0, 1, 2+ submissions queued after the one
 * processed; log 216) */
uint64_t g_varcheck_lag[3] = {}, g_varfix_lag[3] = {};
/* corrections still to report word by word; live_cmd.txt "vardiag N" gives N more */
volatile int g_vardiag_left = 0;

uint64_t SpecOfInfos(DkProgram& p, const Regs& regs) {
    const uint64_t spec = Gow3Common::Specialization(p.vs, p.ps, p.fetch, regs, false);
    const uint16_t ubo[2] = {UboMask(p.vs, AmdGpu::GetParams(regs.vs_program)), UboMask(p.ps, AmdGpu::GetParams(regs.ps_program))};
    return MixSpec(spec, ubo, p.vs, p.ps);
}

void RefreshInfos(DkProgram& p, const Regs& regs) {
    for (Gow3::TranslatedStage* st : {&p.vs, &p.ps}) {
        if (!st->info) continue;
        auto& info = *st->info;
        const auto params = AmdGpu::GetParams(st == &p.vs ? regs.vs_program : regs.ps_program);
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        info.RefreshFlatBuf();
    }
    g_flat_done[0] = {p.vs.info.get(), g_draw_serial};
    g_flat_done[1] = {p.ps.info.get(), g_draw_serial};
}

/* live_cmd.txt "glsl N" (log 216): program N translated again at its next draw, here, and the GLSL
 * UAM gets written to sdmc:/switch/gow3/glsl/top_p<N>_<stage>.glsl (a program from the translation
 * cache keeps no GLSL). One translation on the GPU thread: a stutter of ~0.1-0.4 s. */
bool WriteCaptureFile(const char* path, const void* data, size_t size);
std::mutex g_glsl_req_lock;
std::vector<unsigned> g_glsl_req;
std::atomic<int> g_glsl_requests{0};
void DumpRequestedGlsl(DkProgram& p, const Regs& regs) {
    {
        std::lock_guard<std::mutex> lock(g_glsl_req_lock);
        auto it = std::find(g_glsl_req.begin(), g_glsl_req.end(), p.number);
        if (it == g_glsl_req.end()) return;
        g_glsl_req.erase(it);
        g_glsl_requests = int(g_glsl_req.size());
    }
    DkProgram tmp;
    tmp.number = p.number;
    tmp.rect = p.rect;
    std::string src[StageCount], error, stage;
    bool ok = false;
    try {
        ok = PrepareProgram(tmp, regs, p.rect, src, error, stage);
    } catch (...) {
        error = gow3_shader_last_message();
    }
    if (!ok) {
        Log("[deko3d] GLSL do programa " + std::to_string(p.number) + ": a traducao falhou (" + stage + ": " + error.substr(0, 200) + ")");
        return;
    }
    mkdir("sdmc:/switch/gow3/glsl", 0777);
    static const char* names[StageCount] = {"vs", "gs", "ps"};
    std::string sizes;
    for (int st = 0; st < StageCount; st++) {
        if (src[st].empty()) continue;
        char path[96];
        std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/top_p%u_%s.glsl", p.number, names[st]);
        WriteCaptureFile(path, src[st].data(), src[st].size());
        sizes += std::string(" ") + names[st] + " " + std::to_string(src[st].size());
    }
    char mods[160];
    std::snprintf(mods, sizeof(mods), "; regs VS %u PS %u%s; modulos VS %016llx PS %016llx", p.gprs[StageVs], p.gprs[StagePs],
                  p.scratch[StagePs] ? " (PS com derrame)" : "", (unsigned long long)p.module[StageVs], (unsigned long long)p.module[StagePs]);
    Log("[deko3d] GLSL do programa " + std::to_string(p.number) + " gravado (bytes:" + sizes + ")" + mods);
}

extern "C" void gow3_dk_request_glsl(int number) {
    std::lock_guard<std::mutex> lock(g_glsl_req_lock);
    if (number > 0 && std::find(g_glsl_req.begin(), g_glsl_req.end(), unsigned(number)) == g_glsl_req.end()) g_glsl_req.push_back(unsigned(number));
    g_glsl_requests = int(g_glsl_req.size());
}

DkProgram* ValidateVariant(DkProgram* p, const Regs& regs) {
    DkProgram* first = g_family_first;
    if (!g_variant_check || !first || !first->variants || !p->vs.info || !p->ps.info) return p;
    if (g_variant_check == 2 && (++g_variant_sample & 31)) return p;
    g_variant_checks++;
    const int lag = gpu_sync_lag();
    const int lag_bin = lag <= 0 ? 0 : lag == 1 ? 1 : 2;
    g_varcheck_lag[lag_bin]++;
    /* the words GetProgram's walk read for this draw, kept while there are corrections left to
     * report: which guest words changed under the GPU thread, and where they are (log 216) */
    std::vector<uint32_t> before[2];
    if (g_vardiag_left > 0)
        for (int s = 0; s < 2; s++)
            if (g_flat_done[s].serial == g_draw_serial && g_flat_done[s].info)
                before[s] = static_cast<const Shader::Info*>(g_flat_done[s].info)->flattened_ud_buf;
    RefreshInfos(*p, regs);
    const uint64_t now = SpecOfInfos(*p, regs);
    if (now == p->spec) return p;
    g_varfix_lag[lag_bin]++;
    if (g_vardiag_left > 0 && (!before[0].empty() || !before[1].empty())) {
        g_vardiag_left--;
        std::string line = "[deko3d] variante: palavras que mudaram entre as leituras (frame " + std::to_string(g_frame) + ", draw serial " +
                           std::to_string(g_draw_serial) + "):";
        int changed = 0;
        for (int s = 0; s < 2; s++) {
            Gow3::TranslatedStage& st = s ? p->ps : p->vs;
            if (before[s].empty() || !st.info) continue;
            const auto& info = *st.info;
            const auto& after = info.flattened_ud_buf;
            if (after.size() != before[s].size()) {
                line += std::string(s ? " PS" : " VS") + " tamanhos diferentes";
                continue;
            }
            std::vector<uint32_t> flat(after.size() > 16 ? after.size() : 16);
            std::vector<uint64_t> src(flat.size());
            std::memcpy(flat.data(), info.user_data.data(), info.user_data.size_bytes());
            if (info.srt_info.walker_func)
                Shader::SrtWalkerTrace(info.srt_info.walker_func.code, info.user_data.data(), flat.data(), src.data(), flat.size());
            for (size_t i = 0; i < after.size() && line.size() < 1400; i++) {
                if (after[i] == before[s][i]) continue;
                changed++;
                char b[200];
                uint64_t mi[5] = {};
                if (i < src.size() && src[i]) gow3_query_memory(src[i], mi);
                std::snprintf(b, sizeof(b), " %s[%zu]@0x%llx (regiao 0x%llx+0x%llx tipo %u) %08x->%08x, 3a leitura %08x", s ? "PS" : "VS", i,
                              (unsigned long long)(i < src.size() ? src[i] : 0), (unsigned long long)mi[3],
                              (unsigned long long)(i < src.size() && src[i] >= mi[3] ? src[i] - mi[3] : 0), unsigned(mi[1]), before[s][i], after[i],
                              i < flat.size() ? flat[i] : 0u);
                line += b;
            }
        }
        if (!changed) line += " nenhuma (a especializacao mudou pelos infos da variante)";
        Log(line);
    }
    DkProgram* q = nullptr;
    if (now == first->spec) {
        q = first;
    } else {
        ProgramKey key = g_family_key;
        key.spec = now;
        auto it = g_programs.find(key);
        if (it != g_programs.end()) q = it->second.get();
    }
    static int logs;
    if (logs < 40) {
        logs++;
        char b[200], sync[420];
        std::snprintf(b, sizeof(b), "[deko3d] variante corrigida no frame %llu, draw serial %llu: programa %u escolhido, os descritores relidos sao do %s",
                      (unsigned long long)g_frame, (unsigned long long)g_draw_serial, p->number,
                      q ? ("programa " + std::to_string(q->number)).c_str() : "(nenhum programa: draw pulado)");
        gpu_sync_info(sync, sizeof(sync));
        Log(std::string(b) + "; " + sync);
    }
    if (!q || q->failed || q->job) {
        g_variant_dropped++;
        return nullptr;
    }
    RefreshInfos(*q, regs);
    g_variant_fixed++;
    return q;
}

/* --------------------------------------------------------------------------------------------
 * Fixed-function state
 * ------------------------------------------------------------------------------------------ */

DkBlendFactor BlendFactorDk(AmdGpu::BlendControl::BlendFactor f) {
    using F = AmdGpu::BlendControl::BlendFactor;
    switch (f) {
    case F::Zero: return DkBlendFactor_Zero;
    case F::One: return DkBlendFactor_One;
    case F::SrcColor: return DkBlendFactor_SrcColor;
    case F::OneMinusSrcColor: return DkBlendFactor_InvSrcColor;
    case F::SrcAlpha: return DkBlendFactor_SrcAlpha;
    case F::OneMinusSrcAlpha: return DkBlendFactor_InvSrcAlpha;
    case F::DstAlpha: return DkBlendFactor_DstAlpha;
    case F::OneMinusDstAlpha: return DkBlendFactor_InvDstAlpha;
    case F::DstColor: return DkBlendFactor_DstColor;
    case F::OneMinusDstColor: return DkBlendFactor_InvDstColor;
    case F::SrcAlphaSaturate: return DkBlendFactor_SrcAlphaSaturate;
    case F::ConstantColor: return DkBlendFactor_ConstColor;
    case F::OneMinusConstantColor: return DkBlendFactor_InvConstColor;
    case F::Src1Color: return DkBlendFactor_Src1Color;
    case F::InvSrc1Color: return DkBlendFactor_InvSrc1Color;
    case F::Src1Alpha: return DkBlendFactor_Src1Alpha;
    case F::InvSrc1Alpha: return DkBlendFactor_InvSrc1Alpha;
    case F::ConstantAlpha: return DkBlendFactor_ConstAlpha;
    case F::OneMinusConstantAlpha: return DkBlendFactor_InvConstAlpha;
    default: return DkBlendFactor_One;
    }
}

DkBlendOp BlendOpDk(AmdGpu::BlendControl::BlendFunc f) {
    using F = AmdGpu::BlendControl::BlendFunc;
    switch (f) {
    case F::Subtract: return DkBlendOp_Sub;
    case F::Min: return DkBlendOp_Min;
    case F::Max: return DkBlendOp_Max;
    case F::ReverseSubtract: return DkBlendOp_RevSub;
    default: return DkBlendOp_Add;
    }
}

/* Viewport of the draw. The device has the upper-left origin; the GL renderer's lower-left draws
 * get a negated y through the viewport swizzle. Depth: the device clips z to -w..w and maps
 * z/w to (near + far) / 2 + (far - near) / 2 * z/w, so near = zoffset - zscale and far =
 * zoffset + zscale give the PS4's zoffset + zscale * z/w for both of its clip spaces (as the GL
 * renderer's glDepthRange). With the 0..1 range of before (dk_depth_01), the -w..w draws
 * (the menu's) were depth clamped: every z/w below 0 came out as zoffset, so the eyes and teeth
 * tied with the skin over them and the last drawn won (log 103). Returns, as the GL renderer,
 * whether the winding seen is mirrored relative to the PS4. */
bool ApplyViewport(const Regs& regs, bool& depth_clamp) {
    DkViewport vp;
    DkViewportSwizzle sw{DkSwizzle_PositiveX, DkSwizzle_PositiveY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW};
    bool flipped;
    depth_clamp = false;
    if (regs.IsClipDisabled()) {
        /* positions are window coordinates: the shader maps the 16K hardware window to NDC */
        vp = {0.f, 0.f, 16384.f * g_draw_scale, 16384.f * g_draw_scale, g_depth_01 ? 0.f : -1.f, 1.f};
        sw.y = DkSwizzle_NegativeY;
        flipped = !g_flip_winding;
    } else {
        const auto& v = regs.viewports[0];
        const auto& ctl = regs.viewport_control;
        const float xoffset = ctl.xoffset_enable ? v.xoffset : 0.f, xscale = ctl.xscale_enable ? v.xscale : 1.f;
        const float yoffset = ctl.yoffset_enable ? v.yoffset : 0.f, yscale = ctl.yscale_enable ? v.yscale : 1.f;
        const float zoffset = ctl.zoffset_enable ? v.zoffset : 0.f, zscale = ctl.zscale_enable ? v.zscale : 1.f;
        float x = xoffset - std::abs(xscale), w = std::abs(xscale) * 2.f;
        float y = yoffset - yscale, h = yscale * 2.f;
        const bool flip = h < 0.f;
        if (flip) {
            y += h;
            h = -h;
        }
        if (!flip) sw.y = DkSwizzle_NegativeY;
        const float sc = g_draw_scale;
        if (g_depth_01) {
            vp = {x * sc, y * sc, w * sc, h * sc, zoffset, zoffset + zscale};
            depth_clamp = !regs.clipper_control.ZclipEnable() || regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        } else {
            vp = {x * sc, y * sc, w * sc, h * sc, zoffset - zscale, zoffset + zscale};
            depth_clamp = !regs.clipper_control.ZclipEnable();
        }
        flipped = flip == g_flip_winding;
    }
    dkCmdBufSetViewports(g_cmd, 0, &vp, 1);
    dkCmdBufSetViewportSwizzles(g_cmd, 0, &sw, 1);
    return flipped;
}

void ApplyState(const Regs& regs, const bool color[4], bool depth_bound, bool flipped, bool depth_clamp) {
    DkColorState cs;
    dkColorStateDefaults(&cs);
    DkColorWriteState cw;
    dkColorWriteStateDefaults(&cw);
    DkBlendState blend[4];
    for (u32 i = 0; i < 4; i++) {
        /* the mask names the shader's components, which the translated PS stores in memory
         * order (export.cpp: memory channel c = component Map(c)): reordered the same way. A
         * BGRA mask target written only in blue had it in red, and the menu's text, faded by
         * that mask, never showed (log 106). */
        uint32_t mask = 0;
        if (color[i]) {
            const uint32_t logical = regs.color_target_mask.GetMask(i);
            const AmdGpu::CompMapping sw = regs.color_buffers[i].Swizzle();
            for (uint32_t c = 0; c < 4; c++) mask |= ((logical >> sw.Map(c)) & 1u) << c;
        }
        dkColorWriteStateSetMask(&cw, i, mask);
        dkBlendStateDefaults(&blend[i]);
        const auto& b = regs.blend_control[i];
        if (!color[i] || !b.enable) continue;
        dkColorStateSetBlendEnable(&cs, i, true);
        const auto asrc = b.separate_alpha_blend ? b.alpha_src_factor : b.color_src_factor;
        const auto adst = b.separate_alpha_blend ? b.alpha_dst_factor : b.color_dst_factor;
        const auto afn = b.separate_alpha_blend ? b.alpha_func : b.color_func;
        dkBlendStateSetFactors(&blend[i], BlendFactorDk(b.color_src_factor), BlendFactorDk(b.color_dst_factor),
                               BlendFactorDk(asrc), BlendFactorDk(adst));
        dkBlendStateSetOps(&blend[i], BlendOpDk(b.color_func), BlendOpDk(afn));
    }
    dkCmdBufBindColorState(g_cmd, &cs);
    dkCmdBufBindColorWriteState(g_cmd, &cw);
    dkCmdBufBindBlendStates(g_cmd, 0, blend, 4);
    dkCmdBufSetBlendConst(g_cmd, regs.blend_constants[0], regs.blend_constants[1], regs.blend_constants[2],
                          regs.blend_constants[3]);

    DkDepthStencilState ds;
    dkDepthStencilStateDefaults(&ds);
    const auto& dc = regs.depth_control;
    bool equal_pass = false;
    if (depth_bound && dc.depth_enable && !g_no_depth) {
        /* EQUAL against a depth pre-pass without depth writes: LEQUAL (see the GL renderer),
         * pulled toward the camera (g_equal_bias): the main pass's vertex shader is another
         * translation than the pre-pass's and may land a hair behind it. In the arena (log 141)
         * nearly all of it failed: the last frames stayed on screen ("trails", black at the gate) */
        equal_pass = u32(dc.depth_func) == 2 && !dc.depth_write_enable;
        const u32 func = equal_pass ? 3u : u32(dc.depth_func);
        ds.depthTestEnable = true;
        ds.depthWriteEnable = dc.depth_write_enable;
        if (dc.depth_write_enable && regs.depth_render_control.depth_clear_enable && g_clear_draw_keeps_depth) {
            ds.depthWriteEnable = false; /* the clear value stays (ApplyClears) */
            g_clear_draw_depth_draws++;
        }
        ds.depthCompareOp = DkCompareOp(1 + func);
    } else {
        ds.depthTestEnable = false;
        ds.depthWriteEnable = false;
    }
    ds.stencilTestEnable = false;
    dkCmdBufBindDepthStencilState(g_cmd, &ds);

    DkRasterizerState rs;
    dkRasterizerStateDefaults(&rs);
    const auto& pc = regs.polygon_control;
    rs.cullMode = DkFace_None;
    const bool face_cw = pc.front_face == AmdGpu::FrontFace::Clockwise;
    const bool skip_cull = g_no_cull || (g_nocull_front && pc.cull_front) || (g_nocull_cw && face_cw) ||
                           (g_nocull_flip && flipped) || (g_nocull_noflip && !flipped);
    bool cw_front = face_cw != flipped;
    bool cull_front = pc.cull_front, cull_back = pc.cull_back;
    if (!cw_front && g_cull_swap) {
        cw_front = true;
        std::swap(cull_front, cull_back);
    }
    const bool ccw_unculled = !cw_front && g_nocull_ccw;
    if (!skip_cull && !ccw_unculled && regs.primitive_type != AmdGpu::PrimitiveType::RectList && (cull_front || cull_back))
        rs.cullMode = cull_front && cull_back ? DkFace_FrontAndBack : cull_front ? DkFace_Front : DkFace_Back;
    rs.frontFace = cw_front ? DkFrontFace_CW : DkFrontFace_CCW;
    rs.depthClampEnable = depth_clamp;
    const bool bias = equal_pass && (g_equal_bias != 0.f || g_equal_slope != 0.f);
    if (bias) rs.depthBiasEnableMask = 7; /* points, lines, fill */
    dkCmdBufBindRasterizerState(g_cmd, &rs);
    {
        const int want = equal_pass && g_far_cut != 0.f ? 1 : 0;
        if (want != g_bounds_state) {
            if (want) dkCmdBufSetDepthBounds(g_cmd, true, g_far_cut > 0.f ? 0.f : -g_far_cut, g_far_cut > 0.f ? g_far_cut : 1.f);
            else dkCmdBufSetDepthBounds(g_cmd, false, 0.f, 1.f);
            g_bounds_state = want;
        }
    }
    if (bias) {
        /* toward the camera (a negative bias: away), the slope factor the same way */
        const float dir = g_equal_bias < 0.f ? 1.f : -1.f;
        dkCmdBufSetDepthBias(g_cmd, -g_equal_bias, 0.f, dir * g_equal_slope);
        g_equal_bias_draws++;
    }
}

DkPrimitive PrimitiveDk(AmdGpu::PrimitiveType t, bool& supported) {
    using P = AmdGpu::PrimitiveType;
    supported = true;
    switch (t) {
    case P::PointList: return DkPrimitive_Points;
    case P::LineList: return DkPrimitive_Lines;
    case P::LineStrip: return DkPrimitive_LineStrip;
    case P::TriangleList:
    case P::RectList: return DkPrimitive_Triangles;
    case P::TriangleFan: return DkPrimitive_TriangleFan;
    case P::TriangleStrip: return DkPrimitive_TriangleStrip;
    default: supported = false; return DkPrimitive_Triangles;
    }
}

/* --------------------------------------------------------------------------------------------
 * Per stage: user data and buffers (shadPS4's BindBuffers), textures, the Gow3Draw block
 * ------------------------------------------------------------------------------------------ */
constexpr uint32_t MaxBufferBytes = 1u << 20;

/* UBOs updated inline (dkCmdBufPushConstants) at every draw: PushData at binding 0 and the
 * Gow3Draw block at binding 1, per stage (vertex, pixel) */
DkMemBlock g_ubo_mem = nullptr;
DkGpuAddr g_push_ubo[2] = {}, g_draw_ubo[2] = {};
constexpr uint32_t PushUboSize = 256;

/* dk_debug: the storage buffers bound for the draw being recorded (vertex, pixel) */
std::vector<DkBufExtents> g_bound_ssbos[2];

/* live_cmd.txt "ubodiag N K": the first 64 words of each buffer of program N, in its next K draws
 * (session 217: the light counts of Hades' lit VS, its loops guarded at 4096) */
unsigned g_ubo_diag_prog = 0, g_bind_prog_number = 0;
int g_ubo_diag_left = 0;
extern "C" void gow3_dk_set_ubo_diag(int prog, int draws) { g_ubo_diag_prog = unsigned(prog); g_ubo_diag_left = draws; }

/* live_cmd.txt "eqlights 0|1" (session 218, experiment): the light counts of the lit VS zeroed in the
 * uploaded copy (no per-vertex light loop runs). Recognized by their layout in the VS block (Hades,
 * program 432: words 36/40/44 = 8, 19, 23, each vec4 the list shifted by one: data[9] = (8,19,23,-),
 * data[10] = (19,23,-,-), data[11] = (23,-,-,-)) */
bool g_eq_lights_off = false;
uint64_t g_eq_lights_cut = 0;
bool IsLightCounts(const uint32_t* w, uint32_t bytes) {
    if (bytes < 48 * 4) return false;
    const uint32_t a = w[36], b = w[40], c = w[44];
    return c && c <= 256 && a <= b && b <= c && w[37] == b && w[38] == c && w[41] == c;
}

/* Lights per object (session 218, plan A). The lit VS loops over the lights of a constant buffer
 * (48 bytes each: position xyz, w = 1/range) in 5 loops, [0,c1) [c1,c2) [0,c1) [c1,c2) [c2,c3),
 * c1/c2/c3 the counts block's words 36/40/44. Every loop multiplies its light's term by
 * (1 + cos(pi * clamp(w * distance)))^2 / 4, zero from w * distance >= 1: a light whose range does
 * not reach the object adds nothing. For a program whose VS passed Gow3LightCull::CheckShader
 * (translated again on the translation thread), each rigid draw gets copies of the block and of the
 * light buffer with only the lights within reach of the object's box (attr0 over the draw's
 * vertices, taken to the world by the block's columns data[0..3]), in their order: the same
 * result (Hades' vista: 38 -> 22 loop iterations a vertex, measured by A166).
 * live_cmd.txt "lightcull 0|1"; sdmc:/switch/gow3/dk_no_lightcull starts with it off. */
struct LightCullDraw {
    const uint32_t* block = nullptr; /* the counts block found in the VS buffers (IsLightCounts) */
    uint64_t pos_base = 0;           /* attr0 (BindVertexInputs) */
    uint32_t pos_stride = 0;
    DkVtxAttribSize pos_size = DkVtxAttribSize(0);
    DkVtxAttribType pos_type = DkVtxAttribType_None;
};
LightCullDraw g_lc;
/* the VS buffers of the draw being recorded (BindStageBuffers), as read from guest memory */
constexpr uint32_t LcMaxBuffers = 16;
const uint32_t* g_vs_buf_data[LcMaxBuffers];
uint32_t g_vs_buf_bytes[LcMaxBuffers];
bool g_vs_buf_ubo[LcMaxBuffers];
uint32_t g_vs_buf_count = 0;
int g_lc_inflight = 0; /* g_light_cull: with the light flags (ReadLightFlags) */
uint32_t g_lc_prog_ok = 0, g_lc_prog_refused = 0;
struct LightCullStats {
    uint64_t draws = 0, cut = 0, unverified = 0, skinned = 0, instanced = 0, nobox = 0, upfail = 0;
    double invocations = 0, old_iter = 0, new_iter = 0, old_lights = 0, new_lights = 0;
} g_lcs;
struct BoxKey {
    uint64_t base;
    uint32_t stride, count, fmt;
    bool operator==(const BoxKey& o) const { return base == o.base && stride == o.stride && count == o.count && fmt == o.fmt; }
};
struct BoxKeyHash {
    size_t operator()(const BoxKey& k) const {
        return size_t((k.base * 0x9E3779B97F4A7C15ull) ^ k.stride ^ (uint64_t(k.count) << 24) ^ (uint64_t(k.fmt) << 48));
    }
};
struct ObjBox {
    float lo[3], hi[3];
    uint64_t sample;  /* 8 vertices spread over the range: a mesh rewritten in place is boxed again */
    uint64_t checked; /* the frame the sample was last compared (every 8 frames: scattered reads, ~1 us) */
    bool ok;
};
std::unordered_map<BoxKey, ObjBox, BoxKeyHash> g_boxes;
/* direct-mapped in front of g_boxes (A197: its lookups were 1.2% of the GPU thread at the Hades view); element
 * addresses are stable until an erase or clear, which bump the generation */
struct BoxFront {
    BoxKey key;
    ObjBox* box;
    uint32_t gen;
};
constexpr unsigned BoxFrontBits = 14;
std::unique_ptr<BoxFront[]> g_box_front(new BoxFront[size_t(1) << BoxFrontBits]());
uint32_t g_box_front_gen = 1;
BoxFront& BoxFrontOf(const BoxKey& k) { return g_box_front[size_t((BoxKeyHash()(k) * 0x9E3779B97F4A7C15ull) >> (64 - BoxFrontBits))]; }

float HalfToFloat(uint16_t h); /* below (readbacks) */

/* attr0.xyz of one vertex as the vertex fetch converts it; false for formats not handled */
bool DecodePosition(const uint8_t* at, DkVtxAttribSize size, DkVtxAttribType type, float out[3]) {
    out[0] = out[1] = out[2] = 0.f;
    if (size == DkVtxAttribSize_2x32 || size == DkVtxAttribSize_3x32 || size == DkVtxAttribSize_4x32) {
        if (type != DkVtxAttribType_Float) return false;
        std::memcpy(out, at, size == DkVtxAttribSize_2x32 ? 8 : 12);
        return true;
    }
    if (size == DkVtxAttribSize_2x16 || size == DkVtxAttribSize_3x16 || size == DkVtxAttribSize_4x16) {
        const int n = size == DkVtxAttribSize_2x16 ? 2 : 3;
        uint16_t h[3] = {};
        std::memcpy(h, at, size_t(n) * 2);
        for (int i = 0; i < n; i++) {
            switch (type) {
            case DkVtxAttribType_Float: out[i] = HalfToFloat(h[i]); break;
            case DkVtxAttribType_Snorm: out[i] = std::max(-1.f, float(int16_t(h[i])) / 32767.f); break;
            case DkVtxAttribType_Unorm: out[i] = float(h[i]) / 65535.f; break;
            case DkVtxAttribType_Sscaled: out[i] = float(int16_t(h[i])); break;
            case DkVtxAttribType_Uscaled: out[i] = float(h[i]); break;
            default: return false;
            }
        }
        return true;
    }
    return false;
}

uint64_t BoxSample(uint64_t first, uint32_t stride, uint32_t count) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t k = 0; k < 8; k++) {
        const uint64_t i = count > 1 ? k * (count - 1) / 7 : 0;
        uint32_t v[3];
        std::memcpy(v, reinterpret_cast<const void*>(uintptr_t(first + i * stride)), 12);
        for (uint32_t x : v) h = (h ^ x) * 1099511628211ull;
    }
    return h;
}

/* The box of attr0 over `count` vertices from `first`, kept per stream range */
const ObjBox* ObjectBox(uint64_t first, uint32_t stride, uint32_t count, DkVtxAttribSize size, DkVtxAttribType type) {
    const uint64_t bytes = uint64_t(count ? count - 1 : 0) * stride + 16;
    if (!count || !stride || count > (1u << 20) || bytes >= (64u << 20)) return nullptr;
    const BoxKey key{first, stride, count, uint32_t(size) | uint32_t(type) << 8};
    BoxFront& front = BoxFrontOf(key);
    ObjBox* known = front.gen == g_box_front_gen && front.box && front.key == key ? front.box : nullptr;
    if (!known) {
        auto it = g_boxes.find(key);
        if (it != g_boxes.end()) known = &it->second, front = BoxFront{key, known, g_box_front_gen};
    }
    /* checked lately: no read of guest memory, so no readability check either (A197) */
    if (known && g_frame - known->checked < 8) return known->ok ? known : nullptr;
    if (!Gow3Common::GuestReadable(first, uint32_t(bytes))) return nullptr;
    const uint64_t sample = BoxSample(first, stride, count);
    if (known && known->sample == sample) {
        known->checked = g_frame;
        return known->ok ? known : nullptr;
    }
    if (g_boxes.size() > 40000) g_boxes.clear(), g_box_front_gen++;
    ObjBox b{};
    b.sample = sample;
    b.checked = g_frame;
    b.ok = true;
    for (int j = 0; j < 3; j++) b.lo[j] = INFINITY, b.hi[j] = -INFINITY;
    for (uint32_t i = 0; i < count && b.ok; i++) {
        float v[3];
        if (!DecodePosition(reinterpret_cast<const uint8_t*>(uintptr_t(first + uint64_t(i) * stride)), size, type, v)) {
            b.ok = false;
            break;
        }
        for (int j = 0; j < 3; j++) {
            if (!std::isfinite(v[j])) b.ok = false;
            b.lo[j] = std::min(b.lo[j], v[j]);
            b.hi[j] = std::max(b.hi[j], v[j]);
        }
    }
    ObjBox& slot = g_boxes[key];
    slot = b;
    return b.ok ? &slot : nullptr;
}

/* A282: the checks kept on the SD card by the VS's module hash (CheckShader and FastLoops read only the VS's
 * GLSL, which that hash names): a program checked in an earlier session takes its result at its first draw,
 * no translation again. 2026-12-07 (Bas510): 823 checks of 100-1400 ms in one session, 297 s of the
 * translation thread, whose mallocs held the malloc lock against the GPU thread's (16% of it waiting) */
struct LcSaved {
    uint64_t fast = 0; /* the faster VS's module (0: none) */
    int8_t state = 0;  /* 2 accepted, -1 refused */
    int8_t block = -1, lights = -1;
    int32_t flag = -1;
};
struct LcRecord {
    uint64_t vs, fast;
    int8_t state, block, lights, pad;
    int32_t flag;
};
static_assert(sizeof(LcRecord) == 24, "luzes_verificadas.bin records");
std::unordered_map<uint64_t, LcSaved> g_lc_saved; /* the GPU thread's */
FILE* g_lc_saved_file = nullptr;
bool g_lc_saved_loaded = false;
uint64_t g_lc_saved_hits = 0, g_lc_saved_new = 0, g_lc_saved_lost = 0;
std::string LcSavedPath = "sdmc:/switch/gow3/luzes_verificadas.bin";

void LcSavedLoad() {
    g_lc_saved_loaded = true;
    LcSavedPath = "sdmc:/switch/gow3/" + LightSavedName(); /* A346 */
    if (FILE* f = std::fopen(LcSavedPath.c_str(), "rb")) {
        char head[4] = {};
        uint32_t version = 0;
        if (std::fread(head, 1, 4, f) == 4 && !std::memcmp(head, "LCV1", 4) && std::fread(&version, 4, 1, f) == 1 &&
            version == Gow3LightCull::kCacheVersion) {
            LcRecord r;
            while (std::fread(&r, sizeof(r), 1, f) == 1)
                if (r.vs && (r.state == 2 || r.state == -1)) g_lc_saved[r.vs] = {r.fast, r.state, r.block, r.lights, r.flag};
        }
        std::fclose(f);
    }
    /* missing, another version or empty: a new file */
    const bool fresh = g_lc_saved.empty();
    g_lc_saved_file = std::fopen(LcSavedPath.c_str(), fresh ? "wb" : "ab");
    if (g_lc_saved_file && fresh) {
        const uint32_t version = Gow3LightCull::kCacheVersion;
        std::fwrite("LCV1", 1, 4, g_lc_saved_file);
        std::fwrite(&version, 4, 1, g_lc_saved_file);
        std::fflush(g_lc_saved_file);
    }
    Log("[deko3d] luzes por objeto: " + std::to_string(g_lc_saved.size()) + " verificacoes lidas do SD (" + LcSavedPath.substr(LcSavedPath.rfind('/') + 1) + ")");
}

void LcSavedPut(uint64_t vs, const LcSaved& s) {
    if (!vs || !g_lc_saved_file) return;
    const auto known = g_lc_saved.find(vs);
    if (known != g_lc_saved.end() && known->second.fast == s.fast && known->second.state == s.state) return;
    g_lc_saved[vs] = s;
    const LcRecord r{vs, s.fast, s.state, s.block, s.lights, 0, s.flag};
    gpu_sd_write(g_lc_saved_file, &r, sizeof(r), 1);
    g_lc_saved_new++;
}

void QueueFastVs(DkProgram& p, std::string src, uint64_t hash, uint64_t save_vs = 0, const LcSaved* save = nullptr) {
    auto fj = std::make_shared<FastVsJob>();
    fj->src = std::move(src);
    fj->hash = hash;
    if (save_vs && save) {
        fj->save_vs = save_vs, fj->save_fast = save->fast;
        fj->save_block = save->block, fj->save_lights = save->lights, fj->save_flag = save->flag;
    }
    p.fast_job = fj;
    {
        std::lock_guard<std::mutex> lock(g_uam_jobs_lock);
        g_fast_jobs.push_back(fj);
    }
    g_uam_jobs_cv.notify_one();
    g_fast_queued++;
}

/* The saved check of p's VS taken (true), or none */
bool LcSavedApply(DkProgram& p) {
    if (!g_lc_saved_loaded) LcSavedLoad();
    if (p.lc_no_saved) return false;
    const uint64_t vs = p.module[StageVs];
    auto it = vs ? g_lc_saved.find(vs) : g_lc_saved.end();
    if (it == g_lc_saved.end()) return false;
    const LcSaved& s = it->second;
    g_lc_saved_hits++;
    if (s.state != 2) {
        p.lc_state = -1;
        g_lc_prog_refused++;
        return true;
    }
    p.lc_state = 2;
    p.lc_block = s.block;
    p.lc_lights = s.lights;
    p.lc_flag = s.flag;
    g_lc_prog_ok++;
    if (g_fast_lights_make && s.fast && !p.fast_job && !p.has_fast) QueueFastVs(p, std::string(), s.fast);
    return true;
}

/* The program being checked (one at a time; programs are never freed): its result taken at any
 * later draw, not only one of its own (A167 waited for the program to be drawn again: 1 checked) */
DkProgram* g_lc_pending = nullptr;

void LightCullCollect() {
    if (!g_lc_pending) return;
    DkProgram& p = *g_lc_pending;
    if (p.lc_state == 1 && p.lc_job && p.lc_job->done.load(std::memory_order_acquire)) {
        g_lc_pending = nullptr;
        LightCullJob& j = *p.lc_job;
        g_lc_inflight--;
        const Gow3LightCull::Check& c = j.check;
        char b[360];
        if (j.spec != p.spec && ++p.lc_tries < 4) {
            p.lc_state = 0;
            p.lc_retry_frame = g_frame + 30;
            std::snprintf(b, sizeof(b), "[deko3d] luzes por objeto: programa %u saiu com outra especializacao na verificacao (%s); de novo depois",
                          p.number, j.snapshot ? "com a copia dos descritores" : "sem a copia");
        } else if (c.ok && j.spec == p.spec && c.block_binding >= int(UboFirstBinding) && c.lights_binding >= int(UboFirstBinding) &&
            c.block_binding != c.lights_binding) {
            p.lc_state = 2;
            p.lc_block = c.block_binding - int(UboFirstBinding);
            p.lc_lights = c.lights_binding - int(UboFirstBinding);
            p.lc_flag = c.flag_word;
            g_lc_prog_ok++;
            std::snprintf(b, sizeof(b), "[deko3d] luzes por objeto: programa %u aceito (bloco vs%d, luzes vs%d, seletor na palavra %d; %d ms)",
                          p.number, p.lc_block, p.lc_lights, p.lc_flag, j.ms);
            /* A277: its faster VS, only when the checked GLSL is the program's own VS (same module hash) */
            const bool own_vs = j.vs_hash && j.vs_hash == p.module[StageVs];
            /* A282: kept by that hash, the faster VS by its module's (BuildModule saves it on the SD card) */
            const LcSaved rec{j.fast_vs.empty() ? 0 : SourceHash(j.fast_vs, StageVs), 2, int8_t(p.lc_block), int8_t(p.lc_lights), p.lc_flag};
            const bool make_fast = g_fast_lights_make && !j.fast_vs.empty() && own_vs && !p.fast_job && !p.has_fast;
            if (own_vs && !make_fast) LcSavedPut(j.vs_hash, rec); /* with a faster VS to make: once it is compiled */
            if (make_fast) {
                QueueFastVs(p, std::move(j.fast_vs), 0, j.vs_hash, &rec);
            } else if (g_fast_lights_make && !j.fast_vs.empty()) {
                if (g_fast_other_hash++ < 8) {
                    char h[200];
                    std::snprintf(h, sizeof(h), "[deko3d] luzes rapidas: programa %u sem VS rapido (GLSL verificado %016llx, modulo do programa %016llx)",
                                  p.number, (unsigned long long)j.vs_hash, (unsigned long long)p.module[StageVs]);
                    Log(h);
                }
            } else if (g_fast_lights_make && g_fast_refused++ < 8) {
                Log("[deko3d] luzes rapidas: programa " + std::to_string(p.number) + " sem VS rapido: " + j.fast_why);
            }
        } else {
            p.lc_state = -1;
            g_lc_prog_refused++;
            std::snprintf(b, sizeof(b), "[deko3d] luzes por objeto: programa %u recusado: %s%s (lacos %016llx %016llx %016llx %016llx %016llx; %d ms)",
                          p.number, j.spec != p.spec ? "outra especializacao; " : "", c.why.c_str(), (unsigned long long)c.loop_hash[0], (unsigned long long)c.loop_hash[1],
                          (unsigned long long)c.loop_hash[2], (unsigned long long)c.loop_hash[3], (unsigned long long)c.loop_hash[4], j.ms);
        }
        Log(b);
        p.lc_job.reset();
    }
}

/* Pre-loading investigation (24/11): with sdmc:/switch/gow3/dk_ingredients, the first draw of every
 * program writes what its translation depends on to sdmc:/switch/gow3/ingredientes.tsv: the code
 * hashes, targets and spec; the registers BuildRuntimeInfo reads (VS outputs, PS inputs and
 * controls, color targets); and the spec's parts with their values (vertex attributes, buffers with
 * stride/format/UBO size, images). Compared offline with what the WADs' shader binaries hold. */
bool g_log_ingredients = false;
FILE* g_ingredients = nullptr;
uint32_t g_ingredient_lines = 0;
template <typename T>
uint32_t RawWord(const T& v) {
    uint32_t w = 0;
    std::memcpy(&w, &v, std::min(sizeof(T), sizeof(w)));
    return w;
}
/* the line of `p` (also the pre-loading tool's, tools/aot: what it laid out against the console's) */
std::string IngredientsLine(const DkProgram& p, const Regs& regs) {
    std::string l;
    char b[160];
    std::snprintf(b, sizeof(b), "%u\t%016llx\t%016llx\t%016llx\t%d\t%016llx\t%x\t%x", p.number, (unsigned long long)p.vs_code,
                  (unsigned long long)p.ps_code, (unsigned long long)p.ps_targets, int(p.rect), (unsigned long long)p.spec,
                  unsigned(p.ubo_mask[0]), unsigned(p.ubo_mask[1]));
    l += b;
    std::snprintf(b, sizeof(b), "\tVSREG %x %x %x %x %x %x", RawWord(regs.vs_program.settings), RawWord(regs.vs_output_control),
                  RawWord(regs.clipper_control), unsigned(regs.vgt_instance_step_rate_0), unsigned(regs.vgt_instance_step_rate_1),
                  unsigned(regs.IsClipDisabled()));
    l += b;
    std::snprintf(b, sizeof(b), "\tPSREG %x %x %x %u %x %x %x", RawWord(regs.ps_program.settings), RawWord(regs.ps_input_ena),
                  RawWord(regs.ps_input_addr), unsigned(regs.num_interp), RawWord(regs.z_export_format),
                  RawWord(regs.depth_shader_control), RawWord(regs.barycentric_control));
    l += b;
    l += "\tPSIN";
    for (u32 i = 0; i < regs.num_interp && i < 32; i++) {
        std::snprintf(b, sizeof(b), " %x", RawWord(regs.ps_inputs[i]));
        l += b;
    }
    l += "\tCOL";
    for (u32 cb = 0; cb < Shader::MaxColorBuffers; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!col || !regs.color_target_mask.GetMask(cb)) continue;
        const auto sw = col.Swizzle();
        std::snprintf(b, sizeof(b), " %u:%u/%u/%u/%u/%u%u%u%u", cb, unsigned(col.GetDataFmt()), unsigned(col.GetNumberFmt()),
                      unsigned(col.GetNumberConversion()), unsigned(regs.color_export_format.GetFormat(cb)), unsigned(sw.r),
                      unsigned(sw.g), unsigned(sw.b), unsigned(sw.a));
        l += b;
    }
    l += "\tFETCH";
    if (p.fetch) {
        for (const auto& a : p.fetch->attributes) {
            const auto v = a.GetSharp(*p.vs.info);
            const auto d = v.DstSelect();
            std::snprintf(b, sizeof(b), " %u:%u/%u/%u%u%u%u/%u/st%u", unsigned(a.semantic), unsigned(v.GetDataFmt()), unsigned(v.GetNumberFmt()),
                          unsigned(d.r), unsigned(d.g), unsigned(d.b), unsigned(d.a), unsigned(a.GetStepRate()), unsigned(v.GetStride()));
            l += b;
        }
    }
    for (int which = 0; which < 2; which++) {
        auto& info = which ? *p.ps.info : *p.vs.info;
        l += which ? "\tPSBUF" : "\tVSBUF";
        for (const auto& desc : info.buffers) {
            if (desc.IsSpecial()) {
                l += " s";
                continue;
            }
            const auto v = desc.GetSharp(info);
            const auto d = v.DstSelect();
            std::snprintf(b, sizeof(b), " %u/%u%s/%u/%u/%u%u%u%u/%u/%u", unsigned(v.GetStride()), unsigned(v.swizzle_enable),
                          desc.is_formatted ? "f" : "", unsigned(v.GetDataFmt()), unsigned(v.GetNumberFmt()), unsigned(d.r), unsigned(d.g),
                          unsigned(d.b), unsigned(d.a), unsigned(v.GetNumberConversion()), unsigned(v.GetSize() <= DK_UNIFORM_BUF_MAX_SIZE ? 1 : 0));
            l += b;
        }
        l += which ? "\tPSIMG" : "\tVSIMG";
        for (const auto& desc : info.images) {
            const auto image = desc.GetSharp(info);
            std::snprintf(b, sizeof(b), " %u/%u", unsigned(image.GetViewType(desc.is_array)), unsigned(AmdGpu::IsInteger(image.GetNumberFmt())));
            l += b;
        }
    }
    /* A175: what the tool needs to replay the translation exactly (the snapshot the console's variants use) */
    for (int which = 0; which < 2; which++) {
        const auto& info = which ? *p.ps.info : *p.vs.info;
        l += which ? "\tPSFLAT" : "\tVSFLAT";
        for (u32 w : info.flattened_ud_buf) {
            std::snprintf(b, sizeof(b), " %x", w);
            l += b;
        }
        l += which ? "\tPSSMP" : "\tVSSMP";
        for (const auto& sm : info.samplers) {
            AmdGpu::Sampler sampler{};
            sm.sharp_fetch.Fetch(info.FlatUserData().data(), &sampler);
            u32 w[4];
            std::memcpy(w, &sampler, 16);
            std::snprintf(b, sizeof(b), " %x:%x:%x:%x", w[0], w[1], w[2], w[3]);
            l += b;
        }
    }
    l += "\tFETCHV";
    if (p.fetch) {
        for (const auto& a : p.fetch->attributes) {
            const AmdGpu::Buffer v = a.GetSharp(*p.vs.info);
            u32 w[4];
            std::memcpy(w, &v, 16);
            std::snprintf(b, sizeof(b), " %u:%u:%x:%x:%x:%x", unsigned(a.sgpr_base), unsigned(a.dword_offset), w[0], w[1], w[2], w[3]);
            l += b;
        }
    }
    l += "\n";
    return l;
}

/* dk_ingredients: the GLSL of the first programs, translated again with this draw's descriptors (like the light
 * check) and written to sdmc:/switch/gow3/aot_glsl/ for the PC tool to compare with its own */
int g_ingredient_dumps = 0;
void DumpProgramGlsl(DkProgram& p, const Regs& regs) {
    if (g_ingredient_dumps >= 40 || !p.vs.info || !p.ps.info) return;
    g_ingredient_dumps++;
    mkdir("sdmc:/switch/gow3/aot_glsl", 0777);
    auto job = std::make_shared<LightCullJob>();
    job->number = p.number;
    job->rect = p.rect;
    job->cj = std::make_shared<CompileJob>();
    job->cj->regs = std::make_unique<Regs>(regs);
    CompileJob& cj = *job->cj;
    cj.flat[0] = p.vs.info->flattened_ud_buf;
    cj.flat[1] = p.ps.info->flattened_ud_buf;
    if (p.fetch) {
        for (const auto& a : p.fetch->attributes) {
            const AmdGpu::Buffer vb = p.vs.info->ReadUdReg<AmdGpu::Buffer>(a.sgpr_base, a.dword_offset);
            Shader::Gcn::Gow3FetchWord fw{a.sgpr_base, a.dword_offset, {}};
            std::memcpy(fw.words, &vb, sizeof(fw.words));
            cj.fetch_words.push_back(fw);
        }
    }
    cj.snapshot = true;
    char name[160];
    std::snprintf(name, sizeof(name), "sdmc:/switch/gow3/aot_glsl/%016llx_%016llx_%016llx", (unsigned long long)p.vs_code,
                  (unsigned long long)p.ps_code, (unsigned long long)p.ps_targets);
    job->dump = name;
    {
        std::lock_guard<std::mutex> lock(g_jobs_lock);
        g_lc_jobs.push_back(job);
    }
    g_jobs_cv.notify_one();
}

void LogIngredients(DkProgram& p, const Regs& regs) {
    p.ingredients_logged = true;
    if (!g_ingredients) {
        g_ingredients = std::fopen("sdmc:/switch/gow3/ingredientes.tsv", "a");
        if (!g_ingredients) return;
        std::fprintf(g_ingredients, "# sessao frame %llu\n", (unsigned long long)g_frame);
    }
    if (!p.vs.info || !p.ps.info) return;
    const std::string l = IngredientsLine(p, regs);
    std::fwrite(l.data(), 1, l.size(), g_ingredients);
    if (!(++g_ingredient_lines % 16)) std::fflush(g_ingredients);
    DumpProgramGlsl(p, regs);
}

/* Our own recipes (A179): each program this console had to translate (found in neither the pre-loading cache nor
 * tcache_r2) as the ingredients line the PC tool reads (tools/aot "gerar"; its synthetic mode remade 856 of 857 of
 * them exactly) with its fetch shader's words, without the raw words of the draw (VSFLAT, PSFLAT, FETCHV: this
 * session's addresses). Appended to sdmc:/switch/gow3/receitas_proprias.tsv at the program's first full draw: what
 * the pre-loading cache misses, for the next one. sdmc:/switch/gow3/dk_sem_receitas: not written. */
FILE* g_own_recipes_file = nullptr;
void LogOwnRecipe(DkProgram& p, const Regs& regs) {
    /* from the translation thread too (A202): one writer at a time */
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    if (p.ingredients_logged) return;
    p.ingredients_logged = true;
    if (!g_own_recipes || !p.vs.info || !p.ps.info) return;
    if (!g_own_recipes_file) {
        g_own_recipes_file = std::fopen("sdmc:/switch/gow3/receitas_proprias.tsv", "a");
        if (!g_own_recipes_file) {
            g_own_recipes = false;
            return;
        }
    }
    const std::string full = IngredientsLine(p, regs);
    std::string l;
    size_t at = 0;
    while (at < full.size()) {
        size_t end = full.find_first_of("\t\n", at);
        if (end == std::string::npos) end = full.size();
        const std::string field = full.substr(at, end - at);
        if (field.rfind("VSFLAT", 0) && field.rfind("PSFLAT", 0) && field.rfind("FETCHV", 0)) l += (l.empty() ? "" : "\t") + field;
        if (end < full.size() && full[end] == '\n') break;
        at = end + 1;
    }
    l += "\tRFETCH";
    if (p.fetch && p.vs.info->has_fetch_shader) {
        const u32* code = Shader::Gcn::GetFetchShaderCode(*p.vs.info, p.vs.info->fetch_shader_sgpr_base);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(code);
        if (code && gow3_guest_readable(addr, p.fetch->size)) {
            char b[16];
            for (u32 i = 0; i < p.fetch->size / 4; i++) {
                std::snprintf(b, sizeof(b), " %x", code[i]);
                l += b;
            }
        }
    }
    l += "\n";
    gpu_sd_write(g_own_recipes_file, l.data(), l.size(), 1);
    g_own_recipes_written++;
}

/* Our own recipe book (A209): with sdmc:/switch/gow3/dk_receitas_todas, the recipe line of EVERY program the game draws
 * (from the caches too, not only the ones translated) goes once to livro_proprio.tsv: a whole playthrough makes the
 * book the pre-loading reads, ours, in place of GOW3rehooked's. The keys already there (program and specialization) are
 * read at the first line, so a session adds only what is new. */
bool g_record_all = false;
uint32_t g_book_written = 0;
void LogBookRecipe(DkProgram& p, const Regs& regs) {
    static std::mutex lock;
    static FILE* book;
    static bool failed;
    static std::unordered_set<std::string> keys;
    std::lock_guard<std::mutex> guard(lock);
    if (p.book_logged || failed) return;
    p.book_logged = true;
    if (!p.vs.info || !p.ps.info) return;
    if (!book) {
        if (FILE* f = std::fopen("sdmc:/switch/gow3/livro_proprio.tsv", "r")) {
            static char line[1 << 16];
            while (std::fgets(line, sizeof(line), f)) {
                /* fields 2-6: VS, PS, targets, rect, spec */
                const char* a = std::strchr(line, '\t');
                if (!a) continue;
                const char* e = a;
                for (int k = 0; k < 5 && e; k++) e = std::strchr(e + 1, '\t');
                if (e) keys.emplace(a + 1, e);
            }
            std::fclose(f);
        }
        book = std::fopen("sdmc:/switch/gow3/livro_proprio.tsv", "a");
        if (!book) {
            failed = true;
            return;
        }
        Log("[deko3d] livro de receitas proprio: " + std::to_string(keys.size()) + " programas ja gravados (dk_receitas_todas)");
    }
    const std::string full = IngredientsLine(p, regs);
    /* the line as LogOwnRecipe writes it (without the console-only fields) */
    std::string l;
    size_t at = 0;
    while (at < full.size()) {
        size_t end = full.find_first_of("\t\n", at);
        if (end == std::string::npos) end = full.size();
        const std::string field = full.substr(at, end - at);
        if (field.rfind("VSFLAT", 0) && field.rfind("PSFLAT", 0) && field.rfind("FETCHV", 0)) l += (l.empty() ? "" : "\t") + field;
        if (end < full.size() && full[end] == '\n') break;
        at = end + 1;
    }
    {
        const size_t a = l.find('\t');
        size_t e = a;
        for (int k = 0; k < 5 && e != std::string::npos; k++) e = l.find('\t', e + 1);
        if (a == std::string::npos || e == std::string::npos || !keys.insert(l.substr(a + 1, e - a - 1)).second) return;
    }
    l += "\tRFETCH";
    if (p.fetch && p.vs.info->has_fetch_shader) {
        const u32* code = Shader::Gcn::GetFetchShaderCode(*p.vs.info, p.vs.info->fetch_shader_sgpr_base);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(code);
        if (code && gow3_guest_readable(addr, p.fetch->size)) {
            char b[16];
            for (u32 i = 0; i < p.fetch->size / 4; i++) {
                std::snprintf(b, sizeof(b), " %x", code[i]);
                l += b;
            }
        }
    }
    l += "\n";
    /* flushed every 50 lines (by the SD thread): a session that ends hard loses little */
    gpu_sd_write(book, l.data(), l.size(), !(++g_book_written % 50));
    if (!(g_book_written % 500)) {
        Log("[deko3d] livro de receitas proprio: " + std::to_string(keys.size()) + " programas (" + std::to_string(g_book_written) +
            " nesta sessao)");
    }
}

/* A program's check asked (one at a time) at a draw with a counts block */
void LightCullProgram(DkProgram& p, const Regs& regs) {
    LightCullCollect();
    if (p.lc_state != 0 || !g_light_cull || !g_lc.block) return;
    if (LcSavedApply(p)) return; /* A282 */
    if (g_frame < p.lc_retry_frame || g_lc_inflight > 0 || g_lc_pending) return;
    auto job = std::make_shared<LightCullJob>();
    job->number = p.number;
    job->rect = p.rect;
    job->cj = std::make_shared<CompileJob>();
    job->cj->regs = std::make_unique<Regs>(regs);
    /* p's infos hold this draw's words: BindStageBuffers refreshed both stages just now (not a
     * fast draw); SnapshotDescriptors wants the family's first program and its walk */
    if (p.vs.info && p.ps.info) {
        CompileJob& cj = *job->cj;
        cj.flat[0] = p.vs.info->flattened_ud_buf;
        cj.flat[1] = p.ps.info->flattened_ud_buf;
        if (p.fetch) {
            for (const auto& a : p.fetch->attributes) {
                const AmdGpu::Buffer vb = p.vs.info->ReadUdReg<AmdGpu::Buffer>(a.sgpr_base, a.dword_offset);
                Shader::Gcn::Gow3FetchWord fw{a.sgpr_base, a.dword_offset, {}};
                std::memcpy(fw.words, &vb, sizeof(fw.words));
                cj.fetch_words.push_back(fw);
            }
        }
        cj.snapshot = true;
    }
    job->snapshot = job->cj->snapshot;
    p.lc_job = job;
    p.lc_state = 1;
    g_lc_inflight++;
    g_lc_pending = &p;
    {
        std::lock_guard<std::mutex> lock(g_jobs_lock);
        g_lc_jobs.push_back(job);
    }
    g_jobs_cv.notify_one();
}

/* The draw's lights cut to those within reach of its box (after BindVertexInputs: the block and the
 * lights bound by BindStageBuffers are bound again, as copies) */
void LightCullApply(const DkProgram& p, uint32_t vertex_offset, uint32_t vertices, uint32_t invocations, uint32_t instances) {
    g_draw_light_turns = 0;
    if (!g_lc.block) return;
    const uint32_t* w = g_lc.block;
    const uint32_t c1 = w[36], c2 = w[40], c3 = w[44];
    g_lcs.draws++;
    g_lcs.invocations += invocations;
    g_lcs.old_iter += (double(c2) + double(c3)) * invocations;
    g_lcs.old_lights += c3;
    uint32_t kept[3] = {c1, c2 - c1, c3 - c2};
    auto done = [&] {
        g_lcs.new_iter += (2.0 * (kept[0] + kept[1]) + kept[2]) * invocations;
        g_draw_light_turns = uint16_t(std::min<uint32_t>(2 * (kept[0] + kept[1]) + kept[2], 0xffff)); /* gpuperfil */
        g_lcs.new_lights += kept[0] + kept[1] + kept[2];
    };
    const int bi = p.lc_block, li = p.lc_lights;
    if (!g_light_cull || g_eq_lights_off || p.lc_state != 2 || bi < 0 || li < 0 || bi >= int(g_vs_buf_count) || li >= int(g_vs_buf_count) ||
        !g_vs_buf_ubo[bi] || !g_vs_buf_ubo[li] || g_vs_buf_data[bi] != w || !g_vs_buf_data[li]) {
        g_lcs.unverified++;
        done();
        return;
    }
    const uint32_t* lights = g_vs_buf_data[li];
    const uint32_t block_bytes = std::min<uint32_t>(g_vs_buf_bytes[bi], DK_UNIFORM_BUF_MAX_SIZE);
    const uint32_t lights_bytes = std::min<uint32_t>(g_vs_buf_bytes[li], DK_UNIFORM_BUF_MAX_SIZE);
    if (lights_bytes < c3 * 48 || block_bytes > 4096 || lights_bytes > 65536) {
        g_lcs.nobox++;
        done();
        return;
    }
    if (p.lc_flag >= 0 && (uint32_t(p.lc_flag) >= block_bytes / 4 || w[p.lc_flag] != 0)) {
        g_lcs.skinned++;
        done();
        return;
    }
    if (instances > 1) {
        g_lcs.instanced++;
        done();
        return;
    }
    const ObjBox* box = g_lc.pos_base && g_lc.pos_stride
                            ? ObjectBox(g_lc.pos_base + uint64_t(vertex_offset) * g_lc.pos_stride, g_lc.pos_stride, vertices, g_lc.pos_size, g_lc.pos_type)
                            : nullptr;
    float m[4][3];
    for (int k = 0; k < 4; k++) std::memcpy(m[k], w + 4 * k, 12);
    float c[3], e[3];
    bool finite = box != nullptr;
    for (int j = 0; j < 3 && finite; j++) {
        const float oc0 = 0.5f * (box->lo[0] + box->hi[0]), oc1 = 0.5f * (box->lo[1] + box->hi[1]), oc2 = 0.5f * (box->lo[2] + box->hi[2]);
        const float oe0 = 0.5f * (box->hi[0] - box->lo[0]), oe1 = 0.5f * (box->hi[1] - box->lo[1]), oe2 = 0.5f * (box->hi[2] - box->lo[2]);
        c[j] = m[3][j] + m[0][j] * oc0 + m[1][j] * oc1 + m[2][j] * oc2;
        e[j] = std::fabs(m[0][j]) * oe0 + std::fabs(m[1][j]) * oe1 + std::fabs(m[2][j]) * oe2;
        e[j] = e[j] * 1.0001f + 1e-3f + 1e-6f * std::fabs(c[j]); /* the GPU's rounding of the same products */
        finite = std::isfinite(c[j]) && std::isfinite(e[j]);
    }
    if (!finite) {
        g_lcs.nobox++;
        done();
        return;
    }
    bool keep[256];
    uint32_t k[3] = {};
    for (uint32_t i = 0; i < c3; i++) {
        float L[4];
        std::memcpy(L, lights + 12 * i, 16);
        keep[i] = true;
        if (L[3] > 0.f && std::isfinite(L[0]) && std::isfinite(L[1]) && std::isfinite(L[2]) && std::isfinite(L[3])) {
            float d2 = 0.f;
            for (int j = 0; j < 3; j++) {
                const float q = std::fabs(L[j] - c[j]) - e[j];
                if (q > 0.f) d2 += q * q;
            }
            keep[i] = std::sqrt(d2) * L[3] < 1.002f;
        }
        if (keep[i]) k[i < c1 ? 0 : i < c2 ? 1 : 2]++;
    }
    if (k[0] + k[1] + k[2] == c3) {
        done();
        return;
    }
    static uint32_t blk[1024];
    static uint8_t lts[256 * 48 + 16];
    /* only the lights kept: the shader reads none past the counts (CheckShader: L only in the loops) */
    uint32_t n = 0;
    for (uint32_t i = 0; i < c3; i++)
        if (keep[i]) std::memcpy(lts + 48 * n++, lights + 12 * i, 48);
    const uint32_t lights_up = std::max<uint32_t>(n * 48, 16);
    if (!n) std::memset(lts, 0, 16);
    std::memcpy(blk, w, block_bytes);
    const uint32_t n1 = k[0], n2 = k[0] + k[1], n3 = n2 + k[2];
    blk[36] = n1, blk[37] = n2, blk[38] = n3, blk[40] = n2, blk[41] = n3, blk[44] = n3;
    const DkGpuAddr la = Upload(lts, lights_up, DK_UNIFORM_BUF_ALIGNMENT, UpBuffers);
    const DkGpuAddr ba = la ? Upload(blk, block_bytes, DK_UNIFORM_BUF_ALIGNMENT, UpBuffers) : 0;
    if (!la || !ba) {
        g_lcs.upfail++;
        done();
        return;
    }
    dkCmdBufBindUniformBuffer(g_cmd, DkStage_Vertex, UboFirstBinding + li, la, (lights_up + 255) & ~255u);
    dkCmdBufBindUniformBuffer(g_cmd, DkStage_Vertex, UboFirstBinding + bi, ba, std::min<uint32_t>((block_bytes + 255) & ~255u, DK_UNIFORM_BUF_MAX_SIZE));
    kept[0] = k[0], kept[1] = k[1], kept[2] = k[2];
    g_lcs.cut++;
    done();
}

void BindStageBuffers(Gow3::TranslatedStage& st, const Shader::ShaderParams& params, DkStage stage,
                      Shader::PushData& push, uint16_t ubo_mask = 0) {
    SubTimer timer(SubStageBuffers);
    auto& info = *st.info;
    info.pgm_base = params.Base();
    info.user_data = params.user_data;
    const FlatDone& done = g_flat_done[stage == DkStage_Vertex ? 0 : 1];
    if (done.info != &info || done.serial != g_draw_serial) {
        SubTimer flat_timer(SubFlatBuf);
        info.RefreshFlatBuf();
    }
    Shader::Backend::Bindings bnd{};
    info.PushUd(bnd, push);
    /* A363: the buffers' V#s read first, their frame range slots prefetched */
    AmdGpu::Buffer sharps[DK_NUM_STORAGE_BUFS];
    for (u32 i = 0; i < info.buffers.size() && i < DK_NUM_STORAGE_BUFS; i++) {
        const auto& desc = info.buffers[i];
        if (desc.buffer_type == Shader::BufferType::Flatbuf || desc.IsSpecial()) continue;
        sharps[i] = desc.GetSharp(info);
        if (g_range_prefetch && sharps[i].base_address) {
            uint32_t size = std::min<uint32_t>(sharps[i].GetSize(), MaxBufferBytes);
            if (ubo_mask >> i & 1) size = std::min<uint32_t>(size, DK_UNIFORM_BUF_MAX_SIZE);
            if (size) g_frame_ranges.prefetch(sharps[i].base_address * 31 + size);
        }
    }
    DkBufExtents ext[DK_NUM_STORAGE_BUFS];
    uint32_t count = 0;
    static const uint32_t zero[4] = {};
    for (u32 i = 0; i < info.buffers.size() && i < DK_NUM_STORAGE_BUFS; i++) {
        const auto& desc = info.buffers[i];
        const u32 binding = bnd.buffer++;
        push.AddOffset(binding, 0);
        const void* data = zero;
        uint32_t bytes = sizeof(zero);
        if (desc.buffer_type == Shader::BufferType::Flatbuf) {
            data = info.FlatUserData().data();
            bytes = uint32_t(info.FlatUserData().size() * sizeof(u32));
        } else if (!desc.IsSpecial()) {
            const AmdGpu::Buffer& v = sharps[i];
            const uint32_t size = std::min<uint32_t>(v.GetSize(), MaxBufferBytes);
            if (v.base_address && size && Gow3Common::GuestReadable(v.base_address, size)) {
                data = reinterpret_cast<const void*>(uintptr_t(v.base_address));
                bytes = size;
            }
        }
        const bool skip_stage = stage == DkStage_Vertex ? g_skip_ssbo_vs : g_skip_ssbo_ps;
        if (!bytes || g_skip_ssbo || skip_stage) bytes = sizeof(zero), data = zero;
        if (g_tracing) {
            char b[80];
            std::snprintf(b, sizeof(b), " %s_b%u=%08x/%u%s%s", stage == DkStage_Vertex ? "vs" : "ps", i, TraceHash(data, bytes), bytes,
                          (ubo_mask >> i & 1) ? "u" : "", desc.buffer_type == Shader::BufferType::Flatbuf ? "f" : "");
            g_draw_detail += b;
        }
        if (g_ubo_diag_left > 0 && g_bind_prog_number == g_ubo_diag_prog) {
            char b[200];
            std::snprintf(b, sizeof(b), "[deko3d] GLSL do programa %u: buffer %s%u tipo %u%s, %u bytes, frame %llu:", g_bind_prog_number,
                          stage == DkStage_Vertex ? "vs" : "ps", i, unsigned(desc.buffer_type), (ubo_mask >> i & 1) ? " (ubo)" : "", bytes,
                          (unsigned long long)g_frame);
            std::string line = b;
            const uint32_t* w = static_cast<const uint32_t*>(data);
            for (uint32_t k = 0; k < 64 && k < bytes / 4; k++) {
                char h[12];
                std::snprintf(h, sizeof(h), "%s%x", k % 4 ? " " : " | ", w[k]);
                line += h;
            }
            Log(line);
        }
        bool patched = false;
        if (g_bind_dof && !g_dof_on && stage == DkStage_Fragment && data != zero && bytes == 80 && !desc.is_written) {
            /* A255: the depth of field's composite with its focus words zeroed (GOW3rehooked): the sharp scene */
            static uint32_t dof_copy[20];
            const float* f = static_cast<const float*>(data);
            if (f[4] < 0.f && f[5] < 0.f && f[6] < 0.f && f[7] > 0.f && f[8] > 0.99f && f[8] < 1.01f) {
                std::memcpy(dof_copy, data, sizeof(dof_copy));
                for (int w : {0, 1, 4, 5, 6, 7}) dof_copy[w] = 0;
                data = dof_copy;
                patched = true;
                g_dof_neutral = true;
                g_dof_zeroed++;
            }
        }
        if (g_bind_dof && !g_dof_on && stage == DkStage_Fragment) {
            /* what the composite's buffers hold (A255: its focus setup was never found in the first test) */
            static int shown;
            if (shown < 12) {
                shown++;
                char b[300];
                const float* f = static_cast<const float*>(data);
                int at = std::snprintf(b, sizeof(b), "[deko3d] composicao do DoF: buffer ps%u tipo %u%s %u bytes%s:", i, unsigned(desc.buffer_type),
                                       (ubo_mask >> i & 1) ? " (ubo)" : "", bytes, patched ? " (foco zerado)" : "");
                for (uint32_t k = 0; k < 12 && k < bytes / 4 && data != zero && at < int(sizeof(b)) - 16; k++)
                    at += std::snprintf(b + at, sizeof(b) - at, " %g", double(f[k]));
                Log(b);
            }
        }
        const bool shareable = data != zero && !desc.is_written && desc.buffer_type != Shader::BufferType::Flatbuf && !patched;
        if (stage == DkStage_Vertex && i < LcMaxBuffers) {
            const uint32_t* words = data != zero && !desc.is_written ? static_cast<const uint32_t*>(data) : nullptr;
            g_vs_buf_data[i] = words;
            g_vs_buf_bytes[i] = bytes;
            g_vs_buf_ubo[i] = (ubo_mask >> i & 1) != 0;
            g_vs_buf_count = i + 1;
            if (words && !g_lc.block && IsLightCounts(words, bytes)) g_lc.block = words;
        }
        if (ubo_mask >> i & 1) { /* read as a uniform buffer (ConvertToUbo); its storage slot gets the zero buffer */
            static const uint32_t zero_ubo[64] = {};
            const uint32_t ubo_bytes = data != zero ? std::min<uint32_t>(bytes, DK_UNIFORM_BUF_MAX_SIZE) : sizeof(zero_ubo);
            static uint32_t lights_copy[1024]; /* room for a counts block past 256 bytes */
            bool copied = false; /* a copy in a static buffer: its own upload (UploadShared keys by address: every later
                                  * copy in the frame got the first one, world matrix included, until 2026-12-21) */
            if (g_eq_lights_off && stage == DkStage_Vertex && data != zero && ubo_bytes <= sizeof(lights_copy) &&
                IsLightCounts(static_cast<const uint32_t*>(data), ubo_bytes)) {
                std::memcpy(lights_copy, data, ubo_bytes);
                lights_copy[36] = lights_copy[40] = lights_copy[44] = 0;
                data = lights_copy;
                copied = true;
                g_eq_lights_cut++;
            }
            const DkGpuAddr ubo = data != zero ? (patched || copied ? Upload(data, ubo_bytes, DK_UNIFORM_BUF_ALIGNMENT, UpBuffers)
                                                                    : UploadShared(data, ubo_bytes))
                                               : UploadShared(zero_ubo, sizeof(zero_ubo));
            if (ubo)
                dkCmdBufBindUniformBuffer(g_cmd, stage, UboFirstBinding + i, ubo,
                                          std::min<uint32_t>((ubo_bytes + 255) & ~255u, DK_UNIFORM_BUF_MAX_SIZE));
            else
                g_upload_failed = true;
            data = zero, bytes = sizeof(zero);
        }
        DkGpuAddr at = shareable && data != zero ? UploadShared(data, bytes) : Upload(data, bytes, DK_UNIFORM_BUF_ALIGNMENT, UpBuffers);
        if (!at) at = UploadShared(zero, sizeof(zero)), bytes = sizeof(zero);
        ext[count++] = DkBufExtents{at, (bytes + 15) & ~15u};
        if (g_dk_debug) {
            char b[96];
            std::snprintf(b, sizeof(b), " %s ssbo%u=0x%llx+%u%s", stage == DkStage_Vertex ? "vs" : "ps", i, (unsigned long long)at,
                          (bytes + 15) & ~15u, desc.is_written ? "(w)" : "");
            g_draw_detail += b;
        }
    }
    if (count) dkCmdBufBindStorageBuffers(g_cmd, stage, 0, ext, count);
    if (g_dk_debug) g_bound_ssbos[stage == DkStage_Vertex ? 0 : 1].assign(ext, ext + count);
}

uint64_t g_attached[5] = {}; /* guest addresses of the draw's attachments (color 0..3, depth) */

/* UBO `id` (0: PushData, 1: Gow3Draw) of the vertex (0) or pixel (1) stage for this draw */
/* A273: the PushData and Gow3Draw blocks bound last per stage, with the bind epoch they were bound in (a frame, a
 * partial submission, a dispatch or another target start a new one): a draw whose block is the one bound skips the
 * upload and the bind. The two blocks were ~2.3 MB of the 3.3 MB uploaded a frame in the POS400 fight, the Gow3Draw
 * (texture scales, base instance) mostly the same from draw to draw. Each block written straight into the ring (it
 * was zeroed and copied on the stack first: 1 KB of memset per call). live_cmd "ubodedup 0|1" */
bool g_ubo_dedup = true;
uint64_t g_ubo_dedup_hits = 0, g_ubo_dedup_calls = 0;
struct LastUbo {
    uint64_t epoch = 0;
    uint32_t size = 0;
    alignas(16) uint8_t data[(DrawBlockSize + 255) & ~255u];
};
LastUbo g_last_ubo[2][2];
void SetStageUbo(int which, uint32_t id, const void* data, uint32_t size) {
    const DkStage stage = which ? DkStage_Fragment : DkStage_Vertex;
    const uint32_t bound = (size + 255) & ~255u;
    if (g_push_constants) {
        const DkGpuAddr ubo = id ? g_draw_ubo[which] : g_push_ubo[which];
        dkCmdBufPushConstants(g_cmd, ubo, id ? (DrawBlockSize + 255) & ~255u : PushUboSize, 0, size, data);
        return;
    }
    LastUbo* last = id < 2 && size <= sizeof(LastUbo::data) ? &g_last_ubo[which & 1][id] : nullptr;
    g_ubo_dedup_calls++;
    if (last && g_ubo_dedup && last->epoch == g_bind_epoch && last->size == size && !std::memcmp(last->data, data, size)) {
        g_ubo_dedup_hits++;
        return;
    }
    /* the tail to 256 zeroed by Upload, as the stack copy had it */
    const DkGpuAddr at = Upload(data, size, DK_UNIFORM_BUF_ALIGNMENT, UpBuffers);
    if (!at) return; /* the draw is dropped (g_upload_failed); the bound block stays the last one */
    dkCmdBufBindUniformBuffer(g_cmd, stage, id, at, bound);
    if (last) {
        last->epoch = g_bind_epoch;
        last->size = size;
        std::memcpy(last->data, data, size);
    }
}

/* A copy of a target made now, for draws that sample the target they render to */
uint32_t TargetCopyDescriptor(uint64_t address, Target& t, const AmdGpu::CompMapping* swizzle, DkImageFormat format) {
    Target* copy = GetTarget(address | (1ull << 62), uint32_t(t.width / t.scale + 0.5f), uint32_t(t.height / t.scale + 0.5f),
                             t.format, t.depth);
    if (!copy || copy->width != t.width || copy->height != t.height) return 0;
    const DkImageView src = TargetView(t, DkImageFormat_None), dst = TargetView(*copy, DkImageFormat_None);
    const DkImageRect rect{0, 0, 0, t.width, t.height, 1};
    dkCmdBufCopyImage(g_cmd, &src, &rect, &dst, &rect, 0);
    g_work.target_copies++;
    if (g_dk_debug) g_draw_detail += " COPIA-ALVO(" + Hex(address) + ")";
    dkCmdBufBarrier(g_cmd, DkBarrier_Primitives, DkInvalidateFlags_Image);
    copy->swapped = t.swapped;
    return TargetDescriptor(*copy, format, swizzle);
}

/* --------------------------------------------------------------------------------------------
 * Guest textures (T#): decoded on the CPU as for the GL renderer (gow3_texture_decode.h), copied
 * into a DkImage through the upload ring. A reduced mip is loaded (tex_max_dim, 256 by default);
 * least recently used textures go when over the budget (tex_budget_mb, 48 by default); a texture
 * the guest rewrote (sampled hash, checked once a frame) is loaded again.
 * ------------------------------------------------------------------------------------------ */
struct GuestTex {
    DkMemBlock mem = nullptr;
    int pool_block = -1;              /* in the texture pool (TexturePool), or its own block (-1) */
    uint32_t pool_offset = 0, pool_size = 0;
    DkImage image{};
    DkImageType type = DkImageType_2D;
    uint32_t width = 0, height = 0, slices = 0, levels = 0; /* as loaded */
    uint32_t descriptor = 0;
    bool integer = false;
    float scale = 1.f;
    uint64_t bytes = 0, last_used = 0, span = 0, hash = 0, checked = 0;
    uint64_t dense = 0; /* DenseSum, checked every DenseCheckFrames frames (hash: SampleSum, every frame) */
    /* how often the dense check runs: a small uncompressed texture (a font atlas) every
     * PlainCheckFrames, one the dense check caught rewritten every frame since. One in 64 before
     * log 139: the chest's and the orbs' texts came ~5 s late, after a button press */
    bool plain = false, pending = false; /* pending: rewritten, the reload waits for room */
    uint32_t dense_changes = 0, sampled_changes = 0;
    uint64_t loaded_frame = 0; /* last (re)load */
    uint32_t dkfmt = 0;
    uint64_t sampled = 0, dense_at = 0; /* frames of the last SampleSum and the last dense check */
    uint32_t same = 0;                  /* SampleSums in a row that found it unchanged */
    uint32_t dense_same = 0;            /* A316: dense checks in a row that found it unchanged */
    uint32_t cpu_pitch = 0;             /* (A234) pitch-linear image in its own CPU-mapped block, written by the CPU */
    int8_t pool = -1;                   /* A264: PoolOf its address */
};
/* Textures that never change are sampled less often (log 204: "texturas" 8.9 ms a frame in Hades,
 * a SampleSum of scattered guest memory per texture used, ~1000 a frame): after 30 unchanged
 * checks every 2nd frame, after 120 every 4th, after 480 every 8th, at most g_tex_stable_max apart.
 * Textures ever seen rewritten (videos, font atlases) and the small uncompressed ones stay every
 * frame. live_cmd "tstable N" (1: every frame) */
uint32_t g_tex_stable_max = 8;
uint64_t g_tex_stable_skips = 0;
/* Hashing every texture densely each frame cost 35-39 ms a frame in gameplay (log 117): the dense
 * check (font atlases rewritten in place, log 107) goes round, one frame in 64 per texture */
constexpr uint64_t PlainCheckFrames = 4;
/* A316: live_cmd "tdense N" (the period, 8-4096 frames), to measure what the dense check costs */
uint64_t DenseCheckFrames = 64;
/* A316: the dense check was ~1.9 ms a frame of the GPU thread in the Helios fight (in-game A/B tdense 64 x 1024: draws
 * 20.2 x 18.3 ms/q); in the sessions it caught 126 rewrites in 85780 checks, nearly all of them video planes, checked
 * every frame from then on. A texture the dense check never caught (not plain) is checked half as often after 4 clean
 * dense checks and a quarter as often after 8, up to g_dense_max frames apart; a reload starts it over. Steady ones only:
 * 0.3 ms (most of the cost is in textures streamed into a reused address, whose new contents the sampled check sees).
 * live_cmd "tdensemax N" (64: as before) */
uint64_t g_dense_max = 256;
constexpr uint64_t PlainMaxSpan = 1u << 20;
uint64_t g_tex_reloads = 0, g_tex_reload_failed = 0;
uint64_t g_tex_dense_hits = 0, g_tex_sample_hits = 0, g_tex_dense_checks = 0, g_tex_reload_deferred = 0;
uint64_t TextureSum(uint64_t address, uint64_t span) {
    const uint8_t* data = reinterpret_cast<const uint8_t*>(uintptr_t(address));
    const uint32_t bytes = uint32_t(std::min<uint64_t>(span, 1u << 30));
    return g_sum_prefetch ? FastSampleSum(data, bytes) : Gow3Common::SampleSum(data, bytes);
}
uint64_t TextureDense(uint64_t address, uint64_t span) {
    const uint8_t* data = reinterpret_cast<const uint8_t*>(uintptr_t(address));
    const uint32_t bytes = uint32_t(std::min<uint64_t>(span, 1u << 30));
    return g_sum_prefetch ? FastDenseSum(data, bytes) : Gow3Common::DenseSum(data, bytes);
}
std::map<std::pair<uint64_t, uint64_t>, GuestTex> g_textures;

/* Ranges the host wrote into guest memory (A224: the video decoder's pictures, runtime_videodec.c): the textures over
 * them reload at their next use. The sampled check missed a video of white text on black (the cutscenes stayed black:
 * the first, black, picture on screen for the whole video). From any thread; applied on the GPU thread each frame. */
std::mutex g_written_lock;
std::vector<std::pair<uint64_t, uint64_t>> g_written_ranges;
uint64_t g_written_marks = 0;
void ApplyWrittenRanges() {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    {
        std::lock_guard<std::mutex> lock(g_written_lock);
        if (g_written_ranges.empty()) return;
        ranges.swap(g_written_ranges);
    }
    for (auto& [key, t] : g_textures)
        for (const auto& [at, size] : ranges)
            if (key.first < at + size && at < key.first + std::max<uint64_t>(t.span, 1)) {
                t.pending = true;
                if (g_written_marks++ < 4)
                    Log("[VIDEO] textura 0x" + std::to_string(key.first) + " marcada para recarregar (quadro de video escrito)");
                break;
            }
}
/* the largest index of an index buffer (A184: the scalar loop was 1.6% of the GPU thread; NEON, 8 or 4 at a time) */
uint32_t MaxIndex(const void* ix, uint32_t count, uint32_t size) {
    uint32_t i = 0, best = 0;
#if defined(__aarch64__)
    if (size == 4) {
        const uint32_t* p = static_cast<const uint32_t*>(ix);
        uint32x4_t m = vdupq_n_u32(0);
        for (; i + 4 <= count; i += 4) m = vmaxq_u32(m, vld1q_u32(p + i));
        best = vmaxvq_u32(m);
    } else {
        const uint16_t* p = static_cast<const uint16_t*>(ix);
        uint16x8_t m = vdupq_n_u16(0);
        for (; i + 8 <= count; i += 8) m = vmaxq_u16(m, vld1q_u16(p + i));
        best = vmaxvq_u16(m);
    }
#endif
    if (size == 4)
        for (const uint32_t* p = static_cast<const uint32_t*>(ix); i < count; i++) best = std::max(best, p[i]);
    else
        for (const uint16_t* p = static_cast<const uint16_t*>(ix); i < count; i++) best = std::max<uint32_t>(best, p[i]);
    return best;
}

/* direct-mapped front of g_textures (A184: its tree walk with 3-way compares was the GPU thread's top line at the Hades
 * view, ~3.5% of it): map nodes keep their address until erased, and every erase moves the generation on */
struct TexFront {
    uint64_t address, desc;
    GuestTex* tex;
    uint32_t gen;
};
constexpr unsigned TexFrontBits = 15; /* A197 */
std::unique_ptr<TexFront[]> g_tex_front(new TexFront[size_t(1) << TexFrontBits]());
uint32_t g_tex_front_gen = 1;
GuestTex* TexLookup(const std::pair<uint64_t, uint64_t>& key) {
    TexFront& f = g_tex_front[size_t(((key.first * 31) ^ key.second) * 0x9E3779B97F4A7C15ull >> (64 - TexFrontBits))];
    if (f.gen == g_tex_front_gen && f.address == key.first && f.desc == key.second) return f.tex;
    auto it = g_textures.find(key);
    if (it == g_textures.end()) return nullptr;
    f = TexFront{key.first, key.second, &it->second, g_tex_front_gen};
    return &it->second;
}
uint64_t g_texture_bytes = 0, g_texture_budget = 192ull << 20;
/* textures refused for the budget (drawn with a placeholder: white chest, invisible enemies,
 * black arena and an empty menu at 95 of 96 MB, log 143) and evicted, total and since the last
 * pressure check (the budget grows while the heap has room) */
uint64_t g_tex_refused = 0, g_tex_evicted = 0, g_tex_refused_recent = 0;
constexpr uint64_t TextureBudgetMax = 512ull << 20;
uint32_t g_texture_max_dim = 256, g_texture_loads = 0;
uint64_t g_texture_frame = ~0ull;
constexpr uint32_t MaxTextureLoadsPerFrame = 32; /* the rest wait for the next frames */

/* The deko3d format of a guest data/number format; integer: sampled with nearest filtering */
DkImageFormat TextureFormat(AmdGpu::DataFormat d, AmdGpu::NumberFormat n, bool& integer) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    const bool srgb = n == NF::Srgb, snorm = n == NF::Snorm, flt = n == NF::Float, uint = n == NF::Uint, sint = n == NF::Sint;
    integer = uint || sint;
    switch (d) {
    case DF::Format8: return uint ? DkImageFormat_R8_Uint : sint ? DkImageFormat_R8_Sint : snorm ? DkImageFormat_R8_Snorm : DkImageFormat_R8_Unorm;
    case DF::Format8_8: return uint ? DkImageFormat_RG8_Uint : snorm ? DkImageFormat_RG8_Snorm : DkImageFormat_RG8_Unorm;
    case DF::Format8_8_8_8:
        return uint ? DkImageFormat_RGBA8_Uint : sint ? DkImageFormat_RGBA8_Sint : srgb ? DkImageFormat_RGBA8_Unorm_sRGB
               : snorm ? DkImageFormat_RGBA8_Snorm : DkImageFormat_RGBA8_Unorm;
    case DF::Format16:
        return flt ? DkImageFormat_R16_Float : uint ? DkImageFormat_R16_Uint : sint ? DkImageFormat_R16_Sint
               : snorm ? DkImageFormat_R16_Snorm : DkImageFormat_R16_Unorm;
    case DF::Format16_16: return flt ? DkImageFormat_RG16_Float : snorm ? DkImageFormat_RG16_Snorm : DkImageFormat_RG16_Unorm;
    case DF::Format16_16_16_16: return flt ? DkImageFormat_RGBA16_Float : snorm ? DkImageFormat_RGBA16_Snorm : DkImageFormat_RGBA16_Unorm;
    case DF::Format32: return uint ? DkImageFormat_R32_Uint : sint ? DkImageFormat_R32_Sint : DkImageFormat_R32_Float;
    case DF::Format32_32: integer = false; return DkImageFormat_RG32_Float;
    case DF::Format32_32_32: integer = false; return DkImageFormat_RGB32_Float;
    case DF::Format32_32_32_32: integer = false; return DkImageFormat_RGBA32_Float;
    case DF::Format2_10_10_10: integer = false; return DkImageFormat_RGB10A2_Unorm;
    case DF::Format10_11_11:
    case DF::Format11_11_10: integer = false; return DkImageFormat_RG11B10_Float;
    case DF::Format5_6_5: integer = false; return DkImageFormat_RGB565_Unorm;
    case DF::Format4_4_4_4: integer = false; return DkImageFormat_RGBA4_Unorm;
    case DF::Format1_5_5_5:
    case DF::Format5_5_5_1: integer = false; return DkImageFormat_RGB5A1_Unorm;
    case DF::FormatBc1: integer = false; return srgb ? DkImageFormat_RGBA_BC1_sRGB : DkImageFormat_RGBA_BC1;
    case DF::FormatBc2: integer = false; return srgb ? DkImageFormat_RGBA_BC2_sRGB : DkImageFormat_RGBA_BC2;
    case DF::FormatBc3: integer = false; return srgb ? DkImageFormat_RGBA_BC3_sRGB : DkImageFormat_RGBA_BC3;
    case DF::FormatBc4: integer = false; return snorm ? DkImageFormat_R_BC4_Snorm : DkImageFormat_R_BC4_Unorm;
    case DF::FormatBc5: integer = false; return snorm ? DkImageFormat_RG_BC5_Snorm : DkImageFormat_RG_BC5_Unorm;
    case DF::FormatBc6: integer = false; return snorm ? DkImageFormat_RGBA_BC6H_SF16_Float : DkImageFormat_RGBA_BC6H_UF16_Float;
    case DF::FormatBc7: integer = false; return srgb ? DkImageFormat_RGBA_BC7_Unorm_sRGB : DkImageFormat_RGBA_BC7_Unorm;
    default: integer = false; return DkImageFormat_None;
    }
}

DkImageSwizzle SwizzleOf(AmdGpu::CompSwizzle c) {
    switch (c) {
    case AmdGpu::CompSwizzle::Zero: return DkImageSwizzle_Zero;
    case AmdGpu::CompSwizzle::One: return DkImageSwizzle_One;
    case AmdGpu::CompSwizzle::Red: return DkImageSwizzle_Red;
    case AmdGpu::CompSwizzle::Green: return DkImageSwizzle_Green;
    case AmdGpu::CompSwizzle::Blue: return DkImageSwizzle_Blue;
    default: return DkImageSwizzle_Alpha;
    }
}

/* Texture pool: guest textures suballocated from shared 16 MB blocks. One block per texture ran
 * into a system limit of memory blocks (nvmap handles / GPU mappings): dkMemBlockCreate
 * "initialization failure" with 1225 textures resident and 239 MB of heap free (log 159) */
constexpr uint32_t PoolBlockSize = 16u << 20;
struct PoolBlock {
    DkMemBlock mem = nullptr;
    std::map<uint32_t, uint32_t> free; /* offset -> size, merged */
};
std::vector<PoolBlock> g_tex_pool;
struct DeadPool {
    uint64_t frame;
    int block;
    uint32_t offset, size;
};
std::vector<DeadPool> g_dead_pool;

bool PoolAllocate(uint32_t bytes, uint32_t align, int& block, uint32_t& offset) {
    for (int pass = 0; pass < 2; pass++) {
        for (size_t b = 0; b < g_tex_pool.size(); b++) {
            if (!g_tex_pool[b].mem) continue; /* released (ReleaseEmptyPoolBlocks) */
            auto& fr = g_tex_pool[b].free;
            for (auto it = fr.begin(); it != fr.end(); ++it) {
                const uint32_t start = (it->first + align - 1) & ~(align - 1);
                const uint32_t end = it->first + it->second;
                if (start + bytes > end) continue;
                const uint32_t at = it->first, size = it->second;
                fr.erase(it);
                if (start > at) fr[at] = start - at;
                if (start + bytes < at + size) fr[start + bytes] = at + size - (start + bytes);
                block = int(b);
                offset = start;
                return true;
            }
        }
        if (pass) break;
        PoolBlock nb;
        nb.mem = MakeBlock(PoolBlockSize, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
        if (!nb.mem) return false;
        nb.free[0] = PoolBlockSize;
        size_t at = 0;
        while (at < g_tex_pool.size() && g_tex_pool[at].mem) at++;
        if (at < g_tex_pool.size()) g_tex_pool[at] = std::move(nb);
        else g_tex_pool.push_back(std::move(nb));
    }
    return false;
}

void PoolFree(int block, uint32_t offset, uint32_t size) {
    auto& fr = g_tex_pool[size_t(block)].free;
    auto it = fr.emplace(offset, size).first;
    auto next = std::next(it);
    if (next != fr.end() && it->first + it->second == next->first) {
        it->second += next->second;
        fr.erase(next);
    }
    if (it != fr.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second == it->first) {
            prev->second += it->second;
            fr.erase(it);
        }
    }
}

void FreeDeadPool(bool all) {
    for (auto it = g_dead_pool.begin(); it != g_dead_pool.end();) {
        if (all || it->frame + 2 <= g_frame) {
            PoolFree(it->block, it->offset, it->size);
            it = g_dead_pool.erase(it);
        } else {
            ++it;
        }
    }
}

/* Blocks left with nothing in them back to the heap (the free entries waited out their frames) */
int ReleaseEmptyPoolBlocks() {
    int released = 0;
    for (auto& b : g_tex_pool) {
        if (!b.mem || b.free.size() != 1 || b.free.begin()->first || b.free.begin()->second != PoolBlockSize) continue;
        bool pending = false;
        for (const auto& d : g_dead_pool) pending |= &g_tex_pool[size_t(d.block)] == &b;
        if (pending) continue;
        DestroyBlock(b.mem);
        b.mem = nullptr;
        b.free.clear();
        released++;
    }
    return released;
}

/* Heap short (the game's own memory comes out of it too, log 138: an abort at 12 MB free): the
 * texture budget comes down, the empty pool blocks go.
 * A257 (a tester's 2.5 h session, A249): the heap stood at 71 MB free, just under the line, and the budget came down 16 MB
 * every check (each second) from 384 to 48 MB in ~30 s: an eviction gives the heap nothing back at once (the 16 MB pool
 * blocks go only when empty). It grew back only above 320 MB free, and the heap was back at 260-310 MB: it stayed at 48 MB
 * for the rest of the session, 53906 textures refused (the HUD in squares). Now a cut takes the budget to what the
 * textures hold less 64 MB (48 MB at least), 5 s apart; it grows back 32 MB every 2 s while textures are refused and the
 * heap has 192 MB free, up to the configured budget */
uint64_t g_texture_budget_start = 0; /* the configured budget (tex_budget_mb) */
uint64_t g_tex_pressure_frame = 0;
void TextureMemoryPressure() {
    const size_t free_mb = gow3_heap_free_mb();
    if (!g_texture_budget_start) g_texture_budget_start = g_texture_budget;
    if (free_mb >= 72) {
        /* refusals with room in the heap: the budget grows 32 MB at a time, keeping 192 MB free */
        if (g_tex_refused_recent && free_mb > 192 && g_texture_budget < g_texture_budget_start && g_frame - g_tex_pressure_frame >= 60) {
            g_tex_pressure_frame = g_frame;
            const uint64_t before = g_texture_budget;
            g_texture_budget = std::min<uint64_t>(g_texture_budget_start, g_texture_budget + (32ull << 20));
            static int grown;
            if (grown++ < 24)
                Log("[deko3d] texturas recusadas pelo orcamento (" + std::to_string(g_tex_refused_recent) + "): orcamento " +
                    std::to_string(before >> 20) + " -> " + std::to_string(g_texture_budget >> 20) + " MB (heap livre " +
                    std::to_string(free_mb) + " MB)");
        }
        g_tex_refused_recent = 0;
        return;
    }
    if (g_frame - g_tex_pressure_frame < 150) return; /* the last cut's effect first */
    g_tex_pressure_frame = g_frame;
    const uint64_t before = g_texture_budget, held = std::min<uint64_t>(g_texture_budget, g_texture_bytes);
    g_texture_budget = std::max<uint64_t>(48ull << 20, held > (64ull << 20) ? held - (64ull << 20) : 0);
    if (g_texture_budget > before) g_texture_budget = before;
    EvictTextures(0);
    FreeDeadPool(false);
    const int released = ReleaseEmptyPoolBlocks();
    static int reports;
    if (reports++ < 24)
        Log("[deko3d] heap curto (" + std::to_string(free_mb) + " MB livres): orcamento de texturas " + std::to_string(before >> 20) + " -> " +
            std::to_string(g_texture_budget >> 20) + " MB, " + std::to_string(released) + " blocos do pool liberados");
}

void ReleaseTexture(GuestTex& t) {
    if (t.pool_block >= 0) g_dead_pool.push_back({g_frame, t.pool_block, t.pool_offset, t.pool_size});
    else g_dead_blocks.emplace_back(g_frame + (g_video_fresh && t.bytes >= (1u << 20) ? 6 : 0), t.mem);
    g_free_image_desc.emplace_back(g_frame, t.descriptor);
    g_texture_bytes -= t.bytes;
}

/* Least recently used textures out until `needed` more bytes fit (none used this frame) */
/* Memory is short (MakeBlock): the least recently used textures go until `bytes` were freed,
 * whatever the budget; their blocks are freed once the GPU is past them, so the whole set of
 * freed blocks is released at once here (the queue is idle-waited first) */
void EvictTexturesForMemory(uint64_t bytes) {
    uint64_t freed = 0;
    while (freed < bytes && !g_textures.empty()) {
        auto oldest = g_textures.end();
        for (auto it = g_textures.begin(); it != g_textures.end(); ++it)
            if (oldest == g_textures.end() || it->second.last_used < oldest->second.last_used) oldest = it;
        if (oldest->second.last_used >= g_frame) break;
        freed += oldest->second.bytes;
        ReleaseTexture(oldest->second);
        g_tex_front_gen++;
        g_textures.erase(oldest);
    }
    if (!freed) return;
    dkQueueWaitIdle(g_queue);
    for (auto& [frame, block] : g_dead_blocks) DestroyBlock(block);
    g_dead_blocks.clear();
    FreeDeadPool(true);
    static int reports;
    if (reports++ < 16) Log("[deko3d] memoria curta: " + std::to_string(freed >> 20) + " MB de texturas liberados");
}

void EvictTextures(uint64_t needed) {
    while (g_texture_bytes + needed > g_texture_budget && !g_textures.empty()) {
        auto oldest = g_textures.end();
        for (auto it = g_textures.begin(); it != g_textures.end(); ++it)
            if (oldest == g_textures.end() || it->second.last_used < oldest->second.last_used) oldest = it;
        if (oldest->second.last_used >= g_frame) return; /* all in use this frame (freed blocks wait two frames) */
        ReleaseTexture(oldest->second);
        g_tex_front_gen++;
        g_textures.erase(oldest);
        g_tex_evicted++;
    }
}

/* sdmc:/switch/gow3/dump_textures: the first decoded level of guest textures (64 or more per
 * side, up to 200) as raw files sdmc:/switch/gow3/texdump/<address>_<w>x<h>_<data>_<number>.bin,
 * for checking the detiling on the PC (debug) */
bool g_dump_textures = false;

/* Every capture file goes through a small buffer in .bss, unbuffered: a large fwrite hands the
 * caller's pointer to the FS service as an IPC buffer, and with heap or guest pages the console's
 * ams.mitm aborted with 0xEC01 (error 2162-0004, captures in Hades, logs 159-160) */
bool WriteCaptureFile(const char* path, const void* data, size_t size) {
    alignas(0x1000) static uint8_t bounce[128u << 10];
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IONBF, 0);
    const uint8_t* p = static_cast<const uint8_t*>(data);
    bool ok = true;
    while (size && ok) {
        const size_t n = std::min(size, sizeof(bounce));
        std::memcpy(bounce, p, n);
        ok = std::fwrite(bounce, 1, n, f) == n;
        p += n, size -= n;
    }
    std::fclose(f);
    return ok;
}

void DumpDecodedTexture(const AmdGpu::Image& image, const Gow3::DecodedImage& decoded) {
    static int dumped;
    if (dumped >= 200 || decoded.width < 64 || decoded.height < 64 || decoded.data.empty()) return;
    dumped++;
    mkdir("sdmc:/switch/gow3/texdump", 0777);
    char path[128];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/texdump/%010llx_%ux%u_%u_%u_t%u.bin", (unsigned long long)image.Address(),
                  decoded.width, decoded.height, unsigned(decoded.dfmt), unsigned(decoded.nfmt), unsigned(image.tiling_index));
    {
        const size_t slice = decoded.block ? size_t((decoded.width + 3) / 4) * ((decoded.height + 3) / 4) * decoded.elem
                                           : size_t(decoded.width) * decoded.height * decoded.elem;
        WriteCaptureFile(path, decoded.data[0].data(), std::min(decoded.data[0].size(), slice));
    }
}

/* Capture (L+R+ZL+ZR): the guest textures of 512 or more per side bound in the traced frame,
 * decoded again from guest memory now, as rtdump/f<frame>_tex_<address>_<w>x<h>_<data>_<number>.bin
 * (the level loaded, BC blocks or texels), to compare with what the cache shows (log 113) */
void QueueGpuImageDump(const DkImage& image, uint32_t width, uint32_t height, DkImageFormat format, const std::string& name);
void QueueGpuBufferDump(DkGpuAddr src, uint32_t bytes, const std::string& name);

void DumpCapturedTexture(const AmdGpu::Image& image) {
    static std::unordered_map<uint64_t, uint64_t> done; /* address: frame */
    /* uncompressed ones from 64 per side too (font atlases: "R1 Segurar", log 141) */
    const bool plain = image.GetDataFmt() < AmdGpu::DataFormat::FormatBc1;
    const uint32_t side = std::max(uint32_t(image.width), uint32_t(image.height)) + 1;
    if (side < (plain ? 64u : 512u)) return;
    auto& at = done[image.Address()];
    if (at == g_frame + 1) return;
    at = g_frame + 1;
    static Gow3::DecodedImage decoded;
    Log("[deko3d] captura: decodificando " + Hex(image.Address()) + " " + std::to_string(side) + " px");
    if (!Gow3::DecodeGuestImage(image, false, g_texture_max_dim, decoded) || decoded.data.empty()) return;
    char path[160];
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/rtdump/f%llu_tex_%llx_%ux%u_%u_%u.bin", (unsigned long long)g_frame,
                  (unsigned long long)image.Address(), decoded.width, decoded.height, unsigned(decoded.dfmt), unsigned(decoded.nfmt));
    {
        const size_t slice = decoded.block ? size_t((decoded.width + 3) / 4) * ((decoded.height + 3) / 4) * decoded.elem
                                           : size_t(decoded.width) * decoded.height * decoded.elem;
        const bool ok = WriteCaptureFile(path, decoded.data[0].data(), std::min(decoded.data[0].size(), slice));
        Log(std::string("[deko3d] captura: gravado ") + path + (ok ? "" : " (FALHOU)"));
    }
    /* the cache's GPU copy too, as the draw samples it (A227: the cutscenes black with the guest bytes right) */
    {
        auto lo = g_textures.lower_bound(std::make_pair(image.Address(), uint64_t(0)));
        if (lo != g_textures.end() && lo->first.first == image.Address() && lo->second.mem && !decoded.block) {
            const GuestTex& gt = lo->second;
            bool integer = false;
            const DkImageFormat format = TextureFormat(image.GetDataFmt(), image.GetNumberFmt(), integer);
            char name[160];
            std::snprintf(name, sizeof(name), "sdmc:/switch/gow3/rtdump/f%llu_texgpu_%llx_%ux%u_fmt%u_load%llu.bin", (unsigned long long)g_frame,
                          (unsigned long long)image.Address(), gt.width, gt.height, unsigned(format), (unsigned long long)gt.loaded_frame);
            if (format != DkImageFormat_None) QueueGpuImageDump(gt.image, gt.width, gt.height, format, name);
        }
    }
    /* the guest bytes as they are (tiled, up to 1 MB), to compare one texture before and after
     * the game moves it */
    std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/rtdump/f%llu_raw_%llx_t%u.bin", (unsigned long long)g_frame,
                  (unsigned long long)image.Address(), unsigned(image.tiling_index));
    /* copied to a host buffer first: guest memory is mapped on demand (log 159) */
    const size_t raw = size_t(std::min<uint64_t>(decoded.span, 1u << 20));
    const bool readable = raw && Gow3Common::GuestReadable(image.Address(), raw);
    if (!readable) return Log(std::string("[deko3d] captura: ") + path + " ilegivel, omitido");
    static std::vector<uint8_t> copy;
    copy.resize(raw);
    std::memcpy(copy.data(), reinterpret_cast<const void*>(uintptr_t(image.Address())), raw);
    WriteCaptureFile(path, copy.data(), raw);
}

/* The decoded levels into `image` through the upload ring; false when the ring had no room */
bool UploadTextureLevels(const DkImage& image, DkImageType type, const Gow3::DecodedImage& decoded) {
    for (uint32_t level = 0; level < decoded.levels; level++) {
        const std::vector<uint8_t>& data = decoded.data[level];
        const DkGpuAddr at = Upload(data.data(), uint32_t(data.size()), 256, UpTextures);
        if (!at) return false;
        const uint32_t w = std::max(decoded.width >> level, 1u), h = std::max(decoded.height >> level, 1u);
        const uint32_t slices = type == DkImageType_2D ? 1 : type == DkImageType_3D ? std::max(decoded.slices >> level, 1u) : decoded.slices;
        DkImageView view;
        dkImageViewDefaults(&view, &image);
        view.mipLevelOffset = uint16_t(level);
        view.mipLevelCount = 1;
        const DkCopyBuf src{at, 0, 0};
        const DkImageRect rect{0, 0, 0, w, h, slices};
        dkCmdBufCopyBufferToImage(g_cmd, &src, &view, &rect, 0);
    }
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    g_work.texture_loads++;
    return true;
}

/* sdmc:/switch/gow3/dk_video_linear (A234): the video pictures (large R8/RG8 single-level 2D textures) as pitch-linear
 * images the CPU writes, no copy engine: the cutscenes' draws read the first (black) picture after copy-engine uploads */
bool g_video_linear = false;
/* sdmc:/switch/gow3/dk_video_pattern (A238): the video's luma (1920x1080 R8) replaced by known patterns: vertical stripes
 * when the texture is made, a checkerboard at each reload. What the screen shows says which uploads the sampler sees */
/* g_video_pattern: defined with the other video flags near the top (MakeBlock/DestroyBlock log with it) */
uint32_t g_pattern_seq = 0, g_pattern_last = 0; /* (A239) uploads so far; the bright value of the last one */
/* (A241) every luma upload (creation: stripes, reload: checkerboard; bright value 40 + 4 * (seq % 50)) in a ring, written
 * to the log by the capture: the value the draw shows names the upload the sampler read */
struct PatternUpload {
    uint32_t seq;
    uint8_t value;
    bool reload;
    uint64_t address, frame;
    uint32_t descriptor;
};
PatternUpload g_pattern_ring[256];
void VideoPattern(Gow3::DecodedImage& d, DkImageFormat format, bool reload, uint64_t address = 0, uint32_t descriptor = 0) {
    if (!g_video_pattern || format != DkImageFormat_R8_Unorm || d.width != 1920 || d.height != 1080 || d.data.empty()) return;
    std::vector<uint8_t>& px = d.data[0];
    const uint32_t row = uint32_t(px.size() / d.height);
    const uint32_t seq = g_pattern_seq++;
    const uint8_t bright = uint8_t(40 + (seq % 50) * 4);
    g_pattern_last = bright;
    g_pattern_ring[seq % 256] = {seq, bright, reload, address, g_frame, descriptor};
    for (uint32_t y = 0; y < d.height; y++)
        for (uint32_t x = 0; x < row; x++)
            px[size_t(y) * row + x] = reload ? ((((x >> 6) ^ (y >> 6)) & 1) ? bright : 16) : (((x >> 6) & 1) ? bright : 16);
}
void LogPatternRing() {
    if (!g_video_pattern) return;
    std::string line = "[PADRAO] ultimos envios (seq valor tipo endereco descritor frame):";
    for (uint32_t i = 0; i < 256; i++) {
        const uint32_t seq = g_pattern_seq >= 256 ? g_pattern_seq - 256 + i : i;
        if (seq >= g_pattern_seq) break;
        const PatternUpload& u = g_pattern_ring[seq % 256];
        char b[96];
        std::snprintf(b, sizeof(b), " %u:%u%s:%llx:d%u:f%llu", u.seq, unsigned(u.value), u.reload ? "R" : "C",
                      (unsigned long long)u.address, u.descriptor, (unsigned long long)u.frame);
        line += b;
    }
    Log(line);
}
void WriteCpuLinear(const GuestTex& t, const Gow3::DecodedImage& decoded) {
    uint8_t* dst = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(t.mem));
    const uint8_t* src = decoded.data[0].data();
    const uint32_t row = uint32_t(decoded.data[0].size() / std::max(1u, decoded.height));
    for (uint32_t y = 0; y < decoded.height; y++) std::memcpy(dst + size_t(y) * t.cpu_pitch, src + size_t(y) * row, row);
    dkCmdBufBarrier(g_cmd, DkBarrier_None, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
}

/* Image descriptor of a guest texture for a sampler of `kind` (2D, 2D array or 3D); 0 when
 * unsupported or not loaded yet (the caller keeps the placeholder) */
uint32_t GuestTextureDescriptor(const AmdGpu::Image& image, Kind kind, bool& integer, float& scale) {
    if (g_texture_frame != g_frame) g_texture_frame = g_frame, g_texture_loads = 0;
    if (!image.Valid() || image.IsGuestMsaa()) return 0;
    const AmdGpu::DataFormat dfmt = image.GetDataFmt();
    const AmdGpu::NumberFormat nfmt = image.GetNumberFmt();
    bool is_integer = false;
    const DkImageFormat format = TextureFormat(dfmt, nfmt, is_integer);
    if (format == DkImageFormat_None) {
        g_stats.tex_unsupported++;
        g_stats.tex_last_unsupported = uint32_t(dfmt) | uint32_t(nfmt) << 8 | uint32_t(image.tiling_index) << 16;
        return 0;
    }
    const uint32_t width = uint32_t(image.width) + 1, height = uint32_t(image.height) + 1;
    const uint64_t desc = uint64_t(dfmt) | uint64_t(nfmt) << 6 | uint64_t(width) << 10 | uint64_t(height) << 24 |
                          uint64_t(std::max(1u, image.NumLevels())) << 38 | uint64_t(image.tiling_index) << 42 |
                          uint64_t(image.NumLayers() & 0xff) << 47 | uint64_t(kind) << 55 ^
                          uint64_t(image.dst_sel_x | image.dst_sel_y << 3 | image.dst_sel_z << 6 | image.dst_sel_w << 9) * 0x9E3779B97F4A7C15ull;
    const auto key = std::make_pair(image.Address(), desc);
    if (GuestTex* found = TexLookup(key)) {
        GuestTex& t = *found;
        bool stale = false;
        const bool steady = g_tex_stable_max > 1 && !t.sampled_changes && !t.dense_changes && !t.plain;
        const uint32_t interval = steady ? std::min<uint32_t>(g_tex_stable_max, t.same >= 480 ? 8 : t.same >= 120 ? 4 : t.same >= 30 ? 2 : 1) : 1;
        if (t.checked != g_frame && g_frame - t.sampled < interval) {
            t.checked = g_frame;
            g_tex_stable_skips++;
        }
        if (t.checked != g_frame) { /* once a frame: the guest may have rewritten it */
            t.checked = g_frame;
            t.sampled = g_frame;
            stale = TextureSum(image.Address(), t.span) != t.hash;
            if (t.pool >= 0) g_pool_tex_checks[t.pool]++, g_pool_tex_changes[t.pool] += stale;
            if (stale) {
                t.sampled_changes++;
                t.same = 0;
                g_tex_sample_hits++;
            } else {
                t.same++;
                uint64_t period = t.dense_changes ? 1 : t.plain ? PlainCheckFrames : DenseCheckFrames;
                if (!t.dense_changes && !t.plain && g_dense_max > period)
                    period = std::min<uint64_t>(period << std::min<uint32_t>(t.dense_same / 4, 6), g_dense_max);
                if (g_frame - t.dense_at >= period) {
                    t.dense_at = g_frame;
                    g_tex_dense_checks++;
                    stale = TextureDense(image.Address(), t.span) != t.dense;
                    t.dense_same = stale ? 0 : t.dense_same + 1;
                    if (stale && t.pool >= 0) g_pool_tex_changes[t.pool]++;
                    if (stale) {
                        g_tex_dense_hits++;
                        if (t.dense_changes++ < 2 || g_tex_dense_hits <= 24) {
                            char msg[200];
                            std::snprintf(msg, sizeof(msg), "[deko3d] textura 0x%llx %ux%u fmt %u (%llu KB) reescrita pelo jogo, vista pela verificacao densa "
                                          "(%u vezes; a cada %llu frames)", (unsigned long long)image.Address(), t.width, t.height, t.dkfmt,
                                          (unsigned long long)(t.span >> 10), t.dense_changes, (unsigned long long)period);
                            Log(msg);
                        }
                    }
                }
            }
        }
        stale |= t.pending;
        if (stale && !(g_texture_loads < MaxTextureLoadsPerFrame && g_slots[g_slot].upload_used <= UploadSlotSize / 2)) {
            /* no room this frame: reloaded later (a change the dense check saw went unseen for
             * another 64 frames before) */
            if (!t.pending) g_tex_reload_deferred++;
            t.pending = true;
            stale = false;
        }
        if (stale && (g_tex_recreate || g_video_fresh) && t.bytes >= (1u << 20) && g_texture_loads < MaxTextureLoadsPerFrame &&
            g_slots[g_slot].upload_used <= UploadSlotSize / 2) {
            /* sdmc:/switch/gow3/dk_tex_recreate (A232): a large rewritten texture (a video picture) made anew, a new image
             * and descriptor, instead of new contents in place (the cutscenes' draws kept sampling the first picture) */
            if (g_tex_recreated++ < 4)
                Log("[VIDEO] textura 0x" + Hex(image.Address()) + " recriada (descritor " + std::to_string(t.descriptor) + " liberado)");
            ReleaseTexture(t);
            g_textures.erase(key);
            g_tex_front_gen++;
            g_force_own_block = g_video_fresh;
            goto make_new;
        }
        if (stale && g_texture_loads < MaxTextureLoadsPerFrame && g_slots[g_slot].upload_used <= UploadSlotSize / 2) {
            /* rewritten by the guest (a video frame): new contents into the same image; the copy
             * runs after the previous frames' draws, which read the old ones */
            static Gow3::DecodedImage again;
            const bool layered = kind == Kind::Tex2DArray || kind == Kind::Tex3D;
            t.pending = false;
            g_tex_reloads++;
            if (Gow3::DecodeGuestImage(image, layered, g_texture_max_dim, again) &&
                (VideoPattern(again, format, true, image.Address(), t.descriptor), true) &&
                again.width == t.width && again.height == t.height && again.slices == t.slices && again.levels == t.levels &&
                (t.cpu_pitch ? (WriteCpuLinear(t, again), true) : UploadTextureLevels(t.image, t.type, again))) {
                if (g_tex_descfix) {
                    /* (A233) the descriptor written again and the GPU's descriptor and image caches dropped: the draws of
                     * the cutscenes sampled the first (black) picture after in-place reloads */
                    DkImageView rv;
                    dkImageViewDefaults(&rv, &t.image);
                    const auto rsel = image.DstSelect();
                    rv.swizzle[0] = SwizzleOf(rsel.r);
                    rv.swizzle[1] = SwizzleOf(rsel.g);
                    rv.swizzle[2] = SwizzleOf(rsel.b);
                    rv.swizzle[3] = SwizzleOf(rsel.a);
                    dkImageDescriptorInitialize(&g_image_desc[t.descriptor], &rv, false, false);
                    dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
                }
                g_texture_loads++;
                t.loaded_frame = g_frame;
                t.hash = TextureSum(image.Address(), t.span);
                t.dense = TextureDense(image.Address(), t.span);
                t.dense_same = 0;
                g_stats.tex_loaded++;
            } else {
                g_tex_reload_failed++;
            }
        }
        t.last_used = g_frame;
        integer = t.integer;
        scale = t.scale;
        if (g_video_poison == 2 && g_first_luma_desc && g_frame > g_first_luma_frame + 60 && format == DkImageFormat_R8_Unorm &&
            t.width == 1920 && t.height == 1080) {
            /* (A244) the bound luma's own descriptor turned white: does the sampler read the table entry we write? */
            g_image_desc[t.descriptor] = g_image_desc[g_placeholders[int(Kind::Tex2D)].descriptor];
            static int poison_reports;
            if (poison_reports++ < 4) Log("[PADRAO] descritor d" + std::to_string(t.descriptor) + " (luma ligada) trocado pelo branco");
        }
        if (g_tracing) {
            /* what the draw gets (A230: the cutscene's luma read as zero): this entry's descriptor, when it was loaded,
             * and a copy of this very image when it is large */
            /* the table's entry against one made now from this texture's image (A232): rewritten by another texture? */
            DkImageView v;
            dkImageViewDefaults(&v, &t.image);
            const auto vsel = image.DstSelect();
            v.swizzle[0] = SwizzleOf(vsel.r);
            v.swizzle[1] = SwizzleOf(vsel.g);
            v.swizzle[2] = SwizzleOf(vsel.b);
            v.swizzle[3] = SwizzleOf(vsel.a);
            DkImageDescriptor fresh;
            dkImageDescriptorInitialize(&fresh, &v, false, false);
            const bool desc_same = !std::memcmp(&fresh, &g_image_desc[t.descriptor], sizeof(fresh));
            if (g_video_pattern && format == DkImageFormat_R8_Unorm) {
                char pv[64];
                std::snprintf(pv, sizeof(pv), " [padrao %u, recarga %u]", unsigned(g_pattern_last), unsigned(g_pattern_seq));
                g_draw_detail += pv;
            }
            if (t.bytes >= (1u << 20) && !g_video_trace_active) { /* A275: a video's own trace writes no files */
                /* (A236) the descriptor as the CPU wrote it (in the trace) and as the GPU reads it (a copy, rtdump) */
                const uint8_t* e = reinterpret_cast<const uint8_t*>(&g_image_desc[t.descriptor]);
                std::string hex = " [tic cpu ";
                for (size_t i = 0; i < sizeof(DkImageDescriptor); i++) {
                    char h[4];
                    std::snprintf(h, sizeof(h), "%02x", e[i]);
                    hex += h;
                }
                g_draw_detail += hex + "]";
                char tn[96];
                std::snprintf(tn, sizeof(tn), "sdmc:/switch/gow3/rtdump/f%llu_ticgpu_d%u.bin", (unsigned long long)g_frame, t.descriptor);
                QueueGpuBufferDump(g_image_desc_gpu + uint64_t(t.descriptor) * sizeof(DkImageDescriptor), sizeof(DkImageDescriptor), tn);
                /* the image's GPU address, for the descriptor's address field */
                char ia[64];
                std::snprintf(ia, sizeof(ia), " [img gpu 0x%llx]", (unsigned long long)dkMemBlockGetGpuAddr(t.mem) +
                              (t.pool_block >= 0 ? t.pool_offset : 0));
                g_draw_detail += ia;
            }
            char b[128];
            std::snprintf(b, sizeof(b), "[gt d%u l%llu%s%s%s]", t.descriptor, (unsigned long long)t.loaded_frame, t.pending ? " pendente" : "",
                          stale ? " recarregada" : "", desc_same ? " desc ok" : " DESC DIFERENTE");
            g_draw_detail += b;
            if (t.bytes >= (1u << 20) && format != DkImageFormat_None && !g_video_trace_active) {
                char name[160];
                std::snprintf(name, sizeof(name), "sdmc:/switch/gow3/rtdump/f%llu_texdraw_%llx_d%u_%ux%u_fmt%u.bin", (unsigned long long)g_frame,
                              (unsigned long long)image.Address(), t.descriptor, t.width, t.height, unsigned(format));
                QueueGpuImageDump(t.image, t.width, t.height, format, name);
            }
        }
        return t.descriptor;
    }
make_new:
    if (g_texture_loads >= MaxTextureLoadsPerFrame) {
        if (g_tracing) g_draw_detail += "[gt NAO CARREGADA: limite de cargas do frame]";
        return 0;
    }
    /* textures go through the upload ring too: never more than a quarter of it per frame, and
     * none when it is past half (the draws need it, log 94) */
    if (g_slots[g_slot].upload_used > UploadSlotSize / 2) {
        if (g_tracing) g_draw_detail += "[gt NAO CARREGADA: anel de upload]";
        return 0;
    }
    g_texture_loads++;

    static Gow3::DecodedImage decoded; /* kept: reallocating megabytes per load fragments the heap */
    const bool layered = kind == Kind::Tex2DArray || kind == Kind::Tex3D;
    if (!Gow3::DecodeGuestImage(image, layered, g_texture_max_dim, decoded)) return 0;
    if (kind == Kind::Tex3D && !decoded.volume) return 0;
    VideoPattern(decoded, format, false, image.Address(), 0);

    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, g_device);
    maker.type = kind == Kind::Tex3D ? DkImageType_3D : kind == Kind::Tex2DArray ? DkImageType_2DArray : DkImageType_2D;
    maker.format = format;
    maker.dimensions[0] = decoded.width;
    maker.dimensions[1] = decoded.height;
    maker.dimensions[2] = maker.type == DkImageType_2D ? 0 : decoded.slices;
    maker.mipLevels = decoded.levels;
    uint32_t cpu_pitch = 0;
    if (g_video_linear && maker.type == DkImageType_2D && decoded.levels == 1 &&
        (format == DkImageFormat_R8_Unorm || format == DkImageFormat_RG8_Unorm) &&
        uint64_t(decoded.width) * decoded.height * TexelBytes(format) >= (1u << 20)) {
        cpu_pitch = (decoded.width * TexelBytes(format) + 31) & ~31u;
        maker.flags = DkImageFlags_PitchLinear;
        maker.pitchStride = cpu_pitch;
    }
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint64_t size = dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    const uint64_t bytes = (size + align - 1) & ~uint64_t(align - 1);
    EvictTextures(bytes);
    if (g_texture_bytes + bytes > g_texture_budget) {
        g_tex_refused++;
        g_tex_refused_recent++;
        return 0;
    }
    uint64_t staged = 0;
    for (const auto& level : decoded.data) staged += level.size() + 256;
    /* A275: the cap of one texture stays 16 MB (a quarter of the 64 MB slot of before): one between 10 and 16 MB would
     * never load with a quarter of the 40 MB one (drawn white); it waits for a frame whose ring is light instead */
    if (staged > (16u << 20) || g_slots[g_slot].upload_used + staged > UploadSlotSize / 2) {
        g_texture_loads = MaxTextureLoadsPerFrame; /* the next frame */
        return 0;
    }
    GuestTex t;
    uint32_t image_offset = 0;
    if (cpu_pitch) {
        t.mem = MakeBlock(uint32_t((bytes + 0xfff) & ~uint64_t(0xfff)), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
        t.cpu_pitch = cpu_pitch;
    } else if (!g_force_own_block && bytes <= PoolBlockSize / 2 &&
               PoolAllocate(uint32_t(bytes), std::max<uint32_t>(align, 512), t.pool_block, t.pool_offset)) {
        t.mem = g_tex_pool[size_t(t.pool_block)].mem;
        t.pool_size = uint32_t(bytes);
        image_offset = t.pool_offset;
    } else {
        t.mem = MakeBlock(uint32_t(bytes), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | (1u << 31));
    }
    g_force_own_block = false;
    if (!t.mem) {
        static bool reported;
        if (!reported) Log("[deko3d] sem memoria para texturas do jogo");
        reported = true;
        return 0;
    }
    if (g_dump_textures) DumpDecodedTexture(image, decoded);
    DkImage& dk_image = t.image;
    dkImageInitialize(&dk_image, &layout, t.mem, image_offset);
    t.type = maker.type;
    t.width = decoded.width, t.height = decoded.height, t.slices = decoded.slices, t.levels = decoded.levels;
    if (t.cpu_pitch) {
        WriteCpuLinear(t, decoded);
        static int linear_reports;
        if (linear_reports++ < 8)
            Log("[VIDEO] textura 0x" + Hex(image.Address()) + " " + std::to_string(t.width) + "x" + std::to_string(t.height) +
                " linear, escrita pela CPU (pitch " + std::to_string(t.cpu_pitch) + ")");
    } else {
        UploadTextureLevels(dk_image, maker.type, decoded);
    }
    /* sdmc:/switch/gow3/dk_video_diag (A222): the first video picture (1920x1080 R8, the luma) schedules a capture of a
     * frame 3 s later (every draw traced, the targets dumped): where the cutscene's picture is lost */

    if (bytes >= (1u << 20)) {
        static int reported;
        if (reported++ < 40) {
            char msg[192];
            std::snprintf(msg, sizeof(msg), "[deko3d] textura grande: 0x%llx %ux%ux%u, %u niveis, formato %u/%u, tipo %d, %llu KB",
                          (unsigned long long)image.Address(), decoded.width, decoded.height, decoded.slices, decoded.levels,
                          unsigned(dfmt), unsigned(nfmt), int(maker.type), (unsigned long long)(bytes >> 10));
            Log(msg);
        }
    }
    DkImageView view;
    dkImageViewDefaults(&view, &dk_image);
    const auto sel = image.DstSelect();
    view.swizzle[0] = SwizzleOf(sel.r);
    view.swizzle[1] = SwizzleOf(sel.g);
    view.swizzle[2] = SwizzleOf(sel.b);
    view.swizzle[3] = SwizzleOf(sel.a);
    t.descriptor = AddImageDescriptor(view);
    if (g_video_poison && !g_first_luma_desc && format == DkImageFormat_R8_Unorm && decoded.width == 1920 && decoded.height == 1080) {
        g_first_luma_desc = t.descriptor;
        g_first_luma_frame = g_frame;
    }
    if (g_video_pattern && format == DkImageFormat_R8_Unorm && decoded.width == 1920 && decoded.height == 1080) {
        /* (A242) where each video luma lives: pool block/offset, its CPU-side GPU addresses and the descriptor's */
        const uint8_t* e = reinterpret_cast<const uint8_t*>(&g_image_desc[t.descriptor]);
        uint32_t w1, w2;
        std::memcpy(&w1, e + 4, 4);
        std::memcpy(&w2, e + 8, 4);
        char b[256];
        std::snprintf(b, sizeof(b), "[PADRAO] criada 0x%llx d%u seq %u: bloco %d +0x%x, pitch 0x%llx, descritor -> 0x%llx, frame %llu",
                      (unsigned long long)image.Address(), t.descriptor, g_pattern_seq ? g_pattern_seq - 1 : 0, t.pool_block, t.pool_offset,
                      (unsigned long long)(dkMemBlockGetGpuAddr(t.mem) + (t.pool_block >= 0 ? t.pool_offset : 0)),
                      (unsigned long long)(uint64_t(w1) | uint64_t(w2 & 0xffff) << 32), (unsigned long long)g_frame);
        Log(b);
    }
    if (g_tex_descfix && t.descriptor) /* (A233) a descriptor written mid-frame: the GPU's cached copy of that slot dropped */
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors | DkInvalidateFlags_L2Cache);
    if (!t.descriptor) {
        if (t.pool_block >= 0) g_dead_pool.push_back({g_frame, t.pool_block, t.pool_offset, t.pool_size});
        else g_dead_blocks.emplace_back(g_frame, t.mem);
        return 0;
    }
    t.integer = is_integer;
    t.scale = decoded.scale;
    t.bytes = bytes;
    t.span = decoded.span;
    t.hash = TextureSum(image.Address(), t.span);
    t.dense = TextureDense(image.Address(), t.span);
    t.plain = !decoded.block && t.span <= PlainMaxSpan;
    t.loaded_frame = g_frame;
    t.dkfmt = uint32_t(dfmt);
    t.last_used = t.checked = t.sampled = g_frame;
    {
        /* the dense checks of different textures spread over the period, as before */
        const uint64_t phase = (image.Address() >> 8) % DenseCheckFrames;
        t.dense_at = g_frame > phase ? g_frame - phase : 0;
    }
    g_texture_bytes += bytes;
    g_stats.tex_loaded++;
    integer = t.integer;
    scale = t.scale;
    const uint32_t id = t.descriptor;
    t.pool = int8_t(PoolOf(image.Address()));
    g_textures.emplace(key, t);
    return id;
}

/* Images written by compute kernels (log 119: a 3D color table, a cube of ambient light), at
 * their guest addresses: kept on the GPU, the draws sampling those addresses get them */
struct ComputeImage {
    DkMemBlock mem = nullptr;
    DkImage image{};
    DkImageType type = DkImageType_2D;
    DkImageFormat format = DkImageFormat_None;
    uint32_t width = 0, height = 0, depth = 0; /* depth: layers, or the 3D depth */
    uint32_t storage = 0;                      /* load/store descriptor */
    std::map<int, uint32_t> sampled;           /* by view type and swizzle */
};
std::unordered_map<uint64_t, ComputeImage> g_compute_images;

/* A descriptor sampling `ci` as `kind` (cube, 3D, array or 2D) with the T#'s channel selection */
uint32_t ComputeSampleDescriptor(ComputeImage& ci, Kind kind, const AmdGpu::CompMapping& sw) {
    const DkImageType type = kind == Kind::Cube && ci.type == DkImageType_2DArray && ci.depth % 6 == 0 ? DkImageType_Cubemap
                             : kind == Kind::Tex2D && ci.type == DkImageType_2DArray                   ? DkImageType_2D
                                                                                                      : ci.type;
    const int key = int(type) | (int(sw.r) | int(sw.g) << 3 | int(sw.b) << 6 | int(sw.a) << 9) << 8;
    auto found = ci.sampled.find(key);
    if (found != ci.sampled.end()) return found->second;
    DkImageView view;
    dkImageViewDefaults(&view, &ci.image);
    view.type = type;
    view.swizzle[0] = SwizzleOf(sw.r);
    view.swizzle[1] = SwizzleOf(sw.g);
    view.swizzle[2] = SwizzleOf(sw.b);
    view.swizzle[3] = SwizzleOf(sw.a);
    const uint32_t id = AddImageDescriptor(view);
    ci.sampled[key] = id;
    return id;
}

/* Captured frame: T#s pointing at nothing, each one once (raw words, and the guest addresses
 * holding a copy of them near the stage's user-data pointers) */
extern "C" int lazy_mem_search(const void* pattern, size_t len, uint64_t* hits, int max);
extern "C" int hle_file_describe_addr(uint64_t addr, char* buf, size_t size);
extern "C" bool lazy_mem_contains(const void* ptr);
static bool lazy_mem_contains_cpp(uint64_t a) { return lazy_mem_contains(reinterpret_cast<const void*>(uintptr_t(a))); }
std::vector<std::array<uint32_t, 8>> g_bad_sharps;
uint64_t g_bad_sharps_frame = ~0ull;

/* conflict: an address the frame also sampled with another format or size (log 153: Gaia's
 * 25 programs, three addresses, BC3 data read as BC1 2048x2048) */
void DescribeBadSharp(const AmdGpu::Image& img, const Shader::ImageResource& res, const Shader::Info& info, bool conflict = false) {
    if (g_bad_sharps_frame != g_frame) g_bad_sharps.clear(), g_bad_sharps_frame = g_frame;
    std::array<uint32_t, 8> w{};
    std::memcpy(w.data(), &img, sizeof(w));
    /* the game's null texture (address 0, 1x1): logged by where the draw took it from, since
     * every copy has the same words (log 148: the arena's 2048 textures all null) */
    const bool null_tex = img.Address() == 0;
    static std::vector<uint64_t> s_null_from;
    static uint64_t s_null_frame = ~0ull;
    if (s_null_frame != g_frame) s_null_from.clear(), s_null_frame = g_frame;
    if (!null_tex) {
        if (std::find(g_bad_sharps.begin(), g_bad_sharps.end(), w) != g_bad_sharps.end() || g_bad_sharps.size() >= 24) return;
        g_bad_sharps.push_back(w);
    } else if (s_null_from.size() >= 16) {
        return;
    }
    char line[1536];
    int n = std::snprintf(line, sizeof(line), "[deko3d] T# %s 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x; palavras:",
                          conflict ? "com formatos diferentes no frame" : "sem memoria",
                          (unsigned long long)img.Address(), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    if (conflict)
        n += std::snprintf(line + n, sizeof(line) - n, " (%ux%u fmt%u/%u base %u ultimo %u min_lod %u tile %u pitch %u)", unsigned(img.width) + 1,
                           unsigned(img.height) + 1, unsigned(img.GetDataFmt()), unsigned(img.GetNumberFmt()), unsigned(img.base_level),
                           unsigned(img.last_level), unsigned(img.min_lod), unsigned(img.tiling_index), unsigned(img.Pitch()));
    /* where each dword of the T# came from: a user-data register, an immediate of the shader, or
     * the guest address the SRT walker copied it from (run again here, tracing) */
    const size_t flat_n = info.srt_info.flattened_bufsize_dw;
    std::vector<uint32_t> flat(flat_n > 16 ? flat_n : 16);
    std::vector<uint64_t> src(flat.size());
    std::memcpy(flat.data(), info.user_data.data(), info.user_data.size_bytes());
    if (info.srt_info.walker_func) Shader::SrtWalkerTrace(info.srt_info.walker_func.code, info.user_data.data(), flat.data(), src.data(), flat.size());
    uint64_t dw0_from = 0;
    if (null_tex) {
        const auto off0 = res.sharp_fetch.offsets[0];
        const uint64_t from0 = (res.sharp_fetch.load_mask & 1) && off0 >= 16 && off0 < src.size() ? src[off0] : 0;
        if (std::find(s_null_from.begin(), s_null_from.end(), from0) != s_null_from.end()) return;
        s_null_from.push_back(from0);
        n = std::snprintf(line, sizeof(line), "[deko3d] T# nulo (textura do jogo nao carregada): %08x %08x %08x %08x; palavras:", w[0], w[1], w[2], w[3]);
    }
    u8 mask = res.sharp_fetch.load_mask;
    for (u32 i = 0; i < res.sharp_fetch.N && n < int(sizeof(line)) - 64; i++, mask >>= 1) {
        const auto off = res.sharp_fetch.offsets[i];
        if (!(mask & 1)) n += std::snprintf(line + n, sizeof(line) - n, " w%u=imm", i);
        else if (off < 16) n += std::snprintf(line + n, sizeof(line) - n, " w%u=ud%u", i, unsigned(off));
        else if (off < src.size() && src[off]) {
            n += std::snprintf(line + n, sizeof(line) - n, " w%u=[0x%llx]%s", i, (unsigned long long)src[off],
                               flat[off] == w[i] ? "" : "(mudou)");
            if (i == 0) dw0_from = src[off];
        } else n += std::snprintf(line + n, sizeof(line) - n, " w%u=flat%u?", i, unsigned(off));
    }
    {
        size_t traced = 0;
        for (uint64_t v : src) traced += v != 0;
        n += std::snprintf(line + n, sizeof(line) - n, "; walker %zu bytes, flat %zu dw, %zu rastreadas", size_t(info.srt_info.walker_func_size),
                           flat_n, traced);
    }
    n += std::snprintf(line + n, sizeof(line) - n, "; ud");
    for (size_t i = 0; i < info.user_data.size() && n < int(sizeof(line)) - 16; i++)
        n += std::snprintf(line + n, sizeof(line) - n, " %08x", info.user_data[i]);
    /* the memory around the first dword's source, and the WAD read that wrote it */
    if (dw0_from && Gow3Common::GuestReadable(dw0_from - 32, 96)) {
        char where[96];
        hle_file_describe_addr(dw0_from, where, sizeof(where));
        n += std::snprintf(line + n, sizeof(line) - n, "; em 0x%llx (%s%s):", (unsigned long long)dw0_from, where,
                           lazy_mem_contains_cpp(dw0_from) ? ", sob demanda" : "");
        const uint32_t* p = reinterpret_cast<const uint32_t*>(uintptr_t(dw0_from - 32));
        for (int k = 0; k < 24 && n < int(sizeof(line)) - 12; k++) n += std::snprintf(line + n, sizeof(line) - n, "%s%08x", k == 8 ? " |" : " ", p[k]);
    }
    /* copies of the first four dwords elsewhere in the memory mapped on demand */
    if (!null_tex && g_bad_sharps.size() <= 4) {
        uint64_t hits[4];
        const int k = lazy_mem_search(w.data(), 16, hits, 4);
        n += std::snprintf(line + n, sizeof(line) - n, "; copias: %d", k);
        for (int i = 0; i < k && n < int(sizeof(line)) - 32; i++) n += std::snprintf(line + n, sizeof(line) - n, " 0x%llx", (unsigned long long)hits[i]);
    }
    Log(line);
}

/* The textures of one stage (which: 0 vertex, 1 pixel, 2 compute; names in the logs) */
/* A T#'s address when the engine rebuilt it from a 32-bit offset that wrapped (as the vertex
 * streams, ResolveStream; log 204: the water gone and dark rectangles flickering in some launches
 * and not others, with the layout fixed: what varies is how far apart the blocks land). A target
 * or compute image whose address has the same low 32 bits is the one (they are keyed by exact
 * address; the pool is under 4 GB, so two of its objects never share them); otherwise memory the
 * game owns (a direct mapping, one of its malloc blocks, an on-demand region) stays where it is,
 * and an address in none of them moves to the nearest 4 GB window that is a direct mapping.
 * live_cmd "twin 0|1" */
bool g_tex_windows = true;
extern "C" int gow3_guest_block_contains(uint64_t addr);
uint64_t ResolveTextureAddress(uint64_t addr) {
    if (!g_tex_windows || !addr) return addr;
    static std::unordered_map<uint64_t, uint64_t> memo;
    static uint32_t generation = ~0u;
    static size_t targets_seen = ~size_t(0), compute_seen = ~size_t(0);
    static int logs;
    const uint32_t now = gow3_direct_map_generation();
    static AddrFront<13> front;
    if (now != generation || g_targets.size() != targets_seen || g_compute_images.size() != compute_seen || memo.size() > 16384)
        memo.clear(), front.Clear(), generation = now, targets_seen = g_targets.size(), compute_seen = g_compute_images.size();
    uint64_t known;
    if (g_addr_fronts && front.Find(addr, known)) return known;
    if (auto it = memo.find(addr); it != memo.end()) {
        front.Put(addr, it->second);
        return it->second;
    }
    uint64_t result = addr;
    const char* how = nullptr;
    if (!g_targets.count(addr) && !g_compute_images.count(addr)) {
        for (const auto& [ta, t] : g_targets)
            if (!(ta >> 40) && ta != addr && uint32_t(ta) == uint32_t(addr) && t.mem) { result = ta, how = "alvo"; break; }
        if (!how)
            for (const auto& [ca, c] : g_compute_images)
                if (!(ca >> 40) && ca != addr && uint32_t(ca) == uint32_t(addr)) { result = ca, how = "imagem de compute"; break; }
        const auto owned = [](uint64_t at) {
            return at >= 0x10000 && at < (1ull << 40) &&
                   (gow3_direct_map_at(at, 16) || gow3_guest_block_contains(at) || lazy_mem_contains(reinterpret_cast<const void*>(uintptr_t(at))));
        };
        if (!how && !owned(addr)) {
            constexpr int64_t Window = int64_t(1) << 32;
            for (int64_t d = 1; d <= 0xff && !how; d++)
                for (const int64_t k : {-d, d}) {
                    const uint64_t at = addr + uint64_t(k * Window);
                    if (at >= 0x10000 && at < (1ull << 40) && gow3_direct_map_at(at, 16)) { result = at, how = "mapeado"; break; }
                }
        }
    }
    memo[addr] = result;
    front.Put(addr, result);
    if (how && logs < 24) {
        logs++;
        char b[200];
        std::snprintf(b, sizeof(b), "[deko3d] T# distante: 0x%llx -> 0x%llx (%s, %lld x 4 GB)", (unsigned long long)addr,
                      (unsigned long long)result, how, (long long)((int64_t(result) - int64_t(addr)) >> 32));
        Log(b);
    }
    return result;
}

/* A261: a stage's texture bindings kept for the rest of the frame (live_cmd "tmemo 0|1"): objects sharing a material
 * and the passes drawing one object again read the same T#s and S#s, and their textures were checked this frame
 * already. Keyed by the stage, the T#s and S#s, the counts of targets and compute images and the mapping generation
 * (two hashes); valid in the frame and texture-cache generation it was made in. Never kept when a unit read a render
 * target or a compute image (barriers, readers, feedback copies: per draw) or fell back to the placeholder. */
bool g_tex_memo = true;
uint64_t g_tex_memo_gen = 1, g_tex_memo_hits = 0, g_tex_memo_misses = 0, g_tex_memo_unsafe = 0;
struct TexMemo {
    uint64_t h1 = 0, h2 = 0, gen = 0;
    uint32_t front_gen = 0, count = 0, top = 0;
    DkResHandle handles[DK_NUM_TEXTURE_BINDINGS];
    float scales[Gow3Common::MaxTextureUnits * 4];
};
constexpr unsigned TexMemoBits = 10;
std::unique_ptr<TexMemo[]> g_tex_memo_slots(new TexMemo[size_t(1) << TexMemoBits]());

void BindStageTextures(const Gow3::TranslatedStage& st, const std::vector<std::pair<int, Kind>>& units, DkStage stage, int which,
                       float scales[Gow3Common::MaxTextureUnits * 4]) {
    DkResHandle handles[DK_NUM_TEXTURE_BINDINGS];
    uint32_t count = 0;
    /* the T#s and S#s first: the memo's key, then the bindings below */
    const bool memo_ok = g_tex_memo && which < 2 && !g_tracing && !g_dk_debug && !g_skip_textures && st.info &&
                         units.size() <= DK_NUM_TEXTURE_BINDINGS;
    AmdGpu::Image imgs[DK_NUM_TEXTURE_BINDINGS];
    AmdGpu::Sampler smps[DK_NUM_TEXTURE_BINDINGS];
    TexMemo* memo = nullptr;
    bool storable = true;
    uint32_t top = 0;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ uint64_t(uintptr_t(&st)), h2 = 0xC2B2AE3D27D4EB4Full + uint64_t(uintptr_t(&units));
    if (memo_ok) {
        const auto mix = [&h1, &h2](uint64_t v) {
            h1 = (h1 ^ v) * 0x9E3779B97F4A7C15ull;
            h1 ^= h1 >> 29;
            h2 = (h2 + v) * 0xFF51AFD7ED558CCDull;
            h2 ^= h2 >> 31;
        };
        const auto mix_words = [&mix](const void* p, size_t bytes) {
            const uint8_t* b = static_cast<const uint8_t*>(p);
            for (size_t i = 0; i + 8 <= bytes; i += 8) {
                uint64_t w;
                std::memcpy(&w, b + i, 8);
                mix(w);
            }
        };
        mix(uint64_t(which) | uint64_t(g_targets.size()) << 8 | uint64_t(g_compute_images.size()) << 40);
        mix(uint64_t(gow3_direct_map_generation()));
        size_t i = 0;
        for (const auto& [unit, kind] : units) {
            const size_t k = i++;
            if (unit < 0 || unit >= int(DK_NUM_TEXTURE_BINDINGS)) continue;
            top = std::max<uint32_t>(top, uint32_t(unit) + 1);
            mix(uint64_t(uint32_t(unit)) | uint64_t(kind) << 32);
            const Gow3::TextureSlot* slot = nullptr;
            for (const auto& s : st.textures)
                if (s.unit == unit) slot = &s;
            if (slot && slot->image >= 0 && size_t(slot->image) < st.info->images.size()) {
                imgs[k] = st.info->images[slot->image].GetSharp(*st.info);
                mix_words(&imgs[k], sizeof(imgs[k]));
                if (slot->sampler >= 0 && size_t(slot->sampler) < st.info->samplers.size()) {
                    smps[k] = st.info->samplers[slot->sampler].GetSharp(*st.info);
                    mix_words(&smps[k], sizeof(smps[k]));
                }
            }
        }
        top = std::min<uint32_t>(top, Gow3Common::MaxTextureUnits);
        memo = &g_tex_memo_slots[size_t(h1 >> (64 - TexMemoBits))];
        if (memo->gen == g_tex_memo_gen && memo->front_gen == g_tex_front_gen && memo->h1 == h1 && memo->h2 == h2 && memo->top == top) {
            g_tex_memo_hits++;
            std::memcpy(scales, memo->scales, top * 4 * sizeof(float));
            if (memo->count) dkCmdBufBindTextures(g_cmd, stage, 0, memo->handles, memo->count);
            g_last_tex_pure = true; /* the memo keeps only storable binds */
            return;
        }
        g_tex_memo_misses++;
    }
    size_t unit_index = 0;
    for (const auto& [unit, kind] : units) {
        const size_t k = unit_index++;
        if (unit < 0 || unit >= int(DK_NUM_TEXTURE_BINDINGS)) continue;
        uint32_t image = g_placeholders[int(kind)].descriptor;
        uint32_t sampler = kind == Kind::Shadow ? g_shadow_sampler : g_default_sampler;
        const Gow3::TextureSlot* slot = nullptr;
        for (const auto& s : st.textures)
            if (s.unit == unit) slot = &s;
        if (!g_skip_textures && slot && slot->image >= 0 && size_t(slot->image) < st.info->images.size()) {
            const auto& res = st.info->images[slot->image];
            AmdGpu::Image img = memo_ok ? imgs[k] : res.GetSharp(*st.info);
            if (img.Valid() && img.Address())
                if (const uint64_t at = ResolveTextureAddress(img.Address()); at != img.Address()) img.base_address = at >> 8;
            bool from_target = false;
            if (img.Valid() && img.Address() && !g_compute_images.empty()) {
                auto ci = g_compute_images.find(img.Address());
                if (ci != g_compute_images.end()) {
                    storable = false;
                    if (const uint32_t id = ComputeSampleDescriptor(ci->second, kind, img.DstSelect())) image = id, from_target = true;
                }
            }
            if (img.Valid() && img.Address() && (kind == Kind::Tex2D || kind == Kind::Shadow)) {
                Target* found = TargetLookup(img.Address());
                /* depth buffers too: read from guest memory they are garbage (the GPU never
                 * writes there), which washed the gameplay out in fog (log 96) */
                if (found && found->mem && (kind == Kind::Tex2D || found->depth)) {
                    /* a reference: the copy may insert into g_targets (references survive a rehash) */
                    storable = false;
                    Target& t = *found;
                    const bool feedback = std::find(std::begin(g_attached), std::end(g_attached), img.Address()) != std::end(g_attached);
                    const AmdGpu::CompMapping swizzle = img.DstSelect();
                    const AmdGpu::CompMapping* sw = g_no_target_swizzle ? nullptr : &swizzle;
                    /* viewed in the T#'s format when it is another of the same size: the scene's sRGB
                     * target read as UNORM by the final composite came out linearized, the
                     * gameplay a gamma too dark (log 125) */
                    DkImageFormat view_format = DkImageFormat_None;
                    if (!t.depth) {
                        bool view_integer = false;
                        const DkImageFormat f = TextureFormat(img.GetDataFmt(), img.GetNumberFmt(), view_integer);
                        if (f != DkImageFormat_None && f != t.format && TexelBytes(f) == TexelBytes(t.format)) view_format = f;
                    }
                    if (t.written == g_tex_epoch) TargetReadBarrier();
                    {   /* A255; recorded once a frame per address, bit and program (A261) */
                        const uint64_t want = g_dof_neutral ? 1 : (2 | uint64_t(g_bind_prog_number) << 8);
                        uint64_t had;
                        if (!g_addr_fronts || !g_reader_front.Find(img.Address(), had) || had != want) {
                            g_readers_now[img.Address()] |= g_dof_neutral ? 1 : 2;
                            if (!g_dof_neutral) g_other_reader_now[img.Address()] = g_bind_prog_number;
                            g_reader_front.Put(img.Address(), want);
                        }
                    }
                    const uint32_t id = feedback ? TargetCopyDescriptor(img.Address(), t, sw, view_format) : TargetDescriptor(t, view_format, sw);
                    if (id) {
                        image = id;
                        const float s = t.scale;
                        scales[unit * 4] = scales[unit * 4 + 1] = s;
                        /* the part of the surface the T# covers (ScaleTargetCoords) */
                        if (!g_no_uv_scale) {
                            scales[unit * 4 + 2] = std::min(1.f, float(img.width + 1) * s / float(t.width));
                            scales[unit * 4 + 3] = std::min(1.f, float(img.height + 1) * s / float(t.height));
                        }
                        g_stats.tex_target_binds++;
                        from_target = true;
                    }
                }
            }
            bool integer = false;
            if (!from_target && img.Valid() && img.Address() && (kind == Kind::Tex2D || kind == Kind::Tex2DArray || kind == Kind::Tex3D)) {
                float scale = 1.f;
                if (const uint32_t id = GuestTextureDescriptor(img, kind, integer, scale)) {
                    image = id;
                    scales[unit * 4] = scales[unit * 4 + 1] = scale;
                } else {
                    storable = false; /* not loaded (yet): a later draw may */
                }
            }
            if (slot->sampler >= 0 && size_t(slot->sampler) < st.info->samplers.size())
                sampler = SamplerFor(memo_ok ? smps[k] : st.info->samplers[slot->sampler].GetSharp(*st.info), kind == Kind::Shadow, integer);
        }
        while (count <= uint32_t(unit)) handles[count++] = dkMakeTextureHandle(g_placeholders[0].descriptor, g_default_sampler);
        handles[unit] = dkMakeTextureHandle(image, sampler);
        if (g_tracing && slot && slot->image >= 0 && size_t(slot->image) < st.info->images.size()) {
            const AmdGpu::Image img = st.info->images[slot->image].GetSharp(*st.info);
            if (img.Valid() && img.Address() && kind == Kind::Tex2D && !g_targets.count(img.Address()) && !g_burst_tracing) DumpCapturedTexture(img);
            const auto sel = img.DstSelect();
            char b[160];
            std::snprintf(b, sizeof(b), " %s_t%d=0x%llx %ux%u fmt%u/%u sel%d%d%d%d k%d i%u%s", which == 2 ? "cs" : which ? "ps" : "vs", unit,
                          (unsigned long long)img.Address(), unsigned(img.width) + 1, unsigned(img.height) + 1,
                          unsigned(img.GetDataFmt()), unsigned(img.GetNumberFmt()), int(sel.r), int(sel.g), int(sel.b), int(sel.a),
                          int(kind), image, image == g_placeholders[int(kind)].descriptor ? "(placeholder)"
                                            : g_compute_images.count(img.Address()) ? "(compute)" : "");
            g_draw_detail += b;
            /* a T# whose address holds nothing (0, or an offset the WAD loader never relocated,
             * log 144): its words, and where in guest memory the draw found it */
            if (img.Valid() && !g_targets.count(img.Address()) && !g_compute_images.count(img.Address()) &&
                (img.Address() == 0 || !Gow3Common::GuestReadable(img.Address(), 256)))
                DescribeBadSharp(img, st.info->images[slot->image], *st.info);
            /* the same address with another format or size in this frame: from then on every T# at
             * that address is described with where it came from (deduplicated by its words) */
            if (img.Valid() && img.Address() && kind == Kind::Tex2D && !g_targets.count(img.Address())) {
                static std::unordered_map<uint64_t, uint64_t> seen; /* address: format and size */
                static std::unordered_set<uint64_t> conflicts;
                static uint64_t seen_frame = ~0ull;
                if (seen_frame != g_frame) seen.clear(), seen_frame = g_frame;
                std::array<uint32_t, 8> w{};
                std::memcpy(w.data(), &img, sizeof(w));
                const uint64_t key = (uint64_t((w[1] >> 20) & 0x3ff) << 32) | (w[2] & 0x0fffffffu);
                auto [it, fresh] = seen.try_emplace(img.Address(), key);
                if (!fresh && it->second != key && conflicts.size() < 64) conflicts.insert(img.Address());
                if (conflicts.count(img.Address())) DescribeBadSharp(img, st.info->images[slot->image], *st.info, true);
            }
            /* the cache's copy: loaded when, and whether guest memory still matches it */
            if (img.Valid() && img.Address() && !g_targets.count(img.Address())) {
                auto lo = g_textures.lower_bound(std::make_pair(img.Address(), uint64_t(0)));
                if (lo != g_textures.end() && lo->first.first == img.Address()) {
                    const GuestTex& gt = lo->second;
                    const bool same = TextureSum(img.Address(), gt.span) == gt.hash && TextureDense(img.Address(), gt.span) == gt.dense;
                    char c[96];
                    std::snprintf(c, sizeof(c), "[cache f%llu %s%s]", (unsigned long long)gt.loaded_frame, same ? "igual" : "DIFERENTE",
                                  gt.pending ? " pendente" : "");
                    g_draw_detail += c;
                } else {
                    g_draw_detail += "[fora do cache]";
                }
            }
        } else if (g_dk_debug) {
            char b[64];
            std::snprintf(b, sizeof(b), " %s_t%d=k%d/i%u/s%u", which == 2 ? "cs" : which ? "ps" : "vs", unit, int(kind), image, sampler);
            g_draw_detail += b;
        }
    }
    if (count) dkCmdBufBindTextures(g_cmd, stage, 0, handles, count);
    g_last_tex_pure = storable && !g_upload_failed && !g_skip_textures;
    if (memo) {
        if (storable && !g_upload_failed) {
            TexMemo& m = *memo;
            m.h1 = h1, m.h2 = h2, m.gen = g_tex_memo_gen, m.front_gen = g_tex_front_gen, m.count = count, m.top = top;
            std::memcpy(m.handles, handles, count * sizeof(handles[0]));
            std::memcpy(m.scales, scales, top * 4 * sizeof(float));
        } else {
            g_tex_memo_unsafe++;
        }
    }
    if (g_tracing && count && stage == DkStage_Fragment) { /* (A237) the handles bound, against the constbuf copy */
        std::string hs = " [handles ps";
        for (uint32_t i = 0; i < count && i < 4; i++) {
            char h[16];
            std::snprintf(h, sizeof(h), " %08x", unsigned(handles[i]));
            hs += h;
        }
        g_draw_detail += hs + "]";
    }
}

void BindTextures(DkProgram& p, int which, float scales[Gow3Common::MaxTextureUnits * 4]) {
    SubTimer timer(SubTextures);
    BindStageTextures(which ? p.ps : p.vs, p.units[which], which ? DkStage_Fragment : DkStage_Vertex, which, scales);
}

/* --------------------------------------------------------------------------------------------
 * Vertex inputs (as the GL renderer: interleaved attributes uploaded once)
 * ------------------------------------------------------------------------------------------ */
constexpr uint32_t MaxVertexBytes = 4u << 20;
constexpr uint32_t MaxAttribs = 16;

struct VertexFormat {
    DkVtxAttribSize size = DkVtxAttribSize(0);
    DkVtxAttribType type = DkVtxAttribType_None;
    bool valid = false;
};

VertexFormat VertexFormatOf(AmdGpu::DataFormat d, AmdGpu::NumberFormat n, InputKind input) {
    using DF = AmdGpu::DataFormat;
    using NF = AmdGpu::NumberFormat;
    VertexFormat f;
    int comps = 0, bits = 32;
    switch (d) {
    case DF::Format8: comps = 1; bits = 8; break;
    case DF::Format8_8: comps = 2; bits = 8; break;
    case DF::Format8_8_8_8: comps = 4; bits = 8; break;
    case DF::Format16: comps = 1; bits = 16; break;
    case DF::Format16_16: comps = 2; bits = 16; break;
    case DF::Format16_16_16_16: comps = 4; bits = 16; break;
    case DF::Format32: comps = 1; break;
    case DF::Format32_32: comps = 2; break;
    case DF::Format32_32_32: comps = 3; break;
    case DF::Format32_32_32_32: comps = 4; break;
    case DF::Format2_10_10_10: f.size = DkVtxAttribSize_10_10_10_2; break;
    case DF::Format10_11_11:
    case DF::Format11_11_10: f.size = DkVtxAttribSize_11_11_10; break;
    default: return f; /* unsupported: the attribute reads zero */
    }
    if (comps) {
        static const DkVtxAttribSize sizes[3][4] = {
            {DkVtxAttribSize_1x8, DkVtxAttribSize_2x8, DkVtxAttribSize_3x8, DkVtxAttribSize_4x8},
            {DkVtxAttribSize_1x16, DkVtxAttribSize_2x16, DkVtxAttribSize_3x16, DkVtxAttribSize_4x16},
            {DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32},
        };
        f.size = sizes[bits == 8 ? 0 : bits == 16 ? 1 : 2][comps - 1];
    }
    const bool is_signed = n == NF::Snorm || n == NF::Sscaled || n == NF::Sint || n == NF::SnormNz;
    if (input != InputKind::Float) f.type = is_signed ? DkVtxAttribType_Sint : DkVtxAttribType_Uint; /* raw bits */
    else if (n == NF::Float || f.size == DkVtxAttribSize_11_11_10) f.type = DkVtxAttribType_Float;
    else if (n == NF::Unorm) f.type = DkVtxAttribType_Unorm;
    else if (n == NF::Snorm || n == NF::SnormNz) f.type = DkVtxAttribType_Snorm;
    else if (n == NF::Uscaled) f.type = DkVtxAttribType_Uscaled;
    else if (n == NF::Sscaled) f.type = DkVtxAttribType_Sscaled;
    else if (n == NF::Uint) f.type = DkVtxAttribType_Uint;
    else if (n == NF::Sint) f.type = DkVtxAttribType_Sint;
    else f.type = DkVtxAttribType_Float;
    f.valid = true;
    return f;
}

/* A guest pointer the game stored as a 32-bit offset from where it was written (FUN_000dbaa0
 * stores every vertex stream outside the video arena that way, relative to its slot in the draw
 * packet): on the PS4 the two are a few GB apart at most, here the packet (engine heap, stack
 * region) and the stream (a block mapped from the heap) are tens of GB apart and the offset
 * wraps, so the V# lands a multiple of 4 GB away with the low 32 bits right (logs 162, 176).
 *
 * Log 177: the wrapped address fell in readable memory (the engine heap reserved on demand, zero)
 * and nothing was moved: the water drew nothing. The GPU reads only memory the game mapped, so the
 * test is the game's own mappings (x64ctx.c): a stream outside the arena stays where it is when it
 * lies in one; otherwise the nearest multiple of 4 GB away that does is taken (a block mapped from
 * the heap before a large mapping on demand), and without any, the memory holding data as before.
 * The answers are kept per address until the game maps or releases memory. Returns the address
 * to read (`address` itself when nothing better is found). */
extern "C" {
int gow3_guest_block_contains(uint64_t addr);
void gow3_guest_block_bounds(uint64_t* lo, uint64_t* hi);
uint32_t gow3_guest_block_generation(void);
}
bool g_exact_blocks = true; /* live_cmd "blocks 0|1": the game's malloc blocks decide the window (gow3_guest_blocks.cpp) */
uint64_t g_exact_block_hits = 0;

uint64_t ResolveStream(uint64_t address, uint64_t bytes, uint32_t program) {
    SubTimer timer(SubResolve);
    constexpr int64_t Window = int64_t(1) << 32;
    static std::unordered_map<uint64_t, uint64_t> answers;
    static std::unordered_map<uint64_t, int64_t> window_shift; /* address >> 32: last shift found */
    static uint32_t generation = ~0u, block_generation = ~0u;
    static bool exact_was = true;
    static int logs;
    const uint32_t now = gow3_direct_map_generation(), blocks_now = gow3_guest_block_generation();
    static AddrFront<13> front;
    if (now != generation || blocks_now != block_generation || exact_was != g_exact_blocks || answers.size() > 8192)
        answers.clear(), front.Clear(), generation = now, block_generation = blocks_now, exact_was = g_exact_blocks;
    uint64_t known;
    if (g_addr_fronts && front.Find(address, known)) return known;
    if (auto it = answers.find(address); it != answers.end()) {
        front.Put(address, it->second);
        return it->second;
    }
    uint64_t arena_size = 0;
    const uint64_t arena = gow3_video_arena(&arena_size);
    const auto mapped = [&](uint64_t at) {
        if (at < 0x10000 || at >= (1ull << 40) || (arena_size && at - arena < arena_size)) return 0;
        return gow3_direct_map_at(at, 16); /* the base: a V#'s size may run past its block */
    };
    const int here = mapped(address);
    /* with the near region the engine's relative pointers no longer wrap: an address inside the
     * memory reserved on demand (the arena, the near region, the pool) is where the data is (log
     * 205: the particles' streams in the arena moved to another window gave screen-wide triangles) */
    static int near_known = -1;
    if (near_known < 0) {
        uintptr_t b = 0;
        size_t s = 0;
        near_known = lazy_mem_near_region(&b, &s) ? 1 : -1;
    }
    if (here || (near_known > 0 && lazy_mem_contains(reinterpret_cast<const void*>(uintptr_t(address))))) {
        answers[address] = address;
        front.Put(address, address);
        return address;
    }
    int64_t best = 0;
    int best_kind = 0;
    std::string seen;
    /* a block of direct memory, then one of flexible memory, then the large mapping on demand;
     * the nearest first within a kind */
    const auto rank = [](int kind) { return kind == 1 ? 3 : kind == 3 ? 2 : kind == 2 ? 1 : 0; };
    const auto consider = [&](int64_t k, int kind) {
        char b[48];
        std::snprintf(b, sizeof(b), " %lld(%s)", (long long)k, kind == 1 ? "mapeado" : kind == 3 ? "flexivel" : "sob demanda");
        if (seen.size() < 200) seen += b;
        if (!best || rank(kind) > rank(best_kind)) best = k, best_kind = kind;
    };
    const uint64_t window = address >> 32;
    if (auto w = window_shift.find(window); w != window_shift.end()) {
        const int kind = mapped(address + uint64_t(w->second * Window));
        if (kind == 1) best = w->second, best_kind = 1;
    }
    if (!best)
        for (int64_t d = 1; d <= 0xff; d++)
            for (const int64_t k : {-d, d})
                if (const int kind = mapped(address + uint64_t(k * Window))) consider(k, kind);
    const char* how = best_kind == 1 ? "bloco mapeado" : best_kind == 3 ? "memoria flexivel" : best_kind == 2 ? "mapeamento sob demanda" : nullptr;
    uint64_t result = address;
    /* no direct mapping: the game's own malloc blocks say exactly which 4 GB window holds it
     * (the engine rebuilds such pointers from 32-bit offsets, gow3_guest_blocks.cpp) */
    bool exact = false;
    if (!best && g_exact_blocks) {
        uint64_t lo = 0, hi = 0;
        gow3_guest_block_bounds(&lo, &hi);
        if (lo < hi) {
            const int64_t from = (int64_t(lo >> 32) - int64_t(address >> 32)) - 1, to = (int64_t((hi - 1) >> 32) - int64_t(address >> 32)) + 1;
            int64_t found = INT64_MIN;
            for (int64_t k = std::max<int64_t>(from, -0xff); k <= std::min<int64_t>(to, 0xff); k++) {
                const uint64_t at = address + uint64_t(k * Window);
                if (at >= 0x10000 && at < (1ull << 40) && gow3_guest_block_contains(at) &&
                    (found == INT64_MIN || std::llabs(k) < std::llabs(found)))
                    found = k;
            }
            if (found != INT64_MIN) {
                exact = true;
                g_exact_block_hits++;
                best = found;
                result = address + uint64_t(found * Window);
                how = "bloco do jogo";
            }
        }
    }
    if (exact) {
        /* found (k may be 0: the pointer was right) */
    } else if (best) {
        window_shift[window] = best;
        result = address + uint64_t(best * Window);
    } else if (!Gow3Common::GuestReadable(address, 16) || !gow3_guest_data_at(address, bytes)) {
        /* no mapping anywhere: memory holding data, as before (heap first) */
        for (int64_t d = 1; d <= 0xff && !best; d++)
            for (const int64_t k : {-d, d})
                if (const uint64_t at = address + uint64_t(k * Window);
                    at >= 0x10000 && at < (1ull << 40) && !(arena_size && at - arena < arena_size) && gow3_guest_data_at(at, bytes) == 2) {
                    best = k;
                    break;
                }
        if (best) result = address + uint64_t(best * Window), how = "heap (sem mapeamento)";
    }
    answers[address] = result;
    front.Put(address, result);
    static int kept_logs;
    const bool kept_with_data = !exact && !best && Gow3Common::GuestReadable(address, 16) && gow3_guest_data_at(address, bytes);
    /* a pointer found right inside one of the game's blocks is not news (it filled the 32 lines, log 205) */
    if (logs < 32 && !(exact && !best) && (!kept_with_data || kept_logs++ < 3)) {
        logs++;
        char b[480];
        std::snprintf(b, sizeof(b), "[deko3d] ponteiro distante: programa %u, V# em 0x%llx (%s) %s 0x%llx (%lld x 4 GB, %s); candidatos:%s",
                      program, (unsigned long long)address,
                      !Gow3Common::GuestReadable(address, 16) ? "ilegivel" : gow3_guest_data_at(address, bytes) ? "legivel com dados, fora dos mapeamentos" : "legivel, vazio",
                      best ? "lido em" : "ficou em", (unsigned long long)result, (long long)best, how ? how : "-",
                      seen.empty() ? " nenhum" : seen.c_str());
        Log(b);
    }
    return result;
}

void BindVertexInputs(const DkProgram& p, const Regs& regs, uint32_t vertices, uint32_t instances) {
    SubTimer timer(SubVertexInputs);
    struct Input {
        uint32_t loc;
        uint64_t base;
        uint32_t stride, bytes, divisor;
        VertexFormat fmt;
    };
    Input inputs[MaxAttribs];
    int count = 0;
    uint32_t max_loc = 0;
    bool used[MaxAttribs] = {};
    if (p.fetch) {
        using Rate = Shader::Gcn::VertexAttribute::InstanceIdType;
        for (const auto& attrib : p.fetch->attributes) {
            const uint32_t loc = attrib.semantic;
            if (loc >= MaxAttribs) continue;
            used[loc] = true;
            max_loc = std::max(max_loc, loc + 1);
            auto v = attrib.GetSharp(*p.vs.info);
            if (v.base_address) {
                uint64_t arena_size = 0;
                const uint64_t arena = gow3_video_arena(&arena_size);
                if (!arena_size || v.base_address - arena >= arena_size)
                    v.base_address = ResolveStream(v.base_address, std::max<uint32_t>(v.GetSize(), 16), p.number);
            }
            const auto fmt = VertexFormatOf(v.GetDataFmt(), v.GetNumberFmt(), p.inputs[loc]);
            if (g_tracing) {
                /* each attribute: location, data/number format, stride, and its first element as
                 * words and floats (log 142: the chest's "Segurar" drawn, not seen) */
                char b[200];
                int n = std::snprintf(b, sizeof(b), " a%u=fmt%u/%u st%u%s", loc, unsigned(v.GetDataFmt()), unsigned(v.GetNumberFmt()),
                                      unsigned(v.GetStride()), fmt.valid ? "" : "(NAO SUPORTADO: zero)");
                if (v.base_address && Gow3Common::GuestReadable(v.base_address, 16)) {
                    uint32_t w[4];
                    std::memcpy(w, reinterpret_cast<const void*>(uintptr_t(v.base_address)), 16);
                    float f[4];
                    std::memcpy(f, w, 16);
                    n += std::snprintf(b + n, sizeof(b) - n, "{%08x %08x %08x %08x | %.3g %.3g %.3g %.3g}", w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
                }
                g_draw_detail += b;
            }
            /* a V# whose memory cannot be read: the attribute reads zero (log 161: program 258,
             * the Styx water in Hades, its stride-28 stream with the position). Its words, the
             * memory there, and the attribute the user data put it in, a few times per session */
            if (v.base_address == 0 || !Gow3Common::GuestReadable(v.base_address, 16)) {
                static int reports;
                if (reports < 24) {
                    reports++;
                    uint32_t w[4];
                    std::memcpy(w, &v, sizeof(w));
                    uint64_t mi[5];
                    gow3_query_memory(v.base_address, mi);
                    char b[320];
                    std::snprintf(b, sizeof(b), "[deko3d] V# ilegivel: programa %u frame %llu a%u fmt%u/%u st%u base 0x%llx tamanho %u; "
                                  "V# %08x %08x %08x %08x; memoria rc 0x%x tipo %u perm %u em 0x%llx+0x%llx; fetch %zu atributos, VS 0x%llx",
                                  p.number, (unsigned long long)g_frame, loc, unsigned(v.GetDataFmt()), unsigned(v.GetNumberFmt()),
                                  unsigned(v.GetStride()), (unsigned long long)v.base_address, unsigned(v.GetSize()), w[0], w[1], w[2], w[3], unsigned(mi[0]),
                                  unsigned(mi[1]), unsigned(mi[2]), (unsigned long long)mi[3], (unsigned long long)mi[4],
                                  p.fetch->attributes.size(), (unsigned long long)(regs.vs_program.address << 8));
                    Log(b);
                }
            }
            if (!fmt.valid || !v.base_address) continue;
            if (loc == 0 && p.inputs[loc] == InputKind::Float && attrib.GetStepRate() == Rate::None) {
                g_lc.pos_base = v.base_address, g_lc.pos_stride = uint32_t(v.GetStride()), g_lc.pos_size = fmt.size, g_lc.pos_type = fmt.type;
            }
            const auto rate = attrib.GetStepRate();
            const u32 divisor = rate == Rate::None ? 0
                                : rate == Rate::OverStepRate0 ? regs.vgt_instance_step_rate_0
                                : rate == Rate::OverStepRate1 ? regs.vgt_instance_step_rate_1
                                                              : 1;
            const uint64_t elements = rate == Rate::None ? vertices : instances / std::max<u32>(divisor, 1) + 1;
            const uint64_t reach = v.GetStride() ? elements * v.GetStride() + 16 : 16;
            const uint32_t bytes = uint32_t(std::min<uint64_t>({reach, std::max<uint32_t>(v.GetSize(), 16), MaxVertexBytes}));
            inputs[count++] = {loc, v.base_address, uint32_t(v.GetStride()), bytes, divisor, fmt};
        }
    }
    /* all of them, every draw: deko3d rewrites only the states given, and an input the shader
     * declares but the fetch does not feed kept a previous draw's state (another buffer slot,
     * maybe one never bound: a GPU page fault) */
    DkVtxAttribState attribs[DK_MAX_VERTEX_ATTRIBS];
    for (uint32_t loc = 0; loc < DK_MAX_VERTEX_ATTRIBS; loc++) {
        attribs[loc] = DkVtxAttribState{};
        attribs[loc].isFixed = 1; /* inputs without data read zero */
        attribs[loc].size = DkVtxAttribSize_1x32;
        attribs[loc].type = DkVtxAttribType_Float;
    }
    DkVtxBufferState buffers[MaxAttribs];
    DkBufExtents extents[MaxAttribs];
    uint32_t nbuf = 0;
    bool grouped[MaxAttribs] = {};
    /* the groups first (A364: their cache slots asked for together), then each one bound */
    struct Group {
        int lead, n;
        int members[MaxAttribs];
        uint64_t start;
        uint32_t bytes;
    };
    Group groups[MaxAttribs];
    int ngroups = 0;
    for (int i = 0; i < count; i++) {
        if (grouped[i]) continue;
        Group& g = groups[ngroups++];
        g.lead = i, g.n = 0;
        uint64_t start = inputs[i].base, end = inputs[i].base + inputs[i].bytes;
        for (int j = i; j < count; j++) {
            const Input& a = inputs[j];
            const bool same = j == i || (!grouped[j] && a.stride && a.stride == inputs[i].stride && a.divisor == inputs[i].divisor &&
                                         (a.base > inputs[i].base ? a.base - inputs[i].base : inputs[i].base - a.base) < a.stride);
            if (!same) continue;
            grouped[j] = true;
            g.members[g.n++] = j;
            start = std::min(start, a.base);
            end = std::max<uint64_t>(end, a.base + a.bytes);
        }
        g.start = start;
        g.bytes = uint32_t(std::min<uint64_t>(end - start, MaxVertexBytes + 4096));
    }
    if (g_pref_early && g_vertex_cache && ngroups > 1) {
        for (int k = 0; k < ngroups; k++) __builtin_prefetch(&RangeFront(RangeKey{groups[k].start, groups[k].bytes}));
        for (int k = 0; k < ngroups; k++) {
            const RangeKey rk{groups[k].start, groups[k].bytes};
            const RangeFrontSlot& f = RangeFront(rk);
            if (f.entry && f.key == rk) __builtin_prefetch(f.entry);
        }
    }
    for (int k = 0; k < ngroups; k++) {
        const int i = groups[k].lead, n = groups[k].n;
        const int* members = groups[k].members;
        const uint64_t start = groups[k].start;
        const uint32_t bytes = groups[k].bytes;
        if (!Gow3Common::GuestReadable(start, bytes)) continue;
        const void* src = reinterpret_cast<const void*>(uintptr_t(start));
        DkGpuAddr addr = CachedRangeFor(src, bytes, 0, nullptr);
        const bool cached = addr != 0;
        if (!addr) addr = UploadShared(src, bytes, UpVertices);
        if (!addr) continue;
        const uint32_t id = nbuf++;
        buffers[id] = DkVtxBufferState{inputs[i].stride, inputs[i].divisor};
        extents[id] = DkBufExtents{addr, bytes};
        if (g_tracing) {
            char b[96];
            std::snprintf(b, sizeof(b), " vb%u=0x%llx+%u st%u%s", id, (unsigned long long)start, bytes, inputs[i].stride,
                          cached ? "(cache)" : "(ring)");
            g_draw_detail += b;
        } else if (g_dk_debug) {
            char b[96];
            std::snprintf(b, sizeof(b), " vb%u=0x%llx+%u st%u", id, (unsigned long long)addr, bytes, inputs[i].stride);
            g_draw_detail += b;
        }
        for (int m = 0; m < n; m++) {
            const Input& a = inputs[members[m]];
            DkVtxAttribState& s = attribs[a.loc];
            s.isFixed = 0;
            s.bufferId = id;
            s.offset = uint32_t(a.base - start) & 0x3fff;
            s.size = a.fmt.size;
            s.type = a.fmt.type;
        }
    }
    (void)used;
    (void)max_loc;
    dkCmdBufBindVtxAttribState(g_cmd, attribs, DK_MAX_VERTEX_ATTRIBS);
    if (nbuf) {
        dkCmdBufBindVtxBufferState(g_cmd, buffers, nbuf);
        uint32_t nbind = nbuf;
        if (g_cmd_edge.load(std::memory_order_relaxed)) {
            /* the test binds 3 at least (few draws have 3: none in the Olympus city): the streams past nbuf, off by
             * the state above, get the first buffer */
            for (; nbind < 3; nbind++) extents[nbind] = extents[0];
            CmdEdgeInject(nbind);
        }
        if (g_vtx_one) {
            for (uint32_t b = 0; b < nbind; b++) dkCmdBufBindVtxBuffers(g_cmd, b, &extents[b], 1); /* A318 */
        } else {
            dkCmdBufBindVtxBuffers(g_cmd, 0, extents, nbind);
        }
    }
}

/* --------------------------------------------------------------------------------------------
 * Clears (fast clears through metadata, depth clears by draw)
 * ------------------------------------------------------------------------------------------ */

/* A252: whether the HTILE at `htile` (one dword per 8x8 tile of the depth target) says its tiles are cleared: ZMask (bits
 * 3:0) 0 = the tile reads as DB_DEPTH_CLEAR. A HTILE the game never wrote (fresh memory, zero) is all cleared on the
 * PS4, so a depth buffer it never cleared still tests against the clear value there; ours started as 0.0 (the
 * cutscenes' quad at z 0.5 with LEQUAL failed everywhere, A245-A248). 64 dwords sampled across the surface. */
bool HtileSaysCleared(uint64_t htile, const Regs& regs) {
    const auto& db = regs.depth_buffer;
    const uint64_t tiles = uint64_t((db.Pitch() + 7) / 8) * uint64_t((db.Height() + 7) / 8);
    if (!tiles || !gow3_guest_readable(htile, tiles * 4)) return false;
    const volatile uint32_t* words = reinterpret_cast<const volatile uint32_t*>(uintptr_t(htile));
    for (uint64_t i = 0; i < 64; i++)
        if (words[i * (tiles - 1) / 63] & 0xf) return false;
    return true;
}

bool ApplyClears(const Regs& regs, const bool color[4], bool depth) {
    using Mode = AmdGpu::ColorControl::OperationMode;
    const Mode mode = regs.color_control.mode;
    for (u32 cb = 0; cb < 4; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!color[cb] || !col.info.fast_clear || !col.CmaskAddress()) continue;
        if (!Gow3Common::TakeMetaClear(col.CmaskAddress(), false)) continue;
        const auto value = Gow3Common::ClearColor(col);
        dkCmdBufClearColorFloat(g_cmd, cb, DkColorMask_RGBA, value[0], value[1], value[2], value[3]);
        Gow3Common::CountMetaClearApplied();
    }
    bool depth_only_clear = false;
    if (depth) {
        const auto& dc = regs.depth_control;
        const uint64_t htile = regs.depth_buffer.z_info.tile_surface_enable ? regs.depth_htile_data_base.GetAddress() : 0;
        static uint64_t last_htile; /* A292: the set's insert per draw (~0.6% of the GPU thread) only for another HTILE */
        const bool first = htile && g_htile_first && htile != last_htile && g_htile_seen.insert(htile).second;
        if (htile && g_htile_first) last_htile = htile;
        const bool by_meta = htile && Gow3Common::TakeMetaClear(htile, true);
        const bool by_draw = regs.depth_render_control.depth_clear_enable && dc.depth_enable && dc.depth_write_enable;
        const bool by_first = first && !by_draw && HtileSaysCleared(htile, regs);
        if (first) {
            char msg[224];
            std::snprintf(msg, sizeof(msg), "[deko3d] HTILE 0x%llx visto pela 1a vez (profundidade 0x%llx %ux%u, func %u, limpeza %g): %s",
                          (unsigned long long)htile, (unsigned long long)regs.depth_buffer.DepthAddress(), regs.depth_buffer.Pitch(),
                          regs.depth_buffer.Height(), unsigned(dc.depth_func), double(regs.depth_clear),
                          by_draw ? "limpo pelo proprio draw" : by_first ? "memoria diz LIMPO -> profundidade limpa" : "memoria nao diz limpo");
            Log(msg);
        }
        if (by_meta || by_draw || by_first) {
            dkCmdBufClearDepthStencil(g_cmd, true, regs.depth_clear, 0, 0);
            Gow3Common::CountMetaClearApplied();
        }
        depth_only_clear = by_draw && !regs.color_target_mask.raw;
    }
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress) return false;
    return !depth_only_clear;
}

/* The render targets bound last (rebinding the same ones costs a pipeline flush on Maxwell) */
struct BoundTargets {
    const DkImage* color[4] = {};
    DkImageFormat format[4] = {};
    const DkImage* depth = nullptr;
    uint32_t width = 0, height = 0;
    bool operator==(const BoundTargets& o) const {
        return std::equal(std::begin(color), std::end(color), std::begin(o.color)) &&
               std::equal(std::begin(format), std::end(format), std::begin(o.format)) && depth == o.depth;
    }
};
BoundTargets g_bound;

void BindTargets(Target* color[4], DkImageFormat formats[4], Target* depth) {
    BoundTargets want;
    uint32_t w = 16384, h = 16384;
    for (int i = 0; i < 4; i++) {
        if (!color[i]) continue;
        want.color[i] = &color[i]->image;
        want.format[i] = formats[i];
        w = std::min(w, color[i]->width);
        h = std::min(h, color[i]->height);
    }
    if (depth) {
        want.depth = &depth->image;
        w = std::min(w, depth->width);
        h = std::min(h, depth->height);
    }
    want.width = w;
    want.height = h;
    if (want == g_bound && !g_rebind_targets) return;
    g_rebind_targets = false;
    g_bound = want;
    DkImageView views[4], depth_view;
    const DkImageView* ptrs[4] = {};
    uint32_t n = 0;
    const Target* first = nullptr;
    for (int i = 0; i < 4; i++) {
        if (color[i]) {
            views[i] = TargetView(*color[i], formats[i]);
            ptrs[i] = &views[i];
            n = i + 1;
            if (!first) first = color[i];
        }
    }
    /* gaps between color targets: deko3d dereferences every one of the first n */
    for (uint32_t i = 0; i < n; i++) {
        if (ptrs[i]) continue;
        views[i] = TargetView(*DummyTarget(first->width, first->height), DkImageFormat_None);
        ptrs[i] = &views[i];
    }
    if (depth) depth_view = TargetView(*depth, DkImageFormat_None);
    if (g_stamp_mem) {
        const Target* named = first ? first : depth;
        /* A273: the address kept in the target (GetTarget), not a walk of every target at each bind; the name only for a
         * pass not named yet (an snprintf per bind) */
        uint64_t address = named ? named->address : 0;
        if (named && (!address || g_targets.find(address) == g_targets.end() || &g_targets.find(address)->second != named))
            for (auto& [a, t] : g_targets)
                if (&t == named) address = a;
        g_render_pass_key = address ^ (depth && first ? 0x8000000000000000ull : 0) ^ (uint64_t(n) << 56);
        char name[96] = "";
        if (const auto known = g_pass_names.find(g_render_pass_key); known == g_pass_names.end() || known->second.empty())
            std::snprintf(name, sizeof(name), "alvo 0x%llx %ux%u fmt %d%s%s", (unsigned long long)address, w, h, named ? int(named->format) : 0,
                          depth && first ? " + profundidade" : "", n > 1 ? " (MRT)" : "");
        MarkPass(g_render_pass_key, name);
    }
    if (g_tile_flush == 1) gow3dk_tiled_cache_flush(g_cmd);
    else if (g_tile_flush == 2) dkCmdBufBarrier(g_cmd, DkBarrier_Tiles, 0);
    dkCmdBufBindRenderTargets(g_cmd, ptrs, n, depth ? &depth_view : nullptr);
    g_bind_epoch++; /* another target: the next draw binds everything (drawfast) */
    const DkScissor scissor{0, 0, w, h};
    dkCmdBufSetScissors(g_cmd, 0, &scissor, 1);
    g_scissor_cut = 0;
}

void MarkPass(uint64_t key, const char* name, uint32_t vertices, uint8_t kind, uint16_t light_turns) {
    auto& passes = g_pass[g_slot];
    if (!g_slots[g_slot].stamped || passes.size() >= MaxPassStamps) return;
    /* the captured frame's stamps count the samples that passed the depth test too (the report's
     * first word), so each draw shows how many pixels it shaded that survived (log 130) */
    /* Primitives (a wait for idle), not Full: Full also turns the list's prefetch off, a list split
     * each time, and ~2500 of them in Hades' captured frame failed the channel's kickoff at
     * dkQueueFlush (frame 7800, session 217) */
    if (g_gpu_prof || (g_draw_stamps[g_slot] && g_perfil_slot[g_slot])) dkCmdBufBarrier(g_cmd, DkBarrier_Primitives, 0);
    dkCmdBufReportCounter(g_cmd, g_draw_stamps[g_slot] ? DkCounter_SamplesPassed : DkCounter_Timestamp,
                          StampGpu(g_slot) + 64 + passes.size() * 16);
    passes.push_back({key, 0, vertices, kind, light_turns});
    auto& known = g_pass_names[key];
    if (known.empty()) known = name;
}

/* gpuperfil: the profile's report, in the log and in sdmc:/switch/gow3/gpuperfil.tsv (tools/gpu_perfil.py reads it).
 * Each draw's time less the fixed cost of a stamp (a wait for idle and a report with nothing between, measured at
 * the frame's start): what is left is the draw's own work, the pipeline's fill and drain included */
void PerfilReport() {
    const double frames = std::max(1, g_perfil_done);
    const double base = g_perfil_calib_n ? g_perfil_calib_ns / double(g_perfil_calib_n) : 0.0;
    const auto net = [&](double ns, uint64_t draws) { return std::max(0.0, ns - base * double(draws)); };
    std::unordered_map<uint32_t, const DkProgram*> by_number;
    for (const auto& [key, prog] : g_programs) by_number[prog->number] = prog.get();
    struct Row {
        uint32_t number;
        const PerfilProg* e;
        double net;
    };
    std::vector<Row> list;
    double raw_ns = 0, net_ns = 0, zero_ns = 0, lit_ns = 0, fast_ns = 0, kind_ns[DrawKinds] = {};
    uint64_t draws = 0, lit_vertices = 0, lit_turns = 0, zero = 0;
    for (const auto& [number, e] : g_perfil_prog) {
        const double n = net(e.ns, e.draws);
        list.push_back({number, &e, n});
        raw_ns += e.ns, net_ns += n, zero_ns += net(e.zero_ns, e.zero), draws += e.draws, zero += e.zero;
        for (int k = 0; k < DrawKinds; k++) kind_ns[k] += net(e.kind_ns[k], e.kind_draws[k]);
        const auto it = by_number.find(number);
        if (it != by_number.end() && it->second->lc_state == 2) {
            lit_ns += n, lit_vertices += e.vertices, lit_turns += e.turns;
            if (it->second->has_fast) fast_ns += n;
        }
    }
    std::sort(list.begin(), list.end(), [](const Row& x, const Row& y) { return x.net > y.net; });
    const auto ms = [&](double ns) { return ns / frames / 1e6; };
    const double share = net_ns > 0 ? 100.0 / net_ns : 0;
    char b[512];
    std::snprintf(b, sizeof(b), "[deko3d] gpuperfil: %d quadros; GPU %.1f ms/quadro com as esperas; draws %.1f ms medidos (%.0f draws), "
                  "%.1f ms sem o custo fixo do carimbo (%.1f us cada, %llu medidos); o resto (troca de alvo, copias, compute) %.1f ms",
                  g_perfil_done, ms(g_perfil_frame_ns), ms(raw_ns), draws / frames, ms(net_ns), base / 1e3, (unsigned long long)g_perfil_calib_n,
                  ms(g_perfil_other_ns));
    Log(b);
    std::snprintf(b, sizeof(b), "[deko3d] gpuperfil por tipo (liquido): EQUAL sobre a pre-passada %.1f ms, escrevendo profundidade %.1f, testando sem "
                  "escrever %.1f, sem profundidade %.1f; draws sem amostra %.1f ms (%.0f draws); VS com laco de luz %.1f ms (%.0f%%; %.1f ms com o "
                  "VS rapido), %.0f mil vertices, %.1f voltas por vertice", ms(kind_ns[KindEqual]), ms(kind_ns[KindDepthWrite]),
                  ms(kind_ns[KindDepthTest]), ms(kind_ns[KindNoDepth]), ms(zero_ns), zero / frames, ms(lit_ns), lit_ns * share, ms(fast_ns),
                  lit_vertices / frames / 1000, lit_vertices ? double(lit_turns) / lit_vertices : 0.0);
    Log(b);
    std::string line = "[deko3d] gpuperfil, programas mais caros (liquido):";
    FILE* tsv = std::fopen("sdmc:/switch/gow3/gpuperfil.tsv", "w");
    if (tsv) {
        std::fprintf(tsv, "# gpuperfil quadros=%d gpu_ms=%.3f draws_ms=%.3f liquido_ms=%.3f carimbo_us=%.3f resto_ms=%.3f\n", g_perfil_done,
                     ms(g_perfil_frame_ns), ms(raw_ns), ms(net_ns), base / 1e3, ms(g_perfil_other_ns));
        std::fprintf(tsv, "programa\tms\tpct\tdraws\tvertices\tamostras\tvoltas_luz\tsem_amostra\tms_sem_amostra\tms_equal\tms_escreve\tms_testa\t"
                          "ms_sem_prof\tlaco_luz\tvs_rapido\tvs_regs\tps_regs\tvs_code\tps_code\tefeito\tms_medido\n");
    }
    static const char* kinds[DrawKinds] = {"EQUAL", "escreve", "testa", "sem prof"};
    for (size_t i = 0; i < list.size(); i++) {
        const uint32_t number = list[i].number;
        const PerfilProg& e = *list[i].e;
        const auto it = by_number.find(number);
        const DkProgram* prog = it != by_number.end() ? it->second : nullptr;
        double kn[DrawKinds];
        for (int k = 0; k < DrawKinds; k++) kn[k] = net(e.kind_ns[k], e.kind_draws[k]);
        const int dominant = int(std::max_element(e.kind_ns, e.kind_ns + DrawKinds) - e.kind_ns);
        const double turns = e.vertices ? double(e.turns) / e.vertices : 0;
        if (i < 20) {
            char t[24] = "";
            if (turns > 0) std::snprintf(t, sizeof(t), " luz %.1f", turns);
            std::snprintf(b, sizeof(b), " | %u: %.2f ms (%.0f%%) %.0f draws %.0f mil vert %.0f mil amostras%s %s", number, ms(list[i].net),
                          list[i].net * share, e.draws / frames, e.vertices / frames / 1000, e.samples / frames / 1000, t, kinds[dominant]);
            line += b;
        }
        if (tsv)
            std::fprintf(tsv, "%u\t%.4f\t%.2f\t%.2f\t%.0f\t%.0f\t%.2f\t%.2f\t%.4f\t%.4f\t%.4f\t%.4f\t%.4f\t%d\t%d\t%u\t%u\t%016llx\t%016llx\t%u\t%.4f\n",
                         number, ms(list[i].net), list[i].net * share, e.draws / frames, e.vertices / frames, e.samples / frames, turns,
                         e.zero / frames, ms(net(e.zero_ns, e.zero)), ms(kn[KindEqual]), ms(kn[KindDepthWrite]), ms(kn[KindDepthTest]),
                         ms(kn[KindNoDepth]), prog && prog->lc_state == 2, prog && prog->has_fast, prog ? prog->gprs[StageVs] : 0u,
                         prog ? prog->gprs[StagePs] : 0u, (unsigned long long)(prog ? prog->vs_code : 0),
                         (unsigned long long)(prog ? prog->ps_code : 0), prog ? unsigned(prog->effect) : 0u, ms(e.ns));
    }
    Log(line);
    if (tsv) std::fclose(tsv);
    Log(std::string("[deko3d] gpuperfil: ") + (tsv ? "tabela em sdmc:/switch/gow3/gpuperfil.tsv" : "a tabela nao pode ser gravada no SD"));
    g_perfil_target = g_perfil_done = 0;
    g_perfil_prog.clear();
}

/* gpuperfil: a measured frame's stamps summed (each until the next stamp, the last until the frame's end) */
void PerfilFrame(const std::vector<PassStamp>& passes, const volatile uint64_t* st) {
    const auto at = [&](size_t i, int word) { return uint64_t(st[(64 + i * 16) / 8 + word]); };
    for (size_t i = 0; i < passes.size(); i++) {
        const uint64_t t0 = at(i, 1), t1 = i + 1 < passes.size() ? at(i + 1, 1) : uint64_t(st[3]);
        if (t1 < t0 || t1 - t0 > 1000000000ull) continue;
        const double ns = double(GpuNs(t1 - t0));
        const PassStamp& ps = passes[i];
        if (ps.key == PerfilCalibKey) {
            g_perfil_calib_ns += ns, g_perfil_calib_n++;
            continue;
        }
        if (ps.key >> 61 != 5) { /* 0xa...: a draw; the others are target changes, copies, dispatches */
            g_perfil_other_ns += ns;
            continue;
        }
        PerfilProg& e = g_perfil_prog[uint32_t(ps.key & 0xffffffff)];
        e.ns += ns, e.draws++, e.vertices += ps.vertices, e.turns += uint64_t(ps.light_turns) * ps.vertices;
        if (ps.kind < DrawKinds) e.kind_ns[ps.kind] += ns, e.kind_draws[ps.kind]++;
        if (i + 1 < passes.size()) {
            const uint64_t samples = at(i + 1, 0) - at(i, 0);
            e.samples += samples;
            if (!samples) e.zero++, e.zero_ns += ns;
        }
    }
    if (st[3] > st[1]) g_perfil_frame_ns += double(GpuNs(st[3] - st[1]));
    if (++g_perfil_done >= g_perfil_target) PerfilReport();
}

/* CPU time of each phase of the draws (system counter, 19.2 MHz), for the [GPU TEMPO] report */
enum Phase { PhaseTargets, PhaseProgram, PhaseState, PhaseBuffers, PhaseTextures, PhaseVertices, PhaseCall, PhaseCount };
uint64_t g_phase[PhaseCount];
struct PhaseClock {
    uint64_t last = gow3_sys_ticks();
    void Mark(Phase phase) {
        const uint64_t now = gow3_sys_ticks();
        g_phase[phase] += now - last;
        last = now;
    }
};

/* dk_debug: copies of deko3d's graphics driver constbuf (c[0x0] of every stage: base vertex and
 * instance, then per stage 32 texture handles, 8 image handles and 16 storage buffer descriptors
 * {address, size}) taken by the GPU before and after each draw. Its GPU address is not public:
 * it is read from the queue's work buffer, found in the DkQueue object by the sizes of its
 * sections (scratch, driver constbuf, 0x100 bytes of vertex runout). */
constexpr uint32_t DriverCbufBytes = 0x830, DriverStageBytes = 0x1a0;
DkGpuAddr g_driver_cbuf = 0;
const uint32_t* g_cbuf_before = nullptr;
const uint32_t* g_cbuf_after = nullptr;

DkGpuAddr FindDriverConstbuf() {
    const uint32_t* w = reinterpret_cast<const uint32_t*>(g_queue);
    /* past libnx's NvGpuChannel (0x800 GPFIFO entries, 16 KB) and the queue's command state */
    constexpr uint32_t ScanWords = 8192;
    for (uint32_t i = 6; i + 6 < ScanWords; i++) {
        if (w[i] != 0 || !w[i + 1] || (w[i + 1] & 0x1ffff) || w[i + 2] < w[i + 1] || (w[i + 2] & 0xff)) continue;
        if ((w[i + 3] != DriverCbufBytes && w[i + 3] != 0x900) || w[i + 5] != 0x100) continue;
        uint64_t base;
        std::memcpy(&base, w + i - 6, 8); /* MemBlock::m_gpuAddrPitch, before the generic and compressed ones */
        if (!base || base >> 40) continue; /* the queue's own memory may sit below 4 GB */
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[deko3d] work buffer da fila: GPU 0x%llx, scratch %u KB, constbuf do driver em +0x%x",
                      (unsigned long long)base, w[i + 1] >> 10, w[i + 2]);
        Log(msg);
        return base + w[i + 2];
    }
    Log("[deko3d] constbuf do driver nao encontrado no DkQueue; inicio do objeto:");
    for (uint32_t row = 0; row < ScanWords; row += 16) {
        bool zero = true;
        for (uint32_t k = 0; k < 16; k++) zero &= !w[row + k];
        if (zero) continue;
        std::string line = "[deko3d]   +" + Hex(row * 4) + ":";
        for (uint32_t k = 0; k < 16; k++) line += " " + Hex(w[row + k]);
        Log(line);
    }
    return 0;
}

/* Records a copy of the driver constbuf into the upload ring: its CPU address */
const uint32_t* SnapshotDriverCbuf() {
    static const uint8_t zero[DriverCbufBytes] = {};
    const DkGpuAddr at = Upload(zero, DriverCbufBytes, 256);
    if (!at) return nullptr;
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    dkCmdBufCopyBuffer(g_cmd, g_driver_cbuf, at, DriverCbufBytes);
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    FrameSlot& s = g_slots[g_slot];
    return reinterpret_cast<const uint32_t*>(s.upload_cpu + (at - s.upload_gpu));
}

/* The storage descriptors of the vertex and pixel stages in a snapshot against what was bound;
 * "" when they agree */
std::string CbufMismatches(const uint32_t* cbuf) {
    std::string out;
    for (int which = 0; which < 2; which++) {
        const uint32_t base = (0x10 + (which ? 4 : 0) * DriverStageBytes + 0xa0) / 4;
        for (size_t i = 0; i < g_bound_ssbos[which].size(); i++) {
            const DkBufExtents& e = g_bound_ssbos[which][i];
            const uint32_t* d = cbuf + base + i * 4;
            if (d[0] == uint32_t(e.addr) && d[1] == uint32_t(e.addr >> 32) && d[2] == e.size) continue;
            char b[160];
            std::snprintf(b, sizeof(b), " %s ssbo%zu: 0x%08x%08x+%u (ligado 0x%llx+%u)", which ? "ps" : "vs", i, d[1], d[0], d[2],
                          (unsigned long long)e.addr, e.size);
            out += b;
        }
    }
    return out;
}

/* After the draw was waited for: what changed in the constbuf during it and whether its storage
 * descriptors were the bound ones before it (logged for the first 8 draws found) */
void CheckDriverCbuf(bool failed) {
    static int reports;
    if (!g_cbuf_before || reports >= 8) return;
    std::string what;
    const std::string before = CbufMismatches(g_cbuf_before);
    if (!before.empty()) what += " ANTES do draw:" + before;
    if (!failed && g_cbuf_after) {
        uint32_t changed = 0;
        std::string words;
        for (uint32_t w = 3; w < DriverCbufBytes / 4; w++) {
            if (g_cbuf_before[w] == g_cbuf_after[w]) continue;
            if (changed++ < 8) {
                char b[64];
                std::snprintf(b, sizeof(b), " +0x%x: 0x%08x->0x%08x", w * 4, g_cbuf_before[w], g_cbuf_after[w]);
                words += b;
            }
        }
        if (changed) what += " MUDOU durante o draw (" + std::to_string(changed) + " palavras):" + words;
    }
    if (what.empty() && !failed) return;
    reports++;
    Log("[deko3d] constbuf do driver, " + g_last_draw.substr(0, 80) + ":" + (what.empty() ? std::string(" igual ao ligado") : what));
}

/* dk_debug, after a GPU error: where its address came from. The faulting addresses of logs 64-73
 * all had the high word of our memory under a low word that reads as a float (0xbf800000 is
 * -1.0), so the low half of some address was overwritten. Looked for: the address stored whole
 * (64 bits) or as a 32-bit word in the memory the GPU reads, and descriptor table entries that
 * differ from what was written there. */
void DescriptorDifferences(const char* what, const uint8_t* table, const uint8_t* shadow, uint32_t count, uint32_t size) {
    uint32_t differ = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (std::memcmp(table + i * size, shadow + i * size, size) == 0) continue;
        if (differ++ >= 4) continue;
        std::string line = std::string("[deko3d] descritor de ") + what + " " + std::to_string(i) + " alterado:";
        for (uint32_t w = 0; w < size / 4; w++) {
            uint32_t now, was;
            std::memcpy(&now, table + i * size + w * 4, 4);
            std::memcpy(&was, shadow + i * size + w * 4, 4);
            line += " " + Hex(was) + (now != was ? "->" + Hex(now) : std::string());
        }
        Log(line);
    }
    Log(std::string("[deko3d] descritores de ") + what + " alterados: " + std::to_string(differ));
}

void FaultForensics() {
    char msg[200];
    std::snprintf(msg, sizeof(msg), "[deko3d] pericia da falha: endereco 0x%llx", (unsigned long long)g_fault_address);
    Log(msg);
    DescriptorDifferences("imagem", reinterpret_cast<const uint8_t*>(g_image_desc), reinterpret_cast<const uint8_t*>(g_image_shadow.data()),
                          MaxImageDescriptors, sizeof(DkImageDescriptor));
    DescriptorDifferences("sampler", reinterpret_cast<const uint8_t*>(g_sampler_desc),
                          reinterpret_cast<const uint8_t*>(g_sampler_shadow.data()), MaxSamplerDescriptors, sizeof(DkSamplerDescriptor));
    if (!g_fault_address) return;
    /* the fault is reported per 4 KB page: compare the address without its low 12 bits */
    const uint32_t low = uint32_t(g_fault_address) >> 12, high = uint32_t(g_fault_address >> 32);
    struct Region {
        const char* name;
        DkMemBlock mem;
    };
    const Region regions[] = {{"upload 0", g_slots[0].upload}, {"upload 1", g_slots[1].upload}, {"vertices", g_vcache_mem},
                              {"descritores", g_desc_mem},     {"ubos", g_ubo_mem}};
    for (const Region& r : regions) {
        const uint32_t* words = static_cast<const uint32_t*>(dkMemBlockGetCpuAddr(r.mem));
        const uint32_t count = dkMemBlockGetSize(r.mem) / 4;
        uint32_t pointers = 0, matches = 0;
        std::string where;
        for (uint32_t i = 0; i < count; i++) {
            if (words[i] >> 12 != low) continue;
            matches++;
            const bool pointer = i + 1 < count && words[i + 1] == high;
            pointers += pointer;
            if (matches <= 6 || (pointer && pointers <= 4)) {
                std::snprintf(msg, sizeof(msg), " +0x%x%s(%08x %08x %08x)", i * 4, pointer ? "[ptr]" : "", i ? words[i - 1] : 0, words[i],
                              i + 1 < count ? words[i + 1] : 0);
                where += msg;
            }
        }
        std::snprintf(msg, sizeof(msg), "[deko3d] pericia %s (GPU 0x%llx, CPU %p): %u palavras, %u como ponteiro", r.name,
                      (unsigned long long)dkMemBlockGetGpuAddr(r.mem), dkMemBlockGetCpuAddr(r.mem), matches, pointers);
        Log(msg + where);
    }
}

extern int g_recoveries;

/* A317 (issue #2: the Skorpius fight on two Switch Lites stopped at "ERRO NA GPU (fila em erro)" with nothing more said;
 * the release build has no dk_debug): a trail of the GPU's progress. The CPU keeps what each draw, dispatch and present
 * blit was by serial; every 4th draw, each dispatch and each blit report their serial into g_trail_mem once the GPU is
 * done with the work before them (dkCmdBufReportValue: a pipelined report, 7 command words, no wait; on every draw it
 * cost ~0.5 ms a frame of the GPU thread in the Helios fight, the words go to uncached command memory). When the
 * queue fails, the items after the last one reported were on the GPU: the culprit is among the first of them.
 * sdmc:/switch/gow3/dk_no_trilha or live_cmd "trilha 0" turn it off. */
struct TrailItem {
    uint32_t serial, frame, number; /* number: the program's */
    char kind;                      /* 'd' draw, 'c' dispatch, 'p' present blit */
    uint64_t vs, ps;
};
constexpr uint32_t TrailItems = 8192; /* two frames of draws and more */
TrailItem g_trail[TrailItems];
uint32_t g_trail_serial = 0;
DkMemBlock g_trail_mem = nullptr;
DkGpuAddr g_trail_gpu = 0;
bool g_trail_on = true;
std::atomic<int> g_fault_inject{0}; /* live_cmd "gpufalha 1": a GPU page fault after the next draw (tests this report) */

void TrailMark(char kind, uint32_t number, uint64_t vs, uint64_t ps) {
    if (!g_trail_on || !g_trail_gpu) return;
    const uint32_t n = ++g_trail_serial;
    g_trail[n & (TrailItems - 1)] = {n, uint32_t(g_frame), number, kind, vs, ps};
    if (kind != 'd' || !(n & 3)) dkCmdBufReportValue(g_cmd, n, g_trail_gpu);
    if (g_fault_inject.load(std::memory_order_relaxed) && kind == 'd') {
        g_fault_inject.store(0);
        /* GPU address 0x1000 is never mapped */
        Log("[deko3d] gpufalha: copia do endereco de GPU 0x1000 (sem mapeamento) depois do item #" + std::to_string(n) + " (programa " +
            std::to_string(number) + ")");
        dkCmdBufCopyBuffer(g_cmd, 0x1000, g_trail_gpu + 256, 256);
    }
}

std::string TrailDescribe(uint32_t n) {
    const TrailItem& t = g_trail[n & (TrailItems - 1)];
    char b[160];
    if (!n || t.serial != n) {
        std::snprintf(b, sizeof(b), "#%u (fora da trilha)", n);
    } else if (t.kind == 'p') {
        std::snprintf(b, sizeof(b), "#%u frame %u: blit de apresentacao", n, t.frame);
    } else {
        std::snprintf(b, sizeof(b), "#%u frame %u: %s do programa %u (%s 0x%llx PS 0x%llx)", n, t.frame, t.kind == 'c' ? "dispatch" : "draw",
                      t.number, t.kind == 'c' ? "CS" : "VS", (unsigned long long)t.vs, (unsigned long long)t.ps);
    }
    return b;
}

void LogTrail() {
    if (!g_trail_mem || !g_trail_serial) return;
    const uint32_t done = *static_cast<const volatile uint32_t*>(dkMemBlockGetCpuAddr(g_trail_mem)), last = g_trail_serial;
    Log("[deko3d] trilha da GPU: terminado ate " + (done ? TrailDescribe(done) : std::string("nenhum item")) + "; " +
        std::to_string(last - done) + " gravados depois (ate o #" + std::to_string(last) + ")");
    for (uint32_t n = done + 1; n <= last && n <= done + 12; n++) Log("[deko3d] trilha: em andamento " + TrailDescribe(n));
    /* the programs further on (the GPU may run many draws at once) */
    std::map<uint32_t, uint32_t> further;
    for (uint32_t n = done + 13; n <= last && n <= done + 128; n++) {
        const TrailItem& t = g_trail[n & (TrailItems - 1)];
        if (t.serial == n && t.kind != 'p') further[t.number]++;
    }
    if (!further.empty()) {
        std::string list;
        for (const auto& [number, count] : further) list += " " + std::to_string(number) + "x" + std::to_string(count);
        Log("[deko3d] trilha: programas dos 116 itens seguintes:" + list);
    }
}

/* What the channel's error was (A317). deko3d's Queue (libdeko3d's Queue::checkError) has its state at +0x10 (2: error)
 * and its NvGpuChannel at +0x18; the release library reads the error there and keeps only "in error". The error info
 * decoded as deko3d's debug library prints it. */
void LogChannelError() {
    uint8_t* q = reinterpret_cast<uint8_t*>(g_queue);
    uint32_t state = 0;
    std::memcpy(&state, q + 0x10, 4);
    if (state != 2) {
        Log("[deko3d] erro do canal: estado da fila " + std::to_string(state) + " em vez de 2 (outra versao do deko3d?); sem detalhes");
        return;
    }
    uint32_t info32 = 0, e[32] = {};
    uint16_t info16 = 0, status = 0;
    const int got = gow3_sys_gpu_channel_error(q + 0x18, &info32, &info16, &status, e);
    const char* kind = info32 == 8    ? "tempo esgotado (FIFO)"
                       : info32 == 13 ? "notificacao do GR"
                       : info32 == 24 ? "tempo esgotado num semaforo do GR"
                       : info32 == 25 ? "notificacao ilegal do GR"
                       : info32 == 31 ? "falha de pagina (MMU)"
                       : info32 == 32 ? "erro do PBDMA (lista de comandos)"
                       : info32 == 43 ? "canal reiniciado"
                       : info32 == 80 ? "CRC do pushbuffer"
                                      : "?";
    char b[320];
    if (got & 1) {
        std::snprintf(b, sizeof(b), "[deko3d] erro do canal: notificacao info32 %u (%s), info16 0x%x, status 0x%x", info32, kind, info16, status);
    } else {
        std::snprintf(b, sizeof(b), "[deko3d] erro do canal: notificacao nao lida");
    }
    Log(b);
    if (!(got & 2)) {
        Log("[deko3d] erro do canal: informacao do erro nao lida");
        return;
    }
    switch (e[0]) {
    case 0: std::snprintf(b, sizeof(b), "[deko3d] erro do canal: sem informacao"); break;
    case 1:
        g_fault_address = uint64_t(e[2]) << 32 | e[3];
        std::snprintf(b, sizeof(b), "[deko3d] erro do canal: falha de pagina da GPU (info 0x%08x) no endereco 0x%llx, %s", e[1],
                      (unsigned long long)g_fault_address, e[4] == 2 ? "escrita" : "leitura");
        break;
    case 2:
        std::snprintf(b, sizeof(b), "[deko3d] erro do canal: erro de metodo (irq 0x%08x) [%04x:%03x] = 0x%08x; outros 0x%08x 0x%04x", e[1], e[5],
                      (e[2] >> 2) & 0x3fff, e[4], e[3], e[2] >> 16);
        break;
    case 3: std::snprintf(b, sizeof(b), "[deko3d] erro do canal: lista de comandos recusada pela GPU"); break;
    case 4: std::snprintf(b, sizeof(b), "[deko3d] erro do canal: tempo esgotado (a GPU nao terminou)"); break;
    default: std::snprintf(b, sizeof(b), "[deko3d] erro do canal: tipo %u", e[0]); break;
    }
    std::string words;
    for (int i = 0; i < 8; i++) {
        char w[12];
        std::snprintf(w, sizeof(w), " %08x", e[i]);
        words += w;
    }
    Log(b + std::string("; palavras:") + words);
}

/* Whether the GPU channel failed; logged once with what was submitted last */
bool QueueFailed(const char* where) {
    if (g_dead) return true;
    if (!dkQueueIsInErrorState(g_queue)) return false;
    g_dead = true;
    char msg[160];
    std::snprintf(msg, sizeof(msg), "[deko3d] ERRO NA GPU (fila em erro) %s, frame %llu; nada mais e enviado. Ultimo draw: ", where,
                  (unsigned long long)g_frame);
    Log(msg + (!g_last_draw.empty()                ? g_last_draw
               : g_trail_on && g_trail_gpu ? std::string("(veja a trilha da GPU)")
                                           : std::string("(ative dk_debug para saber)")));
    LogChannelError();
    LogTrail();
    if (g_dk_debug && g_recoveries < 2) FaultForensics(); /* reads ~170 MB of uncached memory */
    return true;
}

/* live_cmd.txt "flush N": what the frame recorded so far to the GPU now (the queue runs lists in
 * order, so the GPU state carries over; the memory is uncached, no CPU flush) */
void KickPartial() {
    g_draws_since_flush = 0;
    g_bind_epoch++;
    if (QueueFailed("no envio parcial")) return;
    dkQueueSubmitCommands(g_queue, dkCmdBufFinishList(g_cmd));
    dkQueueFlush(g_queue);
    g_partial_kicks++;
}

/* dk_debug, after the GPU channel failed in a draw of `culprit`: a new queue in place of the dead
 * one and the program skipped from then on, so one run finds every program that faults (the
 * rest of the frame is drawn without what was already rendered) */
void BeginFrame();
constexpr int MaxRecoveries = 24;
int g_recoveries = 0;

bool RecoverQueue(DkProgram* culprit) {
    if (g_recoveries >= MaxRecoveries) return false;
    g_recoveries++;
    /* only a page fault is the program's; a rejected command list (log 85) is not */
    if (culprit && !g_fault_address) culprit = nullptr;
    if (culprit) culprit->faulted = true;
    dkQueueDestroy(g_queue);
    g_queue = dkQueueCreate(&g_queue_maker);
    if (!g_queue) {
        Log("[deko3d] recuperacao: a fila nova nao foi criada");
        return false;
    }
    g_driver_cbuf = FindDriverConstbuf();
    for (FrameSlot& slot : g_slots) slot.fenced = false;
    dkCmdBufClear(g_cmd);
    g_dead = false;
    g_fault_address = 0;
    BeginFrame();
    if (!culprit) {
        Log("[deko3d] recuperacao " + std::to_string(g_recoveries) + "/" + std::to_string(MaxRecoveries) +
            ": fila recriada (erro sem falha de pagina; nenhum programa bloqueado)");
        return true;
    }
    Log("[deko3d] recuperacao " + std::to_string(g_recoveries) + "/" + std::to_string(MaxRecoveries) + ": fila recriada, programa " +
        std::to_string(culprit->number) + " bloqueado (glsl/dk_p" + (culprit->number < 100 ? std::string(culprit->number < 10 ? "00" : "0") : "") +
        std::to_string(culprit->number) + "_*.glsl)");
    return true;
}

/* dk_debug: the commands so far submitted and waited for */
void Checkpoint(const std::string& what, DkProgram* program) {
    if (!g_dk_debug || g_dead) return;
    g_last_draw = what;
    const DkCmdList list = dkCmdBufFinishList(g_cmd);
    /* in status.txt: the system may close the process on a GPU fault before anything is logged */
    static char stage[192];
    std::snprintf(stage, sizeof(stage), "esperando a GPU (dk_debug): %.150s", what.c_str());
    g_stage = stage;
    dkQueueSubmitCommands(g_queue, list);
    dkQueueWaitIdle(g_queue);
    g_stage = "draw: depois da espera";
    const bool failed = dkQueueIsInErrorState(g_queue);
    if (g_driver_cbuf) CheckDriverCbuf(failed);
    g_cbuf_before = g_cbuf_after = nullptr;
    if (QueueFailed("depois do draw")) {
        g_stage = "draw: recriando a fila";
        RecoverQueue(program);
    } else if (program) {
        program->draws++;
    }
    g_stage = "draw";
}

/* --------------------------------------------------------------------------------------------
 * Frames
 * ------------------------------------------------------------------------------------------ */

DkSwapchain g_swapchain = nullptr;

/* Frame cap (A176, the community's ask: a steady 30 instead of the most the scene gives): the swapchain presents every
 * `interval` vertical blanks of the 60 Hz screen (2: 30 fps, 3: 20 fps), the game waiting on its flips meanwhile.
 * sdmc:/switch/gow3/dk_fps_cap holding 30 or 20 (60 or none: no cap); live_cmd "fpscap 30|20|60". */
std::atomic<int> g_fps_cap_req{-1};
int g_swap_interval = 1;
void ApplyFpsCap(int fps) {
    /* 0: no cap and no vertical sync (A215: the menu's "Sem limite") */
    const int interval = fps == 0 ? 0 : fps >= 55 || fps < 0 ? 1 : fps >= 28 ? 2 : fps >= 18 ? 3 : 4;
    if (!g_swapchain || interval == g_swap_interval) return;
    dkSwapchainSetSwapInterval(g_swapchain, interval);
    g_swap_interval = interval;
    Log(interval ? "[deko3d] limite de quadros: " + std::to_string(60 / interval) + " fps (intervalo de troca " + std::to_string(interval) + ")"
                 : std::string("[deko3d] sem limite de quadros (sem sincronia vertical)"));
}

DkMemBlock g_fb_mem = nullptr;
/* three: with two, the frame waited for the display to give one back (log 134) */
constexpr int SwapImages = 3;
DkImage g_framebuffers[SwapImages];
uint64_t g_frame_draws = 0;

/* What every frame's commands start with: caches invalidated (the CPU wrote uploads, vertex
 * data, descriptors and code since the GPU last read them) and the tables and UBOs bound */
void BeginFrame() {
    g_bind_epoch++;
    ApplyWrittenRanges();
    if (const int n = g_occl_dump_req.exchange(0); n > 0) g_occl_dump_frame = std::min(n, 8), g_occl_dump.clear();
    if (g_video_poison == 1 && g_first_luma_desc && g_frame == g_first_luma_frame + 60) {
        g_image_desc[g_first_luma_desc] = g_image_desc[g_placeholders[int(Kind::Tex2D)].descriptor];
        Log("[PADRAO] descritor da primeira luma (d" + std::to_string(g_first_luma_desc) + ") trocado pelo branco no frame " +
            std::to_string(g_frame));
    }
    if (!g_open_jobs.empty()) SaveFinishedJobs();
    DynResApply();
    {
        const int want = g_ab_request.load() & 3;
        if (want != g_ab_mode) Log("[A/B] modo " + std::to_string(want) + " a partir do frame " + std::to_string(g_frame) +
                                   (want == 0 ? " (normal)" : want == 1 ? " (PS branco)" : want == 2 ? " (VS e PS nulos)" : " (sem draws)"));
        g_ab_mode = want;
        g_ab_slot_mode[g_slot] = want;
    }
    static bool corruption_reported;
    if (g_dk_debug && !corruption_reported && !g_image_shadow.empty() &&
        (std::memcmp(g_image_desc, g_image_shadow.data(), MaxImageDescriptors * sizeof(DkImageDescriptor)) ||
         std::memcmp(g_sampler_desc, g_sampler_shadow.data(), MaxSamplerDescriptors * sizeof(DkSamplerDescriptor)))) {
        corruption_reported = true;
        Log("[deko3d] tabela de descritores alterada por fora antes do frame " + std::to_string(g_frame));
        DescriptorDifferences("imagem", reinterpret_cast<const uint8_t*>(g_image_desc), reinterpret_cast<const uint8_t*>(g_image_shadow.data()),
                              MaxImageDescriptors, sizeof(DkImageDescriptor));
        DescriptorDifferences("sampler", reinterpret_cast<const uint8_t*>(g_sampler_desc),
                              reinterpret_cast<const uint8_t*>(g_sampler_shadow.data()), MaxSamplerDescriptors, sizeof(DkSamplerDescriptor));
    }
    dkCmdBufClear(g_cmd);
    g_bounds_state = -1;
    g_tex_epoch++; /* the frame before ended with a fragment barrier; this one starts invalidating the texture cache */
    if (g_occl_mode && !g_occl_mem) {
        g_occl_mem = MakeBlock(OcclRegions * OcclReports * 16, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
        if (g_occl_mem)
            for (uint32_t k = 0; k < OcclRegions; k++) {
                for (uint32_t i = 0; i < OcclReports; i++) OcclCpu(k)[i * 2] = i + 1;
                g_occl_used[k] = 0;
            }
    }
    g_occl_serial++;
    if (g_occl_mem) {
        /* the region's frame was 4 frames ago, read by none past 2 frames after it: back to distinct
         * values (a report not written yet reads as "differ": the draw is made) */
        const uint32_t region = OcclRegion();
        uint64_t* r = OcclCpu(region);
        for (uint32_t i = 0; i < g_occl_used[region]; i++) r[i * 2] = i + 1;
        g_occl_used[region] = 0;
        g_occl_cond[g_slot].clear();
        g_occl_check_list[g_slot].clear();
    }
    g_occl_next = 0;
    g_occl_open = false;
    g_occl_pending = false;
    if (g_occl_active) g_occl_cur ^= 1, g_occl_maps[g_occl_cur].clear(), g_occl_active = false;
    g_occl_main.clear();
    /* a fresh chunk of this frame's slot: dkCmdBufClear goes back to the start of the last chunk,
     * which holds the previous frame's commands, still being read by the GPU (the "GPU rejected
     * command list" of the runs without dk_debug, log 92) */
    AddCmdMemory(nullptr, g_cmd, 0);
    dkCmdBufBarrier(g_cmd, DkBarrier_None,
                    DkInvalidateFlags_L2Cache | DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors);
    g_code_dirty = false;
    if (g_stamp_mem) {
        dkCmdBufReportCounter(g_cmd, DkCounter_Timestamp, StampGpu(g_slot));
        g_slots[g_slot].stamped = true;
        g_pass[g_slot].clear();
        g_perfil_slot[g_slot] = false;
    }
    dkCmdBufBindImageDescriptorSet(g_cmd, g_image_desc_gpu, MaxImageDescriptors);
    dkCmdBufBindSamplerDescriptorSet(g_cmd, g_sampler_desc_gpu, MaxSamplerDescriptors);
    for (int i = 0; i < 2; i++) {
        const DkStage stage = i ? DkStage_Fragment : DkStage_Vertex;
        dkCmdBufBindUniformBuffer(g_cmd, stage, 0, g_push_ubo[i], PushUboSize);
        dkCmdBufBindUniformBuffer(g_cmd, stage, 1, g_draw_ubo[i], (DrawBlockSize + 255) & ~255u);
    }
    /* every texture binding of every stage valid until a draw sets its own */
    DkResHandle defaults[DK_NUM_TEXTURE_BINDINGS];
    for (auto& h : defaults) h = dkMakeTextureHandle(g_placeholders[int(Kind::Tex2D)].descriptor, g_default_sampler);
    for (DkStage stage : {DkStage_Vertex, DkStage_Geometry, DkStage_Fragment})
        dkCmdBufBindTextures(g_cmd, stage, 0, defaults, DK_NUM_TEXTURE_BINDINGS);
    g_bound = BoundTargets{};
    g_bound_shader_count = 0;
    g_frame_ranges.clear();
    g_frame_spans.clear();
    g_tex_memo_gen++; /* (A261) the textures' checks are once a frame */
}

/* Submits the frame's commands, then moves to the other slot once the GPU left it */
/* The frame's readback targets: their first texels into this slot's buffer (the GPU copy runs
 * after the frame's draws) */
void RecordReadbacks() {
    auto& list = g_readbacks[g_slot];
    list.clear();
    if (g_readback_targets.empty()) return;
    if (!g_readback_mem[g_slot]) g_readback_mem[g_slot] = MakeBlock(4096, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!g_readback_mem[g_slot]) return;
    const DkGpuAddr base = dkMemBlockGetGpuAddr(g_readback_mem[g_slot]);
    dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, 0);
    uint32_t offset = 0;
    for (uint64_t address : g_readback_targets) {
        auto it = g_targets.find(address);
        if (it == g_targets.end() || !it->second.mem || it->second.depth) continue;
        const uint32_t bytes = TexelBytes(it->second.format);
        if (!bytes || offset + 256 > 4096) continue;
        const DkImageView view = TargetView(it->second, DkImageFormat_None);
        const DkImageRect rect{0, 0, 0, 1, 1, 1};
        const DkCopyBuf dst{base + offset, 0, 0};
        dkCmdBufCopyImageToBuffer(g_cmd, &view, &rect, &dst, 0);
        list.push_back({address, bytes, offset});
        offset += 256;
        static int reports;
        if (reports++ < 8) Log("[deko3d] readback do alvo " + Hex(address) + " (" + std::to_string(bytes) + " bytes) para a CPU do jogo");
    }
    g_readback_targets.clear();
}

float HalfToFloat(uint16_t h) {
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp(float(m), -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp(float(m | 1024), e - 25);
    return h & 0x8000 ? -v : v;
}

/* Once the slot's frame is done: the copied texels into the game's memory */
void ApplyReadbacks(int slot) {
    if (g_readbacks[slot].empty() || !g_readback_mem[slot]) return;
    const uint8_t* cpu = static_cast<const uint8_t*>(dkMemBlockGetCpuAddr(g_readback_mem[slot]));
    for (const Readback& r : g_readbacks[slot])
        if (Gow3Common::GuestReadable(r.address, r.bytes)) std::memcpy(reinterpret_cast<void*>(uintptr_t(r.address)), cpu + r.offset, r.bytes);
    /* the first target's values, 24 frames in a row every 600 (the exposure "pulsing", log 137) */
    static std::string series;
    static int in_series;
    const Readback& first = g_readbacks[slot].front();
    if (g_frame % 600 == 0 && !in_series) in_series = 24, series.clear();
    if (in_series && first.bytes == 4) {
        uint16_t h[2];
        std::memcpy(h, cpu + first.offset, 4);
        char v[40];
        std::snprintf(v, sizeof(v), " %.3g/%.3g", HalfToFloat(h[0]), HalfToFloat(h[1]));
        series += v;
        if (--in_series == 0) Log("[deko3d] readback " + Hex(first.address) + " por frame (r/g):" + series);
    }
    g_readbacks[slot].clear();
}

void EndFrame() {
    FrameSlot& s = g_slots[g_slot];
    if (g_stamp_mem && s.stamped) {
        /* the frame's last stamp once its work is done: the command processor writes a timestamp
         * when it reaches it, ahead of the draws still running (log 174: 85 ms measured, the render
         * thread waiting 70 ms more for the fence). One barrier a frame; "endbarrier 0" by
         * live_cmd.txt for the old measure */
        if (g_gpu_prof || g_end_barrier) dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
        dkCmdBufReportCounter(g_cmd, DkCounter_Timestamp, StampGpu(g_slot) + 16);
        if (g_draw_stamps[g_slot] && !g_perfil_slot[g_slot]) {
            char b[160];
            std::snprintf(b, sizeof(b), "[deko3d] frame capturado enviado: frame %llu, %zu carimbos, %u KB de comandos", (unsigned long long)g_frame,
                          g_pass[g_slot].size(), s.cmd_used >> 10);
            Log(b);
        }
    }
    if (g_occl_dump_frame && !g_occl_dump.empty() && g_occl_dump.back() != '-') /* the game presents twice in a row now and then (log 111) */
        g_occl_dump += "--- fim do frame " + std::to_string(g_frame) + "\n-", g_occl_dump_frame--;
    if (g_occl_dump_frame == 0 && !g_occl_dump.empty()) {
        if (FILE* f = std::fopen("sdmc:/switch/gow3/occldump.txt", "w")) {
            std::fwrite(g_occl_dump.data(), 1, g_occl_dump.size(), f);
            std::fclose(f);
        }
        Log("[deko3d] occldump: frame " + std::to_string(g_frame) + ", " + std::to_string(g_occl_dump.size()) + " bytes");
        std::string().swap(g_occl_dump);
    }
    const DkCmdList list = dkCmdBufFinishList(g_cmd);
    if (!QueueFailed("no fim do frame")) {
        dkQueueSubmitCommands(g_queue, list);
        dkQueueSignalFence(g_queue, &s.fence, true);
        s.fenced = true;
        s.submit_tick = gow3_sys_ticks();
    }
    g_slot ^= 1;
    FrameSlot& next = g_slots[g_slot];
    if (next.fenced && !g_dead) {
        const uint64_t fence_t0 = gow3_sys_ticks();
        const DkResult fence_result = dkFenceWait(&next.fence, 2000000000ll);
        const uint64_t fence_t1 = gow3_sys_ticks();
        g_present_fence += fence_t1 - fence_t0;
        g_last_fence_wait_ms = double(fence_t1 - fence_t0) / 19200.0;
        ApplyReadbacks(g_slot);
        /* A294: the skipped count is a statistic of uncached reads (two per conditioned draw, ~0.7% of the GPU thread in
         * the Olympus city fight): one frame in 8, its mean per frame the same */
        if (g_occl_mem && !g_occl_cond[g_slot].empty() && (g_frame & 7) == 0) {
            for (const uint32_t c : g_occl_cond[g_slot]) {
                const uint64_t* r = OcclCpu(c >> 16);
                const uint32_t end = c & 0xffff;
                g_occl_skipped += r[end * 2] == r[(end - 1) * 2];
            }
            g_occl_frames++;
        }
        if (g_occl_mem && !g_occl_check_list[g_slot].empty()) {
            for (const OcclCheck& c : g_occl_check_list[g_slot]) {
                const uint64_t* rp = OcclCpu(c.pre >> 16);
                const uint64_t* rm = OcclCpu(c.main >> 16);
                const uint32_t pe = c.pre & 0xffff, me = c.main & 0xffff;
                const bool skip = rp[pe * 2] == rp[(pe - 1) * 2];
                const uint64_t samples = rm[me * 2] - rm[(me - 1) * 2];
                if (c.learn) {
                    if (skip && samples && g_occl_unsafe.insert(c.key).second) g_occl_learned++;
                    if (g_occl_unsafe.size() > 8192) g_occl_unsafe.clear();
                    continue;
                }
                g_occl_chk_draws++;
                g_occl_chk_skip += skip;
                g_occl_chk_skip_carried += skip && c.carried;
                if (skip && samples) {
                    g_occl_chk_false++, g_occl_chk_false_samples += samples, g_occl_chk_false_carried += c.carried;
                    g_occl_chk_progs[c.program]++;
                    if (g_occl_chk_examples < 40) {
                        g_occl_chk_examples++;
                        char b[300];
                        std::snprintf(b, sizeof(b), "[deko3d] occlcheck exemplo: principal prog %u (pre-passada prog %u) idx 0x%llx n %u voff %u, %s (idade %u), "
                                      "pre-passada %llu..%llu (relatorios %u..%u da regiao %u), principal %llu amostras",
                                      c.program, c.pre_program, (unsigned long long)c.index, c.count, c.voff, c.carried ? "antes do present" : "mesmo frame",
                                      c.age, (unsigned long long)rp[(pe - 1) * 2], (unsigned long long)rp[pe * 2], pe - 1, pe, c.pre >> 16,
                                      (unsigned long long)samples);
                        Log(b);
                    }
                }
            }
        }
        if (g_stamp_mem && next.stamped) {
            const volatile uint64_t* st = reinterpret_cast<const volatile uint64_t*>(StampCpu(g_slot));
            if (st[3] > st[1] && st[3] - st[1] < 5000000000ull) {
                g_gpu_ns += GpuNs(st[3] - st[1]), g_gpu_frames++;
                {
                    const int mode = g_ab_slot_mode[g_slot];
                    if (mode != g_ab_window_mode) g_ab_window_mode = mode, g_ab_ns = g_ab_frames = g_ab_draws = 0;
                    g_ab_ns += GpuNs(st[3] - st[1]);
                    for (const auto& pass : g_pass[g_slot]) g_ab_draws += pass.draws;
                    if (++g_ab_frames == 30) {
                        char b[200];
                        std::snprintf(b, sizeof(b), "[A/B] modo %d: GPU %.1f ms/frame, %.0f draws/frame, %.1f us/draw (30 frames)", mode,
                                      g_ab_ns / 30.0 / 1e6, g_ab_draws / 30.0, g_ab_draws ? g_ab_ns / 1e3 / double(g_ab_draws) : 0.0);
                        Log(b);
                        g_ab_ns = g_ab_frames = g_ab_draws = 0;
                    }
                }
                if (next.flush_tick) {
                    /* the previous frame's GPU work against this frame's CPU work (log 177), in ms
                     * from the previous frame's kickoff: the GPU stamps / 32 on the system
                     * counter's scale (614.4 MHz = 32 x 19.2; same origin if they come out between
                     * the kickoff and the fence's return) */
                    static double sum[6];
                    static int n;
                    const int64_t t0 = int64_t(next.flush_tick);
                    const auto ms = [&](int64_t t) { return double(t - t0) / 19200.0; };
                    sum[0] += ms(int64_t(st[1] / 32)), sum[1] += ms(int64_t(st[3] / 32)), sum[2] += GpuNs(st[3] - st[1]) / 1e6;
                    sum[3] += ms(int64_t(s.record_tick)), sum[4] += ms(int64_t(fence_t0)), sum[5] += ms(int64_t(fence_t1));
                    if (++n == 30) {
                        char b[320];
                        std::snprintf(b, sizeof(b), "[A/B] linha do tempo (ms desde o envio do frame anterior, 30 frames): GPU dele de %.1f a %.1f "
                                      "(ocupada %.1f); este frame gravado ate %.1f, espera da cerca de %.1f a %.1f; envio a cada %d draws (%llu parciais)",
                                      sum[0] / 30, sum[1] / 30, sum[2] / 30, sum[3] / 30, sum[4] / 30, sum[5] / 30, g_flush_draws,
                                      (unsigned long long)g_partial_kicks);
                        Log(b);
                        for (double& v : sum) v = 0;
                        n = 0;
                        g_partial_kicks = 0;
                    }
                }
                g_fps_gpu_ms = GpuNs(st[3] - st[1]) / 1e6;
                /* the passes: each until the next stamp, the last until the frame's end */
                const auto& passes = g_pass[g_slot];
                std::unordered_map<uint64_t, PassTotal> frame;
                for (size_t i = 0; i < passes.size(); i++) {
                    const uint64_t t0 = st[(64 + i * 16) / 8 + 1];
                    const uint64_t t1 = i + 1 < passes.size() ? st[(64 + (i + 1) * 16) / 8 + 1] : st[3];
                    if (t1 < t0 || t1 - t0 > 1000000000ull) continue;
                    PassTotal& tot = g_draw_stamps[g_slot] ? frame[passes[i].key] : g_pass_total[passes[i].key];
                    tot.ns += GpuNs(t1 - t0);
                    tot.draws += passes[i].draws;
                    tot.frames++;
                }
                if (g_draw_stamps[g_slot] && g_perfil_slot[g_slot]) {
                    g_draw_stamps[g_slot] = g_perfil_slot[g_slot] = false;
                    PerfilFrame(passes, st);
                } else if (g_draw_stamps[g_slot]) {
                    g_draw_stamps[g_slot] = false;
                    std::vector<std::pair<uint64_t, PassTotal>> sorted(frame.begin(), frame.end());
                    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
                    /* the slowest draws themselves, with the samples they let through */
                    std::vector<std::pair<uint64_t, size_t>> draws;
                    for (size_t i = 0; i + 1 < passes.size(); i++) {
                        if (!(passes[i].key >> 61 == 5)) continue; /* 0xa...: a draw */
                        const uint64_t t0 = st[(64 + i * 16) / 8 + 1], t1 = st[(64 + (i + 1) * 16) / 8 + 1];
                        if (t1 >= t0) draws.push_back({GpuNs(t1 - t0), i});
                    }
                    std::sort(draws.begin(), draws.end(), std::greater<>());
                    std::string slow = "[deko3d] draws mais lentos do frame capturado:";
                    for (size_t k = 0; k < draws.size() && k < 25; k++) {
                        const size_t i = draws[k].second;
                        const uint64_t samples = st[(64 + (i + 1) * 16) / 8] - st[(64 + i * 16) / 8];
                        char b[160];
                        std::snprintf(b, sizeof(b), " | %llu us prog %llu %u vertices %llu amostras", (unsigned long long)(draws[k].first / 1000),
                                      (unsigned long long)(passes[i].key & 0xffffffff), passes[i].vertices, (unsigned long long)samples);
                        slow += b;
                    }
                    Log(slow);
                    {
                        /* the draws by depth state: time, count, vertices, samples */
                        double ns[DrawKinds] = {}, zero_ns[DrawKinds] = {};
                        uint64_t n[DrawKinds] = {}, verts[DrawKinds] = {}, samples[DrawKinds] = {}, zero[DrawKinds] = {};
                        for (size_t i = 0; i + 1 < passes.size(); i++) {
                            const uint8_t k = passes[i].kind;
                            if (passes[i].key >> 61 != 5 || k >= DrawKinds) continue;
                            const uint64_t t0 = st[(64 + i * 16) / 8 + 1], t1 = st[(64 + (i + 1) * 16) / 8 + 1];
                            if (t1 < t0 || t1 - t0 > 1000000000ull) continue;
                            ns[k] += GpuNs(t1 - t0), n[k]++, verts[k] += passes[i].vertices;
                            const uint64_t got = st[(64 + (i + 1) * 16) / 8] - st[(64 + i * 16) / 8];
                            samples[k] += got;
                            if (!got) zero[k]++, zero_ns[k] += GpuNs(t1 - t0); /* nothing visible drawn */
                        }
                        static const char* names[DrawKinds] = {"EQUAL sobre a pre-passada", "escrevendo profundidade", "testando sem escrever",
                                                               "sem profundidade"};
                        std::string kinds = "[deko3d] GPU por tipo de draw no frame capturado:";
                        for (int k = 0; k < DrawKinds; k++) {
                            char b[220];
                            std::snprintf(b, sizeof(b), " | %s: %.1f ms, %llu draws, %llu mil vertices, %llu mil amostras; %llu draws sem amostra (%.1f ms)",
                                          names[k], ns[k] / 1e6, (unsigned long long)n[k], (unsigned long long)(verts[k] / 1000),
                                          (unsigned long long)(samples[k] / 1000), (unsigned long long)zero[k], zero_ns[k] / 1e6);
                            kinds += b;
                        }
                        Log(kinds);
                    }
                    /* the small draws in order (the HUD: quads of 4-12 vertices), with their
                     * samples: a text drawn but not seen shows how many pixels passed */
                    std::string small = "[deko3d] draws pequenos do frame capturado (ordem, prog/vertices/amostras):";
                    int shown = 0;
                    for (size_t i = 0; i + 1 < passes.size() && shown < 160; i++) {
                        if (!(passes[i].key >> 61 == 5) || passes[i].vertices == 0 || passes[i].vertices > 12) continue;
                        const uint64_t samples = st[(64 + (i + 1) * 16) / 8] - st[(64 + i * 16) / 8];
                        char b[64];
                        std::snprintf(b, sizeof(b), " %llu/%u/%llu", (unsigned long long)(passes[i].key & 0xffffffff), passes[i].vertices,
                                      (unsigned long long)samples);
                        small += b;
                        shown++;
                    }
                    Log(small);
                    std::string line = "[deko3d] GPU por programa no frame capturado (" + std::to_string(GpuNs(st[3] - st[1]) / 1000) + " us):";
                    for (size_t i = 0; i < sorted.size() && i < 30; i++) {
                        char b[200];
                        std::snprintf(b, sizeof(b), " | %llu us em %llu draws %s", (unsigned long long)(sorted[i].second.ns / 1000),
                                      (unsigned long long)sorted[i].second.frames, g_pass_names[sorted[i].first].c_str());
                        line += b;
                    }
                    Log(line);
                    /* the GLSL of the costliest programs, once each (sdmc:/switch/gow3/glsl/top_p<n>_*.glsl):
                     * their compiled code studied on the PC (log 165: ~90 us a draw in Hades) */
                    static std::unordered_set<unsigned> dumped;
                    mkdir("sdmc:/switch/gow3/glsl", 0777);
                    for (size_t i = 0, n = 0; i < sorted.size() && n < 8; i++) {
                        if (sorted[i].first >> 61 != 5) continue;
                        n++;
                        const unsigned number = unsigned(sorted[i].first & 0xffffffff);
                        if (!dumped.insert(number).second) continue;
                        for (auto& [key, prog] : g_programs) {
                            if (prog->number != number) continue;
                            char path[96];
                            for (int st = 0; st < 2; st++) {
                                const std::string& glsl = st ? prog->ps.glsl : prog->vs.glsl;
                                if (glsl.empty()) continue;
                                std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/top_p%u_%s.glsl", number, st ? "ps" : "vs");
                                WriteCaptureFile(path, glsl.data(), glsl.size());
                            }
                            char mods[128];
                            std::snprintf(mods, sizeof(mods), "modulos VS %016llx PS %016llx", (unsigned long long)prog->module[StageVs],
                                          (unsigned long long)prog->module[StagePs]);
                            Log("[deko3d] programa caro " + std::to_string(number) + ": " + mods + ", GLSL " + std::to_string(prog->vs.glsl.size()) +
                                " + " + std::to_string(prog->ps.glsl.size()) + " bytes");
                            break;
                        }
                    }
                }
            } else if (g_draw_stamps[g_slot]) {
                /* a captured frame thrown away (Hades with dk_gpu_prof: no report from frames
                 * 5400 and 6000): its stamps and the fence's result, then the next one tried */
                g_draw_stamps[g_slot] = false;
                g_perfil_slot[g_slot] = false;
                char b[240];
                std::snprintf(b, sizeof(b), "[deko3d] falha no frame capturado: inicio %llu fim %llu (%lld), %zu carimbos, espera %d em %.1f ms, comandos %u KB",
                              (unsigned long long)st[1], (unsigned long long)st[3], (long long)(st[3] - st[1]), g_pass[g_slot].size(),
                              int(fence_result), double(fence_t1 - fence_t0) / 19200.0, next.cmd_used >> 10);
                Log(b);
            }
        }
    }
    next.stamped = false;
    next.fenced = false;
    next.cmd_used = 0;
    {
        const uint32_t used = g_slots[g_slot ^ 1].upload_used; /* the frame just submitted */
        if (used > g_upload_peak) g_upload_peak = used;
        for (int k = 0; k < UpKinds; k++) {
            if (g_upload_kind[k] > g_upload_kind_max[k]) g_upload_kind_max[k] = g_upload_kind[k];
            g_upload_kind[k] = 0;
        }
    }
    next.upload_used = 0;
    g_cmd_full_reported = g_upload_full_reported = false;
    BeginFrame();
}

} // namespace

/* --------------------------------------------------------------------------------------------
 * Entry points
 * ------------------------------------------------------------------------------------------ */

extern "C" void gow3_dk_set_log(void (*sink)(const char*)) {
    g_log = sink;
    Gow3Common::SetLog(sink);
}

extern "C" const char* gow3_dk_stage(void) {
    return g_stage;
}

extern "C" void gow3_dk_stats(Gow3RenderStats* out) {
    g_stats.tex_resident = uint32_t(g_textures.size());
    g_stats.tex_mb = uint32_t(g_texture_bytes >> 20);
    *out = g_stats;
}

extern "C" void gow3_dk_fill(uint64_t address, uint32_t bytes, uint32_t value) {
    (void)value;
    Gow3Common::MarkMetaCleared(address, bytes, 0);
}

/* --------------------------------------------------------------------------------------------
 * Compute (log 117): the dispatches whose results the draws read through images, such as the
 * gameplay's ambient light (an 8x8 cube, 6 groups) and a 64x32 table, which left the scene dark
 * while they did not run. Each storage image the kernel writes becomes a target at its guest
 * address, so later draws sampling that address get it. Not done: images with layers (cubes),
 * kernels writing buffers (those are skipped and reported).
 * ------------------------------------------------------------------------------------------ */
bool g_no_compute = false; /* sdmc:/switch/gow3/dk_no_compute (debug): dispatches skipped as before log 117 */

struct ComputeProgram {
    Gow3::TranslatedStage cs;
    std::vector<std::pair<int, Kind>> units;
    DkShader shader{};
    bool draw_block = false, failed = false;
    unsigned number = 0;
    int logged = 0; /* dispatches with their constants in the log */
    uint64_t dispatches = 0;
};
std::map<std::pair<uint64_t, uint64_t>, std::unique_ptr<ComputeProgram>> g_compute;

/* Translated and compiled on this thread the first time (few kernels: a stall once each) */
ComputeProgram* GetComputeProgram(const Regs& regs) {
    const uint64_t address = regs.cs_program.Address<uint64_t>();
    if (!address) return nullptr;
    const auto key = std::make_pair(address, ShaderCode(address));
    auto& slot = g_compute[key];
    if (slot) return slot->failed ? nullptr : slot.get();
    slot = std::make_unique<ComputeProgram>();
    ComputeProgram& p = *slot;
    p.number = unsigned(g_compute.size());
    const auto t0 = std::chrono::steady_clock::now();
    std::string error, src;
    try {
        Shader::Backend::Bindings bindings{};
        int units = 0, images = 0;
        p.cs = Gow3::TranslateStage(regs, HwStage::Compute, bindings, units, images, "cs_");
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = gow3_shader_last_message();
    }
    bool writes_buffers = false;
    if (error.empty()) {
        for (const auto& b : p.cs.info->buffers) writes_buffers |= b.is_written && !b.IsSpecial();
        Gow3Common::ScaleTexelFetches(p.cs.glsl);
        if (!g_no_loop_guard) Gow3Common::GuardLoops(p.cs.glsl);
        Gow3Common::FindSamplerUnits(p.cs.glsl, p.units);
        src = std::move(p.cs.glsl);
        p.draw_block = AdaptForUam(src);
        if (!g_no_bounds) BoundStorageAccesses(src);
        if (g_dump_glsl) {
            mkdir("sdmc:/switch/gow3/glsl", 0777);
            char path[96];
            std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/dk_c%03u_cs.glsl", p.number);
            if (FILE* f = std::fopen(path, "w")) {
                std::fputs(src.c_str(), f);
                std::fclose(f);
            }
        }
        std::vector<uint8_t> dksh;
        int from_disk = 0;
        if (BuildModule(StageCompute, src, dksh, error, from_disk) && !LoadShader(p.shader, dksh)) error = "LoadShader";
        if (!error.empty()) { /* the source and UAM's whole message, to fix the translation (log 118) */
            mkdir("sdmc:/switch/gow3/glsl", 0777);
            char path[96];
            std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/glsl/dk_c%03u_cs_falhou.glsl", p.number);
            if (FILE* f = std::fopen(path, "w")) {
                std::fprintf(f, "/* UAM:\n%s\n*/\n", error.c_str());
                std::fputs(src.c_str(), f);
                std::fclose(f);
            }
        }
    }
    char msg[320];
    std::snprintf(msg, sizeof(msg), "[deko3d] compute %u: CS 0x%llx %s em %d ms (%zu imagens, %zu texturas%s)%s%s", p.number,
                  (unsigned long long)address, error.empty() ? "pronto" : "falhou", MsSince(t0), p.cs.images.size(), p.units.size(),
                  writes_buffers ? ", escreve buffers: resultado nao chega aos draws" : "", error.empty() ? "" : ": ",
                  error.substr(0, 200).c_str());
    Log(msg);
    p.failed = !error.empty();
    return p.failed ? nullptr : &p;
}

/* The GPU image behind a storage T# (made, or made again for another size/format) */
ComputeImage* GetComputeImage(const AmdGpu::Image& img) {
    const DkImageFormat format = ColorFormat(img.GetDataFmt(), img.GetNumberFmt());
    if (format == DkImageFormat_None) return nullptr;
    const auto type = img.GetType();
    const uint32_t w = uint32_t(img.width) + 1, h = uint32_t(img.height) + 1;
    const uint32_t d = type == AmdGpu::ImageType::Color3D ? uint32_t(img.depth) + 1 : std::max(1u, img.NumLayers());
    const DkImageType dt = type == AmdGpu::ImageType::Color3D ? DkImageType_3D : d > 1 ? DkImageType_2DArray : DkImageType_2D;
    ComputeImage& ci = g_compute_images[img.Address()];
    if (ci.mem && ci.width == w && ci.height == h && ci.depth == d && ci.format == format && ci.type == dt) return &ci;
    if (ci.mem) g_dead_blocks.emplace_back(g_frame, ci.mem);
    ci = ComputeImage{};
    DkImageLayoutMaker maker;
    dkImageLayoutMakerDefaults(&maker, g_device);
    maker.type = dt;
    maker.flags = DkImageFlags_UsageLoadStore;
    maker.format = format;
    maker.dimensions[0] = w;
    maker.dimensions[1] = h;
    maker.dimensions[2] = dt == DkImageType_2D ? 0 : d;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &maker);
    const uint64_t size = dkImageLayoutGetSize(&layout);
    const uint32_t align = dkImageLayoutGetAlignment(&layout);
    ci.mem = MakeBlock(uint32_t((size + align - 1) & ~uint64_t(align - 1)), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    if (!ci.mem) return nullptr;
    dkImageInitialize(&ci.image, &layout, ci.mem, 0);
    ci.type = dt;
    ci.format = format;
    ci.width = w, ci.height = h, ci.depth = d;
    DkImageView view;
    dkImageViewDefaults(&view, &ci.image);
    ci.storage = AddImageDescriptor(view, true);
    char msg[160];
    std::snprintf(msg, sizeof(msg), "[deko3d] imagem de compute 0x%llx: %ux%ux%u tipo dk %d formato dk %d", (unsigned long long)img.Address(), w, h,
                  d, int(dt), int(format));
    Log(msg);
    return &ci;
}

/* Constants read as zero at a dispatch, read again a few frames later (log 124: does the game
 * write them after submitting, counting on the GPU running behind?) */
struct LateCheck {
    uint64_t frame, ptr;
    unsigned program;
};
std::vector<LateCheck> g_late_checks;

void RunLateChecks() {
    for (auto it = g_late_checks.begin(); it != g_late_checks.end();) {
        if (g_frame < it->frame + 3) {
            ++it;
            continue;
        }
        std::string line = "[deko3d] compute " + std::to_string(it->program) + " constantes " + std::to_string(g_frame - it->frame) +
                           " frames depois em " + Hex(it->ptr) + ":";
        if (Gow3Common::GuestReadable(it->ptr, 80)) {
            const uint32_t* m = reinterpret_cast<const uint32_t*>(uintptr_t(it->ptr));
            char b[16];
            for (int i = 0; i < 20; i++) std::snprintf(b, sizeof(b), " %08x", m[i]), line += b;
        }
        Log(line);
        it = g_late_checks.erase(it);
    }
}

void Dispatch(const Regs& regs) {
    g_bind_epoch++;
    const auto& cs = regs.cs_program;
    if (!cs.dim_x || !cs.dim_y || !cs.dim_z) return; /* indirect: not done */
    ComputeProgram* p = GetComputeProgram(regs);
    if (!p) return;
    auto& info = *p->cs.info;
    /* the storage images, kept on the GPU at their guest addresses */
    DkResHandle images[8];
    uint32_t nimages = 0;
    info.user_data = AmdGpu::GetParams(cs).user_data;
    for (const auto& slot : p->cs.images) {
        if (slot.unit < 0 || slot.unit >= 8 || slot.image < 0 || size_t(slot.image) >= info.images.size()) return;
        const AmdGpu::Image img = info.images[slot.image].GetSharp(info);
        ComputeImage* ci = img.Valid() && img.Address() ? GetComputeImage(img) : nullptr;
        if (!ci || !ci->storage) {
            static int reported;
            if (reported++ < 20)
                Log("[deko3d] compute " + std::to_string(p->number) + ": imagem nao suportada (tipo " + std::to_string(int(img.GetType())) +
                    ", formato " + std::to_string(unsigned(img.GetDataFmt())) + "/" + std::to_string(unsigned(img.GetNumberFmt())) + ")");
            return;
        }
        while (nimages < uint32_t(slot.unit)) images[nimages++] = dkMakeImageHandle(ci->storage);
        images[slot.unit] = dkMakeImageHandle(ci->storage);
        nimages = std::max(nimages, uint32_t(slot.unit) + 1);
    }
    if (g_code_dirty) {
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
        g_code_dirty = false;
    }
    /* what the draws before wrote (targets the kernel may read) */
    dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    const DkShader* shaders[] = {&p->shader};
    dkCmdBufBindShaders(g_cmd, DkStageFlag_Compute, shaders, 1);
    Shader::PushData push{};
    BindStageBuffers(p->cs, AmdGpu::GetParams(cs), DkStage_Compute, push);
    /* the constants the kernel reads through pointers in its user data (log 122: the ambient
     * cube came out black, its 18 constants all zero): the first dispatches of each kernel */
    p->dispatches++;
    if (p->logged < 6 || p->dispatches % 1000 == 0) { /* the first dispatches (boot) and then from time to time (gameplay) */
        p->logged++;
        const auto flat = info.FlatUserData();
        std::string line = "[deko3d] compute " + std::to_string(p->number) + " constantes: ud";
        char b[24];
        for (uint32_t i = 0; i < 4 && i < info.user_data.size(); i++) std::snprintf(b, sizeof(b), " %08x", info.user_data[i]), line += b;
        line += "; flat[16..]";
        for (size_t i = 16; i < flat.size() && i < 36; i++) std::snprintf(b, sizeof(b), " %08x", flat[i]), line += b;
        const uint64_t ptr = info.user_data.size() >= 2 ? (uint64_t(info.user_data[0]) | uint64_t(info.user_data[1]) << 32) : 0;
        line += "; memoria em " + Hex(ptr) + ":";
        if (ptr && Gow3Common::GuestReadable(ptr, 80)) {
            const uint32_t* m = reinterpret_cast<const uint32_t*>(uintptr_t(ptr));
            for (int i = 0; i < 20; i++) std::snprintf(b, sizeof(b), " %08x", m[i]), line += b;
        }
        Log(line);
        bool zero = true;
        for (size_t i = 16; i < flat.size() && i < 34; i++) zero &= flat[i] == 0;
        if (zero && ptr) g_late_checks.push_back({g_frame, ptr, p->number});
    }
    {
        uint8_t padded[PushUboSize] = {};
        std::memcpy(padded, &push, std::min<size_t>(sizeof(push), sizeof(padded)));
        if (const DkGpuAddr at = Upload(padded, PushUboSize, DK_UNIFORM_BUF_ALIGNMENT, UpPush))
            dkCmdBufBindUniformBuffer(g_cmd, DkStage_Compute, 0, at, PushUboSize);
    }
    float scales[Gow3Common::MaxTextureUnits * 4];
    std::fill(std::begin(scales), std::end(scales), 1.f);
    BindStageTextures(p->cs, p->units, DkStage_Compute, 2, scales);
    if (p->draw_block) {
        uint8_t block[(DrawBlockSize + 255) & ~255u] = {};
        std::memcpy(block, scales, sizeof(scales));
        if (const DkGpuAddr at = Upload(block, sizeof(block), DK_UNIFORM_BUF_ALIGNMENT, UpPush))
            dkCmdBufBindUniformBuffer(g_cmd, DkStage_Compute, 1, at, sizeof(block));
    }
    if (nimages) dkCmdBufBindImages(g_cmd, DkStage_Compute, 0, images, nimages);
    if (g_upload_failed) return;
    if (g_stamp_mem) {
        char name[48];
        std::snprintf(name, sizeof(name), "compute %u (%ux%ux%u grupos)", p->number, cs.dim_x, cs.dim_y, cs.dim_z);
        MarkPass(0xc000000000000000ull | p->number, name);
    }
    dkCmdBufDispatchCompute(g_cmd, cs.dim_x, cs.dim_y, cs.dim_z);
    TrailMark('c', p->number, regs.cs_program.Address<uint64_t>(), 0);
    if (g_stamp_mem && g_render_pass_key) MarkPass(g_render_pass_key, "");
    /* the draws after it sample what it wrote */
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image | DkInvalidateFlags_L2Cache);
    g_stats.dispatches_run++;
}

extern "C" void gow3_dk_dispatch(const uint32_t* raw) {
    const Regs& regs = *reinterpret_cast<const Regs*>(raw);
    Gow3Common::ScanDispatchForMetaClears(regs);
    if (g_no_compute || g_dead) return;
    g_upload_failed = false;
    Dispatch(regs);
}

extern "C" void gow3_dk_phase_report(char* out, size_t size, double frames) {
    static const char* names[PhaseCount] = {"alvos", "programa", "estado", "buffers", "texturas", "vertices", "chamada"};
    int n = std::snprintf(out, size, "deko3d: cache de vertices %u MB, %llu reusos, %llu envios, %llu pelo ring; draws por fase:",
                          unsigned((g_vcache_head) >> 20), (unsigned long long)g_cache_hits, (unsigned long long)g_cache_uploads,
                          (unsigned long long)g_cache_bypass);
    g_cache_hits = g_cache_uploads = g_cache_bypass = 0;
    for (int i = 0; i < PhaseCount && n > 0 && size_t(n) < size; i++) {
        n += std::snprintf(out + n, size - n, " %s %.1f ms", names[i], g_phase[i] / 19200.0 / frames);
        g_phase[i] = 0;
    }
    if (n > 0 && size_t(n) < size)
        std::snprintf(out + n, size - n, "; apresentacao: aquisicao %.1f ms, espera do frame anterior %.1f ms, present %.1f ms",
                      g_present_acquire / 19200.0 / frames, g_present_fence / 19200.0 / frames, g_present_call / 19200.0 / frames);
    g_present_acquire = g_present_fence = g_present_call = 0;
    n = int(std::strlen(out));
    if (n > 0 && size_t(n) < size) {
        static const char* sub_names[SubCount] = {"ShaderCode", "ProgramSpec", "UboMask", "BindStageBuffers", "RefreshFlatBuf", "Upload",
                                                  "BindTextures", "BindVertexInputs", "CachedRangeFor", "ResolveStream", "Settled"};
        n += std::snprintf(out + n, size - n, "; subfases:");
        for (int i = 0; i < SubCount && n > 0 && size_t(n) < size; i++) {
            n += std::snprintf(out + n, size - n, " %s %.1f", sub_names[i], g_sub[i] / 19200.0 / frames);
            g_sub[i] = 0;
        }
        if (n > 0 && size_t(n) < size)
            n += std::snprintf(out + n, size - n, " ms; walker SRT: %.0f por plano, %.0f interpretados por frame (%llu planos recusados)",
                               Shader::g_walker_plan_runs / frames, Shader::g_walker_interp_runs / frames,
                               (unsigned long long)Shader::g_walker_plan_rejects);
        Shader::g_walker_plan_runs = Shader::g_walker_interp_runs = 0;
        if (n > 0 && size_t(n) < size)
            n += std::snprintf(out + n, size - n, "; upload %.1f MB/frame; ring de vertices/indices: dinamicos %.1f MB (%.0f mudaram), pequenos %.1f MB, "
                               "sem espaco %.1f MB por frame; %llu recuperados; especializacao: %.0f do cache, %.0f calculadas; faixas ja vistas no frame %.0f, faixas estaveis sem amostra %.0f",
                               g_upload_bytes / 1048576.0 / frames, g_ring_dynamic_bytes / 1048576.0 / frames, g_ring_changed / frames,
                               g_ring_small_bytes / 1048576.0 / frames, g_ring_nospace_bytes / 1048576.0 / frames, (unsigned long long)g_cache_recovered,
                               g_spec_hits / frames, g_spec_misses / frames, g_range_same_frame / frames, g_range_stable_skips / frames);
        g_spec_hits = g_spec_misses = g_range_same_frame = g_range_stable_skips = 0;
        if (n > 0 && size_t(n) < size) /* A273 */
            n += std::snprintf(out + n, size - n, "; A273: blocos por draw repetidos %.0f de %.0f, faixas Garlic sem amostra %.0f, "
                               "especializacao por mascara %s (%llu conferidas, %llu erradas); mascaras refeitas %.1f por frame",
                               g_ubo_dedup_hits / frames, g_ubo_dedup_calls / frames, g_range_garlic_skips / frames,
                               g_spec_masked ? "ligada" : "desligada", (unsigned long long)g_spec_mask_checks, (unsigned long long)g_spec_mask_bad,
                               g_spec_words_made / frames);
        g_ubo_dedup_hits = g_ubo_dedup_calls = g_range_garlic_skips = 0;
        g_spec_words_made = 0;
        g_upload_bytes = g_ring_dynamic_bytes = g_ring_small_bytes = g_ring_nospace_bytes = g_ring_changed = 0;
    }
    n = int(std::strlen(out));
    if (n > 0 && size_t(n) < size)
        std::snprintf(out + n, size - n, "; trabalho: %.0f draws, %.0f mil vertices, %.1f copias de alvo, %.1f texturas carregadas, %.0f trocas de shader, %.1f barreiras de codigo",
                      g_work.draws / frames, g_work.vertices / frames / 1000.0, g_work.target_copies / frames, g_work.texture_loads / frames,
                      g_work.shader_binds / frames, g_work.code_barriers / frames);
    g_work = GpuWork{};
}

/* The GPU thread shares core 1 with guest host 1 above its priority: recording a frame stopped that
 * host for 25-35 ms at a time (the audio thread on it ran dry: log 214). gduty <work_us> <pause_us>
 * (live_cmd) pauses the thread for pause_us after every work_us of drawing, so the host gets a
 * share of the core all along; 0 = never. */
static volatile int g_gpu_duty_work_us = 0, g_gpu_duty_pause_us = 0;
extern "C" void gow3_dk_set_gpu_duty(int work_us, int pause_us) {
    g_gpu_duty_work_us = work_us > 0 ? work_us : 0;
    g_gpu_duty_pause_us = pause_us > 0 && pause_us <= 5000 ? pause_us : 0;
}
static uint64_t g_gpu_duty_since, g_gpu_duty_pauses;
/* glock 1|0 (live_cmd, log 214): while guest host 1 (core 1, below this thread) holds the HLE lock,
 * give it the core for 0.1 ms at a time (at most 1 ms a draw) so it releases the lock; recording a
 * frame stopped it mid-call and every guest thread then stood 20-35 ms on the lock */
extern "C" bool hle_lock_held_by_host(int index); /* hle_thread.c */
static volatile int g_gpu_lock_yield = 1;
extern "C" void gow3_dk_set_gpu_lock_yield(int on) { g_gpu_lock_yield = on != 0; }
static uint64_t g_gpu_lock_yields;
/* also from the GPU thread's loop before each work item (gpu_gl.c): a flip wakes this thread, which
 * then took core 1 from the guest thread that flipped (log 214) */
extern "C" void gow3_dk_gpu_lock_yield(void) {
    if (g_gpu_lock_yield)
        for (int k = 0; k < 10 && hle_lock_held_by_host(1); k++) { gow3_sys_sleep_us(100); g_gpu_lock_yields++; }
}
static void GpuDutyPoint() {
    if (g_gpu_lock_yield)
        for (int k = 0; k < 10 && hle_lock_held_by_host(1); k++) { gow3_sys_sleep_us(100); g_gpu_lock_yields++; }
    const int work = g_gpu_duty_work_us, pause = g_gpu_duty_pause_us;
    if (!work || !pause) return;
    const uint64_t now = gow3_sys_ticks();
    if (!g_gpu_duty_since) { g_gpu_duty_since = now; return; }
    if (gow3_sys_ticks_to_ns(now - g_gpu_duty_since) < (uint64_t)work * 1000) return;
    gow3_sys_sleep_us(pause);
    g_gpu_duty_pauses++;
    g_gpu_duty_since = gow3_sys_ticks();
}

/* A275 (2026-12-06: the FLAMEINT cutscene all white, late in a 24-min session, the texture budget full): a video is its
 * picture's draws (p.video) after 3 s with none. Each of the first three of a session: a line when it starts (memory,
 * textures) and one frame traced ~3 s in, in the log only (draws, targets, textures loaded or placeholders, blend, depth):
 * with the targets and textures written to rtdump/ the trace of the opening video froze the game 5.9 s (35 targets) */
void VideoDrawSeen() {
    if (!g_video_last_draw || g_frame > g_video_last_draw + 90) {
        g_video_seq++;
        char b[256];
        std::snprintf(b, sizeof(b), "[VIDEO] video %d desenhado a partir do frame %llu: heap livre %zu MB, texturas %llu de %llu MB, %zu residentes%s",
                      g_video_seq, (unsigned long long)g_frame, gow3_heap_free_mb(), (unsigned long long)(g_texture_bytes >> 20),
                      (unsigned long long)(g_texture_budget >> 20), g_textures.size(),
                      g_video_trace_on && g_video_traced < 3 && !g_video_diag ? "; trace em 90 frames" : "");
        Log(b);
        if (g_video_trace_on && g_video_traced < 3 && !g_video_diag) g_video_trace_at = g_frame + 90;
    }
    g_video_last_draw = g_frame;
}

extern "C" void gow3_dk_draw(const uint32_t* raw, const Gow3Draw* d) {
    const Regs& regs = *reinterpret_cast<const Regs*>(raw);
    if (!g_gpu_thread_self) {
        g_gpu_thread_self = gow3_sys_thread_self();
        gow3_rp_thread_use(); /* A283 */
    }
    GpuDutyPoint();
    PhaseClock clock;
    g_stats.draws++;
    g_draw_serial++;
    if (!d->count || g_dead) return;
    if (g_dk_debug || g_tracing) g_draw_detail.clear();
    const RangeKey index_key{d->index_addr, d->count * d->index_size}; /* A364 */
    const bool index_pref = g_pref_early && d->indexed && g_vertex_cache;
    if (index_pref) __builtin_prefetch(&RangeFront(index_key));
    g_upload_failed = false;
    if (d->count > (4u << 20)) {
        g_stats.skipped_unsupported++;
        return;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        /* MSAA resolve: targets are single-sampled, a copy */
        const auto& src = regs.color_buffers[0];
        const auto& dst = regs.color_buffers[1];
        auto it = g_targets.find(src.Address());
        if (!src || !dst || it == g_targets.end() || !it->second.mem) return;
        Target* to = GetTarget(dst.Address(), dst.Pitch(), dst.Height(), ColorFormat(dst.GetDataFmt(), dst.GetNumberFmt()), false);
        it = g_targets.find(src.Address()); /* GetTarget may rehash */
        /* the resolve copies bits (log 202: the scene, sRGB, into an RGBA8 texture the fire's heat
         * haze samples as sRGB; the 2D engine's sRGB -> linear conversion on the way darkened it
         * twice: dark rectangles over the fire). The source viewed in the destination's format
         * when both have the same texel size. live_cmd "rawresolve 0|1" */
        const DkImageFormat as = g_resolve_raw && it->second.format != to->format && TexelBytes(it->second.format) == TexelBytes(to->format)
                                     ? to->format : DkImageFormat_None;
        if (g_resolve_logs < 8 && it->second.format != to->format) {
            g_resolve_logs++;
            Log("[deko3d] resolve " + Hex(src.Address()) + " fmt " + std::to_string(int(it->second.format)) + " -> " + Hex(dst.Address()) +
                " fmt " + std::to_string(int(to->format)) + (as != DkImageFormat_None ? " (bits copiados)" : " (convertido)"));
        }
        const DkImageView a = TargetView(it->second, as), b = TargetView(*to, DkImageFormat_None);
        const DkImageRect ra{0, 0, 0, it->second.width, it->second.height, 1}, rb{0, 0, 0, to->width, to->height, 1};
        if (it->second.written == g_tex_epoch) TargetReadBarrier();
        dkCmdBufBlitImage(g_cmd, &a, &ra, &b, &rb, DkBlitFlag_FilterNearest, 0);
        if (g_resolve_raw) to->swapped = it->second.swapped;
        g_bound = BoundTargets{}; /* the 2D engine leaves the 3D state alone, but be safe */
        return;
    }

    /* color targets 0..3 and depth */
    Target* color[4] = {};
    DkImageFormat formats[4] = {};
    bool has_color[4] = {};
    bool any = false;
    for (u32 cb = 0; cb < 4; cb++) {
        const auto& col = regs.color_buffers[cb];
        if (!col || !regs.color_target_mask.GetMask(cb) || !col.Address()) continue;
        formats[cb] = ColorFormat(col.GetDataFmt(), col.GetNumberFmt());
        color[cb] = GetTarget(col.Address(), col.Pitch(), col.Height(), formats[cb], false);
        any = true;
    }
    Target* depth = nullptr;
    if (regs.depth_buffer.DepthValid() && regs.depth_control.depth_enable) {
        const auto& db = regs.depth_buffer;
        depth = GetTarget(db.DepthAddress(), db.Pitch(), db.Height(), DkImageFormat_ZF32, true);
        any = true;
    }
    /* GetTarget can rehash g_targets: take the pointers again (A292: through the front; the elements of an unordered_map
     * stay in place, the same pointers) */
    for (u32 cb = 0; cb < 4; cb++) {
        if (!color[cb]) continue;
        color[cb] = TargetLookup(regs.color_buffers[cb].Address()), has_color[cb] = true;
        const AmdGpu::CompMapping sw = regs.color_buffers[cb].Swizzle();
        color[cb]->swapped = sw.r == AmdGpu::CompSwizzle::Blue && sw.b == AmdGpu::CompSwizzle::Red;
    }
    if (depth) depth = TargetLookup(regs.depth_buffer.DepthAddress());
    {
        uint64_t first = 0;
        for (u32 cb = 0; cb < 4 && !first; cb++)
            if (color[cb]) first = regs.color_buffers[cb].Address();
        if (!first && depth) first = regs.depth_buffer.DepthAddress();
        g_draw_scale = first ? TargetLookup(first)->scale : g_scale;
    }
    if (!any) {
        g_stats.skipped_no_target++;
        /* what these draws have instead of a target (the missing menu items, log 101) */
        static int reported;
        if (reported < 24 && g_frame > 600) {
            reported++;
            const auto& cb0 = regs.color_buffers[0];
            char msg[256];
            std::snprintf(msg, sizeof(msg), "[deko3d] draw sem alvo (frame %llu): VS 0x%llx PS 0x%llx prim %u; cb0 0x%llx formato %u mascara 0x%x; "
                          "db 0x%llx valido %d z %d stencil %d (valido %d)",
                          (unsigned long long)g_frame, (unsigned long long)(regs.vs_program.address << 8),
                          (unsigned long long)(regs.ps_program.address << 8), unsigned(regs.primitive_type),
                          (unsigned long long)cb0.Address(), unsigned(cb0.info.format), unsigned(regs.color_target_mask.raw),
                          (unsigned long long)regs.depth_buffer.DepthAddress(), int(regs.depth_buffer.DepthValid()),
                          int(regs.depth_control.depth_enable), int(regs.depth_control.stencil_enable),
                          int(regs.depth_buffer.StencilValid()));
            Log(msg);
        }
        return;
    }
    BindTargets(color, formats, depth);
    if (!ApplyClears(regs, has_color, depth != nullptr)) return;

    bool supported;
    const DkPrimitive prim = PrimitiveDk(regs.primitive_type, supported);
    if (!supported || !regs.vs_program.address || !regs.ps_program.address) {
        g_stats.skipped_unsupported++;
        return;
    }
    const bool rect = regs.primitive_type == AmdGpu::PrimitiveType::RectList;
    clock.Mark(PhaseTargets);
    DkProgram* p = nullptr;
    {   /* A343: the previous draw's program (progrep) */
        ProgRepeat& last = g_prog_last;
        const uint64_t vs_addr = regs.vs_program.address << 8, ps_addr = regs.ps_program.address << 8;
        const uint64_t targets = PsTargetsOf(regs), info_epoch = g_gow3_info_epoch.load(std::memory_order_relaxed);
        const uint32_t flags = uint32_t(g_no_ubo) | uint32_t(g_spec_sampler_modes) << 1 | uint32_t(g_spec_masked) << 2 |
                               uint32_t(g_spec_memo) << 3 | uint32_t(g_variant_check) << 4;
        const auto vsp = AmdGpu::GetParams(regs.vs_program);
        const auto psp = AmdGpu::GetParams(regs.ps_program);
        const uint32_t n0 = uint32_t(std::min<size_t>(vsp.user_data.size(), 16)), n1 = uint32_t(std::min<size_t>(psp.user_data.size(), 16));
        if (g_prog_repeat && last.p && !g_tracing && last.vs == vs_addr && last.ps == ps_addr && last.rect == rect && last.targets == targets &&
            last.epoch == g_bind_epoch && last.info_epoch == info_epoch && last.flags == flags && last.n[0] == n0 && last.n[1] == n1 &&
            !std::memcmp(last.ud[0], vsp.user_data.data(), n0 * 4) && !std::memcmp(last.ud[1], psp.user_data.data(), n1 * 4)) {
            p = static_cast<DkProgram*>(last.p);
            g_prog_repeats++;
        } else {
            p = GetProgram(regs, vs_addr, ps_addr, rect);
            last.p = p;
            if (p) {
                last.vs = vs_addr, last.ps = ps_addr, last.rect = rect, last.targets = targets, last.epoch = g_bind_epoch;
                last.info_epoch = info_epoch, last.flags = flags, last.n[0] = n0, last.n[1] = n1;
                std::memcpy(last.ud[0], vsp.user_data.data(), n0 * 4);
                std::memcpy(last.ud[1], psp.user_data.data(), n1 * 4);
            }
        }
    }
    if (!p) {
        g_stats.skipped_no_program++;
        if (g_tracing) Log("[deko3d] trace f" + std::to_string(g_frame) + " draw sem programa: VS " + Hex(regs.vs_program.address << 8) +
                           " PS " + Hex(regs.ps_program.address << 8));
        return;
    }
    if (p->faulted) return;
    p = ValidateVariant(p, regs);
    if (!p) return;
    if (g_glsl_requests.load(std::memory_order_relaxed)) DumpRequestedGlsl(*p, regs);
    bool draw_fast = false;
    bool ps_fast = false; /* A342: the pixel stage keeps its bindings (psrapido) */
    {
        /* log 215: how much of a draw's state repeats the previous draw's (program, then the user
         * data registers of each stage: the tables of constants, textures and vertex buffers) */
        static const DkProgram* prev_p;
        static uint32_t prev_ud[2][16];
        static uint32_t prev_n[2];
        const auto vsp = AmdGpu::GetParams(regs.vs_program);
        const auto psp = AmdGpu::GetParams(regs.ps_program);
        const bool same_p = p == prev_p;
        bool same[2];
        for (int s = 0; s < 2; s++) {
            const auto& ud = s ? psp.user_data : vsp.user_data;
            const uint32_t n = uint32_t(std::min<size_t>(ud.size(), 16));
            same[s] = same_p && n == prev_n[s] && !std::memcmp(prev_ud[s], ud.data(), n * 4);
            std::memcpy(prev_ud[s], ud.data(), n * 4);
            prev_n[s] = n;
        }
        prev_p = p;
        /* the viewport fields of the push block, and the draw scale */
        static float prev_vp[4];
        static float prev_scale;
        static uint64_t prev_epoch;
        const float vp[4] = {regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f,
                             regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f,
                             regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f,
                             regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f};
        draw_fast = g_draw_fast && same[0] && same[1] && prev_epoch == g_bind_epoch && !std::memcmp(vp, prev_vp, sizeof(vp)) &&
                    prev_scale == g_draw_scale && !g_tracing && !g_dk_debug && p->lc_state != 2;
        if (!draw_fast && g_ps_fast && g_ps_bound.valid && !g_tracing && !g_dk_debug && p->ps.info) {
            const PsBound& b = g_ps_bound;
            const uint32_t n = uint32_t(std::min<size_t>(psp.user_data.size(), 16));
            ps_fast = b.program == p && b.info == p->ps.info.get() && b.number == p->number && b.n == n && !std::memcmp(b.ud, psp.user_data.data(), n * 4) && b.epoch == g_bind_epoch &&
                      !std::memcmp(b.vp, vp, sizeof(vp)) && b.scale == g_draw_scale && b.tex_gen == g_tex_memo_gen &&
                      b.front_gen == g_tex_front_gen && b.map_gen == gow3_direct_map_generation() && b.targets == g_targets.size();
            for (const auto& desc : p->ps.info->buffers)
                if (desc.is_written) ps_fast = false;
        }
        std::memcpy(prev_vp, vp, sizeof(vp));
        prev_scale = g_draw_scale;
        prev_epoch = g_bind_epoch;
        g_rep_draws++;
        g_rep_program += same_p;
        g_rep_vs += same[0];
        g_rep_ps += same[1];
        g_rep_both += same[0] && same[1];
    }
    clock.Mark(PhaseProgram);
    if (index_pref) { /* A364: the slot is here by now: its entry asked for (read in the vertex phase) */
        const RangeFrontSlot& f = RangeFront(index_key);
        if (f.entry && f.key == index_key) __builtin_prefetch(f.entry);
    }
    if (g_skip_fx && p->effect >= EffectParticleDistortion && (g_skip_fx >> (p->effect - EffectParticleDistortion) & 1)) {
        g_fx_skipped++;
        return;
    }
    if (!g_dof_on && p->effect == EffectDofBlur) { /* A255: the depth of field off, its blurs not drawn when only it reads them */
        const auto it = g_readers_last.find(regs.color_buffers[0].Address());
        if (it != g_readers_last.end() && it->second == 1) {
            g_dof_skipped++;
            return;
        }
        g_dof_kept++;
        static int told;
        if (told < 8) {
            told++;
            const uint64_t at = regs.color_buffers[0].Address();
            const auto o = g_other_reader_last.find(at);
            char b[200];
            std::snprintf(b, sizeof(b), "[deko3d] desfoque do DoF (programa %u) mantido: alvo 0x%llx lido no quadro anterior por %s%s%u", p->number,
                          (unsigned long long)at, it == g_readers_last.end() ? "ninguem" : (it->second & 1) ? "a composicao e " : "",
                          o != g_other_reader_last.end() ? "o programa " : "", o != g_other_reader_last.end() ? o->second : 0u);
            Log(b);
        }
    }
    g_bind_dof = p->effect == EffectDofComposite;
    g_dof_neutral = false;
    g_frame_draws++;
    bool depth_clamp = false;
    const bool flipped = ApplyViewport(regs, depth_clamp);
    if (!g_no_readback && color[0]) {
        const auto& v = regs.viewports[0];
        const auto& ctl = regs.viewport_control;
        const float vw = std::abs(ctl.xscale_enable ? v.xscale : 1.f) * 2.f, vh = std::abs(ctl.yscale_enable ? v.yscale : 1.f) * 2.f;
        if (vw <= 2.5f && vh <= 2.5f) g_readback_targets.insert(regs.color_buffers[0].Address());
    }
    ApplyState(regs, has_color, depth != nullptr, flipped, depth_clamp);
    if (p->video) VideoDrawSeen(); /* A275 */
    if ((p->video && !g_video_keep_depth) || (g_video_nodepth && p->number == 60)) {
        /* (A247) the video's draw without the depth test: it wrote nothing (the magenta test) */
        DkDepthStencilState nds;
        dkDepthStencilStateDefaults(&nds);
        nds.depthTestEnable = false;
        nds.depthWriteEnable = false;
        nds.stencilTestEnable = false;
        dkCmdBufBindDepthStencilState(g_cmd, &nds);
    }
    const auto& pcl = regs.polygon_control;
    p->cull_seen |= uint16_t(1u << (pcl.cull_front | pcl.cull_back << 1 | u32(pcl.front_face) << 2 | u32(flipped) << 3));
    const DkShader* shaders[StageCount];
    uint32_t nshaders = 0;
    /* sdmc:/switch/gow3/dk_ps_trivial (debug, log 136): every pixel stage replaced at bind time by
     * one that writes white, no recompiling; what the main pass keeps is vertices and raster */
    static DkShader trivial_ps{}, null_vs{};
    static int trivial_state = 0; /* 0 not tried, 1 ready, -1 failed */
    static int null_vs_state = 0;
    if (g_ab_mode == 2 && null_vs_state == 0) {
        std::vector<uint8_t> dksh;
        std::string error;
        int from_disk = 0;
        const std::string src = "#version 430\nvoid main() { gl_Position = vec4(2.0, 2.0, 2.0, 1.0); }\n";
        null_vs_state = BuildModule(StageVs, src, dksh, error, from_disk) && LoadShader(null_vs, dksh) ? 1 : -1;
        Log(std::string("[A/B] VS nulo: ") + (null_vs_state > 0 ? "pronto" : "falhou: " + error));
    }
    if ((g_ps_trivial || g_ab_mode == 1 || g_ab_mode == 2) && trivial_state == 0) {
        std::vector<uint8_t> dksh;
        std::string error;
        int from_disk = 0;
        const std::string src = "#version 430\nlayout(location = 0) out vec4 o0;\nlayout(location = 1) out vec4 o1;\n"
                                "layout(location = 2) out vec4 o2;\nlayout(location = 3) out vec4 o3;\n"
                                "void main() { o0 = o1 = o2 = o3 = vec4(1.0); }\n";
        trivial_state = BuildModule(StagePs, src, dksh, error, from_disk) && LoadShader(trivial_ps, dksh) ? 1 : -1;
        Log(std::string("[deko3d] dk_ps_trivial: ") + (trivial_state > 0 ? "pronto" : "falhou: " + error));
    }
    /* depth tested, not written (and no stencil): the early-tested pixel stage */
    const bool guest_stencil = regs.depth_control.stencil_enable;
    const bool early = p->has_early && depth != nullptr && regs.depth_control.depth_enable && !regs.depth_control.depth_write_enable &&
                       (!guest_stencil || g_early_ignore_stencil) && !g_no_depth;
    /* live_cmd.txt "abscope N" (log 187): the A/B modes on every draw (0), only the main pass's
     * EQUAL draws (1) or only the others (2): the main pass is 63 of the 85 ms of GPU in Hades */
    const bool ab_eq = regs.depth_control.depth_enable && u32(regs.depth_control.depth_func) == 2 && !regs.depth_control.depth_write_enable;
    bool ab_here = g_ab_scope == 0 || (g_ab_scope == 1) == ab_eq;
    if (ab_eq) {
        g_eqz_draws++;
        if (early) g_eqz_early++;
        else if (!p->has_early) g_eqz_novariant++;
        else if (guest_stencil) g_eqz_stencil++;
        else g_eqz_other++;
    }
    if (g_ab_program_count) {
        bool listed = false;
        for (int i = 0; i < g_ab_program_count; i++) listed |= g_ab_programs[i] == p->number;
        ab_here = ab_here && listed;
    }
    const bool white_ps = trivial_state > 0 && (g_ps_trivial || ((g_ab_mode == 1 || g_ab_mode == 2) && ab_here));
    const bool null_vertex = g_ab_mode == 2 && null_vs_state > 0 && ab_here;
    g_ab_skip_draw = g_ab_mode == 3 && ab_here;
    if (p->fast_job && p->fast_job->done.load(std::memory_order_acquire)) {
        /* A277: the faster VS compiled (compile thread) */
        FastVsJob& fj = *p->fast_job;
        char b[200];
        if (fj.error.empty() && LoadShader(p->vs_fast, fj.dksh)) {
            p->has_fast = true;
            g_fast_ready++;
            if (fj.save_vs) LcSavedPut(fj.save_vs, {fj.save_fast, 2, fj.save_block, fj.save_lights, fj.save_flag});
            std::snprintf(b, sizeof(b), "[deko3d] luzes rapidas: programa %u com o VS rapido (%d ms%s, %zu bytes)", p->number, fj.ms,
                          fj.from_disk ? ", do SD" : "", fj.dksh.size());
        } else if (fj.hash && !p->lc_no_saved) {
            /* the saved check's faster VS is not on the SD: the program checked again, which makes it (and keeps it) */
            p->lc_no_saved = true;
            p->lc_state = 0;
            p->lc_retry_frame = g_frame + 30;
            g_fast_regen++;
            std::snprintf(b, sizeof(b), "[deko3d] luzes rapidas: programa %u: o VS rapido salvo nao esta no SD; verificado de novo para gera-lo",
                          p->number);
        } else {
            g_fast_failed++;
            std::snprintf(b, sizeof(b), "[deko3d] luzes rapidas: programa %u: VS rapido falhou (%.120s)", p->number, fj.error.c_str());
        }
        Log(b);
        p->fast_job.reset();
    }
    for (int s = 0; s < StageCount; s++) {
        if (!p->has[s] || (null_vertex && s == StageGs)) continue;
        shaders[nshaders++] = s == StagePs && white_ps   ? &trivial_ps
                              : s == StageVs && null_vertex ? &null_vs
                              : s == StageVs && p->has_fast && g_fast_lights ? &p->vs_fast
                              : s == StagePs && early      ? &p->ps_early
                                                           : &p->shader[s];
    }
    if (g_code_dirty) {
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
        g_code_dirty = false;
        g_work.code_barriers++;
    }
    if (nshaders != g_bound_shader_count || std::memcmp(shaders, g_bound_shaders, nshaders * sizeof(shaders[0]))) {
        dkCmdBufBindShaders(g_cmd, DkStageFlag_GraphicsMask, shaders, nshaders);
        std::memcpy(g_bound_shaders, shaders, nshaders * sizeof(shaders[0]));
        g_bound_shader_count = nshaders;
        g_work.shader_binds++;
    }
    clock.Mark(PhaseState);

    for (int which = 0; which < 2 && !draw_fast; which++) {
        if (which && ps_fast) break; /* A342: its buffers and push block as bound */
        if (which) g_ps_bound.valid = false; /* until its textures are bound too */
        Gow3::TranslatedStage& st = which ? p->ps : p->vs;
        Shader::PushData push{};
        push.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
        push.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
        push.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
        push.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
        if (g_draw_scale != 1.0f) push.scene_size = u32(1920 * g_draw_scale) | (u32(1080 * g_draw_scale) << 16);
        g_bind_prog_number = p->number;
        if (!which) g_lc = LightCullDraw{}, g_vs_buf_count = 0;
        BindStageBuffers(st, AmdGpu::GetParams(which ? regs.ps_program : regs.vs_program), which ? DkStage_Fragment : DkStage_Vertex, push,
                         p->ubo_mask[which]);
        SetStageUbo(which, 0, &push, sizeof(push));
    }
    if (g_ubo_diag_left > 0 && p->number == g_ubo_diag_prog && !draw_fast) g_ubo_diag_left--;
    if (g_log_ingredients && !p->ingredients_logged && !draw_fast) LogIngredients(*p, regs);
    else if (g_own_recipes && p->translated && !p->ingredients_logged && !draw_fast) LogOwnRecipe(*p, regs);
    if (g_record_all && !p->book_logged && !draw_fast) LogBookRecipe(*p, regs);
    if (!draw_fast && g_lc.block) LightCullProgram(*p, regs);
    else if (g_lc_pending) LightCullCollect();
    clock.Mark(PhaseBuffers);
    for (u32 cb = 0; cb < 4; cb++) g_attached[cb] = color[cb] ? regs.color_buffers[cb].Address() : 0;
    g_attached[4] = depth ? regs.depth_buffer.DepthAddress() : 0;
    auto [vertex_offset, instance_offset] = Gow3Common::DrawOffsets(p->vs, p->fetch, regs);
    if (g_tracing) {
        char ob[96];
        std::snprintf(ob, sizeof(ob), " [offsets v%u i%u idx_offset %u]", unsigned(vertex_offset), unsigned(instance_offset),
                      unsigned(regs.index_offset));
        g_draw_detail += ob;
    }
    if (g_video_vofs0 && p->number == 60 && !d->indexed) vertex_offset = 0; /* (A246) the video quad from vertex 0 */
    static float last_scales[2][Gow3Common::MaxTextureUnits * 4];
    static int32_t last_base = INT32_MIN;
    for (int which = 0; which < 2; which++) {
        float* scales = last_scales[which];
        if (!draw_fast && !(which && ps_fast)) {
            /* only the units the program samples (A184: all 32 of both stages at every draw was 1.2% of the thread) */
            int top = 0;
            for (const auto& u : p->units[which]) top = std::max(top, u.first + 1);
            std::fill(scales, scales + std::min(top, Gow3Common::MaxTextureUnits) * 4, 1.f);
            BindTextures(*p, which, scales);
            if (which && g_last_tex_pure && !g_upload_failed) { /* A342: what the pixel stage was bound for */
                PsBound& b = g_ps_bound;
                const auto psp = AmdGpu::GetParams(regs.ps_program);
                b.program = p, b.info = p->ps.info.get(), b.number = p->number;
                b.n = uint32_t(std::min<size_t>(psp.user_data.size(), 16));
                std::memcpy(b.ud, psp.user_data.data(), b.n * 4);
                b.epoch = g_bind_epoch, b.tex_gen = g_tex_memo_gen, b.front_gen = g_tex_front_gen;
                b.map_gen = gow3_direct_map_generation(), b.targets = g_targets.size();
                b.vp[0] = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
                b.vp[1] = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
                b.vp[2] = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
                b.vp[3] = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
                b.scale = g_draw_scale;
                b.valid = true;
            }
        } else if (int32_t(instance_offset) == last_base) {
            continue;
        }
        if (g_tracing && which == 1) {
            /* (A235) what the pixel stage's Gow3Draw gets for units 0-1 */
            char b[160];
            std::snprintf(b, sizeof(b), " [ubo1 ps %s u0 %.3f,%.3f,%.3f,%.3f u1 %.3f,%.3f,%.3f,%.3f%s]", p->draw_block[1] ? "sim" : "NAO",
                          scales[0], scales[1], scales[2], scales[3], scales[4], scales[5], scales[6], scales[7], draw_fast ? " fast" : "");
            g_draw_detail += b;
        }
        if (p->draw_block[which]) {
            uint8_t block[(DrawBlockSize + 255) & ~255u] = {};
            std::memcpy(block, scales, sizeof(last_scales[which])); /* scales points into last_scales */
            const int32_t base = int32_t(instance_offset);
            std::memcpy(block + DrawBlockBaseInstance, &base, 4);
            SetStageUbo(which, 1, block, DrawBlockSize);
        }
    }
    last_base = int32_t(instance_offset);
    clock.Mark(PhaseTextures);

    const uint32_t instances = d->instances ? d->instances : 1;
    uint32_t max_vertex = d->count;
    DkGpuAddr index_addr = 0;
    const uint32_t index_bytes = d->count * d->index_size;
    if (d->indexed && Gow3Common::GuestReadable(d->index_addr, index_bytes)) {
        const void* ix = reinterpret_cast<const void*>(uintptr_t(d->index_addr));
        uint32_t max_index = 0;
        index_addr = CachedRangeFor(ix, index_bytes, d->index_size, &max_index);
        if (g_tracing) {
            char b[80];
            std::snprintf(b, sizeof(b), " ib=0x%llx+%u%s", (unsigned long long)d->index_addr, index_bytes, index_addr ? "(cache)" : "(ring)");
            g_draw_detail += b;
        }
        if (!index_addr) {
            max_index = MaxIndex(ix, d->count, d->index_size);
            index_addr = Upload(ix, index_bytes, 4, UpIndices);
        }
        max_vertex = std::min<uint32_t>(max_index, 0xffffff) + 1;
        if (!index_addr) return;
    }
    {
        static uint32_t bound_vertices, bound_instances;
        const uint32_t need_v = max_vertex + vertex_offset, need_i = instances + instance_offset;
        if (!draw_fast) {
            BindVertexInputs(*p, regs, need_v, need_i);
            bound_vertices = need_v, bound_instances = need_i;
        } else if (need_v > bound_vertices || need_i > bound_instances) {
            /* a run of draws over one vertex buffer reaches further each time (another part of the
             * mesh, a larger base vertex): the buffer bound whole (its V# size), once for the run */
            BindVertexInputs(*p, regs, 0xffffffffu, need_i);
            bound_vertices = 0xffffffffu, bound_instances = need_i;
            g_fast_vtx_rebinds++;
        }
        if (draw_fast) g_fast_draws++;
        if (ps_fast) g_ps_fast_draws++;
        if (!draw_fast) LightCullApply(*p, vertex_offset, max_vertex, d->count * instances, instances);
    }
    clock.Mark(PhaseVertices);
    if (g_upload_failed) {
        g_stats.skipped_unsupported++;
        return;
    }
    /* a burst's trace adds no counter per draw: the frames traced with them never lost the face (log 195) */
    if (((g_tracing && !g_burst_tracing) || g_auto_stamp) && g_stamp_mem) {
        if (!g_draw_stamps[g_slot]) dkCmdBufResetCounter(g_cmd, DkCounter_SamplesPassed);
        g_draw_stamps[g_slot] = true;
        if (g_perfil_capture && !g_perfil_slot[g_slot]) {
            g_perfil_slot[g_slot] = true;
            for (int k = 0; k < PerfilCalibStamps; k++) MarkPass(PerfilCalibKey, "calibracao do gpuperfil");
        }
        char name[160];
        std::snprintf(name, sizeof(name), "programa %u (VS %u regs%s, PS %u regs%s, alvo 0x%llx)", p->number, p->gprs[StageVs],
                      p->scratch[StageVs] ? " +spill" : "", p->gprs[StagePs], p->scratch[StagePs] ? " +spill" : "",
                      (unsigned long long)regs.color_buffers[0].Address());
        const auto& dc = regs.depth_control;
        const uint8_t kind = !dc.depth_enable ? KindNoDepth : dc.depth_write_enable ? KindDepthWrite : u32(dc.depth_func) == 2 ? KindEqual : KindDepthTest;
        MarkPass(0xa000000000000000ull | p->number, name, d->count * instances, kind, p->lc_state == 2 ? g_draw_light_turns : 0);
    }
    if (g_top_cut > 0.f || g_scissor_cut) {
        const auto& dc = regs.depth_control;
        const bool eq = dc.depth_enable && u32(dc.depth_func) == 2 && !dc.depth_write_enable;
        /* mode 0: the EQUAL draws; 1: every draw on a full-size target; 2: those but the EQUAL ones */
        const bool big = g_bound.height >= 400;
        const bool pick = g_top_cut_mode == 0 ? eq : g_top_cut_mode == 1 ? big : (big && !eq);
        const int want = pick && g_top_cut > 0.f ? 1 : 0;
        if (want != g_scissor_cut && g_bound.height) {
            const uint32_t top = want ? std::min<uint32_t>(g_bound.height - 1, uint32_t(g_bound.height * g_top_cut)) : 0;
            const DkScissor sc{0, top, g_bound.width, g_bound.height - top};
            dkCmdBufSetScissors(g_cmd, 0, &sc, 1);
            g_scissor_cut = want;
        }
    }
    for (Target* t : color)
        if (t) t->written = g_tex_epoch;
    if (depth) depth->written = g_tex_epoch;
    if (g_occl_dump_frame && d->indexed && index_addr && g_occl_dump.size() < (1u << 20)) {
        const auto& dc = regs.depth_control;
        const char kind = !dc.depth_enable ? 'N' : dc.depth_write_enable ? 'P' : u32(dc.depth_func) == 2 ? 'E' : 'O';
        char b[200];
        std::snprintf(b, sizeof(b), "%c prog %u idx 0x%llx n %u tam %u voff %u inst %u ioff %u prof %p func %u\n", kind, p->number,
                      (unsigned long long)d->index_addr, d->count, d->index_size, unsigned(vertex_offset), instances,
                      unsigned(instance_offset), (void*)depth, u32(dc.depth_func));
        g_occl_dump += b;
    }
    int occl_kind = 0; /* 1: a pre-pass draw measured, 2: a main pass draw conditioned */
    int32_t occl_end = 0; /* group mode: the report written after this pre-pass draw */
    if (g_occl_mode && d->indexed && index_addr && regs.depth_control.depth_enable) {
        /* the game frame's pre-pass (A271): also in a frame not measured, so its main pass never
         * takes the measure of an older one */
        if (regs.depth_control.depth_write_enable) {
            if (g_occl_after_main) g_occl_gen++, g_occl_after_main = false;
        } else if (u32(regs.depth_control.depth_func) == 2) {
            g_occl_after_main = true;
        }
    }
    if (g_occl_mode && g_occl_mem && (!g_draw_stamps[g_slot] || g_perfil_slot[g_slot]) && d->indexed && index_addr) {
        const auto& dc = regs.depth_control;
        const uint32_t region = OcclRegion();
        uint64_t key = 1469598103934665603ull;
        for (uint64_t v : {uint64_t(d->index_addr), uint64_t(d->count), uint64_t(vertex_offset), uint64_t(instances), uint64_t(instance_offset)})
            key = (key ^ v) * 1099511628211ull;
        if (g_occl_key_depth) key = (key ^ uint64_t(uintptr_t(depth))) * 1099511628211ull;
        auto& table = g_occl_maps[g_occl_cur];
        if (dc.depth_enable && dc.depth_write_enable && g_occl_group) {
            g_occl_active = true;
            bool fresh = false;
            OcclEntry* e = table.emplace(key, key, OcclEntry{-1, g_occl_gen, g_occl_serial, p->number}, fresh);
            if (e && !fresh && e->gen != g_occl_gen) fresh = true; /* an older pre-pass' measure: replaced */
            if (e && fresh && g_occl_next + 2 <= OcclReports) {
                dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, OcclGpu(region) + g_occl_next * 16);
                *e = OcclEntry{int32_t(g_occl_next + 1), g_occl_gen, g_occl_serial, p->number};
                g_occl_next += 2;
                occl_end = e->end;
                occl_kind = 1;
            } else if (e && fresh) {
                *e = OcclEntry{-1, g_occl_gen, g_occl_serial, p->number};
            } else if (e && e->end > 0 && e->serial == g_occl_serial) {
                occl_end = e->end; /* another copy: the pair's end moves past it */
                occl_kind = 1;
                g_occl_regrouped++;
            } else if (e) {
                e->end = -1;
            }
        } else if (dc.depth_enable && dc.depth_write_enable) {
            g_occl_active = true;
            bool fresh = false;
            OcclEntry* e = table.emplace(key, key, OcclEntry{-1, g_occl_gen, g_occl_serial, p->number}, fresh);
            if (e && !fresh && e->gen != g_occl_gen) fresh = true; /* an older pre-pass' measure: replaced */
            if (e && fresh) {
                const OcclEntry* last = g_occl_maps[g_occl_cur ^ 1].find(key, key);
                if (last && last->gen == g_occl_gen) {
                    *e = OcclEntry{-1, g_occl_gen, g_occl_serial, p->number}; /* drawn again in this pre-pass, before the present */
                } else if (g_occl_next + 2 <= OcclReports) {
                    if (!g_occl_open) dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, OcclGpu(region) + g_occl_next++ * 16);
                    *e = OcclEntry{int32_t(g_occl_next), g_occl_gen, g_occl_serial, p->number};
                    occl_kind = 1;
                } else {
                    *e = OcclEntry{-1, g_occl_gen, g_occl_serial, p->number};
                }
            } else if (e) {
                e->end = -1; /* drawn again: which one the main pass means is unknown */
            }
        } else if (g_occl_mode == 2 && dc.depth_enable && u32(dc.depth_func) == 2) {
            g_occl_active = true;
            bool carried = false;
            const OcclEntry* e = OcclFind(key, carried);
            g_occl_equal++;
            bool first = false;
            if (e && e->end > 0) g_occl_main.emplace(key, key, 1, first);
            if (!e) g_occl_nokey++;
            else if (e->end <= 0) g_occl_ambiguous++;
            else if (!first) g_occl_repeat++;
            if (e && e->end > 0 && (first || g_occl_repeat_ok)) {
                if (g_occl_wait && g_occl_pending) {
                    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
                    g_occl_pending = false;
                    g_occl_waits++;
                }
                const uint32_t at = e->serial % OcclRegions;
                const bool learn = g_occl_learn && ((key * 0x9E3779B97F4A7C15ull) >> 60) == (g_occl_serial & 15);
                if (g_occl_learn && g_occl_unsafe.count(key)) {
                    g_occl_blocked++;
                } else if (g_occl_check || learn) {
                    if (g_occl_next + 2 <= OcclReports) {
                        if (!g_occl_open) dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, OcclGpu(region) + g_occl_next++ * 16);
                        g_occl_check_list[g_slot].push_back({at << 16 | uint32_t(e->end), region << 16 | g_occl_next, p->number, e->program, d->count, uint32_t(vertex_offset),
                                                                     g_occl_serial - e->serial, uint64_t(d->index_addr), key, carried, learn});
                        occl_kind = 3; /* drawn, measured like a pre-pass draw */
                    }
                } else {
                    gow3dk_set_render_enable(g_cmd, OcclGpu(at) + (e->end - 1) * 16, Gow3RenderIfNotEqual);
                    g_occl_cond[g_slot].push_back(at << 16 | uint32_t(e->end));
                    occl_kind = 2;
                }
            }
        }
    }
    if (d->indexed && index_addr) {
        dkCmdBufBindIdxBuffer(g_cmd, d->index_size == 4 ? DkIdxFormat_Uint32 : DkIdxFormat_Uint16, index_addr);
        if (g_dk_debug && g_driver_cbuf) g_cbuf_before = SnapshotDriverCbuf();
        if (!g_ab_skip_draw) dkCmdBufDrawIndexed(g_cmd, prim, d->count, instances, 0, int32_t(vertex_offset), instance_offset);
        g_work.draws++, g_work.vertices += uint64_t(d->count) * instances;
    } else if (!d->indexed) {
        if (g_video_clear && p->number == 60) {
            /* (A245) the video's target painted magenta right before its draw: magenta on screen = the draw writes nothing */
            dkCmdBufClearColorFloat(g_cmd, 0, DkColorMask_RGBA, 1.f, 0.f, 1.f, 1.f);
            static int clear_reports;
            if (clear_reports++ < 2) Log("[PADRAO] alvo do video pintado de magenta antes do draw (frame " + std::to_string(g_frame) + ")");
        }
        if (g_tracing && g_driver_cbuf && p->number == 60) {
            /* (A237) the pixel stage's texture handles in deko3d's constbuf as the GPU has them at the video's draw */
            char hn[96];
            std::snprintf(hn, sizeof(hn), "sdmc:/switch/gow3/rtdump/f%llu_handles_ps_draw%llu.bin", (unsigned long long)g_frame,
                          (unsigned long long)g_traced_draws + 1);
            QueueGpuBufferDump(g_driver_cbuf + 0x10 + 4 * DriverStageBytes, 0x80, hn);
        }
        if (g_dk_debug && g_driver_cbuf) g_cbuf_before = SnapshotDriverCbuf();
        if (!g_ab_skip_draw) dkCmdBufDraw(g_cmd, prim, d->count, instances, vertex_offset, instance_offset);
        g_work.draws++, g_work.vertices += uint64_t(d->count) * instances;
    }
    g_stats.drawn++;
    if (g_tile_flush == 3 || (g_tile_flush == 4 && regs.depth_control.depth_enable && regs.depth_control.depth_write_enable))
        gow3dk_tiled_cache_flush(g_cmd);
    if (occl_kind == 1) g_occl_pending = true;
    if (occl_kind == 1 && occl_end > 0) {
        dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, OcclGpu(OcclRegion()) + uint32_t(occl_end) * 16);
        g_occl_used[OcclRegion()] = std::max(g_occl_used[OcclRegion()], g_occl_next);
        g_occl_open = false;
        g_occl_measured++;
    } else if (occl_kind == 1 || occl_kind == 3) {
        dkCmdBufReportCounter(g_cmd, DkCounter_SamplesPassed, OcclGpu(OcclRegion()) + g_occl_next++ * 16);
        g_occl_used[OcclRegion()] = g_occl_next;
        g_occl_open = true;
        g_occl_measured += occl_kind == 1;
    } else {
        g_occl_open = false;
        if (occl_kind == 2) gow3dk_set_render_enable(g_cmd, 0, Gow3RenderAlways), g_occl_conditioned++;
    }
    TrailMark('d', p->number, uint64_t(regs.vs_program.address) << 8, uint64_t(regs.ps_program.address) << 8);
    /* gpuperfil's frames go whole at the present: a partial kick lets the GPU run dry until the next one, and that
     * wait fell in some draw's time */
    if (g_flush_draws > 0 && !g_perfil_slot[g_slot] && ++g_draws_since_flush >= g_flush_draws) KickPartial();
    if (!g_pass[g_slot].empty()) g_pass[g_slot].back().draws++;
    if (!g_dk_debug) p->draws++;
    clock.Mark(PhaseCall);
    if (g_tracing) {
        const auto& b0 = regs.blend_control[0];
        const auto& dc = regs.depth_control;
        const auto& cb0 = regs.color_buffers[0];
        const auto& v = regs.viewports[0];
        char t[512];
        std::snprintf(t, sizeof(t), "[deko3d] trace f%llu #%llu prog %u prim %u n%u x%u; cb0 0x%llx fmt %u mask 0x%x; blend %d %u/%u/%u a %u/%u/%u sep %d; "
                      "z %d w %d f%u db 0x%llx; cull %d%d cw %d; clip %d zclip %d vp x %.1f/%.1f y %.1f/%.1f z %.3f/%.3f;",
                      (unsigned long long)g_frame, (unsigned long long)g_frame_draws, p->number, unsigned(regs.primitive_type), d->count, instances,
                      (unsigned long long)cb0.Address(), unsigned(cb0.info.format), unsigned(regs.color_target_mask.raw),
                      int(b0.enable), unsigned(b0.color_src_factor), unsigned(b0.color_func), unsigned(b0.color_dst_factor),
                      unsigned(b0.alpha_src_factor), unsigned(b0.alpha_func), unsigned(b0.alpha_dst_factor), int(b0.separate_alpha_blend),
                      int(dc.depth_enable), int(dc.depth_write_enable), unsigned(dc.depth_func), (unsigned long long)regs.depth_buffer.DepthAddress(),
                      int(regs.polygon_control.cull_front), int(regs.polygon_control.cull_back), int(regs.polygon_control.front_face),
                      int(regs.IsClipDisabled()), int(regs.clipper_control.ZclipEnable()), v.xoffset, v.xscale, v.yoffset, v.yscale, v.zoffset, v.zscale);
        if (TraceWanted(p->number)) Log(std::string(t) + g_draw_detail);
        g_traced_draws++;
    }
    if (g_dk_debug) {
        if (g_driver_cbuf) g_cbuf_after = SnapshotDriverCbuf();
        char what[224];
        std::snprintf(what, sizeof(what), "draw %llu do frame %llu: programa %u (VS 0x%llx PS 0x%llx) prim %u n%u x%u indexado %d cb0 0x%llx db 0x%llx",
                      (unsigned long long)g_frame_draws, (unsigned long long)g_frame, p->number,
                      (unsigned long long)(regs.vs_program.address << 8), (unsigned long long)(regs.ps_program.address << 8),
                      unsigned(regs.primitive_type), d->count, instances, d->indexed,
                      (unsigned long long)g_attached[0], (unsigned long long)g_attached[4]);
        char ib[64] = "";
        if (index_addr) std::snprintf(ib, sizeof(ib), " ib=0x%llx+%u", (unsigned long long)index_addr, index_bytes);
        Checkpoint(what + std::string(ib) + g_draw_detail, p);
    }
}

namespace {

/* Frame rate in the top left corner (log 124: the Tesla overlay does not show over the game):
 * "FPS 12.3 81ms", 5x7 glyphs drawn on the CPU into a small image, copied and blitted 3x onto
 * the swapchain image. sdmc:/switch/gow3/no_fps hides it. */
bool g_fps_overlay = true;   /* the frame rate (the menu's "FPS na tela", A215) */
bool g_overlay_sh = true;    /* the shaders next to it ("Shaders (SH) na tela") */
bool g_overlay_failed = false;
constexpr uint32_t OverlayW = 198, OverlayH = 9; /* 33 glyphs */
DkMemBlock g_overlay_mem = nullptr;
DkImage g_overlay_image{};
char g_overlay_text[40] = "FPS --";

const uint8_t* Glyph(char c) {
    static const uint8_t digits[10][7] = {
        {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},   {14, 17, 1, 2, 4, 8, 31},  {31, 2, 4, 2, 1, 17, 14},
        {2, 6, 10, 18, 31, 2, 2},     {31, 16, 30, 1, 1, 17, 14}, {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
        {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 2, 12}};
    static const uint8_t F[7] = {31, 16, 16, 30, 16, 16, 16}, P[7] = {30, 17, 17, 30, 16, 16, 16}, S[7] = {15, 16, 16, 14, 1, 1, 30},
                         M[7] = {0, 0, 26, 21, 21, 21, 21}, Sl[7] = {0, 0, 14, 16, 14, 1, 30}, dot[7] = {0, 0, 0, 0, 0, 12, 12},
                         dash[7] = {0, 0, 0, 31, 0, 0, 0}, H[7] = {17, 17, 17, 31, 17, 17, 17},
                         pct[7] = {24, 25, 2, 4, 8, 19, 3}, plus[7] = {0, 4, 4, 31, 4, 4, 0}, none[7] = {},
                         p[7] = {0, 0, 30, 17, 30, 16, 16}, D[7] = {28, 18, 17, 17, 17, 18, 28}, I[7] = {14, 4, 4, 4, 4, 4, 14},
                         N[7] = {17, 25, 21, 19, 17, 17, 17};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    switch (c) {
    case 'F': return F;
    case 'P': return P;
    case 'S': return S;
    case 'm': return M;
    case 's': return Sl;
    case '.': return dot;
    case '-': return dash;
    case 'H': return H;
    case '%': return pct;
    case '+': return plus;
    case 'p': return p;
    case 'D': return D;
    case 'I': return I;
    case 'N': return N;
    default: return none;
    }
}

/* Recorded after the frame's blit to `fb` */
void DrawFpsOverlay(const DkImageView& fb) {
    static uint64_t frames;
    static auto since = std::chrono::steady_clock::now();
    frames++;
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - since).count();
    if (secs >= 0.5) {
        const double fps = frames / secs;
        int n = 0;
        g_overlay_text[0] = 0;
        if (g_fps_overlay) {
            /* the rendered lines (A251: "540p"; " DIN" while the dynamic resolution moves them) */
            n = std::max(0, std::snprintf(g_overlay_text, sizeof(g_overlay_text), "FPS %.1f %dms %dp%s", fps,
                                          int(1000.0 / std::max(fps, 0.1)), int(g_scale * 1080.f + 0.5f), g_dyn.on ? " DIN" : ""));
        }
        /* shaders: the cache read at start (percent), then the compiles waiting */
        const uint32_t total = g_preload_total.load(), done = g_preload_done.load();
        const int pending = g_jobs_pending.load();
        const char* gap = n ? " " : "";
        if (g_overlay_sh && total && done < total)
            std::snprintf(g_overlay_text + n, sizeof(g_overlay_text) - n, "%sSH %u%%", gap, done * 100 / total);
        else if (g_overlay_sh && pending > 0)
            std::snprintf(g_overlay_text + n, sizeof(g_overlay_text) - n, "%sSH +%d", gap, pending);
        frames = 0;
        since = now;
    }
    if (!g_overlay_text[0]) return; /* nothing to show (the frame rate off, no shader waiting) */
    if (!g_overlay_mem) {
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, g_device);
        maker.flags = DkImageFlags_Usage2DEngine;
        maker.format = DkImageFormat_RGBA8_Unorm;
        maker.dimensions[0] = OverlayW;
        maker.dimensions[1] = OverlayH;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &maker);
        g_overlay_mem = MakeBlock(uint32_t(dkImageLayoutGetSize(&layout)), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
        if (!g_overlay_mem) {
            g_overlay_failed = true;
            return;
        }
        dkImageInitialize(&g_overlay_image, &layout, g_overlay_mem, 0);
    }
    static uint32_t texels[OverlayW * OverlayH];
    std::fill(std::begin(texels), std::end(texels), 0xc0000000u); /* dark, mostly opaque */
    uint32_t x = 1;
    for (const char* c = g_overlay_text; *c && x + 5 <= OverlayW; c++, x += 6) {
        const uint8_t* g = Glyph(*c);
        for (uint32_t row = 0; row < 7; row++)
            for (uint32_t col = 0; col < 5; col++)
                if (g[row] & (16 >> col)) texels[(row + 1) * OverlayW + x + col] = 0xff40ff40u; /* green */
    }
    const DkGpuAddr at = Upload(texels, sizeof(texels), 256);
    if (!at) return;
    DkImageView view;
    dkImageViewDefaults(&view, &g_overlay_image);
    const DkCopyBuf src{at, 0, 0};
    const DkImageRect rect{0, 0, 0, OverlayW, OverlayH, 1};
    dkCmdBufCopyBufferToImage(g_cmd, &src, &view, &rect, 0);
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    const uint32_t used = std::min(OverlayW, x); /* the strip as long as the text */
    const DkImageRect part{0, 0, 0, used, OverlayH, 1};
    const DkImageRect dst{8, 8, 0, used * 3, OverlayH * 3, 1};
    dkCmdBufBlitImage(g_cmd, &view, &part, &fb, &dst, DkBlitFlag_FilterNearest, 0);
}

/* The port's on-screen panels (the save list, source/ui_choice.c; the settings menu, source/ui_settings.c, A215): drawn
 * on the CPU, copied to an image when they change, blitted at the centre of the screen every frame one is open */
struct PanelImage {
    DkMemBlock mem = nullptr;
    DkImage image{};
    uint32_t version = ~0u;
};
PanelImage g_choice_panel, g_settings_panel, g_notice_panel;

/* `ph`: the panel's rows (UI_PANEL_W wide; the notice is shorter, A304) */
void DrawPanelOverlay(const DkImageView& fb, PanelImage& pi, const uint32_t* (*lock)(uint32_t*), void (*unlock)(),
                      uint32_t ph = UI_PANEL_H) {
    uint32_t version;
    const uint32_t* panel = lock(&version);
    if (!panel) {
        pi.version = ~0u;
        return;
    }
    if (!pi.mem) {
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, g_device);
        maker.flags = DkImageFlags_Usage2DEngine;
        maker.format = DkImageFormat_RGBA8_Unorm;
        maker.dimensions[0] = UI_PANEL_W;
        maker.dimensions[1] = ph;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &maker);
        pi.mem = MakeBlock(uint32_t(dkImageLayoutGetSize(&layout)), DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
        if (!pi.mem) {
            unlock();
            return;
        }
        dkImageInitialize(&pi.image, &layout, pi.mem, 0);
    }
    DkImageView view;
    dkImageViewDefaults(&view, &pi.image);
    const DkImageRect rect{0, 0, 0, UI_PANEL_W, ph, 1};
    if (version != pi.version) {
        const DkGpuAddr at = Upload(panel, UI_PANEL_W * ph * 4, 256);
        if (at) {
            const DkCopyBuf src{at, 0, 0};
            dkCmdBufCopyBufferToImage(g_cmd, &src, &view, &rect, 0);
            dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Image);
            pi.version = version;
        }
    }
    unlock();
    if (pi.version != version) return;
    /* 1:1 at 1280x720, scaled with the screen (docked 1080p) */
    const uint32_t w = UI_PANEL_W * uint32_t(g_window_h) / 720, h = ph * uint32_t(g_window_h) / 720;
    const uint32_t x = (uint32_t(g_window_w) - w) / 2, y = (uint32_t(g_window_h) - h) / 2;
    const DkImageRect dst{x, y, 0, w, h, 1};
    dkCmdBufBlitImage(g_cmd, &view, &rect, &fb, &dst, DkBlitFlag_FilterLinear, 0);
}

void DrawChoiceOverlay(const DkImageView& fb) {
    DrawPanelOverlay(fb, g_choice_panel, ui_choice_panel_lock, ui_choice_panel_unlock);
    DrawPanelOverlay(fb, g_settings_panel, ui_settings_panel_lock, ui_settings_panel_unlock);
    DrawPanelOverlay(fb, g_notice_panel, ui_notice_panel_lock, ui_notice_panel_unlock, UI_NOTICE_H);
}

/* A297: the game's brightness option (GOW3rehooked 49b77cf). Its 0 to 100 sends a VideoOut gamma of 1.2 to 0.8
 * through sceVideoOutAdjustColor (x64ctx.c) and the game draws nothing for it itself. The presentation raises the
 * encoded output to that power: a full-screen pass in place of the 2D engine's blit (which has no such step), only
 * when the gamma is not 1 (50, the default) or with live_cmd "presentshader 1" (the A/B against the blit at 1).
 * The target is read through a UNORM view, as the blit copies its encoded values. */
std::atomic<float> g_present_gamma{1.f};
bool g_present_shader_forced = false;
DkShader g_present_vs{}, g_present_ps{};
int g_present_state = 0;        /* 0 not built, 1 ready, -1 failed */
uint32_t g_present_desc[2] = {}; /* an image descriptor per frame slot: a slot comes back once the GPU left it */
float g_present_logged = 1.f;

bool PresentWithGamma(const Target& t, DkImageFormat as, uint32_t sw, uint32_t sh, const DkImageView& fb, float gamma) {
    DkImageFormat raw = as != DkImageFormat_None ? as : t.format;
    if (raw == DkImageFormat_RGBA8_Unorm_sRGB) raw = DkImageFormat_RGBA8_Unorm;
    if (raw == DkImageFormat_BGRA8_Unorm_sRGB) raw = DkImageFormat_BGRA8_Unorm;
    const DkImageView src = TargetView(t, raw);
    /* clip space y up (+1 at the top of the window): uv's 0 row, the target's first, at the top */
    if (g_present_state == 0) {
        std::vector<uint8_t> vs, ps;
        std::string error;
        int from_disk = 0;
        const std::string vsrc = "#version 430\nlayout(location = 0) out vec2 uv;\n"
                                 "void main() {\n"
                                 "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
                                 "    uv = p;\n"
                                 "    gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
                                 "}\n";
        const std::string psrc = "#version 430\nlayout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 color;\n"
                                 "layout(binding = 0) uniform sampler2D game;\n"
                                 "layout(std140, binding = 0) uniform Present { vec4 p; };\n"
                                 "void main() { color = vec4(pow(max(texture(game, uv * p.zw).rgb, vec3(0.0)), vec3(p.x)), 1.0); }\n";
        const bool ok = BuildModule(StageVs, vsrc, vs, error, from_disk) && LoadShader(g_present_vs, vs) &&
                        BuildModule(StagePs, psrc, ps, error, from_disk) && LoadShader(g_present_ps, ps);
        if (ok)
            for (auto& d : g_present_desc) d = AddImageDescriptor(src);
        g_present_state = ok && g_present_desc[0] && g_present_desc[1] ? 1 : -1;
        Log(std::string("[deko3d] apresentacao com gamma (brilho): ") + (g_present_state > 0 ? "pronta" : "falhou: " + error));
    }
    if (g_present_state < 0) return false;
    const uint32_t desc = g_present_desc[g_slot & 1];
    dkImageDescriptorInitialize(&g_image_desc[desc], &src, false, false);
    if (g_dk_debug) g_image_shadow[desc] = g_image_desc[desc];
    const float block[4] = {gamma, 0.f, float(sw) / float(t.width), float(sh) / float(t.height)};
    const DkGpuAddr ubo = Upload(block, sizeof(block), DK_UNIFORM_BUF_ALIGNMENT, UpBuffers);
    if (!ubo) return false;
    if (g_code_dirty) {
        dkCmdBufBarrier(g_cmd, DkBarrier_Full, DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
        g_code_dirty = false;
    }
    dkCmdBufBarrier(g_cmd, DkBarrier_None, DkInvalidateFlags_Descriptors);
    const DkImageView* views[1] = {&fb};
    dkCmdBufBindRenderTargets(g_cmd, views, 1, nullptr);
    const DkViewport vp{0.f, 0.f, float(g_window_w), float(g_window_h), 0.f, 1.f};
    dkCmdBufSetViewports(g_cmd, 0, &vp, 1);
    const DkViewportSwizzle swz{DkSwizzle_PositiveX, DkSwizzle_PositiveY, DkSwizzle_PositiveZ, DkSwizzle_PositiveW};
    dkCmdBufSetViewportSwizzles(g_cmd, 0, &swz, 1);
    const DkScissor scissor{0, 0, uint32_t(g_window_w), uint32_t(g_window_h)};
    dkCmdBufSetScissors(g_cmd, 0, &scissor, 1);
    DkRasterizerState rs;
    dkRasterizerStateDefaults(&rs);
    rs.cullMode = DkFace_None;
    dkCmdBufBindRasterizerState(g_cmd, &rs);
    DkColorState cs;
    dkColorStateDefaults(&cs);
    dkCmdBufBindColorState(g_cmd, &cs);
    DkColorWriteState cw;
    dkColorWriteStateDefaults(&cw);
    dkCmdBufBindColorWriteState(g_cmd, &cw);
    DkDepthStencilState ds;
    dkDepthStencilStateDefaults(&ds);
    ds.depthTestEnable = false;
    ds.depthWriteEnable = false;
    dkCmdBufBindDepthStencilState(g_cmd, &ds);
    dkCmdBufBindVtxAttribState(g_cmd, nullptr, 0);
    dkCmdBufBindVtxBufferState(g_cmd, nullptr, 0);
    const DkShader* shaders[2] = {&g_present_vs, &g_present_ps};
    dkCmdBufBindShaders(g_cmd, DkStageFlag_GraphicsMask, shaders, 2);
    dkCmdBufBindUniformBuffer(g_cmd, DkStage_Fragment, 0, ubo, (sizeof(block) + 255) & ~255u);
    const DkResHandle tex = dkMakeTextureHandle(desc, g_default_sampler);
    dkCmdBufBindTextures(g_cmd, DkStage_Fragment, 0, &tex, 1);
    dkCmdBufDraw(g_cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
    /* the overlays blit onto it next (2D engine); the game's next draw binds its own shaders, targets and blocks */
    dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, 0);
    g_bound_shader_count = 0;
    g_bound = BoundTargets{};
    g_bind_epoch++;
    if (gamma != g_present_logged) {
        char b[96];
        std::snprintf(b, sizeof(b), "[deko3d] brilho: gamma %.3f na apresentacao", gamma);
        Log(b);
        g_present_logged = gamma;
    }
    return true;
}

} // namespace

namespace {

/* sdmc:/switch/gow3/dk_dump_targets (debug): at the frames listed in the file (default 1200 and
 * 2400), every render target as raw texels in sdmc:/switch/gow3/rtdump/
 * f<frame>_<address>_<w>x<h>_fmt<DkImageFormat>_s<swapped>.bin (color targets), for viewing on the
 * PC with tools/rtdump_to_png.py */
std::vector<uint64_t> g_dump_frames;
struct TargetDump {
    DkMemBlock mem;
    std::string name;
    uint32_t bytes;
};
std::vector<TargetDump> g_target_dumps;

/* a copy of a texture's GPU image into a buffer, written to the SD card after the frame (A227) */
/* (A236) a copy of GPU memory as the GPU sees it (through its L2) at this point of the frame */
void QueueGpuBufferDump(DkGpuAddr src, uint32_t bytes, const std::string& name) {
    const DkMemBlock mem = MakeBlock((bytes + 0xfff) & ~0xfffu, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!mem) return;
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    dkCmdBufCopyBuffer(g_cmd, src, dkMemBlockGetGpuAddr(mem), bytes);
    dkCmdBufBarrier(g_cmd, DkBarrier_Full, 0);
    g_target_dumps.push_back({mem, name, bytes});
}

void QueueGpuImageDump(const DkImage& image, uint32_t width, uint32_t height, DkImageFormat format, const std::string& name) {
    const uint32_t bytes = width * height * TexelBytes(format);
    if (!bytes || bytes > (16u << 20)) return;
    const DkMemBlock mem = MakeBlock(bytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    if (!mem) return;
    DkImageView view;
    dkImageViewDefaults(&view, &image);
    const DkImageRect rect{0, 0, 0, width, height, 1};
    const DkCopyBuf dst{dkMemBlockGetGpuAddr(mem), 0, 0};
    dkCmdBufCopyImageToBuffer(g_cmd, &view, &rect, &dst, 0);
    g_target_dumps.push_back({mem, name, bytes});
}

void LoadDumpFrames() {
    FILE* f = std::fopen("sdmc:/switch/gow3/dk_dump_targets", "r");
    if (!f) return;
    unsigned long long n;
    while (std::fscanf(f, "%llu", &n) == 1) g_dump_frames.push_back(n);
    std::fclose(f);
    if (g_dump_frames.empty()) g_dump_frames = {1200, 2400};
    mkdir("sdmc:/switch/gow3/rtdump", 0777);
    Log("[deko3d] dk_dump_targets: " + std::to_string(g_dump_frames.size()) + " frames");
}

/* Copies of this frame's targets into linear buffers (recorded before the frame's submit) */
void RecordTargetDumps() {
    if (std::find(g_dump_frames.begin(), g_dump_frames.end(), g_frame) == g_dump_frames.end()) return;
    for (auto& [address, t] : g_targets) {
        if (!t.mem || !t.width || !t.height || t.depth) continue; /* color only: depth copies are untested */
        /* a burst: the RGBA8 targets only (the video buffers among them), 3-6 a frame instead of ~26 */
        if (g_burst_tracing && t.format != DkImageFormat_RGBA8_Unorm) continue;
        const uint32_t bytes = t.width * t.height * TexelBytes(t.format);
        const DkMemBlock mem = MakeBlock(bytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!mem) continue;
        const DkImageView view = TargetView(t, DkImageFormat_None);
        const DkImageRect rect{0, 0, 0, t.width, t.height, 1};
        const DkCopyBuf dst{dkMemBlockGetGpuAddr(mem), 0, 0};
        dkCmdBufCopyImageToBuffer(g_cmd, &view, &rect, &dst, 0);
        char name[160];
        std::snprintf(name, sizeof(name), "sdmc:/switch/gow3/rtdump/f%llu_%llx_%ux%u_fmt%d_s%d%s.bin", (unsigned long long)g_frame,
                      (unsigned long long)address, t.width, t.height, int(t.format), int(t.swapped), "");
        g_target_dumps.push_back({mem, name, bytes});
    }
    /* the images compute kernels wrote (log 120: is the 3D lighting table filled?) */
    for (auto& [address, ci] : g_compute_images) {
        if (!ci.mem) continue;
        const uint32_t bytes = ci.width * ci.height * ci.depth * TexelBytes(ci.format);
        const DkMemBlock mem = MakeBlock(bytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!mem) continue;
        DkImageView view;
        dkImageViewDefaults(&view, &ci.image);
        const DkImageRect rect{0, 0, 0, ci.width, ci.height, ci.depth};
        const DkCopyBuf dst{dkMemBlockGetGpuAddr(mem), 0, 0};
        dkCmdBufCopyImageToBuffer(g_cmd, &view, &rect, &dst, 0);
        char name[160];
        std::snprintf(name, sizeof(name), "sdmc:/switch/gow3/rtdump/f%llu_cimg_%llx_%ux%ux%u_fmt%d.bin", (unsigned long long)g_frame,
                      (unsigned long long)address, ci.width, ci.height, ci.depth, int(ci.format));
        g_target_dumps.push_back({mem, name, bytes});
    }
}

/* After the submit: the copies written to the SD card */
void WriteTargetDumps() {
    if (g_target_dumps.empty()) return;
    dkQueueWaitIdle(g_queue);
    for (auto& d : g_target_dumps) {
        WriteCaptureFile(d.name.c_str(), dkMemBlockGetCpuAddr(d.mem), d.bytes);
        DestroyBlock(d.mem);
    }
    Log("[deko3d] dk_dump_targets: " + std::to_string(g_target_dumps.size()) + " alvos gravados no frame " + std::to_string(g_frame));
    g_target_dumps.clear();
}

} // namespace

/* GPU nanoseconds and frames measured since the last call */
extern "C" void gow3_dk_gpu_time(uint64_t* ns, uint64_t* frames) {
    *ns = g_gpu_ns;
    *frames = g_gpu_frames;
    g_gpu_ns = g_gpu_frames = 0;
}

/* What the renderer is waiting on (L+R+ZL+ZR, with the capture): the programs not ready, the
 * upload ring, the textures waiting for a reload */
void DumpWaitState() {
    char msg[320];
    std::vector<std::pair<uint64_t, const DkProgram*>> waiting;
    for (const auto& [key, prog] : g_programs)
        if (prog->job && !prog->job->done.load(std::memory_order_acquire)) waiting.push_back({key.vs_addr, prog.get()});
    std::snprintf(msg, sizeof(msg), "[MARCA] frame %llu: %zu programas esperando compilacao, %d pendentes; upload %u KB de %u KB",
                  (unsigned long long)g_frame, waiting.size(), g_jobs_pending.load(), g_slots[g_slot].upload_used >> 10, UploadSlotSize >> 10);
    Log(msg);
    int shown = 0;
    for (const auto& [vs, prog] : waiting) {
        if (shown++ >= 48) break;
        const CompileJob& j = *prog->job;
        const uint64_t wanted = j.wanted.load(std::memory_order_relaxed);
        std::snprintf(msg, sizeof(msg), "[MARCA]   programa %u (VS 0x%llx): ha %d ms, %s, %llu KB de GLSL, pedido no frame %llu, ultimo pedido %llu%s",
                      prog->number, (unsigned long long)vs, MsSince(prog->created), j.regs ? "na fila de traducao" : "traduzido, na fila do UAM",
                      (unsigned long long)(j.src_bytes >> 10), (unsigned long long)(j.asked ? j.asked - 1 : 0),
                      (unsigned long long)(wanted ? wanted - 1 : 0), j.expected_spec ? " (variante)" : "");
        Log(msg);
    }
    uint32_t pending = 0;
    for (const auto& [key, tex] : g_textures) pending += tex.pending;
    std::snprintf(msg, sizeof(msg), "[MARCA] texturas: %zu residentes, %u esperando recarga; reescritas vistas: %llu pela amostra, %llu pela verificacao densa",
                  g_textures.size(), pending, (unsigned long long)g_tex_sample_hits, (unsigned long long)g_tex_dense_hits);
    Log(msg);
}

/* Frame rate and frame times (log 140: "a capture of fps and ms to follow"): one row a second
 * in sdmc:/switch/gow3/fps.csv (seconds, frames, average/worst ms, frames over 50/100 ms,
 * GPU ms, compile queue, free heap) and a line in the log every 10 s */
struct FpsWindow {
    std::chrono::steady_clock::time_point start, last;
    uint32_t frames = 0, over50 = 0, over100 = 0;
    double sum_ms = 0, max_ms = 0;
} g_fps_window, g_fps_log;
FILE* g_fps_csv = nullptr;
std::chrono::steady_clock::time_point g_fps_t0;

void FpsAdd(FpsWindow& w, std::chrono::steady_clock::time_point now) {
    if (w.frames || w.last.time_since_epoch().count()) {
        const double ms = std::chrono::duration<double, std::milli>(now - w.last).count();
        w.sum_ms += ms;
        w.max_ms = std::max(w.max_ms, ms);
        w.over50 += ms > 50.0;
        w.over100 += ms > 100.0;
        w.frames++;
    } else {
        w.start = now;
    }
    w.last = now;
}

/* The compile threads above the game's hosts while programs wait (log 216): below them (0x2E) a
 * CPU-bound scene left them nearly no time and a fresh translation cache stood at ~75 programs for
 * minutes in Hades with objects missing. After 2 s of pending work they run at 0x2B (a compile can
 * hold a core for ~1 s: stutter instead of missing objects), back to g_compile_priority when the
 * queue empties. live_cmd.txt "cboost 0|1" */
bool g_compile_boost = true;
void CompileBoostTick(std::chrono::steady_clock::time_point now) {
    static bool boosted = false;
    static std::chrono::steady_clock::time_point pending_since{};
    const int pending_now = g_jobs_pending.load();
    const bool pending = pending_now > 0;
    {   /* A258: each burst (from g_burst_min waiting to none): its length, its peak, the helpers' share */
        static std::chrono::steady_clock::time_point burst_since{};
        static int peak = 0;
        static uint64_t helped_at = 0;
        if (pending_now >= g_burst_min && !burst_since.time_since_epoch().count())
            burst_since = now, peak = 0, helped_at = g_burst_jobs.load();
        if (burst_since.time_since_epoch().count()) {
            peak = std::max(peak, pending_now);
            if (!pending) {
                static int logs;
                if (logs++ < 40) {
                    char b[160];
                    std::snprintf(b, sizeof(b), "[deko3d] rajada de compilacao: pico %d na fila, vazia em %.1f s (%llu trabalhos dos ajudantes, %d ajudantes)",
                                  peak, std::chrono::duration<double>(now - burst_since).count(),
                                  (unsigned long long)(g_burst_jobs.load() - helped_at), g_burst_helpers);
                    Log(b);
                }
                burst_since = {};
            }
        }
    }
    if (!pending) pending_since = {};
    else if (!pending_since.time_since_epoch().count()) pending_since = now;
    const bool want = g_compile_boost && pending && now - pending_since > std::chrono::seconds(2);
    if (want == boosted) return;
    boosted = want;
    const int prio = want ? 0x2B : g_compile_priority;
    gow3_sys_thread_set_priority(g_compile_thread, prio);
    gow3_sys_thread_set_priority(g_translate_thread, prio);
    static int logs;
    if (logs++ < 12) Log(std::string("[deko3d] compilacao ") + (want ? "acima do jogo (0x2B): programas esperando ha 2 s" : "de volta abaixo do jogo"));
}

void FpsTick() {
    const auto now = std::chrono::steady_clock::now();
    CompileBoostTick(now);
    if (!g_fps_t0.time_since_epoch().count()) {
        g_fps_t0 = now;
        g_fps_csv = std::fopen("sdmc:/switch/gow3/fps.csv", "w");
        if (g_fps_csv) {
            std::fputs("segundos,frame,fps,ms_medio,ms_pior,acima_50ms,acima_100ms,gpu_ms,fila_compilacao,heap_livre_mb\n", g_fps_csv);
            std::fflush(g_fps_csv);
        }
    }
    FpsAdd(g_fps_window, now);
    FpsAdd(g_fps_log, now);
    const auto report = [&](FpsWindow& w, double period_s, bool csv) {
        const double span = std::chrono::duration<double>(now - w.start).count();
        if (span < period_s || !w.frames) return;
        const double fps = w.frames / span, avg = w.sum_ms / w.frames;
        const double t = std::chrono::duration<double>(now - g_fps_t0).count();
        const unsigned heap = unsigned(gow3_heap_free_mb());
        if (csv && g_fps_csv) {
            std::fprintf(g_fps_csv, "%.1f,%llu,%.2f,%.1f,%.1f,%u,%u,%.1f,%d,%u\n", t, (unsigned long long)g_frame, fps, avg, w.max_ms, w.over50,
                         w.over100, g_fps_gpu_ms, g_jobs_pending.load(), heap);
            /* every 30 lines (A196: a flush a second was an SD card write on the GPU thread, ~0.7% of its time) */
            static unsigned lines;
            if (!(++lines % 30)) std::fflush(g_fps_csv);
        }
        if (!csv) {
            char msg[256];
            std::snprintf(msg, sizeof(msg), "[FPS] t=%.0fs frame %llu: %.1f fps, %.1f ms medio, pior %.1f ms, %u frames acima de 50 ms, %u acima de 100 ms "
                          "(ultimos %.0f s); GPU %.1f ms; fila de compilacao %d; heap livre %u MB",
                          t, (unsigned long long)g_frame, fps, avg, w.max_ms, w.over50, w.over100, span, g_fps_gpu_ms, g_jobs_pending.load(), heap);
            Log(msg);
        }
        const auto last = w.last;
        w = FpsWindow{};
        w.start = w.last = last;
    };
    report(g_fps_window, 1.0, true);
    report(g_fps_log, 10.0, false);
}

extern "C" void gow3_dk_capture(void) {
    g_capture_request.store(true);
}

/* live_cmd.txt "capture N" (log 190): the targets of the next N frames dumped to rtdump/, one
 * frame after the other (the game crawls while the SD writes: a glitch of one frame in ~16 shows
 * up in one of them) */
std::atomic<int> g_capture_burst{0};
extern "C" void gow3_dk_set_variant_check(int on) {
    g_variant_check = on < 0 ? 0 : on > 2 ? 2 : on;
}

extern "C" void gow3_dk_set_vardiag(int n) { g_vardiag_left = n; }

extern "C" void gow3_dk_set_tile_flush(int mode) {
    g_tile_flush = mode < 0 ? 0 : mode > 4 ? 4 : mode;
}

extern "C" void gow3_dk_set_pacing(int sync_frame, int slowmo_ms) {
    if (sync_frame >= 0) g_sync_frame = sync_frame != 0;
    if (slowmo_ms >= 0) g_slowmo_ms = slowmo_ms > 2000 ? 2000 : slowmo_ms;
}

extern "C" void gow3_dk_trace_log(int frames, const int* progs, int count) {
    count = count < 0 ? 0 : count > 8 ? 8 : count;
    for (int i = 0; i < count; i++) g_tracelog_progs[i] = uint32_t(progs[i]);
    g_tracelog_prog_count.store(count, std::memory_order_release);
    g_tracelog_request.store(frames < 1 ? 1 : frames > 64 ? 64 : frames);
}

extern "C" void gow3_dk_capture_burst(int frames) {
    g_capture_burst.store(frames < 1 ? 1 : frames > 32 ? 32 : frames);
}

extern "C" void gow3_dk_ab_cycle(void) {
    g_ab_request.fetch_add(1);
}

/* live_cmd.txt (x64ctx.c watchdog): the A/B mode set directly, the end-of-frame barrier */
extern "C" void gow3_dk_set_ab(int mode) {
    int now = g_ab_request.load();
    while ((now & 3) != (mode & 3)) now++;
    g_ab_request.store(now);
}

extern "C" void gow3_dk_set_top_cut(float f, int mode) {
    g_top_cut = f < 0.f ? 0.f : f > 1.f ? 1.f : f;
    g_top_cut_mode = mode;
}

/* live_cmd.txt: the vertex cache's knobs, to find what makes the cloth jump (log 188) */
/* the host wrote [address, address + size) of guest memory (the video decoder): textures there reload (A224) */
extern "C" void gow3_dk_mark_written(uint64_t address, uint64_t size) {
    std::lock_guard<std::mutex> lock(g_written_lock);
    if (g_written_ranges.size() < 256) g_written_ranges.push_back({address, size});
}

extern "C" void gow3_dk_set_vcache(const char* what, int value) {
    if (!std::strcmp(what, "dof")) {
        g_dof_on = value != 0;
        Log(std::string("[deko3d] profundidade de campo ") + (g_dof_on ? "ligada" : "desligada"));
        return;
    }
    if (!std::strcmp(what, "burst")) {
        g_burst_helpers = std::max(0, std::min(2, value));
        Log("[deko3d] ajudantes de compilacao: " + std::to_string(g_burst_helpers));
        return;
    }
    if (!std::strcmp(what, "gpuperfil")) {
        g_perfil_request.store(std::max(0, std::min(value, 600)));
        Log("[deko3d] gpuperfil " + std::to_string(value) + ": um quadro medido draw a draw a cada 30");
        return;
    }
    if (!std::strcmp(what, "skipfx")) {
        Log("[deko3d] skipfx " + std::to_string(value) + " (antes: " + std::to_string(g_skip_fx) + ", " + std::to_string(g_fx_skipped) +
            " draws deixados de fora)");
        g_skip_fx = value;
        g_fx_skipped = 0;
        return;
    }
    if (!std::strcmp(what, "burstmin")) {
        g_burst_min = std::max(1, value);
        return;
    }
    if (!std::strcmp(what, "vcache")) g_vertex_cache = value != 0;
    else if (!std::strcmp(what, "vskip")) g_vcache_frame_skip = value != 0;
    else if (!std::strcmp(what, "rawresolve")) g_resolve_raw = value != 0, g_resolve_logs = 0;
    else if (!std::strcmp(what, "samplerlod")) g_sampler_lod = value != 0;
    else if (!std::strcmp(what, "blocks")) g_exact_blocks = value != 0;
    else if (!std::strcmp(what, "twin")) g_tex_windows = value != 0;
    else if (!std::strcmp(what, "varsnap")) g_variant_snapshot = value != 0;
    else if (!std::strcmp(what, "missnap")) g_miss_snapshot = value != 0;
    else if (!std::strcmp(what, "occlgroup")) g_occl_group = value != 0;
    else if (!std::strcmp(what, "occlwait")) g_occl_wait = value != 0;
    else if (!std::strcmp(what, "earlystencil")) g_early_ignore_stencil = value != 0;
    else if (!std::strcmp(what, "eqlights")) g_eq_lights_off = value != 0;
    else if (!std::strcmp(what, "eqbias") && value >= -4096 && value <= 4096) g_equal_bias = float(value); /* A281 */
    else if (!std::strcmp(what, "eqslope") && value >= 0 && value <= 16000) g_equal_slope = float(value) / 1000.f;
    else if (!std::strcmp(what, "zlimpa")) g_clear_draw_keeps_depth = value != 0; /* A353 */
    else if (!std::strcmp(what, "occldump")) g_occl_dump_req.store(value);
    else if (!std::strcmp(what, "caudaleve")) g_tail_lite = value != 0; /* A363 */
    else if (!std::strcmp(what, "codrodape")) g_code_footer = value != 0;
    else if (!std::strcmp(what, "preup")) g_range_prefetch = value != 0;
    else if (!std::strcmp(what, "cortes")) g_tail_lite = g_code_footer = g_range_prefetch = value != 0;
    else if (!std::strcmp(what, "prefcedo")) g_pref_early = value != 0; /* A364 */
    else if (!std::strcmp(what, "copiafundida")) g_fused_copy = value != 0; /* A365 */
    else if (!std::strcmp(what, "occlcheck")) g_occl_check = value != 0;
    else if (!std::strcmp(what, "occllearn")) g_occl_learn = value != 0;
    else if (!std::strcmp(what, "lightcull")) g_light_cull = value != 0;
    else if (!std::strcmp(what, "luzrapida")) g_fast_lights = value != 0;
    else if (!std::strcmp(what, "fpscap")) g_fps_cap_req.store(value);
    else if (!std::strcmp(what, "sumpf")) g_sum_prefetch = value != 0; /* A291 */
    else if (!std::strcmp(what, "overlay")) g_fps_overlay = value != 0;
    else if (!std::strcmp(what, "overlaysh")) g_overlay_sh = value != 0;
    else if (!std::strcmp(what, "dinamica")) g_dyn_request.store(value != 0);
    else if (!std::strcmp(what, "cboost")) g_compile_boost = value != 0;
    else if (!std::strcmp(what, "cprio") && value >= 0x20 && value <= 0x3F) {
        g_compile_priority = value;
        gow3_sys_thread_set_priority(g_compile_thread, value);
        gow3_sys_thread_set_priority(g_translate_thread, value);
    }
    else if (!std::strcmp(what, "trilha")) g_trail_on = value != 0;
    else if (!std::strcmp(what, "gpufalha")) g_fault_inject.store(value);
    else if (!std::strcmp(what, "vtxum")) g_vtx_one = value != 0;
    else if (!std::strcmp(what, "cmdborda")) g_cmd_edge.store(value);
    else if (!std::strcmp(what, "tdensemax")) g_dense_max = uint64_t(value < 8 ? 8 : value > 8192 ? 8192 : value);
    else if (!std::strcmp(what, "tdense")) DenseCheckFrames = uint64_t(value < 8 ? 8 : value > 4096 ? 4096 : value);
    else if (!std::strcmp(what, "tstable")) g_tex_stable_max = value < 1 ? 1 : value > 64 ? 64 : uint32_t(value);
    else if (!std::strcmp(what, "vstable")) g_vcache_stable_max = value < 1 ? 1 : value > 64 ? 64 : uint32_t(value);
    else if (!std::strcmp(what, "vrecover")) g_vcache_recover = value != 0;
    else if (!std::strcmp(what, "vmin")) g_vcache_min = uint32_t(std::max(256, value));
    else if (!std::strcmp(what, "vgarlic")) g_vcache_garlic = value != 0; /* A273 */
    else if (!std::strcmp(what, "ubodedup")) g_ubo_dedup = value != 0;
    else if (!std::strcmp(what, "uboempty")) g_ubo_empty = value != 0; /* A274 */
    else if (!std::strcmp(what, "specmask")) g_spec_masked = value != 0;
}

extern "C" void gow3_dk_set_ab_programs(const int* numbers, int count) {
    int n = 0;
    for (int i = 0; i < count && n < 8; i++)
        if (numbers[i] > 0) g_ab_programs[n++] = unsigned(numbers[i]);
    g_ab_program_count = n;
    Log("[A/B] programas: " + (n ? std::to_string(n) + " (primeiro " + std::to_string(g_ab_programs[0]) + ")" : std::string("todos")));
}

extern "C" void gow3_dk_set_ab_scope(int scope) {
    g_ab_scope = scope < 0 ? 0 : scope > 2 ? 2 : scope;
}

extern "C" void gow3_dk_set_spec_memo(int on) {
    g_spec_memo = on != 0;
}

extern "C" void gow3_dk_set_draw_fast(int on) { g_draw_fast = on != 0; }
extern "C" void gow3_dk_set_ps_fast(int on) { g_ps_fast = on != 0, g_ps_bound.valid = false; } /* A342 */
extern "C" void gow3_dk_set_prog_repeat(int on) { g_prog_repeat = on != 0, g_prog_last.p = nullptr; } /* A343 */
extern "C" void gow3_dk_set_addr_fronts(int on) { g_addr_fronts = on != 0; }
extern "C" void gow3_dk_set_tex_memo(int on) { g_tex_memo = on != 0; }
extern "C" void gow3_dk_set_auto_stamp(int on) { g_auto_stamp_on = on != 0; } /* live_cmd "quadromedido" (A202) */
/* [NUCLEOS] (x64ctx.c): 0 the translation thread, 1 the UAM compile thread */
extern "C" uint32_t gow3_dk_worker_handle(int which) { return gow3_sys_thread_handle(which ? g_compile_thread : g_translate_thread); }
extern "C" void gow3_dk_set_occl_key(int depth_in_key, int repeat) {
    if (depth_in_key >= 0) g_occl_key_depth = depth_in_key != 0;
    if (repeat >= 0) g_occl_repeat_ok = repeat != 0;
}
extern "C" void gow3_dk_set_occlusion(int mode) {
    g_occl_mode = mode < 0 ? 0 : mode > 2 ? 2 : mode;
}

/* A297: sceVideoOutAdjustColor's gamma (the brightness option), any thread; live_cmd "gamma X" / "presentshader 0|1" */
extern "C" void gow3_dk_set_gamma(float gamma) {
    if (gamma >= 0.1f && gamma <= 2.f) g_present_gamma.store(gamma, std::memory_order_relaxed);
}
extern "C" void gow3_dk_set_present_shader(int on) { g_present_shader_forced = on != 0; }

extern "C" void gow3_dk_set_far_cut(float t) {
    g_far_cut = t;
    g_bounds_state = -1;
}

extern "C" void gow3_dk_set_flush_draws(int draws) {
    g_flush_draws = draws < 0 ? 0 : draws;
}

extern "C" void gow3_dk_set_end_barrier(int on) {
    g_end_barrier = on != 0;
    Log(std::string("[A/B] barreira no fim do frame: ") + (g_end_barrier ? "ligada" : "desligada"));
}

extern "C" int gow3_dk_present(uint64_t address, uint32_t width, uint32_t height) {
    g_bind_epoch++;
    (void)width;
    (void)height;
    g_stage = "present";
    g_frame++;
    FpsTick();
    g_readers_last.swap(g_readers_now); /* A255: who read each target in the frame just ended */
    g_readers_now.clear();
    g_reader_front.Clear();
    g_other_reader_last.swap(g_other_reader_now);
    g_other_reader_now.clear();
    /* the draws recorded after this present: traced from the first frame at or past the next
     * one asked for (the exact match of before never fired, log 105) */
    /* the game presents twice in a row now and then: a trace lasts until it has draws (log 111) */
    if (g_tracing && g_traced_draws) {
        g_tracing = false;
        Log("[deko3d] trace: fim no frame " + std::to_string(g_frame) + ", " + std::to_string(g_traced_draws) + " draws");
        LogPatternRing();
    }
    if (g_video_trace_active && !g_tracing) g_video_trace_active = false, g_burst_tracing = g_video_trace_burst_before;
    if (g_video_trace_at && g_frame >= g_video_trace_at) { /* A275 (VideoDrawSeen) */
        g_video_trace_at = 0;
        if (!g_tracing && g_frame <= g_video_last_draw + 2) { /* the video still drawn */
            g_video_traced++;
            g_video_trace_active = true;
            g_video_trace_burst_before = g_burst_tracing;
            g_burst_tracing = true; /* RGBA8 targets only, no dump of every texture of 512 px or more */
            g_tracing = true;
            g_traced_draws = 0;
            Log("[VIDEO] trace do video " + std::to_string(g_video_seq) + ": frame " + std::to_string(g_frame + 1) + " (so no log)");
        }
    }
    if (!g_trace_frames.empty() && g_frame >= g_trace_frames.front()) {
        g_trace_frames.erase(g_trace_frames.begin());
        g_tracing = true;
        g_traced_draws = 0;
        Log("[deko3d] trace: inicio no frame " + std::to_string(g_frame));
    }
    if (const int frames = g_tracelog_request.exchange(0)) {
        const int count = g_tracelog_prog_count.load(std::memory_order_acquire);
        g_trace_progs.assign(g_tracelog_progs, g_tracelog_progs + count);
        for (int i = 1; i <= frames; i++) g_trace_frames.push_back(g_frame + i);
        g_burst_tracing = true;
        std::string progs;
        for (uint32_t n : g_trace_progs) progs += " " + std::to_string(n);
        Log("[deko3d] tracelog: frames " + std::to_string(g_frame + 1) + " a " + std::to_string(g_frame + frames) + " so no log" +
            (progs.empty() ? std::string(", todos os programas") : ", programas" + progs));
    }
    if (const int burst = g_capture_burst.exchange(0)) {
        g_trace_progs.clear(); /* a capture traces every draw */
        mkdir("sdmc:/switch/gow3/rtdump", 0777);
        for (int i = 1; i <= burst; i++) g_dump_frames.push_back(g_frame + i), g_trace_frames.push_back(g_frame + i);
        g_burst_tracing = true;
        /* each frame traced too (every draw: program, targets, depth, textures, samples): the
         * glitched frame against a good one (log 192: the face lost in the final display pass) */
        Log("[deko3d] captura em sequencia: alvos dos frames " + std::to_string(g_frame + 1) + " a " + std::to_string(g_frame + burst));
    }
    /* dk_video_diag (A231): once video N opened, the capture after 90 of its pictures were decoded (A230: 150 frames after
     * the open came before the picture, the level was still loading) */
    {
        static uint64_t pictures_at_open = ~0ull;
        if (g_video_diag && !g_video_diag_at && g_gow3_videos_opened >= g_video_diag_n) {
            if (pictures_at_open == ~0ull) {
                pictures_at_open = g_gow3_video_pictures;
                Log("[VIDEO] video " + std::to_string(g_gow3_videos_opened) + " aberto no frame " + std::to_string(g_frame) +
                    ": captura depois de 90 quadros decodificados");
            } else if (g_gow3_video_pictures - pictures_at_open >= 90) {
                g_video_diag_at = g_frame + 1;
                Log("[VIDEO] 90 quadros de video decodificados: captura no frame " + std::to_string(g_video_diag_at));
            }
        }
    }
    if (g_video_diag_at > 1 && g_frame >= g_video_diag_at) {
        g_video_diag_at = 1; /* once */
        g_capture_request.store(true);
    }
    if (g_capture_request.exchange(false)) {
        /* the frame recorded from here on: traced now, its targets dumped at the next present */
        if (g_dump_frames.empty()) mkdir("sdmc:/switch/gow3/rtdump", 0777);
        g_dump_frames.push_back(g_frame + 1);
        g_tracing = true;
        g_traced_draws = 0;
        Log("[deko3d] captura pedida pelos botoes: trace e dump do frame " + std::to_string(g_frame + 1));
        DumpWaitState();
    }
    FreeDeadBlocks();
    FreeDeadPool(false);
    if (!(g_frame % 30)) TextureMemoryPressure();
    /* a frame asked for but drawn empty (two presents in a row): the next one tried, up to 4 */
    static int stamp_retries;
    const bool stamp_retry = g_auto_stamp && !g_draw_stamps[g_slot] && stamp_retries < 4;
    stamp_retries = stamp_retry ? stamp_retries + 1 : 0;
    if (const int want = g_perfil_request.exchange(-1); want >= 0) {
        g_perfil_target = want, g_perfil_done = 0;
        g_perfil_prog.clear();
        g_perfil_other_ns = g_perfil_frame_ns = g_perfil_calib_ns = 0;
        g_perfil_calib_n = 0;
    }
    g_perfil_capture = g_perfil_target > g_perfil_done && g_stamp_mem && !g_tracing && (g_frame % 30 == 0 || (stamp_retry && g_perfil_capture));
    g_auto_stamp = (g_auto_stamp_on && g_stamp_mem && (g_frame % 600 == 0 || stamp_retry) && !g_tracing) || g_perfil_capture;
    if (g_auto_stamp_on && g_stamp_mem && g_frame % 600 == 0)
        Log("[deko3d] frame capturado pedido: frame " + std::to_string(g_frame + 1) + (g_tracing ? " (trace ativo: nao)" : ""));
    if (!(g_frame % 600)) Log(Gow3Common::MetaSummary());
    if (!(g_frame % 600)) { /* where the heap goes (logs 155-156: 300 MB free down to ~20 MB, then an abort) */
        size_t tcache = 0, records = 0;
        for (const auto& [key, recs] : g_tcache)
            for (const auto& r : recs) tcache += r.size() + 64, records++;
        size_t pool_blocks = 0;
        for (const auto& pb : g_tex_pool) pool_blocks += pb.mem != nullptr;
        char b[400];
        std::snprintf(b, sizeof(b), "[deko3d] memoria: %zu programas, cache de traducao %zu registros (%.1f MB), texturas %u MB (pool %zu x 16 MB, orcamento %llu MB), "
                      "alvos %llu MB, blocos de GPU %llu MB, jogo no heap %llu MB, fila %d, heap livre %zu MB",
                      g_programs.size(), records, tcache / 1048576.0, g_stats.tex_mb, pool_blocks, (unsigned long long)(g_texture_budget >> 20),
                      (unsigned long long)(g_target_bytes >> 20), (unsigned long long)(g_block_bytes >> 20),
                      (unsigned long long)(gow3_guest_heap_bytes() >> 20), g_jobs_pending.load(), gow3_heap_free_mb());
        Log(b);
    }
    if (QueueFailed("antes do present")) {
        dkCmdBufClear(g_cmd); /* the frame is dropped; the screen keeps the last image */
        g_slots[g_slot].cmd_used = g_slots[g_slot].upload_used = 0;
        BeginFrame();
        return 0;
    }
    /* the frame's end in the pass report: presentation (acquire, blit, overlay) and, in a
     * captured frame, the dump copies, apart from the last draws (logs 129-131: they were
     * credited to the last program) */
    if (g_stamp_mem) MarkPass(0xb000000000000001ull, "apresentacao (aquisicao da imagem, blit, overlay)");
    /* the frame's commands go to the GPU now: the image acquired below makes the queue wait for
     * the display, which before held the whole frame back (log 134: the CPU waited ~77 ms at
     * present for ~60 ms of GPU work). The blit is the last list, after the acquire's wait. */
    g_slots[g_slot].record_tick = gow3_sys_ticks();
    if (!QueueFailed("antes da aquisicao")) {
        dkQueueSubmitCommands(g_queue, dkCmdBufFinishList(g_cmd));
        if (g_flush_draws > 0) dkQueueFlush(g_queue), g_draws_since_flush = 0;
    }
    const uint64_t acquire_t0 = gow3_sys_ticks();
    const int slot = dkQueueAcquireImage(g_queue, g_swapchain);
    g_present_acquire += gow3_sys_ticks() - acquire_t0;
    if (slot < 0 || slot >= SwapImages) {
        static int reports;
        if (reports++ < 8) Log("[deko3d] imagem da swapchain invalida: " + std::to_string(slot));
        EndFrame();
        return 0;
    }
    /* the 2D engine's blit reads the frame's last target: its draws done and their tiles written
     * first (log 189: Kratos' face in the menu still missing blocks with the read barriers) */
    TargetReadBarrier();
    DkImageView fb;
    dkImageViewDefaults(&fb, &g_framebuffers[slot]);
    auto it = g_targets.find(address);
    int found = 0;
    if (it != g_targets.end() && it->second.mem && !it->second.depth) {
        const Target& t = it->second;
        /* a target written in BGRA order (Target::swapped) is read as BGRA */
        DkImageFormat as = DkImageFormat_None;
        if (t.swapped && t.format == DkImageFormat_RGBA8_Unorm) as = DkImageFormat_BGRA8_Unorm;
        if (t.swapped && t.format == DkImageFormat_RGBA8_Unorm_sRGB) as = DkImageFormat_BGRA8_Unorm_sRGB;
        const DkImageView src = TargetView(t, as);
        /* 16:9 of the target's width, not its height: that is aligned (1088, 544 at half scale),
         * and the rows below the picture showed as a colored strip at the bottom. The registered
         * video out size is not usable (read as 32x14, log 140). */
        const uint32_t sw = t.width;
        /* three rows less than the 16:9 picture (402 of 408 at 720 wide): the rows past the
         * picture (405-407, the PS4 target's 1080-1087 padding) hold whatever the passes left
         * there, and the game's full-screen filters (distortion waves, blurs) pull them into the
         * last rows: a 1-pixel blue or white line at the bottom, rippling with the effects (logs
         * 199-200; one row less removed most of it) */
        const uint32_t sh = std::min<uint32_t>(t.height, (t.width * 9 + 8) / 16) - 3;
        const DkImageRect sr{0, 0, 0, sw, sh, 1}, dr{0, 0, 0, uint32_t(g_window_w), uint32_t(g_window_h), 1};
        const float gamma = g_present_gamma.load(std::memory_order_relaxed);
        if (!((gamma != 1.f || g_present_shader_forced) && PresentWithGamma(t, as, sw, sh, fb, gamma)))
            dkCmdBufBlitImage(g_cmd, &src, &sr, &fb, &dr, DkBlitFlag_FilterLinear, 0);
        g_stats.presents_found++;
        found = 1;
    } else {
        /* nothing drawn there yet: dark crimson, as the GL path */
        const DkImageView* views[1] = {&fb};
        dkCmdBufBindRenderTargets(g_cmd, views, 1, nullptr);
        const DkScissor scissor{0, 0, uint32_t(g_window_w), uint32_t(g_window_h)};
        dkCmdBufSetScissors(g_cmd, 0, &scissor, 1);
        dkCmdBufClearColorFloat(g_cmd, 0, DkColorMask_RGBA, 0.10f, 0.02f, 0.02f, 1.0f);
        g_stats.presents_missing++;
    }
    DynResFrame();
    if ((g_fps_overlay || g_overlay_sh) && !g_overlay_failed) DrawFpsOverlay(fb);
    DrawChoiceOverlay(fb);
    if (!g_late_checks.empty()) RunLateChecks();
    /* the swapchain image may be read by the compositor only after this frame's commands */
    dkCmdBufBarrier(g_cmd, DkBarrier_Fragments, 0);
    const FrameSlot& s = g_slots[g_slot];
    if (!(g_frame % 300)) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[deko3d] frame %llu: %llu draws, comandos %u KB, upload %u KB, codigo %u KB, descritores %u",
                      (unsigned long long)g_frame, (unsigned long long)g_frame_draws, s.cmd_used >> 10, s.upload_used >> 10,
                      g_code_used >> 10, g_image_desc_used);
        Log(msg);
        {
            /* the upload ring over these 300 frames: the fullest frame, the most of each kind in a frame */
            char up[640];
            int n = std::snprintf(up, sizeof(up), "[deko3d] anel de upload (300 frames): maximo %u KB de %u KB, %llu frames cheios, %llu envios omitidos; maximo por tipo:",
                                  g_upload_peak >> 10, UploadSlotSize >> 10, (unsigned long long)g_upload_full_frames,
                                  (unsigned long long)g_upload_dropped);
            for (int k = 0; k < UpKinds && n > 0 && n < int(sizeof(up)); k++)
                n += std::snprintf(up + n, sizeof(up) - n, " %s %llu KB", UploadKindNames[k], (unsigned long long)(g_upload_kind_max[k] >> 10));
            Log(up);
            size_t translating, compiling;
            {
                std::lock_guard<std::mutex> lock(g_jobs_lock);
                translating = g_jobs.size();
            }
            {
                std::lock_guard<std::mutex> lock(g_uam_jobs_lock);
                compiling = g_uam_jobs.size();
            }
            std::snprintf(up, sizeof(up), "[deko3d] compilacao: %zu para traduzir, %zu para o UAM, %d pendentes; %llu draws esperando programa (300 frames); "
                          "%llu programas com descritores diferentes da traducao, %llu variantes refeitas; S_WQM_B64 crescidas %u; "
                          "variantes com a copia dos descritores %llu (%llu ainda diferentes), UAM poupado %llu",
                          translating, compiling, g_jobs_pending.load(), (unsigned long long)g_waiting_draws,
                          (unsigned long long)g_first_stale, (unsigned long long)g_variant_retries, g_gow3_wqm_grown,
                          (unsigned long long)g_snap_jobs.load(), (unsigned long long)g_snap_still_diff.load(), (unsigned long long)g_uam_skipped.load());
            Log(up);
            if (g_occl_mode) {
                std::snprintf(up, sizeof(up), "[deko3d] oclusao pela pre-passada (modo %d, 300 frames): %.0f draws medidos, %.0f condicionados, %.0f pulados pela GPU por frame; "
                              "EQUAL %.0f por frame: sem medida %.0f (so de outro quadro do jogo %.0f), ambiguos %.0f, repetidos %.0f, medidos antes do present %.0f "
                              "(chave com profundidade %d, repetidos condicionados %d); "
                              "grupos %d: %.0f copias na pre-passada por frame; espera %d: %.1f por frame; aprendizado %d: %zu chaves bloqueadas (%llu novas), "
                              "%.0f draws bloqueados por frame",
                              g_occl_mode, g_occl_measured / 300.0, g_occl_conditioned / 300.0, g_occl_frames ? double(g_occl_skipped) / g_occl_frames : 0.0,
                              g_occl_equal / 300.0, g_occl_nokey / 300.0, g_occl_stale / 300.0, g_occl_ambiguous / 300.0, g_occl_repeat / 300.0,
                              g_occl_carried / 300.0, int(g_occl_key_depth), int(g_occl_repeat_ok),
                              int(g_occl_group), g_occl_regrouped / 300.0, int(g_occl_wait), g_occl_waits / 300.0, int(g_occl_learn),
                              g_occl_unsafe.size(), (unsigned long long)g_occl_learned, g_occl_blocked / 300.0);
                Log(up);
                if (g_occl_check) {
                    int at = std::snprintf(up, sizeof(up), "[deko3d] occlcheck (300 frames, nada pulado): %llu draws da passada principal verificados, %llu seriam "
                                  "pulados (%llu medidos antes do present), %llu desses com amostras (%llu antes do present; %llu amostras, so pela folga do EQUAL: "
                                  "bias %.0f); programas:",
                                  (unsigned long long)g_occl_chk_draws, (unsigned long long)g_occl_chk_skip, (unsigned long long)g_occl_chk_skip_carried,
                                  (unsigned long long)g_occl_chk_false, (unsigned long long)g_occl_chk_false_carried,
                                  (unsigned long long)g_occl_chk_false_samples, double(g_equal_bias));
                    std::vector<std::pair<uint32_t, uint32_t>> progs(g_occl_chk_progs.begin(), g_occl_chk_progs.end());
                    std::sort(progs.begin(), progs.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                    for (size_t i = 0; i < progs.size() && i < 12 && at < int(sizeof(up)) - 24; i++)
                        at += std::snprintf(up + at, sizeof(up) - at, " %u=%u", progs[i].first, progs[i].second);
                    Log(up);
                }
                g_occl_chk_draws = g_occl_chk_skip = g_occl_chk_false = g_occl_chk_false_samples = 0;
                g_occl_chk_skip_carried = g_occl_chk_false_carried = 0;
                g_occl_chk_progs.clear();
            }
            if (g_eqz_draws) {
                std::snprintf(up, sizeof(up), "[deko3d] early-Z no EQUAL (300 frames, earlystencil %d): %.0f draws por frame; com a variante early %.0f, "
                              "sem variante (shader ja early ou falhou) %.0f, sem por stencil do jogo %.0f, outros %.0f; eqlights %d: %.0f blocos de luzes zerados por frame",
                              int(g_early_ignore_stencil), g_eqz_draws / 300.0, g_eqz_early / 300.0, g_eqz_novariant / 300.0,
                              g_eqz_stencil / 300.0, g_eqz_other / 300.0, int(g_eq_lights_off), g_eq_lights_cut / 300.0);
                g_eq_lights_cut = 0;
                Log(up);
            }
            g_eqz_draws = g_eqz_early = g_eqz_novariant = g_eqz_stencil = g_eqz_other = 0;
            if (g_lcs.draws) {
                const LightCullStats& t = g_lcs;
                std::snprintf(up, sizeof(up), "[deko3d] luzes por objeto (lightcull %d, 300 frames): programas %u aceitos, %u recusados; %.0f draws com o bloco "
                              "por frame: cortados %.0f, nao verificados %.0f, com esqueleto %.0f, instanciados %.0f, sem caixa %.0f, sem espaco %.0f; "
                              "luzes por draw %.1f -> %.1f; voltas por vertice %.1f -> %.1f (%.0f mil vertices por frame); caixas %zu",
                              int(g_light_cull), g_lc_prog_ok, g_lc_prog_refused, t.draws / 300.0, t.cut / 300.0, t.unverified / 300.0,
                              t.skinned / 300.0, t.instanced / 300.0, t.nobox / 300.0, t.upfail / 300.0, t.old_lights / t.draws,
                              t.new_lights / t.draws, t.invocations ? t.old_iter / t.invocations : 0.0,
                              t.invocations ? t.new_iter / t.invocations : 0.0, t.invocations / 300000.0, g_boxes.size());
                Log(up);
                std::snprintf(up, sizeof(up), "[deko3d] luzes rapidas (luzrapida %d): %u programas com o VS rapido, %u na fila, %u com outro GLSL, "
                              "%u recusados, %u falharam, %u sem o modulo no SD (verificados de novo); verificacoes do SD: %llu usadas, %llu novas, "
                              "%zu no arquivo; A346 indices %d: %u simplificados, %u recusados",
                              int(g_fast_lights), g_fast_ready,
                              g_fast_queued - g_fast_ready - g_fast_failed - g_fast_regen, g_fast_other_hash, g_fast_refused, g_fast_failed, g_fast_regen,
                              (unsigned long long)g_lc_saved_hits, (unsigned long long)g_lc_saved_new, g_lc_saved.size(),
                              int(g_light_simplify), g_simplify_ok.load(), g_simplify_refused.load());
                Log(up);
            }
            g_lcs = LightCullStats{};
            g_occl_measured = g_occl_conditioned = g_occl_skipped = g_occl_frames = 0;
            g_occl_nokey = g_occl_ambiguous = g_occl_repeat = g_occl_equal = g_occl_regrouped = g_occl_waits = 0;
            g_occl_carried = g_occl_stale = g_occl_blocked = g_occl_learned = 0;
            if (g_rep_draws) {
                std::snprintf(up, sizeof(up), "[deko3d] estado repetido do draw anterior (300 frames): %.0f draws por frame; mesmo programa %.0f%%, "
                              "mesmos dados VS %.0f%%, PS %.0f%%, ambos %.0f%%; drawfast %d: %.0f rapidos por frame (%.0f religaram vertices); "
                              "psrapido %d: %.0f por frame so com o VS religado; progrep %d: %.0f programas do draw anterior por frame",
                              g_rep_draws / 300.0, 100.0 * g_rep_program / g_rep_draws, 100.0 * g_rep_vs / g_rep_draws,
                              100.0 * g_rep_ps / g_rep_draws, 100.0 * g_rep_both / g_rep_draws, int(g_draw_fast), g_fast_draws / 300.0,
                              g_fast_vtx_rebinds / 300.0, int(g_ps_fast), g_ps_fast_draws / 300.0, int(g_prog_repeat), g_prog_repeats / 300.0);
                Log(up);
            }
            if (g_tex_memo_hits + g_tex_memo_misses) {
                std::snprintf(up, sizeof(up), "[deko3d] memoria de texturas (tmemo %d, 300 frames): %.0f estagios por frame da memoria, %.0f montados "
                              "(%.0f com alvo, compute ou textura nao carregada)", int(g_tex_memo), g_tex_memo_hits / 300.0, g_tex_memo_misses / 300.0,
                              g_tex_memo_unsafe / 300.0);
                Log(up);
            }
            g_tex_memo_hits = g_tex_memo_misses = g_tex_memo_unsafe = 0;
            g_rep_draws = g_rep_program = g_rep_vs = g_rep_ps = g_rep_both = 0;
            g_fast_draws = g_fast_vtx_rebinds = g_ps_fast_draws = g_prog_repeats = 0;
            std::snprintf(up, sizeof(up), "[deko3d] variantes conferidas: %llu, corrigidas %llu, draws pulados %llu (300 frames); "
                          "por atraso do jogo 0/1/2+: conferidas %llu/%llu/%llu, corrigidas %llu/%llu/%llu",
                          (unsigned long long)g_variant_checks, (unsigned long long)g_variant_fixed, (unsigned long long)g_variant_dropped,
                          (unsigned long long)g_varcheck_lag[0], (unsigned long long)g_varcheck_lag[1], (unsigned long long)g_varcheck_lag[2],
                          (unsigned long long)g_varfix_lag[0], (unsigned long long)g_varfix_lag[1], (unsigned long long)g_varfix_lag[2]);
            Log(up);
            {
                char sync[420];
                gpu_sync_info(sync, sizeof(sync));
                Log(std::string("[deko3d] sincronia agora: ") + sync);
            }
            g_variant_checks = g_variant_fixed = g_variant_dropped = 0;
            for (int i = 0; i < 3; i++) g_varcheck_lag[i] = g_varfix_lag[i] = 0;
            std::snprintf(up, sizeof(up), "[deko3d] barreiras antes de ler alvos desenhados no frame: %.1f por frame", g_target_barriers / 300.0);
            Log(up);
            g_target_barriers = 0;
            if (g_dof_skipped || g_dof_zeroed || !g_dof_on) {
                char dof[200];
                std::snprintf(dof, sizeof(dof), "[deko3d] profundidade de campo %s: %llu desfoques pulados, %llu mantidos (lidos por outros), "
                              "%llu composicoes com o foco zerado (300 frames)", g_dof_on ? "ligada" : "desligada",
                              (unsigned long long)g_dof_skipped, (unsigned long long)g_dof_kept, (unsigned long long)g_dof_zeroed);
                Log(dof);
                g_dof_skipped = g_dof_zeroed = g_dof_kept = 0;
            }
            std::snprintf(up, sizeof(up), "[deko3d] leituras de constantes traduzidas (total): %llu diretas, %llu por gow3u_pick%s",
                          (unsigned long long)g_ubo_reads_direct.load(), (unsigned long long)g_ubo_reads_picked.load(),
                          g_ubo_pick ? " (dk_ubo_pick: todas por gow3u_pick)" : "");
            Log(up);
            std::snprintf(up, sizeof(up), "[deko3d] texturas reescritas pelo jogo (total): %llu pela amostra, %llu pela verificacao densa (%llu verificacoes), "
                          "%llu recarregadas, %llu falharam, %llu adiadas por falta de espaco; %llu recusadas pelo orcamento (%llu MB), %llu despejadas; "
                          "%llu amostras de texturas estaveis puladas",
                          (unsigned long long)g_tex_sample_hits, (unsigned long long)g_tex_dense_hits, (unsigned long long)g_tex_dense_checks,
                          (unsigned long long)g_tex_reloads, (unsigned long long)g_tex_reload_failed, (unsigned long long)g_tex_reload_deferred,
                          (unsigned long long)g_tex_refused, (unsigned long long)(g_texture_budget >> 20), (unsigned long long)g_tex_evicted,
                          (unsigned long long)g_tex_stable_skips);
            Log(up);
            std::snprintf(up, sizeof(up), "[deko3d] reescritas por pool (300 frames, mudancas/conferencias): texturas Onion %llu/%llu Garlic %llu/%llu "
                          "outro %llu/%llu; faixas de vertices Onion %llu/%llu Garlic %llu/%llu outro %llu/%llu",
                          (unsigned long long)g_pool_tex_changes[0], (unsigned long long)g_pool_tex_checks[0], (unsigned long long)g_pool_tex_changes[1],
                          (unsigned long long)g_pool_tex_checks[1], (unsigned long long)g_pool_tex_changes[2], (unsigned long long)g_pool_tex_checks[2],
                          (unsigned long long)g_pool_range_changes[0], (unsigned long long)g_pool_range_checks[0],
                          (unsigned long long)g_pool_range_changes[1], (unsigned long long)g_pool_range_checks[1],
                          (unsigned long long)g_pool_range_changes[2], (unsigned long long)g_pool_range_checks[2]);
            Log(up);
            for (int i = 0; i < 3; i++) g_pool_tex_checks[i] = g_pool_tex_changes[i] = g_pool_range_checks[i] = g_pool_range_changes[i] = 0;
            std::snprintf(up, sizeof(up), "[deko3d] draws EQUAL sobre a pre-passada com bias de profundidade %.1f, inclinacao %.3f: %llu (total)",
                          g_equal_bias, g_equal_slope, (unsigned long long)g_equal_bias_draws);
            Log(up);
            std::snprintf(up, sizeof(up), "[deko3d] draws de limpeza (DEPTH_CLEAR_ENABLE) sem escrever o proprio z: %llu (total, zlimpa %d)",
                          (unsigned long long)g_clear_draw_depth_draws, int(g_clear_draw_keeps_depth));
            Log(up);
            g_waiting_draws = 0;
            g_upload_peak = 0;
            for (auto& m : g_upload_kind_max) m = 0;
        }
        /* which programs drew in these 300 frames (number:draws), and the blocked ones */
        std::string used, blocked;
        for (auto& [key, prog] : g_programs) {
            if (prog->draws) {
                char cull[8];
                std::snprintf(cull, sizeof(cull), "/c%x", prog->cull_seen);
                used += " " + std::to_string(prog->number) + ":" + std::to_string(prog->draws) + cull;
            }
            prog->cull_seen = 0;
            if (prog->faulted) blocked += " " + std::to_string(prog->number);
            prog->draws = 0;
        }
        Log("[deko3d] draws por programa:" + used + (blocked.empty() ? std::string() : "; bloqueados:" + blocked));
        /* GPU time per pass over these frames, the costliest first */
        if (!g_pass_total.empty()) {
            std::vector<std::pair<uint64_t, PassTotal>> sorted(g_pass_total.begin(), g_pass_total.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
            uint64_t total = 0;
            for (const auto& e : sorted) total += e.second.ns;
            std::string line = "[deko3d] GPU por passada (ms/frame, total " + std::to_string(total / 300 / 1000000.0).substr(0, 5) + "):";
            for (size_t i = 0; i < sorted.size() && i < 16; i++) {
                char b[192];
                std::snprintf(b, sizeof(b), " | %.2f ms %llu draws %s", sorted[i].second.ns / 300.0 / 1e6,
                              (unsigned long long)(sorted[i].second.draws / 300), g_pass_names[sorted[i].first].c_str());
                line += b;
            }
            Log(line);
            g_pass_total.clear();
        }
    }
    g_frame_draws = 0;
    TrailMark('p', 0, 0, 0);
    if (g_dk_debug) Checkpoint("blit de apresentacao do frame " + std::to_string(g_frame) + (found ? "" : " (limpeza)"), nullptr);
    if (!g_dump_frames.empty() && g_stamp_mem) MarkPass(0xb000000000000002ull, "copias da captura");
    if (!g_dump_frames.empty()) RecordTargetDumps();
    RecordReadbacks();
    EndFrame(); /* submits the frame (blit included) */
    if (g_readback_sync && !g_readbacks[g_slot ^ 1].empty() && g_slots[g_slot ^ 1].fenced) {
        /* submitted commands only run once flushed (without this the wait ran into its 2 s
         * timeout every frame: 0.5 fps, log 138) */
        dkQueueFlush(g_queue);
        dkFenceWait(&g_slots[g_slot ^ 1].fence, 2000000000ll);
        ApplyReadbacks(g_slot ^ 1);
    }
    /* deko3d aborts the process on a present to a queue in error (log 94) */
    const uint64_t present_t0 = gow3_sys_ticks();
    g_slots[g_slot ^ 1].flush_tick = present_t0; /* the frame EndFrame just submitted */
    if (const int cap = g_fps_cap_req.exchange(-1); cap >= 0) ApplyFpsCap(cap);
    if (!QueueFailed("no present")) dkQueuePresentImage(g_queue, g_swapchain, slot);
    g_present_call += gow3_sys_ticks() - present_t0;
    WriteTargetDumps();
    /* live_cmd.txt "syncframe 1" / "slowmo <ms>" (log 191): the captured frames (each waited
     * for, the game paced by the SD) never showed the face's missing blocks; is it the GPU
     * overlapping two frames (syncframe: each frame finished before the next is recorded) or the
     * game writing the next frame's data while this one is recorded (slowmo: frames spaced out,
     * no wait for the GPU)? */
    if (g_sync_frame) dkQueueWaitIdle(g_queue);
    if (g_slowmo_ms > 0) gow3_sys_sleep_ms(g_slowmo_ms);
    g_stage = "draw";
    return found;
}

namespace {

/* Placeholder images, white (or depth 1.0), filled through a one-off command list */
bool MakePlaceholders() {
    struct Spec {
        Kind kind;
        DkImageType type;
        DkImageFormat format;
        uint32_t layers;
    };
    static const Spec specs[] = {
        {Kind::Tex2D, DkImageType_2D, DkImageFormat_RGBA8_Unorm, 1},
        {Kind::Tex2DArray, DkImageType_2DArray, DkImageFormat_RGBA8_Unorm, 1},
        {Kind::Tex2DMS, DkImageType_2D, DkImageFormat_RGBA8_Unorm, 1},
        {Kind::Shadow, DkImageType_2D, DkImageFormat_ZF32, 1},
        {Kind::Tex3D, DkImageType_3D, DkImageFormat_RGBA8_Unorm, 1},
        {Kind::Cube, DkImageType_Cubemap, DkImageFormat_RGBA8_Unorm, 6},
        {Kind::Tex1D, DkImageType_1D, DkImageFormat_RGBA8_Unorm, 1},
    };
    constexpr uint32_t Side = 16; /* not 1x1: whole GOBs of texels */
    static uint32_t white[Side * Side * 6];
    /* sdmc:/switch/gow3/dk_placeholder_gray: placeholders at 64/255 (0.251) instead of white, to see
     * whether the page faults (low word 0x3f800000 = 1.0, logs 64-87) carry texture results (debug) */
    const bool gray = FlagFile("dk_placeholder_gray");
    if (gray) Log("[deko3d] bissecao: dk_placeholder_gray");
    std::fill(std::begin(white), std::end(white), gray ? 0x40404040u : 0xffffffffu);
    const DkGpuAddr texels = Upload(white, sizeof(white), 256);
    for (const Spec& spec : specs) {
        Placeholder& ph = g_placeholders[int(spec.kind)];
        DkImageLayoutMaker maker;
        dkImageLayoutMakerDefaults(&maker, g_device);
        maker.type = spec.type;
        maker.format = spec.format;
        maker.flags = spec.format == DkImageFormat_ZF32 ? DkImageFlags_UsageRender : 0;
        maker.dimensions[0] = Side;
        maker.dimensions[1] = spec.type == DkImageType_1D ? 0 : Side;
        maker.dimensions[2] = spec.type == DkImageType_2D || spec.type == DkImageType_1D ? 0 : spec.layers;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &maker);
        const uint64_t size = dkImageLayoutGetSize(&layout);
        const uint32_t align = dkImageLayoutGetAlignment(&layout);
        /* zero-filled: the 1D one stays so (the copy engine takes no 1D images: transparent black) */
        ph.mem = MakeBlock(uint32_t((size + align - 1) & ~uint64_t(align - 1)),
                           DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image | DkMemBlockFlags_ZeroFillInit);
        dkImageInitialize(&ph.image, &layout, ph.mem, 0);
        DkImageView view;
        dkImageViewDefaults(&view, &ph.image);
        if (spec.format == DkImageFormat_ZF32) {
            const DkImageView* none[1] = {nullptr};
            dkCmdBufBindRenderTargets(g_cmd, none, 0, &view);
            const DkScissor scissor{0, 0, Side, Side};
            dkCmdBufSetScissors(g_cmd, 0, &scissor, 1);
            dkCmdBufClearDepthStencil(g_cmd, true, 1.0f, 0, 0);
        } else if (spec.type != DkImageType_1D) {
            for (uint32_t layer = 0; layer < spec.layers; layer++) {
                const DkCopyBuf src{texels + layer * Side * Side * 4, 0, 0};
                const DkImageRect rect{0, 0, layer, Side, Side, 1};
                dkCmdBufCopyBufferToImage(g_cmd, &src, &view, &rect, 0);
            }
        }
        ph.descriptor = AddImageDescriptor(view);
    }
    /* every entry past the ones in use: the white 2D image and the default sampler, so a stale
     * or unset binding can never send the GPU through garbage (logs 63/64: page faults) */
    for (uint32_t i = g_image_desc_used; i < MaxImageDescriptors; i++)
        g_image_desc[i] = g_image_desc[g_placeholders[int(Kind::Tex2D)].descriptor];
    for (uint32_t i = g_sampler_desc_used; i < MaxSamplerDescriptors; i++) g_sampler_desc[i] = g_sampler_desc[g_default_sampler];
    if (g_dk_debug) {
        std::memcpy(g_image_shadow.data(), g_image_desc, MaxImageDescriptors * sizeof(DkImageDescriptor));
        std::memcpy(g_sampler_shadow.data(), g_sampler_desc, MaxSamplerDescriptors * sizeof(DkSamplerDescriptor));
    }
    const DkCmdList list = dkCmdBufFinishList(g_cmd);
    dkQueueSubmitCommands(g_queue, list);
    dkQueueWaitIdle(g_queue);
    dkCmdBufClear(g_cmd);
    g_slots[g_slot].cmd_used = 0;
    g_slots[g_slot].upload_used = 0;
    return !dkQueueIsInErrorState(g_queue);
}

} // namespace

extern "C" int gow3_dk_init(int window_width, int window_height) {
    AmdGpu::no_msaa = true;
    g_window_w = window_width;
    g_window_h = window_height;
    g_scale_rg16f = FlagFile("dk_lum_escalada");
    /* the render scale: the menu's resolution (gow3_nx.ini, or the older dk_scale holding 0.25 to 1; A215) */
    g_scale = float(g_settings.lines) / 1080.f;
    if (FlagFile("full_res")) g_scale = 1.0f;
    if (FILE* f = std::fopen("sdmc:/switch/gow3/render_scale", "r")) {
        float scale = 0.f;
        if (std::fscanf(f, "%f", &scale) == 1 && scale >= 0.2f && scale <= 1.0f) g_scale = scale;
        std::fclose(f);
    }
    {
        /* dynamic resolution (A191): its steps from the fixed scale up; on with dk_dinamica */
        int low = int(g_scale * 1080.f + 0.5f), high = 540;
        if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_dinamica", "r")) {
            int a = 0, b = 0;
            if (std::fscanf(f, "%d %d", &a, &b) == 2 && a >= 180 && b >= a && b <= 1080) low = a, high = b;
            std::fclose(f);
            g_dyn.on = true;
        }
        DynResSetup(low, std::max(high, low));
        g_dyn.on = g_dyn.on && g_dyn.lines.size() > 1;
    }
    g_flip_winding = FlagFile("flip_winding");
    g_no_cull = FlagFile("dk_no_cull");
    g_no_compute = FlagFile("dk_no_compute");
    g_no_early_z = FlagFile("dk_no_early_z");
    ReadLightFlags(); /* dk_no_lightcull, dk_sem_luzrapida, dk_luz_enderecos (logged below) */
    if (FlagFile("dk_sem_rpmalloc")) gow3_rp_threads_set(0); /* A283 */
    g_log_ingredients = FlagFile("dk_ingredients");
    g_own_recipes = !FlagFile("dk_sem_receitas");
    g_record_all = FlagFile("dk_receitas_todas");
    g_ldg = FlagFile("dk_ldg");
    g_ubo_pick = FlagFile("dk_ubo_pick");
    g_gpu_prof = FlagFile("dk_gpu_prof");
    g_auto_stamp_on = FlagFile("dk_quadro_medido");
    g_ps_precise = FlagFile("dk_ps_precise");
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_ps_sink", "rb")) { /* A344 */
        char text[8] = {};
        const size_t n = std::fread(text, 1, sizeof(text) - 1, f);
        std::fclose(f);
        text[n] = 0;
        /* A349: only a number counts; anything else (the test scripts leave "padrao") keeps the default */
        if (text[0] >= '0' && text[0] <= '9') g_ps_sink = std::max(0, std::min(31, std::atoi(text)));
    }
    if (g_ps_sink == kPsSinkDefault) Log("[deko3d] A344+A348 (dk_ps_sink " + std::to_string(g_ps_sink) + ", padrao): temporarios ate o primeiro uso, leituras dos filtros na ordem das somas");
    else Log("[deko3d] dk_ps_sink " + std::to_string(g_ps_sink) + (g_ps_sink ? ": temporarios descem ate o primeiro uso" : ": A344/A348 desligadas") +
             " (cache tcache_r2_af" + std::to_string(g_ps_sink) + ".bin)");
    Log(g_light_simplify ? "[deko3d] A346: o VS rapido das luzes le cada luz pelo indice do laco"
                         : "[deko3d] dk_luz_enderecos 0: A346 desligada (o VS rapido das luzes com a cadeia de bytes)");
    g_vs_noprecise = !FlagFile("dk_vs_precise");
    g_vs_invariant = !FlagFile("dk_vs_no_invariant");
    if (!g_vs_invariant) Log("[deko3d] dk_vs_no_invariant: posicao dos VS sem invariant (A298)");
    /* opt-in while it is tested (new translations: the first run compiles the shaders again) */
    g_gow3_wqm = FlagFile("dk_wqm");
    g_tcache_fresh = !FlagFile("dk_tcache_old"); /* tcache_r2.bin by default (A249; dk_tcache_fresh was a file) */
    if (g_tcache_fresh) Log("[deko3d] dk_tcache_fresh: cache de traducao novo (tcache_r2.bin)");
    if (g_gow3_wqm) Log("[deko3d] dk_wqm: S_WQM_B64 com mascara crescida ao quad (cache tcache_vsnp_wqm.bin)");
    if (!g_vs_noprecise) Log("[deko3d] dk_vs_precise: estagios de vertice com precise (cache de traducao tcache.bin)");
    g_ps_trivial = FlagFile("dk_ps_trivial");
    if (g_gpu_prof) Log("[deko3d] bissecao: dk_gpu_prof");
    if (g_ps_trivial) Log("[deko3d] bissecao: dk_ps_trivial");
    g_fps_overlay = g_settings.overlay_fps != 0; /* gow3_nx.ini (or the older no_fps), A215 */
    g_overlay_sh = g_settings.overlay_shaders != 0;
    g_dof_on = g_settings.depth_of_field != 0; /* A255 */
    g_nocull_front = FlagFile("dk_nocull_front");
    g_nocull_ccw = FlagFile("dk_nocull_ccw");
    g_depth_01 = FlagFile("dk_depth_01");
    g_cull_swap = FlagFile("dk_cull_swap");
    g_nocull_cw = FlagFile("dk_nocull_cw");
    g_nocull_flip = FlagFile("dk_nocull_flip");
    g_nocull_noflip = FlagFile("dk_nocull_noflip");
    g_no_depth = FlagFile("no_depth");
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_bias_equal", "r")) {
        float v, s;
        if (std::fscanf(f, "%f", &v) == 1 && v >= -4096.f && v <= 4096.f) {
            g_equal_bias = v;
            if (std::fscanf(f, "%f", &s) == 1 && s >= 0.f && s <= 16.f) g_equal_slope = s;
        }
        std::fclose(f);
    }
    g_no_loop_guard = FlagFile("no_loop_guard");
    g_disk_cache = !FlagFile("no_shader_cache");
    g_vertex_cache = !FlagFile("no_vertex_cache");
    g_dk_debug = FlagFile("dk_debug");
    g_video_diag = FlagFile("dk_video_diag");
    g_video_trace_on = !FlagFile("dk_video_trace_off"); /* A275 */
    g_tex_recreate = FlagFile("dk_tex_recreate");
    g_video_fresh = FlagFile("dk_video_fresh");
    g_video_clear = FlagFile("dk_video_clear");
    g_video_vofs0 = FlagFile("dk_video_vofs0");
    g_video_nodepth = FlagFile("dk_video_nodepth");
    g_video_keep_depth = FlagFile("dk_video_keep_depth");
    g_htile_first = !FlagFile("dk_htile_old");
    if (FILE* pf = std::fopen("sdmc:/switch/gow3/dk_video_poison", "r")) {
        const int c = std::fgetc(pf);
        std::fclose(pf);
        g_video_poison = c >= '1' && c <= '9' ? c - '0' : 0;
        if (g_video_poison) Log("[deko3d] dk_video_poison " + std::to_string(g_video_poison));
    }
    if (g_video_fresh) Log("[deko3d] dk_video_fresh: cada recarga de video num bloco de memoria novo");
    g_tex_descfix = FlagFile("dk_tex_descfix");
    g_video_linear = FlagFile("dk_video_linear");
    g_video_pattern = FlagFile("dk_video_pattern");
    if (g_video_pattern) Log("[deko3d] dk_video_pattern: luma do video = listras na criacao, xadrez nas recargas");
    if (g_video_linear) Log("[deko3d] dk_video_linear: videos em imagens lineares escritas pela CPU");
    if (g_tex_descfix) Log("[deko3d] dk_tex_descfix: descritores regravados e invalidados no meio do frame");
    if (g_tex_recreate) Log("[deko3d] dk_tex_recreate: texturas grandes reescritas recriadas");
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_video_diag", "r")) {
        const int c = std::fgetc(f);
        std::fclose(f);
        g_video_diag_n = c >= '1' && c <= '9' ? c - '0' : 1;
    }
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_video_test", "r")) {
        const int c = std::fgetc(f);
        std::fclose(f);
        g_video_test = c >= '1' && c <= '9' ? c - '0' : 0;
    }
    g_no_bounds = FlagFile("dk_no_bounds");
    g_no_ubo = FlagFile("dk_no_ubo");
    g_sync_variants = FlagFile("dk_sync_variants");
    g_no_readback = FlagFile("dk_no_readback");
    g_readback_sync = FlagFile("dk_readback_sync");
    g_dump_glsl = FlagFile("dump_glsl");
    g_skip_ssbo = FlagFile("dk_skip_ssbo");
    g_skip_textures = FlagFile("dk_skip_textures");
    g_skip_ssbo_vs = FlagFile("dk_skip_ssbo_vs");
    g_skip_ssbo_ps = FlagFile("dk_skip_ssbo_ps");
    g_ps_white = FlagFile("dk_ps_white");
    g_verify_uam = FlagFile("dk_verify_uam");
    g_safe_sched = FlagFile("dk_safe_sched") ? 1 : FlagFile("dk_safe_ipa") ? 3 : FlagFile("dk_unsafe_sched") ? 0 : 2;
    gow3_uam_set_safe_sched(g_safe_sched);
    gow3_uam_set_ldg(g_ldg ? 1 : 0);
    if (g_safe_sched) Log("[deko3d] agendamento seguro do UAM: nivel " + std::to_string(g_safe_sched));
    if (g_verify_uam) Log("[deko3d] dk_verify_uam: cada estagio compilado mais duas vezes e comparado");
    g_no_zcull = FlagFile("dk_no_zcull");
    g_ps_notex = FlagFile("dk_ps_notex");
    g_push_constants = FlagFile("dk_push_constants");
    /* sdmc:/switch/gow3/tex_max_dim (largest side loaded, 256) and tex_budget_mb (48) */
    const auto read_number = [](const char* name, uint32_t low, uint32_t high, uint32_t fallback) {
        char path[96];
        std::snprintf(path, sizeof(path), "sdmc:/switch/gow3/%s", name);
        uint32_t v = fallback;
        if (FILE* f = std::fopen(path, "r")) {
            if (std::fscanf(f, "%u", &v) != 1 || v < low || v > high) v = fallback;
            std::fclose(f);
        }
        return v;
    };
    /* the defaults the beta was tested with (A249: they were files on the developer's SD card only) */
    g_texture_max_dim = read_number("tex_max_dim", 16, 2048, 512);
    /* A258; 0 by default since 2026-12-11: A258b's helpers (0x2B, above the hosts) froze the game ~27 s in a stress
     * test, and the tested setup has had them off since */
    g_burst_helpers = int(read_number("dk_burst", 0, 2, 0));
    g_texture_budget = uint64_t(read_number("tex_budget_mb", 8, 512, 384)) << 20;
    Log("[deko3d] texturas do jogo: lado maximo " + std::to_string(g_texture_max_dim) + ", orcamento " +
        std::to_string(g_texture_budget >> 20) + " MB");
    g_no_tex_guard = FlagFile("dk_no_tex_guard");
    if (g_push_constants) Log("[deko3d] dk_push_constants: dados por draw inline");
    g_ps_nossbo = FlagFile("dk_ps_nossbo");
    g_no_target_swizzle = FlagFile("dk_no_target_swizzle");
    g_dump_textures = FlagFile("dump_textures");
    LoadDumpFrames();
    if (FILE* f = std::fopen("sdmc:/switch/gow3/dk_trace_frame", "r")) {
        unsigned long long n;
        while (std::fscanf(f, "%llu", &n) == 1) g_trace_frames.push_back(n);
        std::fclose(f);
        if (g_trace_frames.empty()) g_trace_frames = {1200};
        std::sort(g_trace_frames.begin(), g_trace_frames.end());
        Log("[deko3d] dk_trace_frame: " + std::to_string(g_trace_frames.size()) + " frames");
    }
    g_no_uv_scale = FlagFile("dk_no_uv_scale");
    if (g_no_uv_scale) Log("[deko3d] bissecao: dk_no_uv_scale");
    if (g_flip_winding) Log("[deko3d] bissecao: flip_winding");
    if (g_no_cull) Log("[deko3d] bissecao: dk_no_cull");
    if (g_nocull_front) Log("[deko3d] bissecao: dk_nocull_front");
    if (g_nocull_ccw) Log("[deko3d] bissecao: dk_nocull_ccw");
    if (g_depth_01) Log("[deko3d] bissecao: dk_depth_01");
    if (g_cull_swap) Log("[deko3d] bissecao: dk_cull_swap");
    if (g_nocull_cw) Log("[deko3d] bissecao: dk_nocull_cw");
    if (g_nocull_flip) Log("[deko3d] bissecao: dk_nocull_flip");
    if (g_nocull_noflip) Log("[deko3d] bissecao: dk_nocull_noflip");
    if (g_no_target_swizzle) Log("[deko3d] bissecao: dk_no_target_swizzle");
    g_ps_nomem = FlagFile("dk_ps_nomem");
    g_tex_const_coords = FlagFile("dk_tex_const_coords");
    if (g_ps_nomem) Log("[deko3d] bissecao: dk_ps_nomem");
    if (g_tex_const_coords) Log("[deko3d] bissecao: dk_tex_const_coords");
    g_ps_const_inputs = FlagFile("dk_ps_const_inputs");
    g_vs_finite = FlagFile("dk_vs_finite");
    if (g_ps_const_inputs) Log("[deko3d] bissecao: dk_ps_const_inputs");
    if (g_vs_finite) Log("[deko3d] bissecao: dk_vs_finite");
    if (g_ps_notex) Log("[deko3d] bissecao: dk_ps_notex");
    if (g_ps_nossbo) Log("[deko3d] bissecao: dk_ps_nossbo");
    if (g_skip_ssbo_vs || g_skip_ssbo_ps || g_ps_white || g_no_zcull)
        Log(std::string("[deko3d] bissecao:") + (g_skip_ssbo_vs ? " dk_skip_ssbo_vs" : "") + (g_skip_ssbo_ps ? " dk_skip_ssbo_ps" : "") +
            (g_ps_white ? " dk_ps_white" : "") + (g_no_zcull ? " dk_no_zcull" : ""));
    if (g_skip_ssbo) Log("[deko3d] dk_skip_ssbo: buffers zerados");
    if (g_skip_textures) Log("[deko3d] dk_skip_textures: so placeholders");
    char msg[192];
    std::snprintf(msg, sizeof(msg), "[deko3d] renderer deko3d: escala %.2f%s%s%s%s", g_scale, g_flip_winding ? ", flip_winding" : "",
                  g_no_cull ? ", sem culling" : "", g_disk_cache ? "" : ", sem cache DKSH", g_vertex_cache ? "" : ", sem cache de vertices");
    if (g_dk_debug) Log("[deko3d] dk_debug: cada draw enviado e esperado (lento)");
    Log(msg);

    DkDeviceMaker device_maker;
    dkDeviceMakerDefaults(&device_maker); /* upper-left origin */
    /* clip depth -1..1, so -w..w draws are not clamped (ApplyViewport) */
    if (!g_depth_01) device_maker.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft;
    device_maker.cbDebug = DebugCallback;
    g_device = dkDeviceCreate(&device_maker);
    if (!g_device) return 0;

    DkQueueMaker& queue_maker = g_queue_maker;
    dkQueueMakerDefaults(&queue_maker, g_device);
    /* dk_default_scratch / dk_graphics_only: deko3d's defaults for the per-warp scratch (2 KB) and a
     * graphics-only queue, for the page faults of logs 64-86 (debug) */
    const bool default_scratch = FlagFile("dk_default_scratch"), graphics_only = FlagFile("dk_graphics_only");
    if (default_scratch || graphics_only)
        Log(std::string("[deko3d] bissecao:") + (default_scratch ? " dk_default_scratch" : "") + (graphics_only ? " dk_graphics_only" : ""));
    queue_maker.flags = DkQueueFlags_Graphics | (graphics_only ? 0 : DkQueueFlags_Compute) | (g_no_zcull ? DkQueueFlags_DisableZcull : 0);
    if (!default_scratch) queue_maker.perWarpScratchMemorySize = 32 * DK_PER_WARP_SCRATCH_MEM_ALIGNMENT; /* 16 KB: shaders that spill */
    g_queue = dkQueueCreate(&queue_maker);
    if ((g_dk_debug || g_video_diag) && g_queue) g_driver_cbuf = FindDriverConstbuf();
    if (g_video_diag) Log("[deko3d] constbuf do driver em 0x" + Hex(g_driver_cbuf));
    if (FlagFile("dk_no_occl")) g_occl_mode = 0;
    if (FlagFile("dk_no_flush")) {
        g_flush_draws = 0;
        Log("[deko3d] dk_no_flush: comandos so vao para a GPU no present");
    }

    if (FlagFile("dk_no_trilha")) g_trail_on = false;
    g_trail_mem = MakeBlock(4096, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
    g_trail_gpu = g_trail_mem ? dkMemBlockGetGpuAddr(g_trail_mem) : 0;
    for (FrameSlot& s : g_slots) {
        s.cmd_mem = MakeBlock(CmdSlotSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!g_stamp_mem) g_stamp_mem = MakeBlock(2 * StampSlotBytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached);
        /* 16 MB past the end: storage reads past a binding (UAM drops the bound checks) stay mapped */
        s.upload = MakeBlock(UploadSlotSize + (16u << 20), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        s.upload_cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(s.upload));
        s.upload_gpu = dkMemBlockGetGpuAddr(s.upload);
    }
    DkCmdBufMaker cmd_maker;
    dkCmdBufMakerDefaults(&cmd_maker, g_device);
    cmd_maker.cbAddMem = AddCmdMemory;
    g_cmd = dkCmdBufCreate(&cmd_maker);

    g_vcache_mem = MakeBlock(CacheSize + (16u << 20), DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    g_vcache_cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_vcache_mem));
    g_vcache_gpu = dkMemBlockGetGpuAddr(g_vcache_mem);
    g_code_mem = MakeBlock(CodeSize, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    g_code_cpu = static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_code_mem));

    const uint32_t image_table = MaxImageDescriptors * sizeof(DkImageDescriptor);
    /* sdmc:/switch/gow3/dk_desc_uncached (A236): the descriptor tables outside the GPU's L2 (the CPU writes them
     * uncached; a line the L2 kept would hold an old descriptor: the cutscene's draw read a black luma of the right size) */
    const bool desc_uncached = FlagFile("dk_desc_uncached");
    if (desc_uncached) Log("[deko3d] dk_desc_uncached: tabelas de descritores fora do L2 da GPU");
    g_desc_mem = MakeBlock(image_table + MaxSamplerDescriptors * sizeof(DkSamplerDescriptor),
                           DkMemBlockFlags_CpuUncached | (desc_uncached ? DkMemBlockFlags_GpuUncached : DkMemBlockFlags_GpuCached));
    g_image_desc = static_cast<DkImageDescriptor*>(dkMemBlockGetCpuAddr(g_desc_mem));
    g_sampler_desc = reinterpret_cast<DkSamplerDescriptor*>(static_cast<uint8_t*>(dkMemBlockGetCpuAddr(g_desc_mem)) + image_table);
    g_image_desc_gpu = dkMemBlockGetGpuAddr(g_desc_mem);
    g_sampler_desc_gpu = g_image_desc_gpu + image_table;
    if (g_dk_debug) {
        g_image_shadow.resize(MaxImageDescriptors);
        g_sampler_shadow.resize(MaxSamplerDescriptors);
    }

    g_ubo_mem = MakeBlock(4096, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    const DkGpuAddr ubo = dkMemBlockGetGpuAddr(g_ubo_mem);
    g_push_ubo[0] = ubo;
    g_push_ubo[1] = ubo + 256;
    g_draw_ubo[0] = ubo + 512;
    g_draw_ubo[1] = ubo + 512 + 1024;

    /* window framebuffers and the swapchain */
    DkImageLayoutMaker fb_maker;
    dkImageLayoutMakerDefaults(&fb_maker, g_device);
    fb_maker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
    fb_maker.format = DkImageFormat_RGBA8_Unorm;
    fb_maker.dimensions[0] = window_width;
    fb_maker.dimensions[1] = window_height;
    DkImageLayout fb_layout;
    dkImageLayoutInitialize(&fb_layout, &fb_maker);
    uint32_t fb_size = uint32_t(dkImageLayoutGetSize(&fb_layout));
    const uint32_t fb_align = dkImageLayoutGetAlignment(&fb_layout);
    fb_size = (fb_size + fb_align - 1) & ~(fb_align - 1);
    g_fb_mem = MakeBlock(SwapImages * fb_size, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    DkImage const* images[SwapImages];
    for (int i = 0; i < SwapImages; i++) {
        dkImageInitialize(&g_framebuffers[i], &fb_layout, g_fb_mem, i * fb_size);
        images[i] = &g_framebuffers[i];
    }
    DkSwapchainMaker swap_maker;
    dkSwapchainMakerDefaults(&swap_maker, g_device, gow3_sys_window(), images, SwapImages);
    g_swapchain = dkSwapchainCreate(&swap_maker);
    /* sdmc:/switch/gow3/dk_swap0: presents without waiting for the vertical blank (test of where
     * the present's time goes, log 146) */
    if (g_swapchain && FlagFile("dk_swap0")) {
        dkSwapchainSetSwapInterval(g_swapchain, 0);
        Log("[deko3d] swap interval 0 (dk_swap0)");
    }
    if (!g_swapchain) return 0;
    if (!FlagFile("dk_swap0")) ApplyFpsCap(g_settings.fps_cap); /* gow3_nx.ini (or the older dk_fps_cap), A215 */

    /* samplers 0 (linear, clamped) and the shadow one; placeholder images */
    DkSampler sampler;
    dkSamplerDefaults(&sampler);
    sampler.minFilter = sampler.magFilter = DkFilter_Linear;
    for (auto& w : sampler.wrapMode) w = DkWrapMode_ClampToEdge;
    g_default_sampler = AddSamplerDescriptor(sampler);
    sampler.compareEnable = true;
    sampler.compareOp = DkCompareOp_Lequal;
    g_shadow_sampler = AddSamplerDescriptor(sampler);
    if (!MakePlaceholders()) {
        Log("[deko3d] falha ao preparar as texturas de reserva");
        return 0;
    }

    g_tcache_enabled = g_disk_cache && !FlagFile("no_tcache");
    OpenTranslationCache();
    /* compile thread: core 3 when the process has it, else 2 (as the GL compile thread) */
    const int core = (gow3_sys_core_mask() & 8) ? 3 : 2;
    /* Below the game's hosts (0x2C), on any of the game's cores (log 207: at 0x2A/0x2B on core 2 a new
     * shader's translation and UAM compile, 100-500 ms each, held that core's game threads: the
     * stutter of new areas; that core idles ~30% of the time). live_cmd "cprio N" */
    /* on the system's core (four-core mode) the lowest priority, time-sliced: a burst of compiles there at 0x2E would
     * hold it for seconds, and the system needs it (A186/A187: the GPU thread on core 3 froze the HOME menu at 0x2B and
     * at 0x2D); renut-nx compiles there at 0x3B too (A188) */
    if (core == 3) g_compile_priority = 0x3B;
    g_compile_thread = gow3_sys_thread_start_mask(CompileMain, nullptr, 4u << 20, g_compile_priority, core, 0x7u | (1u << core));
    if (!g_compile_thread) {
        Log("[deko3d] falha ao criar a thread de compilacao");
        return 0;
    }
    /* translation: the same core, a step above (a translation waits for no UAM compile) */
    g_translate_thread = gow3_sys_thread_start_mask(TranslateMain, nullptr, 4u << 20, g_compile_priority, core, 0x7u | (1u << core));
    if (!g_translate_thread) {
        Log("[deko3d] falha ao criar a thread de traducao");
        return 0;
    }
    /* A258: the burst helpers, idle (8 ms naps) until a burst */
    for (int i = 0; i < 2; i++) {
        const int hcore = i == 0 ? 0 : 2;
        if (!gow3_sys_thread_start_mask(BurstMain, reinterpret_cast<void*>(intptr_t(i)), 4u << 20, 0x2B, hcore, 1u << hcore))
            Log("[deko3d] falha ao criar um ajudante de compilacao");
    }
    if (g_disk_cache) mkdir("sdmc:/switch/gow3/dksh", 0777);
    BeginFrame();
    std::snprintf(msg, sizeof(msg), "[deko3d] pronto: janela %dx%d, compilacao no nucleo %d", window_width, window_height, core);
    Log(msg);
    {
        const auto range = [](const char* name, DkMemBlock m) {
            char b[160];
            std::snprintf(b, sizeof(b), "[deko3d] memoria %s: GPU 0x%llx..0x%llx, CPU %p", name, (unsigned long long)dkMemBlockGetGpuAddr(m),
                          (unsigned long long)(dkMemBlockGetGpuAddr(m) + dkMemBlockGetSize(m)), dkMemBlockGetCpuAddr(m));
            Log(b);
        };
        range("upload 0", g_slots[0].upload);
        range("upload 1", g_slots[1].upload);
        range("vertices", g_vcache_mem);
        range("codigo", g_code_mem);
        range("descritores", g_desc_mem);
        range("ubos", g_ubo_mem);
        for (int k = 0; k < 7; k++) {
            char b[96];
            std::snprintf(b, sizeof(b), "[deko3d] placeholder %d: imagem GPU 0x%llx", k,
                          (unsigned long long)dkImageGetGpuAddr(&g_placeholders[k].image));
            Log(b);
        }
    }
    return 1;
}

extern "C" void gow3_dk_exit(void) {
    if (g_compile_thread) {
        g_async_quit = true;
        g_jobs_cv.notify_all();
        g_uam_jobs_cv.notify_all();
        gow3_sys_thread_join(g_compile_thread);
        g_compile_thread = nullptr;
        if (g_translate_thread) gow3_sys_thread_join(g_translate_thread);
        g_translate_thread = nullptr;
    }
    if (g_queue) dkQueueWaitIdle(g_queue);
}

#if defined(GOW3_AOT_HOST) || defined(GOW3_AOT_CONSOLE)
/* The pre-loading tool's entry (tools/aot; on the console too since A204: main.c's [Y] pre-compilar): PrepareProgram on registers the tool laid out, with the
 * descriptors of its snapshots when given (as the console translates a variant: SnapshotScope) */
#include "gow3_aot.h"
namespace {
template <typename T>
Gow3AotSharp AotSharp(const Shader::SharpFetch<T>& f) {
    Gow3AotSharp s;
    s.dwords = uint32_t(f.N);
    for (size_t i = 0; i < f.N; i++) s.offset[i] = f.offsets[i];
    s.load_mask = f.load_mask;
    return s;
}
void AotLayout(const Gow3::TranslatedStage& st, Gow3AotStage& out) {
    if (!st.info) return;
    const auto& info = *st.info;
    out.flat = info.flattened_ud_buf;
    for (const auto& b : info.buffers) {
        Gow3AotSharp s = AotSharp(b.sharp_fetch);
        s.special = b.IsSpecial();
        s.formatted = b.is_formatted;
        out.buffers.push_back(s);
    }
    for (const auto& im : info.images) {
        Gow3AotSharp s = AotSharp(im.sharp_fetch);
        s.is_array = im.is_array;
        out.images.push_back(s);
    }
    for (const auto& sm : info.samplers) out.samplers.push_back(AotSharp(sm.sharp_fetch));
}
} // namespace
Gow3AotResult Gow3AotTranslate(const AmdGpu::Regs& regs, bool rect, uint64_t vs_code, uint64_t ps_code, uint64_t ps_targets,
                               const std::vector<uint32_t>* flat_vs, const std::vector<uint32_t>* flat_ps,
                               const std::vector<Shader::Gcn::Gow3FetchWord>* fetch) {
    Gow3AotResult r;
    DkProgram p;
    p.vs_code = vs_code;
    p.ps_code = ps_code;
    p.ps_targets = ps_targets;
    p.rect = rect;
    std::string src[StageCount];
    Shader::gow3_flat_override[0] = flat_vs;
    Shader::gow3_flat_override[1] = flat_ps;
    Shader::Gcn::gow3_fetch_override = fetch;
    const bool ok = PrepareProgram(p, regs, rect, src, r.error, r.stage);
    Shader::gow3_flat_override[0] = Shader::gow3_flat_override[1] = nullptr;
    Shader::Gcn::gow3_fetch_override = nullptr;
    AotLayout(p.vs, r.layout[0]);
    AotLayout(p.ps, r.layout[1]);
    if (p.fetch)
        for (const auto& a : p.fetch->attributes)
            r.layout[0].fetch.push_back({a.semantic, a.sgpr_base, a.dword_offset, a.instance_data});
    if (!ok) return r;
    for (int s = 0; s < StageCount; s++) {
        if (src[s].empty()) continue;
        r.module_hash[s] = SourceHash(src[s], s);
        p.has[s] = true;
        r.src[s] = src[s];
    }
    r.spec = p.spec;
    r.ubo[0] = p.ubo_mask[0];
    r.ubo[1] = p.ubo_mask[1];
    r.record = CachedProgramRecord(p, r.module_hash);
    {
        /* RefreshFlatBuf with the same snapshots, as BindStageBuffers would at the draw */
        Shader::gow3_flat_override[0] = flat_vs;
        Shader::gow3_flat_override[1] = flat_ps;
        p.vs.info->RefreshFlatBuf();
        p.ps.info->RefreshFlatBuf();
        Shader::gow3_flat_override[0] = Shader::gow3_flat_override[1] = nullptr;
        Shader::Gcn::gow3_fetch_override = fetch;
        r.ingredients = IngredientsLine(p, regs);
        Shader::Gcn::gow3_fetch_override = nullptr;
    }
    r.ok = true;
    return r;
}
uint64_t Gow3AotTCacheVersion() { return TCacheVersion(); }
void Gow3AotSamplerModesInSpec(bool on) { g_spec_sampler_modes = on; }
/* UAM as gow3_dk_init sets it, then one stage of a translated program into its module (BuildModule without the SD) */
void Gow3AotUamInit() {
    gow3_uam_set_safe_sched(g_safe_sched);
    gow3_uam_set_ldg(g_ldg ? 1 : 0);
}
/* A355: LightCullJob's check and LightCullCollect's acceptance, on the GLSL the [Y] made (the program's own VS: the
 * game looks the result up by that module's hash) */
void Gow3AotLightInit() { ReadLightFlags(); }
Gow3AotLight Gow3AotLightCheck(const std::string& vs) {
    Gow3AotLight r;
    if (!g_light_cull || !g_fast_lights_make || vs.empty()) return r;
    const Gow3LightCull::Check c = Gow3LightCull::CheckShader(vs);
    if (!c.ok || c.block_binding < int(UboFirstBinding) || c.lights_binding < int(UboFirstBinding) || c.block_binding == c.lights_binding)
        return r;
    r.ok = true;
    r.vs = SourceHash(vs, StageVs);
    r.block = int8_t(c.block_binding - int(UboFirstBinding));
    r.lights = int8_t(c.lights_binding - int(UboFirstBinding));
    r.flag = c.flag_word;
    r.fast_src = MakeFastVs(vs, nullptr, false);
    if (!r.fast_src.empty()) r.fast = SourceHash(r.fast_src, StageVs);
    return r;
}
/* none when the game makes no faster VS (a record without one would keep it from making them later) */
std::string Gow3AotLightFile() { return g_light_cull && g_fast_lights_make ? LightSavedName() : std::string(); }
uint32_t Gow3AotLightVersion() { return Gow3LightCull::kCacheVersion; }
bool Gow3AotCompile(int stage, const std::string& src, std::vector<uint8_t>& out, std::string& error) {
    /* A352: the [Y]'s threads compile at the same time (before: one at a time, g_uam_lock; see BuildModule) */
    char log[4096];
    size_t size = 0;
    void* module = gow3_uam_compile(UamStageOf[stage], src.c_str(), &size, log, sizeof(log));
    if (!module) {
        error = log;
        return false;
    }
    out.assign(static_cast<uint8_t*>(module), static_cast<uint8_t*>(module) + size);
    std::free(module);
    return true;
}
#endif
