/* Headless GNM driver for the recompiled game.
 *
 * The CPU side of GoW3 builds AMD PM4 command buffers itself and waits on memory labels that
 * the GPU writes when it reaches end-of-pipe events. Until a real renderer exists (OpenGL, gpu_gl.c),
 * submitted buffers are walked here and only their memory side effects are executed, so every
 * fence the game waits on completes as if the GPU were infinitely fast.
 *
 * Packet layouts and the GnmDriver command writers follow shadPS4 (gpu/shadps4/video_core/
 * amdgpu/pm4_cmds.h and core/libraries/gnmdriver/gnmdriver.cpp).
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "../include/x64ctx.h"
#include "../include/hle_gnm.h"
#include "../include/hle.h"
#include "../include/gpu.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

enum {
    PM4_CLEAR_STATE = 0x12,
    PM4_INDEX_BUFFER_SIZE = 0x13,
    PM4_DISPATCH_DIRECT = 0x15,
    PM4_DISPATCH_INDIRECT = 0x16,
    PM4_DRAW_INDIRECT = 0x24,
    PM4_DRAW_INDEX_INDIRECT = 0x25,
    PM4_INDEX_BASE = 0x26,
    PM4_DRAW_INDEX_2 = 0x27,
    PM4_INDEX_TYPE = 0x2A,
    PM4_DRAW_INDEX_AUTO = 0x2D,
    PM4_NUM_INSTANCES = 0x2F,
    PM4_DRAW_INDEX_OFFSET_2 = 0x35,
    PM4_SET_UCONFIG_REG = 0x79,
    PM4_NOP = 0x10,
    PM4_WRITE_DATA = 0x37,
    PM4_INDIRECT_BUFFER = 0x3F,
    PM4_EVENT_WRITE = 0x46,
    PM4_EVENT_WRITE_EOP = 0x47,
    PM4_EVENT_WRITE_EOS = 0x48,
    PM4_WAIT_REG_MEM = 0x3C,
    PM4_RELEASE_MEM = 0x49,
    PM4_DMA_DATA = 0x50,
    PM4_SET_CONTEXT_REG = 0x69,
    PM4_SET_SH_REG = 0x76,
};

#define PM4_TYPE3(op, count) ((3u << 30) | (((count) & 0x3fffu) << 16) | ((op) << 8))

static GnmStats s_stats;

const GnmStats *gnm_stats(void) { return &s_stats; }

static uint64_t gpu_clock(void) {
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick());
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------------------------------
 * Event queues: only what GNM (EOP interrupts) and VideoOut (flips) deliver. The GPU is
 * instantaneous, so a registered event is always ready when the game waits for it.
 * ------------------------------------------------------------------------------------------ */

#define MAX_EQ_EVENTS 256

typedef struct {
    int32_t eq;
    uint64_t ident;
    int16_t filter;
    uint64_t udata;
    uint32_t pending;
    int level; /* user events added without EV_CLEAR stay triggered after a wait returns them */
} EqEvent;

static EqEvent s_events[MAX_EQ_EVENTS];
static int s_event_count;

enum { FILTER_USER = -11, FILTER_VIDEO_OUT = -13, FILTER_GRAPHICS_CORE = -14 };

static EqEvent *eq_find(int32_t eq, uint64_t ident, int16_t filter) {
    for (int i = 0; i < s_event_count; i++)
        if (s_events[i].eq == eq && s_events[i].ident == ident && s_events[i].filter == filter) return &s_events[i];
    return NULL;
}

static int eq_add(int32_t eq, uint64_t ident, int16_t filter, uint64_t udata) {
    EqEvent *e = eq_find(eq, ident, filter);
    if (e) {
        e->udata = udata;
        return 0;
    }
    if (s_event_count >= MAX_EQ_EVENTS) return -1;
    s_events[s_event_count++] = (EqEvent){eq, ident, filter, udata, 0, 0};
    return 0;
}

static void eq_remove(EqEvent *e) {
    *e = s_events[--s_event_count];
}

static void eq_trigger(int16_t filter) {
    /* the GPU thread is not a scheduler host: it takes the HLE lock for the event state */
    bool foreign = gpu_is_gpu_thread();
    if (foreign) hle_lock_foreign();
    for (int i = 0; i < s_event_count; i++)
        if (s_events[i].filter == filter) s_events[i].pending++;
    hle_thread_wake_all();
    if (foreign) hle_unlock_foreign();
}

void gnm_add_eq_event(int32_t eq, uint64_t id, uint64_t udata) { eq_add(eq, id, FILTER_GRAPHICS_CORE, udata); }
void gnm_add_flip_event(int32_t eq, uint64_t udata) { eq_add(eq, 0x6 /* flip */, FILTER_VIDEO_OUT, udata); }

/* Flips complete at the next 60 Hz vblank, one per vblank, like the console's video out: the
 * game paces its loop on the flip event, and completing flips at once let loading screens spin
 * thousands of frames per second, taking time from the loading threads. */
#define VBLANK_NS 16666667ULL
#define FLIP_QUEUE 16
static uint64_t s_flip_due[FLIP_QUEUE];
static int64_t s_flip_arg[FLIP_QUEUE];
static int s_flip_head, s_flip_count;
static uint64_t s_last_flip_due;

static void deliver_due_flips(uint64_t now) {
    while (s_flip_count && s_flip_due[s_flip_head] <= now) {
        for (int i = 0; i < s_event_count; i++)
            if (s_events[i].filter == FILTER_VIDEO_OUT) s_events[i].pending++;
        s_stats.last_flip_arg = s_flip_arg[s_flip_head];
        s_flip_head = (s_flip_head + 1) % FLIP_QUEUE;
        s_flip_count--;
    }
}

/* A269: the engine's frame step (f_0x1ef9e0, once per frame before its flip) advances the time the last frame took, in
 * 59.94 Hz frames from 1 to 4 (+0x1a77f40: TSC ticks of the last frame; +0x3cdca0: the dt applied): a long frame moves
 * everything, the camera too, by 3-4 frames at once. Every 300 flips the log counts the frames by the step measured and
 * the one applied, and the frames whose applied step changed by a whole frame or more from the one before.
 * live_cmd "passo N" sets the engine's own averaging (+0x1a77f34: 1, 2, 3 = the mean of the last 8, 15, 30 steps;
 * 0 = none, the game's default). */
uintptr_t gow3_image_base(void); /* main.c */
static struct { uint32_t frames, raw[4], applied[4], changes; float prev, max_change; } s_step;

static volatile int s_smoothing_req = -1; /* applied at the next flip (a live_cmd read before the image loaded counts) */

static int step_bucket(float s) { return s < 1.5f ? 0 : s < 2.5f ? 1 : s < 3.5f ? 2 : 3; }

static void step_stats(void) {
    const uintptr_t img = gow3_image_base();
    if (!img) return;
    const int req = s_smoothing_req;
    if (req >= 0) {
        s_smoothing_req = -1;
        *(volatile int32_t *)(img + 0x1a77f34) = req;
        if (g_gow3_log_file) {
            static const char *const what[5] = {"nenhuma, o passo de cada quadro", "media de 8 quadros",
                                                "media de 15 quadros", "media de 30 quadros",
                                                "fixo de 2 quadros (30 fps)"};
            fprintf(g_gow3_log_file, "[MOTOR] suavizacao do passo %d (%s)\n", req, what[req]);
            gow3_log_flush();
        }
    }
    extern void camera_diag_frame(uintptr_t img); /* camera_diag.c (A270) */
    camera_diag_frame(img);
    const float rate = *(volatile const float *)(img + 0x3cdc80);
    if (!(rate > 1.0f)) return;
    const float raw = (float)*(volatile const int64_t *)(img + 0x1a77f40) * rate / (float)armGetSystemTickFreq();
    const float applied = *(volatile const float *)(img + 0x3cdca0) * rate;
    s_step.raw[step_bucket(raw)]++;
    s_step.applied[step_bucket(applied)]++;
    if (s_step.frames) {
        const float d = applied > s_step.prev ? applied - s_step.prev : s_step.prev - applied;
        if (d >= 1.0f) s_step.changes++;
        if (d > s_step.max_change) s_step.max_change = d;
    }
    s_step.prev = applied;
    if (++s_step.frames < 300) return;
    if (g_gow3_log_file) {
        extern volatile uint32_t g_gow3_cut_calls, g_gow3_cut_kept; /* x64ctx.c (A319) */
        fprintf(g_gow3_log_file, "[MOTOR] 300 quadros: passo medido 1:%u 2:%u 3:%u 4+:%u; aplicado 1:%u 2:%u 3:%u 4+:%u; "
                "%u trocas de 1 quadro ou mais (maior %.2f); suavizacao %d; cortes de camera: %u chamadas, %u canais "
                "devolvidos\n",
                s_step.raw[0], s_step.raw[1], s_step.raw[2], s_step.raw[3], s_step.applied[0], s_step.applied[1],
                s_step.applied[2], s_step.applied[3], s_step.changes, s_step.max_change,
                *(volatile const int32_t *)(img + 0x1a77f34), g_gow3_cut_calls, g_gow3_cut_kept);
        gow3_log_flush();
        g_gow3_cut_calls = g_gow3_cut_kept = 0;
    }
    const float prev = s_step.prev;
    memset(&s_step, 0, sizeof(s_step));
    s_step.prev = prev;
}

/* live_cmd "passo N": the engine's own step modes (f_0x1ef9e0, +0x1a77f34): 0 the measured step, 1/2/3 its mean over
 * 8/15/30 frames, 4 a fixed 2/rate (A270: the 30 fps frame, the screen's own cadence when it holds 30) */
void gow3_engine_smoothing(int n) {
    if (n >= 0 && n <= 4) s_smoothing_req = n;
}

void gnm_flip(int64_t flip_arg) {
    s_stats.flips++;
    step_stats();
    uint64_t now = hle_now_ns();
    deliver_due_flips(now);
    if (s_flip_count == FLIP_QUEUE) deliver_due_flips(UINT64_MAX); /* queue full: complete the oldest */
    uint64_t due = s_last_flip_due + VBLANK_NS;
    if (due < now) due = now;
    s_last_flip_due = due;
    int slot = (s_flip_head + s_flip_count) % FLIP_QUEUE;
    s_flip_due[slot] = due;
    s_flip_arg[slot] = flip_arg;
    s_flip_count++;
    deliver_due_flips(now);
    hle_thread_wake_all();
}

/* OrbisKernelEvent */
typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
} KernelEvent;

int gnm_wait_equeue(int32_t eq, void *out_events, int num, int32_t *out_count, uint32_t *timeout_us) {
    KernelEvent *ev = (KernelEvent*)out_events;
    uint64_t deadline = (timeout_us && *timeout_us) ? hle_now_ns() + (uint64_t)*timeout_us * 1000ULL : 0;
    s_stats.equeue_waits++;
    for (;;) {
        int n = 0;
        deliver_due_flips(hle_now_ns());
        for (int i = 0; i < s_event_count && n < num; i++) {
            EqEvent *e = &s_events[i];
            if (e->eq != eq || !e->pending) continue;
            ev[n].ident = e->ident;
            ev[n].filter = e->filter;
            ev[n].flags = e->level ? 0 : 0x20; /* EV_CLEAR */
            ev[n].fflags = 0;
            ev[n].data = e->filter == FILTER_VIDEO_OUT ? s_stats.last_flip_arg :
                         e->filter == FILTER_USER ? 0 : (int64_t)e->ident;
            ev[n].udata = e->udata;
            if (!e->level) e->pending = 0;
            n++;
        }
        if (out_count) *out_count = n;
        if (n) return 0;
        /* timeout pointer with 0: poll */
        if ((timeout_us && !*timeout_us) || (deadline && hle_now_ns() >= deadline))
            return (int)0x8002003c; /* SCE_KERNEL_ERROR_ETIMEDOUT */
        /* sleep until the deadline or the next flip completion, whichever comes first */
        uint64_t wake = deadline;
        if (s_flip_count && (!wake || s_flip_due[s_flip_head] < wake)) wake = s_flip_due[s_flip_head];
        if (!hle_thread_wait(wake) && wake == deadline)
            return (int)0x8002003c; /* SCE_KERNEL_ERROR_ETIMEDOUT */
    }
}

/* ------------------------------------------------------------------------------------------
 * PM4 processing
 * ------------------------------------------------------------------------------------------ */

static void write_fence(uint32_t *addr, uint32_t data_sel, uint32_t lo, uint32_t hi) {
    if (!addr) return;
    switch (data_sel) {
    case 1: *addr = lo; break;                                            /* Data32Low */
    case 2: *(uint64_t*)addr = lo | ((uint64_t)hi << 32); break;          /* Data64 */
    case 3: case 4: *(uint64_t*)addr = gpu_clock(); break;                /* GpuClock64 / PerfCounter */
    default: break;
    }
}

/* ------------------------------------------------------------------------------------------
 * Register state of the command processor (GPU thread). Offsets are relative to each space:
 * context 0xA000, SH 0x2C00, uconfig 0xC000 (dword registers).
 * ------------------------------------------------------------------------------------------ */
#define NUM_REGS 0xD000 /* AmdGpu::Regs::NumRegs: the shader library reads this layout */
#define CTX_BASE 0xA000
#define SH_BASE 0x2C00
#define UCONFIG_BASE 0xC000
static uint32_t s_regs[NUM_REGS];
#define s_ctx_regs (s_regs + CTX_BASE)
#define s_sh_regs (s_regs + SH_BASE)
static uint64_t s_index_base;
static uint32_t s_index_type, s_index_size, s_num_instances = 1;

/* What one frame (between two presents) asked the GPU for */
#define FRAME_SHADERS 64
static GnmFrameStats s_frame;
static uint64_t s_frame_ps[FRAME_SHADERS];
static uint64_t s_last_ps = ~0ull; /* A363: the previous draw's (most draws repeat it), the list not scanned */

static void set_regs(uint32_t base, const uint32_t *p, uint32_t count) {
    uint32_t off = base + (p[0] & 0xffff);
    for (uint32_t i = 0; i + 1 < count && off + i < NUM_REGS; i++) s_regs[off + i] = p[1 + i];
}

static void record_draw(uint32_t op, const uint32_t *p) {
    s_frame.draws++;
    if (gpu_is_gpu_thread()) {
        GpuDraw d = {0};
        d.instances = s_num_instances;
        d.index_size = s_index_type == 1 ? 4 : 2;
        switch (op) {
        case PM4_DRAW_INDEX_2: /* max_size, base lo, base hi, count, initiator */
            d.indexed = 1;
            d.index_addr = p[1] | ((uint64_t)(p[2] & 0xffff) << 32);
            d.count = p[3];
            break;
        case PM4_DRAW_INDEX_OFFSET_2: /* max_size, offset, count, initiator */
            d.indexed = 1;
            d.index_addr = s_index_base + (uint64_t)p[1] * d.index_size;
            d.count = p[2];
            break;
        case PM4_DRAW_INDEX_AUTO: /* count, initiator */
            d.count = p[0];
            break;
        default: /* indirect draws: arguments in GPU memory, not handled yet */
            break;
        }
        gpu_on_draw(s_regs, &d);
    }
    /* SPI_SHADER_PGM_LO_PS (SH 0x08): one entry per pixel shader used this frame */
    uint64_t ps = (uint64_t)s_sh_regs[0x08] << 8;
    if (ps == s_last_ps) return;
    s_last_ps = ps;
    for (uint32_t i = 0; i < s_frame.pixel_shaders; i++)
        if (s_frame_ps[i] == ps) return;
    if (s_frame.pixel_shaders < FRAME_SHADERS) s_frame_ps[s_frame.pixel_shaders++] = ps;
}

/* Called at each present: returns the finished frame's numbers and starts a new frame */
GnmFrameStats gnm_end_frame(void) {
    GnmFrameStats f = s_frame;
    /* CB_COLOR0_BASE (0x318) and CB_COLOR0_INFO (0x31C) of the last draw, DB_DEPTH_INFO-ish */
    f.color0_base = (uint64_t)s_ctx_regs[0x318] << 8;
    f.color0_info = s_ctx_regs[0x31c];
    f.viewport_xscale = s_ctx_regs[0x10f];
    memset(&s_frame, 0, sizeof(s_frame));
    s_last_ps = ~0ull;
    return f;
}

/* The game's image copy kernel (log 116), run on the CPU since the renderers run no compute:
 *   user data s[2:3] -> destination T# in memory, s[4:11] source T#, s[12:15] V# of
 *   {dst x, dst y, src x, src y, width, height}; threads 8x8, each (x, y) below width x height:
 *   image_store(dst, (x + dst x, y + dst y), image_load_mip(src, (x + src x, y + src y), 0)).
 * The game moves its GPU memory with it, 128 KB at a time viewed as 1024x8 texels of 16 bytes
 * (on a language change the textures after the language pack move down: Kratos's face, logs
 * 111-116). Linear images only (tiling index 8 or 0): others are reported. */
static const uint32_t s_copy_kernel[] = {
    0xbeeb03ff, 0x00000012, 0x8f008310, 0x8f018311, 0x4a000000, 0x4a020201, 0xc2400d04, 0xbf8c007f,
    0xd1880010, 0x00020201, 0x7d880000, 0x87ea6a10, 0xbe80246a, 0xbf88000d, 0xc2860d00, 0xbf8c007f,
    0x4a04000e, 0x4a06020f, 0x7e080280, 0xf0041f00, 0x00010202, 0x4a00000c, 0x4a02020d, 0xc0c00300,
    0xbf8c0070, 0xf0201f00, 0x00000200, 0xbf810000,
};

typedef struct {
    uint8_t *base;
    uint32_t bpp, pitch, width, height, tiling;
} LinearImage;

static uint32_t texel_bytes(uint32_t dfmt) {
    static const uint8_t bytes[16] = {0, 1, 2, 2, 4, 4, 4, 4, 4, 4, 4, 8, 8, 12, 16, 0};
    return dfmt < 16 ? bytes[dfmt] : 0;
}

static LinearImage linear_image(const uint32_t *t) {
    LinearImage im;
    im.base = (uint8_t *)(uintptr_t)(((uint64_t)t[0] | ((uint64_t)(t[1] & 0x3f) << 32)) << 8);
    im.bpp = texel_bytes((t[1] >> 20) & 0x3f);
    im.width = (t[2] & 0x3fff) + 1;
    im.height = ((t[2] >> 14) & 0x3fff) + 1;
    im.tiling = (t[3] >> 20) & 0x1f;
    im.pitch = ((t[4] >> 13) & 0x3fff) + 1;
    return im;
}

/* True when the dispatch was the copy kernel (done here) */
static bool emulate_copy_kernel(uint32_t op, const uint32_t *p) {
    const uint64_t cs = ((uint64_t)s_sh_regs[0x20c] | ((uint64_t)(s_sh_regs[0x20d] & 0xff) << 32)) << 8;
    if (!cs || op != PM4_DISPATCH_DIRECT) return false;
    if (memcmp((const void *)(uintptr_t)cs, s_copy_kernel, sizeof(s_copy_kernel))) return false;
    const uint32_t *ud = s_sh_regs + 0x240;
    const uint32_t *dst_t = (const uint32_t *)(uintptr_t)((uint64_t)ud[2] | ((uint64_t)ud[3] << 32));
    const uint32_t *args = (const uint32_t *)(uintptr_t)((uint64_t)ud[12] | ((uint64_t)(ud[13] & 0xffff) << 32));
    static uint32_t s_reported;
    if (!dst_t || !args) return true;
    const LinearImage src = linear_image(ud + 4), dst = linear_image(dst_t);
    const bool linear = (src.tiling == 8 || src.tiling == 0) && (dst.tiling == 8 || dst.tiling == 0);
    if (!linear || !src.bpp || src.bpp != dst.bpp || !src.base || !dst.base) {
        if (g_gow3_log_file && s_reported++ < 20)
            fprintf(g_gow3_log_file, "[GNM] copia por compute nao suportada: tiling %u->%u, bytes %u->%u\n", src.tiling, dst.tiling,
                    src.bpp, dst.bpp);
        return true;
    }
    const uint32_t w = args[4], h = args[5];
    const uint32_t xs = p[0] * s_sh_regs[0x207], ys = p[1] * s_sh_regs[0x208];
    const uint32_t cw = w < xs ? w : xs, ch = h < ys ? h : ys;
    const uint64_t copy_start = gpu_clock();
    for (uint32_t y = 0; y < ch; y++) {
        const uint32_t sy = y + args[3], dy = y + args[1];
        if (sy >= src.height || dy >= dst.height) break;
        uint32_t n = cw;
        if (args[2] + n > src.width) n = args[2] < src.width ? src.width - args[2] : 0;
        if (args[0] + n > dst.width) n = args[0] < dst.width ? dst.width - args[0] : 0;
        memmove(dst.base + ((uint64_t)dy * dst.pitch + args[0]) * dst.bpp, src.base + ((uint64_t)sy * src.pitch + args[2]) * src.bpp,
                (size_t)n * src.bpp);
        s_stats.copy_bytes += (uint64_t)n * src.bpp;
    }
    s_stats.copy_ns += gpu_clock() - copy_start;
    s_stats.compute_copies++;
    if (g_gow3_log_file && s_reported++ < 20)
        fprintf(g_gow3_log_file, "[GNM] copia por compute: 0x%llx -> 0x%llx, %ux%u texels de %u bytes\n",
                (unsigned long long)(uintptr_t)src.base, (unsigned long long)(uintptr_t)dst.base, cw, ch, src.bpp);
    return true;
}

/* The compute dispatches are not run by the renderers (log 115): each compute shader once in
 * the log, with its size, user data and first code dwords, to see what they do (memory copies
 * of the game's defragmentation, skinning...) */
static void log_dispatch(uint32_t op, const uint32_t *p) {
    static uint64_t s_seen[64];
    static int s_count;
    if (!g_gow3_log_file) return;
    const uint64_t cs = ((uint64_t)s_sh_regs[0x20c] | ((uint64_t)(s_sh_regs[0x20d] & 0xff) << 32)) << 8;
    for (int i = 0; i < s_count; i++)
        if (s_seen[i] == cs) return;
    if (s_count >= 64) return;
    s_seen[s_count++] = cs;
    fprintf(g_gow3_log_file, "[GNM] compute %d: CS 0x%llx %s grupos %u,%u,%u threads %u,%u,%u; user data:", s_count,
            (unsigned long long)cs, op == PM4_DISPATCH_DIRECT ? "direto" : "indireto",
            op == PM4_DISPATCH_DIRECT ? p[0] : 0, op == PM4_DISPATCH_DIRECT ? p[1] : 0, op == PM4_DISPATCH_DIRECT ? p[2] : 0,
            s_sh_regs[0x207], s_sh_regs[0x208], s_sh_regs[0x209]);
    for (int i = 0; i < 16; i++) fprintf(g_gow3_log_file, " %08x", s_sh_regs[0x240 + i]);
    fprintf(g_gow3_log_file, "; codigo:");
    const uint32_t *code = (const uint32_t *)(uintptr_t)cs;
    for (int i = 0; cs && i < 600; i++) {
        fprintf(g_gow3_log_file, " %08x", code[i]);
        if (code[i] == 0xbf810000u) break;
    }
    fprintf(g_gow3_log_file, "\n");
    gow3_log_flush();
}

/* the last WAIT_REG_MEM passed: the label, its reference, the value that released it, when
 * (log 216: where the game is when a draw's packet changes under the GPU thread) */
static volatile uint64_t s_wait_addr, s_wait_release_ns;
static volatile uint32_t s_wait_ref, s_wait_val;
void gnm_last_wait(uint64_t *addr, uint32_t *ref, uint32_t *val, uint64_t *release_ns) {
    *addr = s_wait_addr, *ref = s_wait_ref, *val = s_wait_val, *release_ns = s_wait_release_ns;
}

/* A356: CLEAR_STATE puts the context registers back to their reset values (shadPS4 video_core/amdgpu/regs.cpp
 * SetDefaults, values from fpPS4; only the context registers here: the SH and uconfig ones are not context state) */
static void clear_context_state(void) {
    static const uint32_t defaults_80[] = {
        0x00000000u, 0x80000000u, 0x40004000u, 0xdeadbeefu, 0x00000000u, 0x40004000u, 0x00000000u,
        0x40004000u, 0x00000000u, 0x40004000u, 0x00000000u, 0x40004000u, 0xaa99aaaau, 0x00000000u,
        0xdeadbeefu, 0xdeadbeefu, 0x80000000u, 0x40004000u, 0x00000000u, 0x00000000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u,
        0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u,
        0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u, 0x40004000u, 0x80000000u,
        0x40004000u, 0x80000000u, 0x40004000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u,
        0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u,
        0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u, 0x00000000u, 0x3f800000u,
        0x2a00161au,
    };
    static const uint32_t single[][2] = {
        {0x000d, 0x40004000u}, {0x01b6, 0x00000002u}, {0x0204, 0x00090000u}, {0x0205, 0x00000004u},
        {0x0295, 0x00000100u}, {0x0296, 0x00000080u}, {0x0297, 0x00000002u}, {0x02aa, 0x00001000u},
        {0x02f7, 0x00001000u}, {0x02f9, 0x00000005u}, {0x02fa, 0x3f800000u}, {0x02fb, 0x3f800000u},
        {0x02fc, 0x3f800000u}, {0x02fd, 0x3f800000u}, {0x0316, 0x0000000eu}, {0x0317, 0x00000010u},
    };
    memset(s_ctx_regs, 0, 0x400 * 4);
    memcpy(s_ctx_regs + 0x80, defaults_80, sizeof(defaults_80));
    for (size_t i = 0; i < sizeof(single) / sizeof(single[0]); i++) s_ctx_regs[single[i][0]] = single[i][1];
}

static void process_pm4(const uint32_t *cmd, uint32_t num_dw, int depth) {
    const uint32_t *end = cmd + num_dw;
    while (cmd < end) {
        uint32_t header = *cmd;
        uint32_t type = header >> 30;
        if (type == 2) { cmd++; continue; }
        uint32_t count = (header >> 16) & 0x3fff;
        if (type == 0) { cmd += count + 2; continue; }
        if (type != 3) { s_stats.bad_packets++; return; }
        uint32_t op = (header >> 8) & 0xff;
        const uint32_t *p = cmd + 1;
        s_stats.packets++;
        switch (op) {
        case PM4_SET_CONTEXT_REG: set_regs(CTX_BASE, p, count + 1); break;
        case PM4_SET_SH_REG: set_regs(SH_BASE, p, count + 1); break;
        case PM4_SET_UCONFIG_REG: set_regs(UCONFIG_BASE, p, count + 1); break;
        case PM4_CLEAR_STATE: clear_context_state(); break;
        case PM4_INDEX_TYPE: s_index_type = p[0] & 3; break;
        case PM4_INDEX_BASE: s_index_base = p[0] | ((uint64_t)(p[1] & 0xffff) << 32); break;
        case PM4_INDEX_BUFFER_SIZE: s_index_size = p[0]; break;
        case PM4_NUM_INSTANCES: s_num_instances = p[0] ? p[0] : 1; break;
        case PM4_DRAW_INDEX_2:
        case PM4_DRAW_INDEX_OFFSET_2:
        case PM4_DRAW_INDEX_AUTO:
        case PM4_DRAW_INDIRECT:
        case PM4_DRAW_INDEX_INDIRECT:
            record_draw(op, p);
            break;
        case PM4_DISPATCH_DIRECT:
        case PM4_DISPATCH_INDIRECT:
            s_frame.dispatches++;
            log_dispatch(op, p);
            if (emulate_copy_kernel(op, p)) break;
            /* COMPUTE_DIM_X/Y/Z, as the hardware sets them, for the renderer's dispatch */
            if (op == PM4_DISPATCH_DIRECT) s_sh_regs[0x201] = p[0], s_sh_regs[0x202] = p[1], s_sh_regs[0x203] = p[2];
            else s_sh_regs[0x201] = s_sh_regs[0x202] = s_sh_regs[0x203] = 0;
            if (gpu_is_gpu_thread()) gpu_on_dispatch(s_regs);
            break;
        case PM4_INDIRECT_BUFFER: {
            const uint32_t *ib = (const uint32_t*)(uintptr_t)(p[0] | ((uint64_t)(p[1] & 0xffff) << 32));
            if (ib && depth < 4) process_pm4(ib, p[2] & 0xfffff, depth + 1);
            break;
        }
        case PM4_EVENT_WRITE_EOP: {
            uint32_t data_control = p[2];
            uint32_t *addr = (uint32_t*)(uintptr_t)(p[1] | ((uint64_t)(data_control & 0xffff) << 32));
            write_fence(addr, (data_control >> 29) & 7, p[3], p[4]);
            if ((data_control >> 24) & 3) { eq_trigger(FILTER_GRAPHICS_CORE); s_stats.eop_irqs++; }
            s_stats.eops++;
            break;
        }
        case PM4_RELEASE_MEM: {
            uint32_t dw2 = p[1];
            uint32_t *addr = (uint32_t*)(uintptr_t)(p[2] | ((uint64_t)p[3] << 32));
            write_fence(addr, (dw2 >> 29) & 7, p[4], p[5]);
            if ((dw2 >> 24) & 7) { eq_trigger(FILTER_GRAPHICS_CORE); s_stats.eop_irqs++; }
            s_stats.eops++;
            break;
        }
        case PM4_WRITE_DATA: {
            uint32_t ctrl = p[0];
            uint32_t dst_sel = (ctrl >> 8) & 0xf;
            /* each destination kind once in the log, and the first writes (log 124: the ambient
             * light's constants never reach memory) */
            {
                static uint32_t s_wd_logged, s_wd_kinds;
                if (g_gow3_log_file && (s_wd_logged < 12 || !(s_wd_kinds & (1u << dst_sel)))) {
                    s_wd_logged++;
                    s_wd_kinds |= 1u << dst_sel;
                    fprintf(g_gow3_log_file, "[GNM] WRITE_DATA dst_sel %u addr 0x%llx dwords %u primeiro 0x%08x\n", dst_sel,
                            (unsigned long long)(p[1] | ((uint64_t)p[2] << 32)), count >= 2 ? count - 2 : 0, count >= 3 ? p[3] : 0);
                }
            }
            /* 1: memory (synchronous), 2: memory through L2, 5: memory (asynchronous) */
            if (dst_sel == 1 || dst_sel == 2 || dst_sel == 5) {
                uint32_t *addr = (uint32_t*)(uintptr_t)(p[1] | ((uint64_t)p[2] << 32));
                if (addr && count >= 2) memcpy(addr, p + 3, (count - 2) * 4);
            }
            break;
        }
        case PM4_DMA_DATA: {
            uint32_t ctrl = p[0];
            uint32_t dst_sel = (ctrl >> 20) & 3, src_sel = (ctrl >> 29) & 3;
            uint8_t *dst = (uint8_t*)(uintptr_t)(p[3] | ((uint64_t)p[4] << 32));
            uint32_t bytes = p[5] & 0x1fffff;
            /* the copies the game asks the GPU for (log 115: textures relocated by the game on
             * a language change, but their bytes never moved): the first ones, and the large ones */
            {
                static uint32_t s_dma_logged;
                if (g_gow3_log_file && (s_dma_logged < 40 || (bytes >= 65536 && s_dma_logged < 400))) {
                    s_dma_logged++;
                    fprintf(g_gow3_log_file, "[GNM] DMA_DATA ctrl=0x%08x src_sel=%u dst_sel=%u src=0x%llx dst=0x%llx bytes=0x%x cmd=0x%08x\n",
                            ctrl, src_sel, dst_sel, (unsigned long long)(p[1] | ((uint64_t)p[2] << 32)),
                            (unsigned long long)(uintptr_t)dst, bytes, p[5]);
                }
            }
            if (dst && (dst_sel == 0 || dst_sel == 3)) {
                if (src_sel == 2) { /* fill with immediate data */
                    for (uint32_t i = 0; i + 4 <= bytes; i += 4) *(uint32_t*)(dst + i) = p[1];
                    if (gpu_is_gpu_thread()) gpu_on_fill((uint64_t)(uintptr_t)dst, bytes, p[1]);
                } else if (src_sel == 0 || src_sel == 3) {
                    const uint8_t *src = (const uint8_t*)(uintptr_t)(p[1] | ((uint64_t)p[2] << 32));
                    if (src) memmove(dst, src, bytes);
                }
            }
            break;
        }
        case PM4_WAIT_REG_MEM: {
            /* the GPU waits for a value in memory: the game's CPU jobs fill constants (the
             * ambient light of compute 1) and release the GPU through a label (log 123). Waited
             * here, polling, up to a limit so a wait that never ends cannot stall the game. */
            if (count >= 5 && ((p[0] >> 4) & 1)) {
                const volatile uint32_t *addr = (const volatile uint32_t *)(uintptr_t)(((uint64_t)p[2] << 32) | (p[1] & ~3u));
                const uint32_t func = p[0] & 7, ref = p[3], mask = p[4];
                if (addr) {
                    const uint64_t start = gpu_clock();
                    bool timed_out = false;
                    for (;;) {
                        const uint32_t v = *addr & mask;
                        const bool ok = func == 0 || (func == 1 && v < ref) || (func == 2 && v <= ref) || (func == 3 && v == ref) ||
                                        (func == 4 && v != ref) || (func == 5 && v >= ref) || (func == 6 && v > ref);
                        if (ok) break;
                        if (gpu_clock() - start > 250000000ull) { timed_out = true; break; }
                        svcSleepThread(50000); /* 50 us */
                    }
                    s_stats.reg_waits++;
                    s_wait_addr = (uint64_t)(uintptr_t)addr, s_wait_ref = ref, s_wait_val = *addr, s_wait_release_ns = gpu_clock();
                    const uint64_t waited = gpu_clock() - start;
                    s_stats.wait_ns += waited;
                    if (timed_out) s_stats.reg_wait_timeouts++;
                    static uint32_t s_wait_logged;
                    if (g_gow3_log_file && (timed_out || waited > 1000000ull) && s_wait_logged < 30) {
                        s_wait_logged++;
                        fprintf(g_gow3_log_file, "[GNM] WAIT_REG_MEM 0x%llx func %u ref 0x%x mask 0x%x: %s em %llu us\n",
                                (unsigned long long)(uintptr_t)addr, func, ref, mask, timed_out ? "TEMPO ESGOTADO" : "liberado",
                                (unsigned long long)(waited / 1000));
                    }
                }
            }
            break;
        }
        case PM4_EVENT_WRITE_EOS: {
            /* end of shader: the fence value into memory (command 2), as shadPS4's SignalFence;
             * the game waits on it after compute work (log 115) */
            if (count >= 3 && ((p[2] >> 29) & 7) == 2) {
                uint32_t *addr = (uint32_t*)(uintptr_t)(p[1] | ((uint64_t)(p[2] & 0xffff) << 32));
                if (addr) *addr = p[3];
            }
            break;
        }
        case PM4_EVENT_WRITE: {
            /* ZPASS_DONE (occlusion query): report "visible" like shadPS4 does without a renderer */
            if (count >= 2 && ((p[0] >> 8) & 0xf) == 1 && (p[0] & 0x3f) == 57) {
                uint64_t *res = (uint64_t*)(uintptr_t)((p[1] & ~7u) | ((uint64_t)(p[2] & 0xffff) << 32));
                if (res) *res = 0x8000000000000000ULL | 0x2ffffff;
            }
            break;
        }
        default: {
            /* opcodes left alone: each one once in the log (log 115) */
            static uint8_t s_seen[256];
            if (g_gow3_log_file && !s_seen[op & 0xff]) {
                s_seen[op & 0xff] = 1;
                fprintf(g_gow3_log_file, "[GNM] PM4 ignorado: opcode 0x%02x (%u dwords)\n", op, count + 1);
            }
            break;
        }
        }
        cmd += count + 2;
    }
}

/* Runs one submission's command buffers (on the GPU thread, or inline without one) */
void gnm_execute(uint32_t count, const uint64_t *dcb_addrs, const uint32_t *dcb_sizes) {
    for (uint32_t i = 0; i < count; i++) {
        if (dcb_addrs[i]) process_pm4((const uint32_t*)(uintptr_t)dcb_addrs[i], dcb_sizes[i] / 4, 0);
    }
    s_stats.submits++;
}

/* The GPU thread executes submissions in order and writes their fences when it reaches them,
 * as the hardware does; the game's command buffers stay untouched until then */
int gnm_submit(uint32_t count, const uint64_t *dcb_addrs, const uint32_t *dcb_sizes,
               const uint64_t *ccb_addrs, const uint32_t *ccb_sizes) {
    (void)ccb_addrs; (void)ccb_sizes;
    if (!dcb_addrs || !dcb_sizes) return 0;
    if (!gpu_queue_submit(count, dcb_addrs, dcb_sizes)) gnm_execute(count, dcb_addrs, dcb_sizes);
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * GnmDriver command writers (sizes must match the real driver: the game reserves exactly that)
 * ------------------------------------------------------------------------------------------ */

static uint32_t *set_reg(uint32_t *cmd, uint32_t op, uint32_t reg, const uint32_t *vals, uint32_t n) {
    *cmd++ = PM4_TYPE3(op, n);
    *cmd++ = reg;
    for (uint32_t i = 0; i < n; i++) *cmd++ = vals[i];
    return cmd;
}

#define SH(cmd, reg, ...) set_reg(cmd, PM4_SET_SH_REG, reg, (const uint32_t[]){__VA_ARGS__}, \
                                  sizeof((const uint32_t[]){__VA_ARGS__}) / 4)
#define CTX(cmd, reg, ...) set_reg(cmd, PM4_SET_CONTEXT_REG, reg, (const uint32_t[]){__VA_ARGS__}, \
                                   sizeof((const uint32_t[]){__VA_ARGS__}) / 4)

static uint32_t *trailing_nop(uint32_t *cmd, uint32_t data_block_size) {
    cmd[0] = PM4_TYPE3(PM4_NOP, data_block_size - 1);
    cmd[1] = 0;
    return cmd + data_block_size + 1;
}

/* A356 (issue #9): sceGnmDrawInitDefaultHardwareState200 writes what the PS4 library writes (sequences from shadPS4,
 * core/libraries/gnmdriver/gnmdriver.cpp and gnmdriver_init.h, GPL-2.0-or-later): CONTEXT_CONTROL, CLEAR_STATE and
 * ACQUIRE_MEM, then the 2.00 init sequence, then a NOP up to 0x100 dwords. It used to be only the NOP, so a command
 * buffer that starts from the default state (the cutscene video after the Three Judges, PAND911.BSF) kept the blend
 * of the previous frame's last draws: additive (SRC_ALPHA + ONE), so each video frame was added to the last one and
 * the picture went white in a few frames. live_cmd "estadopadrao 0|1" (0 = the old NOP, for comparison). */
static const uint32_t k_clear_state_seq[] = {
    0xc0012800u, 0x80000000u, 0x80000000u, 0xc0001200u, 0u, 0xc0055800u,
    0x2ec47fc0u, 0xffffffffu, 0u,          0u,          0u, 10u,
};
static const uint32_t k_init_seq200[] = {
    0xc0017600u, 0x216u, 0xffffffffu,
    0xc0017600u, 0x217u, 0xffffffffu,
    0xc0017600u, 0x215u, 0u,
    0xc0016900u, 0x2f9u, 0x2du,
    0xc0016900u, 0x282u, 8u,
    0xc0016900u, 0x280u, 0x80008u,
    0xc0016900u, 0x281u, 0xffff0000u,
    0xc0016900u, 0x204u, 0u,
    0xc0016900u, 0x206u, 0x43fu,
    0xc0016900u, 0x83u,  0xffffu,
    0xc0016900u, 0x317u, 0x10u,
    0xc0016900u, 0x2fau, 0x3f800000u,
    0xc0016900u, 0x2fcu, 0x3f800000u,
    0xc0016900u, 0x2fbu, 0x3f800000u,
    0xc0016900u, 0x2fdu, 0x3f800000u,
    0xc0016900u, 0x202u, 0xcc0010u,
    0xc0016900u, 0x30eu, 0xffffffffu,
    0xc0016900u, 0x30fu, 0xffffffffu,
    0xc0002f00u, 1u,
    0xc0017600u, 7u,     0x1701ffu,
    0xc0017600u, 0x46u,  0x1701fdu,
    0xc0017600u, 0x87u,  0x1701ffu,
    0xc0017600u, 0xc7u,  0x1701fdu,
    0xc0017600u, 0x107u, 0x17u,
    0xc0017600u, 0x147u, 0x1701fdu,
    0xc0017600u, 0x47u,  0x1cu,
    0xc0016900u, 0x1b1u, 2u,
    0xc0016900u, 0x101u, 0u,
    0xc0016900u, 0x100u, 0xffffffffu,
    0xc0016900u, 0x103u, 0u,
    0xc0016900u, 0x284u, 0u,
    0xc0016900u, 0x290u, 0u,
    0xc0016900u, 0x2aeu, 0u,
    0xc0016900u, 0x292u, 0u,
    0xc0016900u, 0x293u, 0x6020000u,
    0xc0016900u, 0x2f8u, 0u,
    0xc0016900u, 0x2deu, 0x1e9u,
    0xc0036900u, 0x295u, 0x100u, 0x100u, 4u,
    0xc0017900u, 0x200u, 0xe0000000u,
};
_Static_assert(sizeof(k_clear_state_seq) / 4 + sizeof(k_init_seq200) / 4 < 0x100, "A356: init block");
int g_gnm_hw_init = 1;
static uint32_t s_hw_init_calls;

uint32_t gnm_init_default_hw_state(uint32_t *cmd, uint32_t size) {
    if (!cmd || size < 0x100) return 0;
    uint32_t *const end = cmd + 0x100;
    if (g_gnm_hw_init) {
        memcpy(cmd, k_clear_state_seq, sizeof(k_clear_state_seq));
        cmd += sizeof(k_clear_state_seq) / 4;
        memcpy(cmd, k_init_seq200, sizeof(k_init_seq200));
        cmd += sizeof(k_init_seq200) / 4;
    }
    trailing_nop(cmd, (uint32_t)(end - cmd) - 1);
    const uint32_t n = ++s_hw_init_calls;
    if (g_gow3_log_file && (n <= 4 || (n & (n - 1)) == 0)) {
        fprintf(g_gow3_log_file, "[GNM] A356: estado padrao da GPU no comando %u (%s)\n", n,
                g_gnm_hw_init ? "CLEAR_STATE + sequencia 2.00" : "so NOP, estadopadrao 0");
    }
    return 0x100;
}

void gpu_capture_shader(char stage, const uint32_t *regs, uint32_t nregs);

int gnm_set_ps_shader(uint32_t *cmd, uint32_t size, const uint32_t *r) {
    if (!cmd || size <= 0x27) return -1;
    if (r) gpu_capture_shader('P', r, 12);
    if (!r) {
        cmd = SH(cmd, 8, 0, 0);
        cmd = CTX(cmd, 0x203, 0);
        trailing_nop(cmd, 0x20);
        return 0;
    }
    if (r[1]) return -1;
    cmd = SH(cmd, 8, r[0], 0);
    cmd = SH(cmd, 10, r[2], r[3]);
    cmd = CTX(cmd, 0x1c4, r[4], r[5]);
    cmd = CTX(cmd, 0x1b3, r[6], r[7]);
    cmd = CTX(cmd, 0x1b6, r[8]);
    cmd = CTX(cmd, 0x1b8, r[9]);
    cmd = CTX(cmd, 0x203, r[10]);
    cmd = CTX(cmd, 0x8f, r[11]);
    trailing_nop(cmd, 11);
    return 0;
}

int gnm_set_vs_shader(uint32_t *cmd, uint32_t size, const uint32_t *r, uint32_t modifier) {
    if (!cmd || size <= 0x1c || !r || (modifier & 0xfcfffc3f) || r[1]) return -1;
    gpu_capture_shader('V', r, 7);
    uint32_t rsrc1 = modifier == 0 ? r[2] : ((r[2] & 0xfcfffc3f) | modifier);
    cmd = SH(cmd, 0x48, r[0], 0);
    cmd = SH(cmd, 0x4a, rsrc1, r[3]);
    cmd = CTX(cmd, 0x207, r[6]);
    cmd = CTX(cmd, 0x1b1, r[4]);
    cmd = CTX(cmd, 0x1c3, r[5]);
    trailing_nop(cmd, 11);
    return 0;
}

int gnm_set_cs_shader(uint32_t *cmd, uint32_t size, const uint32_t *r) {
    if (!cmd || size <= 0x18 || !r || r[1]) return -1;
    gpu_capture_shader('C', r, 7);
    cmd = SH(cmd, 0x20c, r[0], 0);
    cmd = SH(cmd, 0x212, r[2], r[3]);
    cmd = SH(cmd, 0x207, r[4], r[5], r[6]);
    trailing_nop(cmd, 11);
    return 0;
}

int gnm_insert_marker(uint32_t *cmd, uint32_t size, const char *marker, uint32_t payload_type) {
    if (!cmd || !marker) return -1;
    size_t len = strlen(marker);
    uint32_t packet_size = (uint32_t)(((len + 8) >> 2) + ((len + 0xc) >> 3) * 2);
    if (packet_size + 2 != size) return -1;
    cmd[0] = PM4_TYPE3(PM4_NOP, packet_size);
    cmd[1] = payload_type;
    memset(cmd + 2, 0, packet_size * 4);
    memcpy(cmd + 2, marker, len + 1);
    return 0;
}

int gnm_insert_pop_marker(uint32_t *cmd, uint32_t size) {
    if (!cmd || size != 6) return -1;
    cmd[0] = PM4_TYPE3(PM4_NOP, 4);
    cmd[1] = 0x68750002; /* DebugMarkerPop */
    cmd[2] = cmd[3] = cmd[4] = cmd[5] = 0;
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * User events and event accessors of libkernel (semantics of shadPS4's equeue.cpp)
 * ------------------------------------------------------------------------------------------ */

#define KERR_EBADF 0x80020009u
#define KERR_ENOENT 0x80020002u
#define KERR_ENOMEM 0x8002000cu

static uint64_t k_add_user_event(X64Ctx *ctx) {
    int32_t eq = (int32_t)ctx->rdi;
    if (eq <= 0) return KERR_EBADF;
    if (eq_add(eq, (uint32_t)ctx->rsi, FILTER_USER, 0)) return KERR_ENOMEM;
    eq_find(eq, (uint32_t)ctx->rsi, FILTER_USER)->level = 1;
    return 0;
}

static uint64_t k_add_user_event_edge(X64Ctx *ctx) {
    int32_t eq = (int32_t)ctx->rdi;
    if (eq <= 0) return KERR_EBADF;
    if (eq_add(eq, (uint32_t)ctx->rsi, FILTER_USER, 0)) return KERR_ENOMEM;
    eq_find(eq, (uint32_t)ctx->rsi, FILTER_USER)->level = 0;
    return 0;
}

static uint64_t k_trigger_user_event(X64Ctx *ctx) {
    EqEvent *e = eq_find((int32_t)ctx->rdi, (uint32_t)ctx->rsi, FILTER_USER);
    if (!e) return KERR_ENOENT;
    e->udata = ctx->rdx;
    e->pending = 1;
    hle_thread_wake_all();
    return 0;
}

static uint64_t k_delete_user_event(X64Ctx *ctx) {
    EqEvent *e = eq_find((int32_t)ctx->rdi, (uint32_t)ctx->rsi, FILTER_USER);
    if (!e) return KERR_ENOENT;
    eq_remove(e);
    return 0;
}

static uint64_t k_delete_equeue(X64Ctx *ctx) {
    int32_t eq = (int32_t)ctx->rdi;
    for (int i = s_event_count - 1; i >= 0; i--)
        if (s_events[i].eq == eq) eq_remove(&s_events[i]);
    return 0;
}

static uint64_t k_event_id(X64Ctx *ctx) { return ((const KernelEvent*)(uintptr_t)ctx->rdi)->ident; }
static uint64_t k_event_udata(X64Ctx *ctx) { return ((const KernelEvent*)(uintptr_t)ctx->rdi)->udata; }
static uint64_t k_event_filter(X64Ctx *ctx) { return (uint64_t)(int64_t)((const KernelEvent*)(uintptr_t)ctx->rdi)->filter; }
static uint64_t k_event_data(X64Ctx *ctx) { return (uint64_t)((const KernelEvent*)(uintptr_t)ctx->rdi)->data; }

const HleExport g_hle_equeue_exports[] = {
    {"4R6-OvI2cEA#libkernel", k_add_user_event},
    {"WDszmSbWuDk#libkernel", k_add_user_event_edge},
    {"F6e0kwo4cnk#libkernel", k_trigger_user_event},
    {"LJDwdSNTnDg#libkernel", k_delete_user_event},
    {"jpFjmgAC5AE#libkernel", k_delete_equeue},
    {"mJ7aghmgvfc#libkernel", k_event_id},
    {"vz+pg2zdopI#libkernel", k_event_udata},
    {"23CPPI1tyBY#libkernel", k_event_filter},
    {"kwGyyjohI50#libkernel", k_event_data},
};
const uint64_t g_hle_equeue_export_count = sizeof(g_hle_equeue_exports) / sizeof(g_hle_equeue_exports[0]);
