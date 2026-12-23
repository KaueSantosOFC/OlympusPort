#include "x64ctx.h"
#include "four_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <math.h>
#ifdef __SWITCH__
#include <switch.h>
#include "../include/gpu.h"
#include "../include/lazy_mem.h"
#include "../gpulib/shim/gow3_render.h"
#include "../include/hle_gnm.h"
#include "../include/hle_audio.h"
#include "../include/hle.h"
#else
static inline uint64_t armGetSystemTick(void) { return (uint64_t)time(NULL) * 19200000ULL; }
static inline uint64_t armGetSystemTickFreq(void) { return 19200000ULL; }
static inline uint64_t armTicksToNs(uint64_t tick) { return tick * 1000000000ULL / 19200000ULL; }
#endif

void x64_ctx_init(X64Ctx *ctx, uintptr_t image_base, void *stack_mem, size_t stack_size) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->image_base = image_base;
    if (stack_mem && stack_size > 0) {
        ctx->stack_bottom = (uintptr_t)stack_mem;
        ctx->stack_top = (uintptr_t)stack_mem + stack_size;
        /* System V AMD64 ABI: 16-byte aligned before call, rsp % 16 == 8 inside func */
        ctx->rsp = (ctx->stack_top - 64) & ~((uintptr_t)15);
    }
}

uint64_t x64_get_rflags(const X64Ctx *ctx) {
    uint64_t flags = 0x2; /* Bit 1 is always 1 in x86 EFLAGS */
    if (ctx->cf) flags |= (1ULL << 0);
    if (ctx->pf) flags |= (1ULL << 2);
    if (ctx->af) flags |= (1ULL << 4);
    if (ctx->zf) flags |= (1ULL << 6);
    if (ctx->sf) flags |= (1ULL << 7);
    if (ctx->df) flags |= (1ULL << 10);
    if (ctx->of) flags |= (1ULL << 11);
    return flags;
}

void x64_set_rflags(X64Ctx *ctx, uint64_t rflags) {
    ctx->cf = (rflags & (1ULL << 0)) ? 1 : 0;
    ctx->pf = (rflags & (1ULL << 2)) ? 1 : 0;
    ctx->af = (rflags & (1ULL << 4)) ? 1 : 0;
    ctx->zf = (rflags & (1ULL << 6)) ? 1 : 0;
    ctx->sf = (rflags & (1ULL << 7)) ? 1 : 0;
    ctx->df = (rflags & (1ULL << 10)) ? 1 : 0;
    ctx->of = (rflags & (1ULL << 11)) ? 1 : 0;
}

#include <malloc.h>

FILE *g_gow3_log_file = NULL;

/* The log is a memory ring (log_ring.c): a flush only copies, the writer thread takes it to the SD
 * card and commits it (log 214: fflush + fsdevCommitDevice from guest threads, inside HLE calls
 * with the global lock held, stopped every guest thread for 20-50 ms) */
void gow3_log_ring_kick(void);
void gow3_log_flush(void) {
    if (g_gow3_log_file) {
        fflush(g_gow3_log_file);
        gow3_log_ring_kick();
    }
}

volatile uint8_t g_cheat_health = 0;
uint8_t *g_primary_guest_heap = NULL;
uint64_t g_import_redirect[X64_MAX_IMPORTS];
uint32_t g_x64_spin_counter;

/* Shadows and motion blur off by default (their GPU work skipped: GPU 53-58 -> 27-32 ms a frame,
 * log 154; the user chose to keep them off); sdmc:/switch/gow3/gfx_com_sombras,
 * gfx_com_motion_blur turn them back on */
uint8_t g_gfx_shadows = 0, g_gfx_motion_blur = 0;
/* A256: the bloom (fxBloom; gow3_nx.ini bloom, the menu's "Bloom", live_cmd "bloom 0|1"). Off: fxBloom takes its inactive
 * path (game_012.c 0x161f05, the je after cmp byte [rbx+0x469], 0), except while the title, pause or power-up menu is open
 * (dwords at 0x4203d0/d4/d8): their text is drawn through it (GOW3rehooked's Bloom toggle, SpartanPort #957/#1177) */
volatile uint8_t g_gfx_bloom = 0; /* settings.c sets it from gow3_nx.ini (default off) */
/* The engine's frame step (f_0x1ef9e0, scripts/game_patches.py): with variable stepping on, each
 * frame advances the frames elapsed at 59.94, clamped to [1, max] (the game's max: 4); below
 * 59.94 / max fps the game slows down instead. sdmc:/switch/gow3/motor_passo_max holds 1 to 4. */
float g_engine_step[2] = {400.0f, 4.0f}; /* the clamp in percent, and as the multiplier */

/* PGO=gen builds (switch/Makefile): the counts written now (libgcov), then zeroed so the next call
 * adds only what came after. A strong reference: a weak one does not pull __gcov_dump out of libgcov
 * (log 208: live_cmd "pgo" found no function and wrote nothing). Returns false in other builds. */
#ifdef GOW3_PGO_GEN
void __gcov_dump(void);
void __gcov_reset(void);
#endif
bool gow3_pgo_dump(void) {
#ifdef GOW3_PGO_GEN
    __gcov_dump();
    __gcov_reset();
    return true;
#else
    return false;
#endif
}

/* The colour correction LUT (log 209; from GOW3rehooked's FillColorLattice, GPL-2.0-or-later):
 * f_0x165ac0 refills it on every frame its blend stack is active, also while the stack holds
 * still: it flips effect+0x160 to the other half of the 0x40000 buffer at effect+0x1c0 and starts
 * the job group at IMG+0x46a5c0 with 32 jobs of f_0x1e08c0 (one 4 KB slice of the 32^3 RGBA8
 * lattice each), the hottest function in crowded fights (10% of all samples). The jobs depend only
 * on the 0xe0-byte block at effect+0x1b8, the effect lives for the session and only these jobs
 * write the buffer: a half last filled from the same block already holds those bytes, so the
 * group starts with no jobs. Returns the job count for the group (rsi at RVA 0x16600a).
 * live_cmd "lattice 0|1" */
volatile int g_lattice_skip = 1;
/* the job queue's enqueue (f_0x1a5d00 at RVA 0x1a5df6) releases its spin lock before signalling the
 * workers' semaphore (log 211; GOW3rehooked): live_cmd "jobq 0|1" */
volatile int g_gow3_jobq_unlock_first = 1;
/* the vertex slots of the draw context cleared at the entry of the HDR luminance passes (f_0x1642d0), which
 * otherwise inherit a slot left on by the previous mesh draw: 2 vertices per pass, exposure frozen, white
 * screen (A280, scripts/game_hooks.py); live_cmd "hdrslots 0|1" */
volatile int g_gow3_hdr_slots = 1;
/* called at f_0x1642d0's entry with the draw context: the slots other than 0 and 2 still on (the passes set those
 * two) logged, the first times and then at each power of two, and all 16 cleared as f_0x1aae70's bit 0x40 does */
void gow3_hdr_slots(uint64_t context) {
    static uint64_t calls, inherited;
    if (!context) return;
    uint32_t on = 0;
    for (int s = 0; s < 16; s++)
        if (*(volatile uint32_t*)(uintptr_t)(context + 0x434 + s * 16) & 0x78000u) on |= 1u << s;
    calls++;
    if (on & ~0x5u) {
        inherited++;
        if (g_gow3_log_file && (inherited <= 8 || !(inherited & (inherited - 1))))
            fprintf(g_gow3_log_file, "[HDR] slots de vertice herdados antes da luminancia: 0x%04x (%s; %llu de %llu chamadas)\n",
                    on & ~0x5u, g_gow3_hdr_slots ? "limpos" : "mantidos: o HDR desenha 2 vertices", (unsigned long long)inherited,
                    (unsigned long long)calls);
    }
    if (g_gow3_hdr_slots)
        for (int s = 0; s < 16; s++) *(volatile uint32_t*)(uintptr_t)(context + 0x434 + s * 16) &= 0xfff87fffu;
}
/* A297 (GOW3rehooked 4426c2e, GPL-2.0-or-later): the Power Up menu (R_UI.WAD's PandoraMenu) moves the orbs into an
 * upgrade in its DumpOrbs state on script event 0x64, which the game broadcasts once per frame: the transfer ran at the
 * frame rate (half as fast at 30). BroadcastScriptEvent's dispatch (f_0x154150, DispatchScriptEvent(script rdi,
 * event rsi), RVA 0x15598d) comes here (scripts/game_hooks.py): while that script is in DumpOrbs the event is
 * dispatched g_gow3_orb_rate times a second of the system clock, the fraction kept, at most a second's worth after a
 * stall. As in GOW3rehooked, only for that script (type 0x138 at +0x58), its state stack's top in DumpOrbs (0x4e4) and
 * the handler's bytecode where it is expected in the script blob; anything else is the one call as before. The rate is
 * 60, the PS4's at its 60 fps: GOW3rehooked's 120 makes the transfer, which speeds up with every tick, finish a 2500-orb
 * upgrade in ~1.6 s where 60 has moved ~560 orbs (A297 on the console, menu at 60 fps). live_cmd "orbs 0|60|120" */
volatile int g_gow3_orb_rate = 60;
void f_0x154150(X64Ctx *ctx);
static bool gow3_dumping_orbs(const uint8_t *script) {
    const uint8_t depth = script[0xb0];
    return depth < 16 && ((const uint32_t *)(script + 0x70))[depth] == 0x4e4;
}
void gow3_powerup_dispatch(X64Ctx *ctx) {
    static const uint8_t tick_code[] = {0x03, 0xe0, 0x56, 0x0b, 0xe0, 0x26, 0x0b, 0x00, 0x94};
    static const uint32_t code_base = 0x1de4, handler = 0x1de4 + 0x44ce;
    static uint64_t previous_ns, remainder, engaged;
    static const uint8_t *owner;
    const uint8_t *script = (const uint8_t *)(uintptr_t)ctx->rdi;
    const uint16_t *event = (const uint16_t *)(uintptr_t)ctx->rsi;
    const int rate = g_gow3_orb_rate;
    if (rate <= 0 || !script || !event || *event != 0x64 || *(const uint32_t *)(script + 0x58) != 0x138) {
        X64_CALL_DIRECT(ctx, 0x154150ULL, f_0x154150);
        return;
    }
    const uint8_t *blob = *(const uint8_t *const *)(script + 0x50);
    if (!gow3_dumping_orbs(script) || !blob || *(const uint32_t *)(blob + 8) < handler + sizeof(tick_code) ||
        *(const uint32_t *)(blob + 0xc) != code_base - 4 || memcmp(blob + handler, tick_code, sizeof(tick_code))) {
        previous_ns = 0;
        X64_CALL_DIRECT(ctx, 0x154150ULL, f_0x154150);
        return;
    }
    const uint64_t now = armTicksToNs(armGetSystemTick());
    uint64_t ticks = 1;
    if (owner == script && previous_ns) {
        uint64_t elapsed = now - previous_ns;
        if (elapsed > 1000000000ULL) elapsed = 1000000000ULL;
        const uint64_t scaled = remainder + elapsed * (uint64_t)rate;
        ticks = scaled / 1000000000ULL;
        remainder = scaled % 1000000000ULL;
    } else {
        remainder = 0;
    }
    owner = script;
    previous_ns = now;
    if (!engaged++ && g_gow3_log_file)
        fprintf(g_gow3_log_file, "[ORBES] transferencia do menu de upgrade a %d por segundo (relogio, nao o quadro)\n", rate);
    if (!ticks) {
        ctx->rsp += 8; /* no dispatch this frame: as if the call returned at once */
        return;
    }
    /* every dispatch after the first as its own call: the return address pushed again, the arguments restored */
    const uint64_t rdi = ctx->rdi, rsi = ctx->rsi, ret = *(const uint64_t *)(uintptr_t)ctx->rsp;
    for (uint64_t i = 0; i < ticks; i++) {
        if (i) {
            ctx->rsp -= 8;
            *(uint64_t *)(uintptr_t)ctx->rsp = ret;
            ctx->rdi = rdi;
            ctx->rsi = rsi;
        }
        X64_CALL_DIRECT(ctx, 0x154150ULL, f_0x154150);
        if (!gow3_dumping_orbs(script)) {
            previous_ns = 0;
            break;
        }
    }
}
/* A319 (GOW3rehooked ac5499e): f_0x14f890 (called only from f_0x1538d0, for an animation controller with a cut channel)
 * resamples a cutscene pose whose cut channel ctl+0xf0[ctl+0x12c] is fractional, i.e. inside the 30 Hz key span that
 * holds a camera cut: half a key before or 1.5 keys after the cut. It overwrites that channel, and the next frame's
 * test is channel - floor(channel of the last evaluation) (ctl+0x128). A frame that lands in the same span after a
 * resample past the cut (two frames a key: the variable step above 30 fps, or slowed animation) sees a negative
 * difference, skips the resample and shows the two shots blended for one frame: the camera halfway between them and
 * the shadow missing (start of the City of Olympia, Gaia/Kratos). The frame's own channel value is put back.
 * live_cmd "cortecam 0|1"; the [MOTOR] report counts the calls and the channels put back. */
void f_0x14f890(X64Ctx *ctx);
volatile int g_gow3_cut_keep = 1;
volatile uint32_t g_gow3_cut_calls, g_gow3_cut_kept;
void gow3_cut_resample(X64Ctx *ctx) {
    const uint8_t *ctl = (const uint8_t *)(uintptr_t)ctx->rdi;
    float *channel = NULL;
    float value = 0.f;
    if (g_gow3_cut_keep && ctl) {
        float *const channels = *(float *const *)(ctl + 0xf0);
        const int32_t index = *(const int32_t *)(ctl + 0x12c);
        if (channels && index >= 0) channel = channels + index, value = *channel;
    }
    X64_CALL_DIRECT(ctx, 0x14f890ULL, f_0x14f890);
    g_gow3_cut_calls++;
    if (channel) {
        if (*channel != value) g_gow3_cut_kept++;
        *channel = value;
    }
}
/* rsqrtps/rcpps as estimate + Newton step (x64simd.h); live_cmd "rcpfast 0|1" */
volatile int g_x86_recip_fast = 1;
uint64_t g_lattice_fills, g_lattice_kept;
uint64_t gow3_lattice_jobs(uint64_t effect) {
    static struct { uint64_t lut; uint8_t block[0xe0]; } filled[2];
    if (!effect) return 32;
    const uint64_t base = *(const uint64_t *)(uintptr_t)(effect + 0x1c0), lut = *(const uint64_t *)(uintptr_t)(effect + 0x160);
    const uint8_t *block = *(const uint8_t *const *)(uintptr_t)(effect + 0x1b8);
    if (!block) return 32;
    const int half = (int)(((lut - base) >> 17) & 1);
    const bool kept = g_lattice_skip && filled[half].lut == lut && !memcmp(filled[half].block, block, sizeof(filled[half].block));
    filled[half].lut = lut;
    memcpy(filled[half].block, block, sizeof(filled[half].block));
    if (kept) g_lattice_kept++;
    else g_lattice_fills++;
    return kept ? 0 : 32;
}

void x64_spin_yield(X64Ctx *ctx) {
    (void)ctx;
    hle_thread_preempt_spin();
}

#ifdef X64_STRICT_MEM
void x64_bad_access(uint64_t addr, uint32_t rva) {
    /* Each faulting site is reported twice at most, so one hot loop cannot hide the others */
    static uint32_t s_sites[256], s_site_hits[256], s_reports;
    uint32_t slot = 0;
    while (slot < 256 && s_sites[slot] && s_sites[slot] != rva) slot++;
    if (slot == 256) return;
    s_sites[slot] = rva;
    if (s_site_hits[slot]++ < 2 && g_gow3_log_file) {
        s_reports++;
        fprintf(g_gow3_log_file, "[NULL ACCESS] RVA 0x%x acessou 0x%llx (no Switch real isto trava)\n",
                rva, (unsigned long long)addr);
        X64Ctx *c = x64_current_ctx();
        if (c && s_reports <= 4)
            fprintf(g_gow3_log_file,
                    "  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r12=%llx r13=%llx r14=%llx r15=%llx rsp=%llx\n",
                    (unsigned long long)c->rax, (unsigned long long)c->rbx, (unsigned long long)c->rcx,
                    (unsigned long long)c->rdx, (unsigned long long)c->rsi, (unsigned long long)c->rdi,
                    (unsigned long long)c->r12, (unsigned long long)c->r13, (unsigned long long)c->r14,
                    (unsigned long long)c->r15, (unsigned long long)c->rsp);
        gow3_log_flush();
    }
}
#endif
volatile uint32_t g_x64_progress; /* bumped every 256 guest calls of a thread (x64_preempt_point) */

/* Debug watchpoint: sdmc:/switch/gow3/watch.txt = "<heap|image> <hex offset>" (4 bytes watched) */
static uint32_t *s_watch_ptr;
static uint32_t s_watch_val;

/* Function tracing: "trace <hex rva>" lines in watch.txt (up to 8 functions, 64 calls each) */
static uint64_t s_trace_rvas[8];
static uint32_t s_trace_calls[8];
static int s_trace_count;

void x64_watch_init(X64Ctx *ctx) {
    FILE *f = fopen("sdmc:/switch/gow3/watch.txt", "r");
    if (!f) return;
    char region[16] = {0};
    unsigned long long off = 0;
    while (fscanf(f, "%15s %llx", region, &off) == 2) {
        if (strcmp(region, "trace") == 0) {
            if (s_trace_count < 8) s_trace_rvas[s_trace_count++] = off;
            continue;
        }
        uint8_t *base = strcmp(region, "image") == 0 ? (uint8_t*)ctx->image_base : g_primary_guest_heap;
        if (base) {
            s_watch_ptr = (uint32_t*)(base + off);
            s_watch_val = *s_watch_ptr;
            if (g_gow3_log_file)
                fprintf(g_gow3_log_file, "[WATCH] observando %s+0x%llx (%p) = 0x%x\n", region, off, (void*)s_watch_ptr, s_watch_val);
        }
    }
    fclose(f);
}

static inline int x64_trace_slot(uint64_t rva) {
    for (int i = 0; i < s_trace_count; i++)
        if (s_trace_rvas[i] == rva && s_trace_calls[i] < 64) return i;
    return -1;
}

static inline void x64_watch_check(X64Ctx *ctx, uint64_t rva) {
    if (s_watch_ptr && *s_watch_ptr != s_watch_val) {
        uint32_t v = *s_watch_ptr;
        if (g_gow3_log_file) {
            uint64_t top = (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) ? *(uint64_t*)ctx->rsp : 0;
            fprintf(g_gow3_log_file, "[WATCH] 0x%x -> 0x%x %s f_0x%llx (rip=0x%llx, [rsp]=0x%llx)\n", s_watch_val, v,
                    (rva & 0x80000000ULL) ? "antes de entrar em" : "apos", (unsigned long long)(rva & 0x7fffffffULL),
                    (unsigned long long)(ctx->rip - ctx->image_base), (unsigned long long)(top - ctx->image_base));
            gow3_log_flush();
        }
        s_watch_val = v;
    }
}

static uint64_t s_guest_alloc_live_bytes;
/* A257: the part of them in the host's heap (the small blocks, through malloc): the renderer's memory line */
static uint64_t s_guest_alloc_heap_bytes;
uint64_t gow3_guest_heap_bytes(void) { return s_guest_alloc_heap_bytes; }
uint64_t g_import_calls[X64_MAX_IMPORTS]; /* per import, for the watchdog's summary */

/* sdmc:/switch/gow3/lazy_mem_off: large direct mappings fully backed up front (comparison) */
static int s_no_lazy;

static void report_big_maps(FILE *out) {
    if (lazy_mem_reserved_mb())
        fprintf(out, "[MEM] memoria direta sob demanda: %llu MB usados de %llu MB reservados (%llu faltas tratadas)\n",
                (unsigned long long)lazy_mem_committed_mb(), (unsigned long long)lazy_mem_reserved_mb(),
                (unsigned long long)lazy_mem_faults());
    lazy_mem_report_regions(out); /* A275 */
    extern void gow3_pool_report(FILE *out); /* pool_trim.c (A276) */
    gow3_pool_report(out);
}
#ifdef __SWITCH__
/* Watchdog: if the guest stops dispatching (silent spin/hang), dump where it was */
void nx_clock_tick(char *line, size_t size);
static Thread s_watchdog_thread;
static X64Ctx *s_watchdog_ctx;

/* the near region's allocator (below), read by the watchdog */
static Mutex s_near_lock;
static uint64_t s_near_bytes, s_near_blocks, s_near_full;

/* In-game A/B (log 210): live_cmd "abcmd <s> <command A> | <command B>" alternates two live
 * commands every <s> seconds (watchdog ticks of 3 s) and counts the frames of each side, so two
 * settings are compared over the same stretch of play; the totals ride on live.txt's first line.
 * "abcmd 0" stops (and leaves command A applied). */
static char s_ab_cmd[2][96];
/* a side may hold several commands separated by ';' (log 214) */
static void ab_apply(const char *cmds) {
    char buf[96];
    snprintf(buf, sizeof(buf), "%s", cmds);
    for (char *part = strtok(buf, ";"); part; part = strtok(NULL, ";")) {
        while (*part == ' ') part++;
        if (*part) gpu_remote_command(part);
    }
}
static int s_ab_period, s_ab_side = -1, s_ab_since_ticks;
static uint64_t s_ab_flips[2], s_ab_ns[2], s_ab_mark_flips, s_ab_mark_tick;
/* audio faults (underruns + drops + resyncs, hle_audio.c) on each side (log 214) */
static uint64_t s_ab_audio[2], s_ab_mark_audio;
extern volatile uint64_t g_gpu_draw_ticks; /* gpu_gl.c (A261): the GPU thread's time in draws, per side below */
static uint64_t s_ab_draw[2], s_ab_mark_draw;
static uint64_t audio_faults(void) { const AudioStats *a = audio_stats(); return a->underruns + a->drops + a->resyncs; }
void x64_ab_start(int period_s, const char *a, const char *b) {
    s_ab_side = -1;
    s_ab_period = period_s > 0 ? (period_s + 2) / 3 : 0;
    snprintf(s_ab_cmd[0], sizeof(s_ab_cmd[0]), "%s", a ? a : "");
    snprintf(s_ab_cmd[1], sizeof(s_ab_cmd[1]), "%s", b ? b : "");
    memset(s_ab_flips, 0, sizeof(s_ab_flips));
    memset(s_ab_ns, 0, sizeof(s_ab_ns));
    memset(s_ab_audio, 0, sizeof(s_ab_audio));
    memset(s_ab_draw, 0, sizeof(s_ab_draw));
    if (!s_ab_period && s_ab_cmd[0][0]) ab_apply(s_ab_cmd[0]);
}
/* from the watchdog's tick: switch sides when the period is over */
static void ab_tick(void) {
    if (!s_ab_period) return;
    const uint64_t flips = gnm_stats()->flips, tick = armGetSystemTick();
    if (s_ab_side >= 0 && ++s_ab_since_ticks < s_ab_period) return;
    if (s_ab_side >= 0) {
        s_ab_flips[s_ab_side] += flips - s_ab_mark_flips;
        s_ab_ns[s_ab_side] += armTicksToNs(tick - s_ab_mark_tick);
        s_ab_audio[s_ab_side] += audio_faults() - s_ab_mark_audio;
        s_ab_draw[s_ab_side] += g_gpu_draw_ticks - s_ab_mark_draw;
    }
    s_ab_side = s_ab_side == 0 ? 1 : 0;
    s_ab_since_ticks = 0;
    ab_apply(s_ab_cmd[s_ab_side]);
    s_ab_mark_flips = flips, s_ab_mark_tick = tick;
    s_ab_mark_audio = audio_faults();
    s_ab_mark_draw = g_gpu_draw_ticks;
}
static int ab_status(char *out, size_t size) {
    if (!s_ab_cmd[0][0] || (!s_ab_ns[0] && !s_ab_ns[1])) return 0;
    const double a = s_ab_ns[0] ? s_ab_flips[0] * 1e9 / s_ab_ns[0] : 0, b = s_ab_ns[1] ? s_ab_flips[1] * 1e9 / s_ab_ns[1] : 0;
    /* (A261) the GPU thread's ms in draws per frame on each side */
    const double da = s_ab_flips[0] ? armTicksToNs(s_ab_draw[0]) / 1e6 / s_ab_flips[0] : 0,
                 db = s_ab_flips[1] ? armTicksToNs(s_ab_draw[1]) / 1e6 / s_ab_flips[1] : 0;
    return snprintf(out, size, " | A/B [%s]=%.2f fps (%.0f s, %llu falhas de audio, draws %.1f ms/q) [%s]=%.2f fps (%.0f s, %llu falhas de audio, draws %.1f ms/q)",
                    s_ab_cmd[0], a, s_ab_ns[0] / 1e9, (unsigned long long)s_ab_audio[0], da, s_ab_cmd[1], b, s_ab_ns[1] / 1e9,
                    (unsigned long long)s_ab_audio[1], db);
}

static void x64_watchdog_main(void *arg) {
    (void)arg;
    int last_idx = -1, stalls = 0;
    for (;;) {
        svcSleepThread(3000000000ULL);
        /* Dump every period for the first minute, then a short line every 30 s: the log shows how
         * long the process lived even when it dies without an exception */
        int idx = (int)g_x64_progress;
        bool moved = idx != last_idx;
        last_idx = idx;
        stalls++;
        if (!g_gow3_log_file) continue;
        {
            char clocks[96];
            nx_clock_tick(clocks, sizeof(clocks));
            if (clocks[0] && (stalls == 1 || stalls % 10 == 0)) {
                fprintf(g_gow3_log_file, "[CLOCK] t=%ds %s\n", stalls * 3, clocks);
                gow3_log_flush();
            }
            /* sdmc:/switch/gow3/live_cmd.txt (sys-botbase): its lines applied, then it is removed */
            {
                FILE *cmd = fopen("sdmc:/switch/gow3/live_cmd.txt", "r");
                if (cmd) {
                    char line[192];
                    while (fgets(line, sizeof(line), cmd)) {
                        line[strcspn(line, "\r\n")] = 0;
                        if (line[0]) gpu_remote_command(line);
                    }
                    fclose(cmd);
                    remove("sdmc:/switch/gow3/live_cmd.txt");
                }
            }
            ab_tick();
            /* sdmc:/switch/gow3/live.txt every 6 s: readable by sys-botbase while the game runs */
            if (!(stalls % 2)) {
                char status[960];
                const AudioStats *au = audio_stats();
                int sn = snprintf(status, sizeof(status), "t=%ds flips=%llu %s | audio: vazio=%llu descartado=%llu ressinc=%llu atraso max %.1f ms, intervalo max %.1f ms, fila min %d, fila<=1 %llu",
                                  stalls * 3, (unsigned long long)gnm_stats()->flips, clocks, (unsigned long long)au->underruns,
                                  (unsigned long long)au->drops, (unsigned long long)au->resyncs, audio_late_max_ns() / 1e6,
                                  au->gap_max_ns / 1e6, au->queued_min == 99 ? -1 : au->queued_min, (unsigned long long)au->low_queue);
                {
                    /* the HLE lock's longest single holds of the window, longest first */
                    uint64_t ht[3];
                    uint32_t hs[3];
                    if (hle_lock_hold_top(ht, hs) && sn > 0 && sn < (int)sizeof(status)) {
                        int order[3] = {0, 1, 2};
                        for (int i = 0; i < 3; i++)
                            for (int j = i + 1; j < 3; j++)
                                if (ht[order[j]] > ht[order[i]]) { int t = order[i]; order[i] = order[j]; order[j] = t; }
                        sn += snprintf(status + sn, sizeof(status) - (size_t)sn, " | trava maior:");
                        for (int k = 0; k < 3 && sn > 0 && sn < (int)sizeof(status); k++) {
                            const int i = order[k];
                            if (!ht[i]) continue;
                            const uint32_t s = hs[i];
                            const char *name = s < X64_MAX_IMPORTS ? hle_import_name(s) : s == HLE_SITE_SCHED ? "escalonador" :
                                               s == HLE_SITE_RELOCK ? "retomada" : s == HLE_SITE_GPU ? "thread de GPU" : "outros";
                            sn += snprintf(status + sn, sizeof(status) - (size_t)sn, " %.1f ms %s", armTicksToNs(ht[i]) / 1e6, name);
                        }
                    }
                }
                if (au->gap_max_ns > 30000000ull) {
                    const uint32_t gs = au->gap_wait_site;
                    const char *site = gs < X64_MAX_IMPORTS ? hle_import_name(gs) : gs == HLE_SITE_SCHED ? "escalonador" : "outros";
                    const uint64_t known = au->gap_wait_ns + au->gap_ajm_ns + au->gap_lock_ns;
                    if (sn > 0 && sn < (int)sizeof(status))
                        sn += snprintf(status + sn, sizeof(status) - (size_t)sn, " | pior intervalo %.0f ms = espera %.0f (maior %.0f em %s) + Ajm %.0f + trava %.0f + resto %.0f",
                                       au->gap_max_ns / 1e6, au->gap_wait_ns / 1e6, au->gap_wait_long_ns / 1e6, site,
                                       au->gap_ajm_ns / 1e6, au->gap_lock_ns / 1e6,
                                       au->gap_max_ns > known ? (au->gap_max_ns - known) / 1e6 : 0.0);
                }
                audio_reset_late_max();
                if (sn > 0 && sn < (int)sizeof(status)) ab_status(status + sn, sizeof(status) - (size_t)sn);
                gpu_live_dump(status);
            }
        }
        u64 mem_total = 0, mem_used = 0;
        svcGetInfo(&mem_total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        if (stalls > 20) {
            if (stalls % 10) continue;
            char gpu_line[160];
            gpu_status(gpu_line, sizeof(gpu_line));
            fprintf(g_gow3_log_file, "[WATCHDOG] t=%ds %s, flips=%llu, memoria %llu/%llu MB, heap livre %zu MB; %s\n", stalls * 3,
                    moved ? "despachando" : "SEM DESPACHOS", (unsigned long long)gnm_stats()->flips,
                    (unsigned long long)(mem_used >> 20), (unsigned long long)(mem_total >> 20),
                    gow3_heap_free_mb(), gpu_line);
            report_big_maps(g_gow3_log_file);
            if (s_watchdog_ctx) { /* the engine's frame step (f_0x1ef9e0) */
                const uint8_t *img = (const uint8_t *)s_watchdog_ctx->image_base;
                const float fps = *(const float *)(img + 0x3cdc80), dt = *(const float *)(img + 0x3cdca0);
                fprintf(g_gow3_log_file, "[MOTOR] passo: modo 0x%x (1 = variavel), suavizacao %d, quadro fixo %d, taxa %.2f, dt %.1f ms (%.2f quadros)\n",
                        *(const uint32_t *)(img + 0x3cdcc0), *(const int32_t *)(img + 0x1a77f34), *(const int32_t *)(img + 0x1a77f50),
                        fps, dt * 1000.0f, dt * fps);
            }
            /* most called imports in the last 30 s (index: calls) */
            static uint64_t s_prev_calls[X64_MAX_IMPORTS];
            static uint64_t delta[X64_MAX_IMPORTS];
            for (int i = 0; i < X64_MAX_IMPORTS; i++) { delta[i] = g_import_calls[i] - s_prev_calls[i]; s_prev_calls[i] = g_import_calls[i]; }
            fprintf(g_gow3_log_file, "[WATCHDOG] imports mais chamados:");
            for (int top = 0; top < 12; top++) {
                int best = 0;
                for (int i = 1; i < X64_MAX_IMPORTS; i++) if (delta[i] > delta[best]) best = i;
                if (!delta[best]) break;
                fprintf(g_gow3_log_file, " %d(%s):%llu", best, hle_import_name(best), (unsigned long long)delta[best]);
                delta[best] = 0;
            }
            fprintf(g_gow3_log_file, "\n");
            gow3_log_flush();
            fsdevCommitDevice("sdmc");
            continue;
        }
        if (stalls == 10 || stalls == 15 || stalls == 20) report_big_maps(g_gow3_log_file);
        fprintf(g_gow3_log_file, "[WATCHDOG] memoria do processo: %llu/%llu MB, alocacoes do jogo vivas %llu MB\n",
                (unsigned long long)(mem_used >> 20), (unsigned long long)(mem_total >> 20),
                (unsigned long long)(s_guest_alloc_live_bytes >> 20));
        X64Ctx *ctx = x64_current_ctx();
        fprintf(g_gow3_log_file, "[WATCHDOG] t=%ds %s. rip=0x%llx rsp=0x%llx rax=0x%llx rdi=0x%llx rsi=0x%llx rbx=0x%llx\n",
                stalls * 3, moved ? "despachando" : "SEM DESPACHOS", (unsigned long long)(ctx->rip - ctx->image_base), (unsigned long long)ctx->rsp,
                (unsigned long long)ctx->rax, (unsigned long long)ctx->rdi, (unsigned long long)ctx->rsi,
                (unsigned long long)ctx->rbx);
        fprintf(g_gow3_log_file, "[WATCHDOG] ultimos RVAs:");
        for (int i = 0; i < 32; i++)
            fprintf(g_gow3_log_file, " 0x%llx", (unsigned long long)x64_rva_hist(i));
        fprintf(g_gow3_log_file, "\n[WATCHDOG] pilha:");
        for (int i = 0; i < 96 && ctx->rsp + i * 8 + 8 <= ctx->stack_top; i++) {
            uint64_t v = *(uint64_t*)(ctx->rsp + i * 8);
            if (v >= ctx->image_base && v < ctx->image_base + 0x3bd43cULL)
                fprintf(g_gow3_log_file, " 0x%llx", (unsigned long long)(v - ctx->image_base));
        }
        const GnmStats *gs = gnm_stats();
        fprintf(g_gow3_log_file, "\n[WATCHDOG] gnm: submits=%llu packets=%llu eops=%llu irqs=%llu flips=%llu waits=%llu bad=%llu copias_compute=%llu esperas=%llu(esgotadas %llu)",
                (unsigned long long)gs->submits, (unsigned long long)gs->packets, (unsigned long long)gs->eops,
                (unsigned long long)gs->eop_irqs, (unsigned long long)gs->flips, (unsigned long long)gs->equeue_waits,
                (unsigned long long)gs->bad_packets, (unsigned long long)gs->compute_copies,
                (unsigned long long)gs->reg_waits, (unsigned long long)gs->reg_wait_timeouts);
        const ThreadStats *ts = hle_thread_stats();
        /* time the hosts stood on the HLE lock, per second since the last report */
        static uint64_t prev_wait, prev_tick;
        const uint64_t tick_now = armGetSystemTick();
        const double lock_ms_per_s = prev_tick && tick_now > prev_tick
            ? armTicksToNs(ts->lock_wait_ticks - prev_wait) / 1e6 / (armTicksToNs(tick_now - prev_tick) / 1e9) : 0.0;
        prev_wait = ts->lock_wait_ticks;
        prev_tick = tick_now;
        fprintf(g_gow3_log_file, "\n[WATCHDOG] threads: criadas=%llu rodando=%llu encerradas=%llu trocas=%llu leituras_io=%llu esperas_trava=%llu (%.1f ms/s)",
                (unsigned long long)ts->created, (unsigned long long)ts->running, (unsigned long long)ts->exited,
                (unsigned long long)ts->switches, (unsigned long long)ts->offloaded, (unsigned long long)ts->lock_waits,
                lock_ms_per_s);
        {
            /* who waits on the HLE lock and who holds it, since the last report (ms per second) */
            const uint64_t *wait, *hold, *count;
            hle_lock_sites(&wait, &hold, &count);
            static uint64_t prev_w[HLE_SITE_COUNT], prev_h[HLE_SITE_COUNT], prev_c[HLE_SITE_COUNT], prev_t;
            const double secs = prev_t && tick_now > prev_t ? armTicksToNs(tick_now - prev_t) / 1e9 : 0.0;
            for (int pass = 0; pass < 2 && secs > 0; pass++) {
                const uint64_t *cur = pass ? hold : wait, *prev = pass ? prev_h : prev_w;
                fprintf(g_gow3_log_file, "\n[WATCHDOG] trava HLE, %s (ms/s):", pass ? "segurada por" : "esperada por");
                bool used[HLE_SITE_COUNT] = {0};
                for (int top = 0; top < 8; top++) {
                    int best = -1;
                    for (int i = 0; i < HLE_SITE_COUNT; i++)
                        if (!used[i] && cur[i] > prev[i] && (best < 0 || cur[i] - prev[i] > cur[best] - prev[best])) best = i;
                    if (best < 0) break;
                    used[best] = true;
                    const double ms = armTicksToNs(cur[best] - prev[best]) / 1e6 / secs;
                    const char *name = best < X64_MAX_IMPORTS ? hle_import_name(best) : best == HLE_SITE_SCHED ? "escalonador" :
                                       best == HLE_SITE_RELOCK ? "retomada" : best == HLE_SITE_GPU ? "thread de GPU" : "outros";
                    fprintf(g_gow3_log_file, " %s=%.1f(%.0f/s)", name, ms, (count[best] - prev_c[best]) / secs);
                }
            }
            memcpy(prev_w, wait, sizeof(prev_w));
            memcpy(prev_h, hold, sizeof(prev_h));
            memcpy(prev_c, count, sizeof(prev_c));
            prev_t = tick_now;
            /* read without the lock: statistics, and the watchdog never waits on game locks */
            const uint64_t near_bytes = s_near_bytes, near_blocks = s_near_blocks;
            fprintf(g_gow3_log_file, "\n[WATCHDOG] regiao proxima: %llu MB em %llu blocos (sem lugar %llu vezes); LUT de cor: %llu refeitas, %llu mantidas",
                    (unsigned long long)(near_bytes >> 20), (unsigned long long)near_blocks, (unsigned long long)s_near_full,
                    (unsigned long long)g_lattice_fills, (unsigned long long)g_lattice_kept);
        }
        {
            static char prios[1536];
            if (hle_thread_prio_report(prios, sizeof(prios)))
                fprintf(g_gow3_log_file, "\n[WATCHDOG] prioridades:%s", prios);
        }
        fprintf(g_gow3_log_file, "\n[WATCHDOG] heaps (0x4762f0 -> +0x18):");
        uint64_t h = *(uint64_t*)(ctx->image_base + 0x4762f0ULL);
        for (int i = 0; i < 12 && h >= 0x10000; i++) {
            fprintf(g_gow3_log_file, " %p[magic=0x%x lo=0x%llx hi=0x%llx]", (void*)h, *(uint32_t*)h,
                    (unsigned long long)*(uint64_t*)(h + 0x20), (unsigned long long)*(uint64_t*)(h + 0x30));
            h = *(uint64_t*)(h + 0x18);
        }
        fprintf(g_gow3_log_file, "\n");
        gow3_log_flush();
        fsdevCommitDevice("sdmc");
    }
}

/* Host -> guest call: pushes a sentinel return address and runs the function at `rva` to completion */
uint64_t x64_call(X64Ctx *ctx, uint64_t rva) {
    if (!s_watchdog_ctx) s_watchdog_ctx = ctx; /* crash reports need the context from the first call */
    ctx->rsp = (ctx->rsp - 8) & ~(uint64_t)15;
    ctx->rsp -= 8;
    *(uint64_t*)ctx->rsp = 0xDEADBEEFULL;
    x64_dispatch(ctx, ctx->image_base + rva);
    return ctx->rax;
}

X64Ctx *x64_current_ctx(void) {
    X64Ctx *c = hle_thread_current_ctx();
    return c ? c : s_watchdog_ctx;
}

uint64_t x64_rva_hist(int i) {
    const X64Ctx *c = x64_current_ctx();
    return c ? c->rva_hist[(c->preempt_tick + 1 + (uint32_t)i) & 31] : 0;
}

/* Sampling profiler: every 10 ms, for each host thread, which guest thread it runs and its
 * PC (the host thread is paused for the sample). A report every 30 s; map the PCs with
 * aarch64-none-elf-addr2line -f -e gow3_switch.elf. */
#define PROF_SLOTS 4096
#define PROF_NAMES 48
static Thread s_prof_thread;

void gow3_status_write(const char *text, size_t len); /* crash_handler.c */

/* sdmc:/switch/gow3/status.txt, rewritten every second: what each host core and the GPU were
 * doing when the process ended without leaving anything in the log */
static void write_status(uint64_t seconds, const char *const *names, const uint64_t *pcs) {
    static char text[2048];
    u64 mem_total = 0, mem_used = 0;
    svcGetInfo(&mem_total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    char gpu_line[160];
    gpu_status(gpu_line, sizeof(gpu_line));
    int n = snprintf(text, sizeof(text),
                     "t=%llus flips=%llu memoria %llu/%llu MB, sob demanda %llu MB (%llu faltas)\n%s\n",
                     (unsigned long long)seconds, (unsigned long long)gnm_stats()->flips,
                     (unsigned long long)(mem_used >> 20), (unsigned long long)(mem_total >> 20),
                     (unsigned long long)lazy_mem_committed_mb(), (unsigned long long)lazy_mem_faults(), gpu_line);
    for (int hi = 0; hi < hle_host_count() && n > 0 && n < (int)sizeof(text) - 128; hi++)
        n += snprintf(text + n, sizeof(text) - n, "nucleo %d: %s pc_elf=0x%llx\n", hi, names[hi] ? names[hi] : "(ocioso)",
                      (unsigned long long)pcs[hi]);
    if (n > 0 && n < (int)sizeof(text) - 400) {
        n += snprintf(text + n, sizeof(text) - n, "ultimos RVAs:");
        for (int i = 16; i < 32; i++)
            n += snprintf(text + n, sizeof(text) - n, " 0x%llx",
                          (unsigned long long)x64_rva_hist(i));
        text[n++] = '\n';
    }
    if (n > 0 && n <= (int)sizeof(text)) gow3_status_write(text, (size_t)n);
}

/* Samples standing in svcArbitrateLock (a host mutex taken by someone else: 13.8% of all samples in
 * the crowded fights, log 208, against ~2.5% measured on the HLE lock): who wanted the lock, as the
 * return addresses up the frame chain, written to sdmc:/switch/gow3/perfil_travas.txt */
#define LOCK_SLOTS 512
static uint64_t s_lock_site[LOCK_SLOTS][4], s_lock_hits[LOCK_SLOTS];
static uint8_t s_lock_who[LOCK_SLOTS];
static void lock_sample(const ThreadContext *tc, uint64_t text_base, int ni) {
    uint64_t ret[4] = {tc->lr ? tc->lr - text_base : 0, 0, 0, 0};
    uint64_t fp = tc->fp;
    const uint64_t sp = tc->sp;
    for (int i = 1; i < 4; i++) {
        if (fp < sp || fp >= sp + (2u << 20) || (fp & 7)) break;
        const uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0], lr = ((const uint64_t *)(uintptr_t)fp)[1];
        ret[i] = lr > text_base ? lr - text_base : 0;
        if (next <= fp) break;
        fp = next;
    }
    const uint64_t key = ret[0] ^ ret[1] << 16 ^ ret[2] << 32 ^ ret[3] << 48 ^ (uint64_t)ni << 60;
    for (uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 55), k = 0; k < LOCK_SLOTS; k++, h = (h + 1) & (LOCK_SLOTS - 1)) {
        if (s_lock_hits[h] && !memcmp(s_lock_site[h], ret, sizeof(ret)) && s_lock_who[h] == ni) { s_lock_hits[h]++; return; }
        if (!s_lock_hits[h]) { memcpy(s_lock_site[h], ret, sizeof(ret)); s_lock_who[h] = (uint8_t)ni; s_lock_hits[h] = 1; return; }
    }
}

/* Core load (session 218): one small thread per core reads that core's idle ticks (the kernel gives
 * them only to a thread running on that core); every 10 s the profiler turns them, and the CPU time
 * of our host threads, into a "[NUCLEOS]" line in the log and in live.txt */
#define CORE_SLOTS 4 /* core 3 measured when the process has it (A181) */
static Thread s_idle_thread[CORE_SLOTS];
static volatile uint64_t s_core_idle[CORE_SLOTS];
static volatile int s_core_idle_ok[CORE_SLOTS];
uint32_t gpu_thread_handle(void);          /* gpu_gl.c */
uint32_t hle_ajm_thread_handle(void);      /* hle_thread.c (A288) */
int hle_ajm_thread_busy(void);
uint32_t gow3_dk_worker_handle(int which); /* gow3_render_dk.cpp: 0 translation, 1 UAM compile */

static void core_idle_main(void *arg) {
    const int core = (int)(uintptr_t)arg;
    for (;;) {
        u64 v = 0;
        if (R_SUCCEEDED(svcGetInfo(&v, InfoType_IdleTickCount, INVALID_HANDLE, (u64)core))) {
            s_core_idle[core] = v;
            s_core_idle_ok[core] = 1;
        }
        svcSleepThread(100000000ULL);
    }
}

static uint64_t thread_ticks(uint32_t handle) {
    u64 v = 0;
    if (!handle) return 0;
    if (R_FAILED(svcGetInfo(&v, InfoType_ThreadTickCount, handle, UINT64_MAX)) &&
        R_FAILED(svcGetInfo(&v, InfoType_ThreadTickCountDeprecated, handle, UINT64_MAX)))
        return 0;
    return v;
}

static void core_report(void) {
    enum { SLOTS = 9 };
    static const char *const names[SLOTS] = {"jogo h0", "jogo h1", "jogo h2", "gpu", "traducao", "compilacao", "perfil", "watchdog", "jogo h3"};
    static uint64_t last_tick, last_idle[CORE_SLOTS], last_t[SLOTS];
    static uint32_t last_h[SLOTS];
    uint32_t handles[SLOTS] = {0};
    for (int hi = 0; hi < 3 && hi < hle_host_count(); hi++) handles[hi] = hle_host_handle(hi);
    handles[3] = gpu_thread_handle();
    handles[4] = gow3_dk_worker_handle(0);
    handles[5] = gow3_dk_worker_handle(1);
    handles[6] = s_prof_thread.handle;
    handles[7] = s_watchdog_thread.handle;
    if (hle_host_count() > 3) handles[8] = hle_host_handle(3);
    uint64_t t[SLOTS], idle[CORE_SLOTS];
    for (int i = 0; i < SLOTS; i++) t[i] = thread_ticks(handles[i]);
    for (int c = 0; c < CORE_SLOTS; c++) idle[c] = s_core_idle[c];
    const uint64_t now = armGetSystemTick();
    if (last_tick && now > last_tick) {
        const double span = (double)(now - last_tick);
        char line[640];
        double busy_sum = 0, known = 0;
        int n = snprintf(line, sizeof(line), "[NUCLEOS] %.1f s: ocupados", span / (double)armGetSystemTickFreq());
        for (int c = 0; c < CORE_SLOTS && n > 0 && n < (int)sizeof(line); c++) {
            if (!(four_core_mask() >> c & 1)) continue;
            if (!s_core_idle_ok[c] || idle[c] < last_idle[c]) {
                n += snprintf(line + n, sizeof(line) - n, " n%d ?", c);
                continue;
            }
            const double busy = 100.0 * (1.0 - (double)(idle[c] - last_idle[c]) / span);
            busy_sum += busy;
            n += snprintf(line + n, sizeof(line) - n, " n%d %.0f%%", c, busy);
        }
        if (n > 0 && n < (int)sizeof(line)) n += snprintf(line + n, sizeof(line) - n, "; threads (%% de um nucleo):");
        for (int i = 0; i < SLOTS && n > 0 && n < (int)sizeof(line); i++) {
            if (!handles[i] || handles[i] != last_h[i] || t[i] < last_t[i]) continue;
            const double p = 100.0 * (double)(t[i] - last_t[i]) / span;
            known += p;
            n += snprintf(line + n, sizeof(line) - n, " %s %.0f%%", names[i], p);
        }
        if (n > 0 && n < (int)sizeof(line)) snprintf(line + n, sizeof(line) - n, "; resto %.0f%%", busy_sum - known);
        if (g_gow3_log_file) fprintf(g_gow3_log_file, "%s\n", line);
        gpu_live_note("", line);
    }
    last_tick = now;
    for (int c = 0; c < CORE_SLOTS; c++) last_idle[c] = idle[c];
    for (int i = 0; i < SLOTS; i++) last_t[i] = t[i], last_h[i] = handles[i];
}

/* GPU thread stacks (session 218): every sample of the GPU thread with its PC, LR and the next 3
 * return addresses up the frame chain, counted per stack in sdmc:/switch/gow3/perfil_gpu_pilhas.txt
 * (who calls malloc, the mutexes, the hash tables) */
#define GPU_STACK_SLOTS 2048
static uint64_t s_gpu_stack[GPU_STACK_SLOTS][5], s_gpu_stack_hits[GPU_STACK_SLOTS];
static void gpu_stack_sample(const ThreadContext *tc, uint64_t text_base) {
    uint64_t st[5] = {tc->pc.x - text_base, tc->lr ? tc->lr - text_base : 0, 0, 0, 0};
    uint64_t fp = tc->fp;
    const uint64_t sp = tc->sp;
    for (int i = 2; i < 5; i++) {
        if (fp < sp || fp >= sp + (4u << 20) || (fp & 7)) break;
        const uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0], lr = ((const uint64_t *)(uintptr_t)fp)[1];
        st[i] = lr > text_base ? lr - text_base : 0;
        if (next <= fp) break;
        fp = next;
    }
    const uint64_t key = st[0] ^ st[1] << 13 ^ st[2] << 26 ^ st[3] << 39 ^ st[4] << 52;
    for (uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 53), k = 0; k < GPU_STACK_SLOTS; k++, h = (h + 1) & (GPU_STACK_SLOTS - 1)) {
        if (s_gpu_stack_hits[h] && !memcmp(s_gpu_stack[h], st, sizeof(st))) { s_gpu_stack_hits[h]++; return; }
        if (!s_gpu_stack_hits[h]) { memcpy(s_gpu_stack[h], st, sizeof(st)); s_gpu_stack_hits[h] = 1; return; }
    }
}

/* A260: the stages of the game's frame. scripts/frame_stages.py puts gow3_stage(call site, target) before every call
 * of the frame loop f_0x1ea670 (and gow3_stage(1, 0) at its returns: the time outside it until the next frame). Each
 * stage's wall time, and of it main's time off its host (hle_thread.c: blocked until made ready, ready until a host
 * took it back) and waiting for the HLE lock; every 300 frames to the log ([ETAPAS]). Main thread only. */
#define STAGE_MAX 128
static struct { uint32_t site, target; uint64_t wall, blocked, ready, lock; } s_stage[STAGE_MAX];
static int s_stage_count, s_stage_cur = -1;
static uint64_t s_stage_since, s_stage_frames;
#define STAGE_SITES 64
static uint64_t s_stage_site_blocked[STAGE_SITES][2]; /* {site + 1, ticks} by what main was blocked in */
static void stage_report(void) {
    if (!g_gow3_log_file || !s_stage_frames) return;
    const double n = (double)s_stage_frames;
    const double ms = 1000.0 / 19200000.0 / n; /* ticks -> ms per frame */
    uint64_t wall = 0, blocked = 0, ready = 0, lock = 0;
    for (int i = 0; i < s_stage_count; i++) wall += s_stage[i].wall, blocked += s_stage[i].blocked, ready += s_stage[i].ready, lock += s_stage[i].lock;
    fprintf(g_gow3_log_file, "[ETAPAS] %.0f quadros: %.1f ms/quadro; main rodando %.1f, bloqueado %.1f, pronto sem host %.1f, na trava HLE %.1f\n", n,
            wall * ms, (wall - blocked - ready - lock) * ms, blocked * ms, ready * ms, lock * ms);
    fprintf(g_gow3_log_file, "[ETAPAS] chamada->alvo parede (bloqueado/pronto/trava) ms:");
    uint8_t listed[STAGE_MAX] = {0};
    for (int top = 0; top < 24; top++) {
        int best = -1;
        for (int i = 0; i < s_stage_count; i++)
            if (!listed[i] && s_stage[i].wall && (best < 0 || s_stage[i].wall > s_stage[best].wall)) best = i;
        if (best < 0 || s_stage[best].wall * ms < 0.05) break;
        listed[best] = 1;
        fprintf(g_gow3_log_file, " 0x%x->0x%x %.2f (%.2f/%.2f/%.2f)", s_stage[best].site, s_stage[best].target, s_stage[best].wall * ms,
                s_stage[best].blocked * ms, s_stage[best].ready * ms, s_stage[best].lock * ms);
    }
    fprintf(g_gow3_log_file, "\n[ETAPAS] main bloqueado em (ms/quadro):");
    for (int top = 0; top < 8; top++) {
        int best = -1;
        for (int i = 0; i < STAGE_SITES; i++)
            if (s_stage_site_blocked[i][0] && s_stage_site_blocked[i][1] && (best < 0 || s_stage_site_blocked[i][1] > s_stage_site_blocked[best][1])) best = i;
        if (best < 0) break;
        const uint32_t site = (uint32_t)s_stage_site_blocked[best][0] - 1;
        fprintf(g_gow3_log_file, " %s %.2f", site < X64_MAX_IMPORTS ? hle_import_name(site) : site == HLE_SITE_SCHED ? "escalonador" : "outros",
                s_stage_site_blocked[best][1] * ms);
        s_stage_site_blocked[best][1] = 0;
    }
    fprintf(g_gow3_log_file, "\n");
    for (int i = 0; i < s_stage_count; i++) s_stage[i].wall = s_stage[i].blocked = s_stage[i].ready = s_stage[i].lock = 0;
    memset(s_stage_site_blocked, 0, sizeof(s_stage_site_blocked));
    s_stage_frames = 0;
}
void gow3_stage(uint32_t site, uint64_t target) {
    const uint64_t now = armGetSystemTick();
    if (s_stage_cur >= 0) s_stage[s_stage_cur].wall += now - s_stage_since;
    s_stage_since = now;
    const X64Ctx *ctx = x64_current_ctx();
    if (ctx && target >= ctx->image_base) target -= ctx->image_base;
    int i = 0;
    while (i < s_stage_count && (s_stage[i].site != site || s_stage[i].target != (uint32_t)target)) i++;
    if (i == s_stage_count) {
        if (s_stage_count == STAGE_MAX) { s_stage_cur = -1; return; }
        s_stage[i].site = site, s_stage[i].target = (uint32_t)target;
        s_stage_count++;
    }
    s_stage_cur = i;
    if (site == 0x1ea67d && ++s_stage_frames == 300) stage_report(); /* the frame loop's first call */
}
void gow3_stage_offcpu(uint64_t blocked, uint64_t ready, uint32_t site) {
    if (s_stage_cur < 0) return;
    s_stage[s_stage_cur].blocked += blocked;
    s_stage[s_stage_cur].ready += ready;
    for (int i = 0; i < STAGE_SITES; i++) {
        if (!s_stage_site_blocked[i][0]) s_stage_site_blocked[i][0] = site + 1ull;
        if (s_stage_site_blocked[i][0] == site + 1ull) { s_stage_site_blocked[i][1] += blocked; break; }
    }
}
void gow3_stage_lock(uint64_t ticks) {
    if (s_stage_cur >= 0) s_stage[s_stage_cur].lock += ticks;
}

/* main's stacks (A198): PC, LR and 6 return addresses up its frame chain on its host stack, counted per stack in
 * sdmc:/switch/gow3/perfil_main_pilhas.txt (the serial part of the frame: what main's own time goes to). A260: 14 */
#define MAIN_STACK_SLOTS 4096
#define MAIN_STACK_DEPTH 16
static uint64_t s_main_stack[MAIN_STACK_SLOTS][MAIN_STACK_DEPTH], s_main_stack_hits[MAIN_STACK_SLOTS];
static void main_stack_sample(const ThreadContext *tc, uint64_t text_base, uintptr_t lo, uintptr_t hi) {
    uint64_t st[MAIN_STACK_DEPTH] = {tc->pc.x - text_base, tc->lr > text_base ? tc->lr - text_base : 0};
    uint64_t fp = tc->fp;
    for (int i = 2; i < MAIN_STACK_DEPTH; i++) {
        if (fp < lo || fp + 16 > hi || (fp & 7)) break;
        const uint64_t next = ((const uint64_t *)(uintptr_t)fp)[0], lr = ((const uint64_t *)(uintptr_t)fp)[1];
        st[i] = lr > text_base ? lr - text_base : 0;
        if (next <= fp) break;
        fp = next;
    }
    uint64_t key = 0;
    for (int i = 0; i < MAIN_STACK_DEPTH; i++) key = (key ^ st[i]) * 0x100000001B3ULL;
    for (uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 52), k = 0; k < MAIN_STACK_SLOTS; k++, h = (h + 1) & (MAIN_STACK_SLOTS - 1)) {
        if (s_main_stack_hits[h] && !memcmp(s_main_stack[h], st, sizeof(st))) { s_main_stack_hits[h]++; return; }
        if (!s_main_stack_hits[h]) { memcpy(s_main_stack[h], st, sizeof(st)); s_main_stack_hits[h] = 1; return; }
    }
}
extern void cheat_tick(void); /* cheat.c (A198) */

static void x64_profiler_main(void *arg) {
    (void)arg;
    static uint64_t rva[PROF_SLOTS], hits[PROF_SLOTS];
    static uint8_t who[PROF_SLOTS]; /* index in names */
    unsigned window = 0;
    static const char *names[PROF_NAMES];
    static uint64_t name_hits[PROF_NAMES];
    uint64_t total = 0, idle = 0, start = armGetSystemTick(), boot = start, last_status = start, last_cores = start;
    static const char *host_names[8];
    static uint64_t host_pcs[8];
    MemoryInfo mi = {0};
    u32 pi;
    uint64_t text_base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&x64_profiler_main)) ? mi.addr : 0;
    for (;;) {
        svcSleepThread(10000000ULL); /* 100 Hz: each sample pauses every guest core for a moment */
        cheat_tick(); /* the values held (live_cmd "trava") */
        /* one sample per host thread: the guest thread it runs and its PC */
        for (int hi = 0; hi < hle_host_count(); hi++) {
            total++;
            const char *n = hle_host_thread_name(hi);
            if (hi < 8) { host_names[hi] = n; host_pcs[hi] = 0; }
            if (!n) { idle++; continue; }
            int ni = PROF_NAMES - 1;
            for (int i = 0; i < PROF_NAMES; i++) {
                if (names[i] == n || !names[i]) { names[i] = n; name_hits[i]++; ni = i; break; }
            }
            Handle th = hle_host_handle(hi);
            ThreadContext tc;
            uint64_t r = 0;
            if (th && R_SUCCEEDED(svcSetThreadActivity(th, ThreadActivity_Paused))) {
                if (R_SUCCEEDED(svcGetThreadContext3(&tc, th))) {
                    r = tc.pc.x - text_base;
                    /* the stack is read while the thread is still paused */
                    if (tc.pc.x - (uintptr_t)&svcArbitrateLock < 0x20) lock_sample(&tc, text_base, ni);
                    /* the bounds of the stack it runs on: main is the first guest thread and runs on its host's own
                     * stack, not a coroutine's (A200: the coroutine bounds missed ~99% of the samples) */
                    if (!strcmp(n, "main")) {
                        MemoryInfo smi = {0};
                        u32 spi;
                        if (R_SUCCEEDED(svcQueryMemory(&smi, &spi, tc.sp)) && (smi.perm & Perm_R))
                            main_stack_sample(&tc, text_base, smi.addr, smi.addr + smi.size);
                    }
                }
                svcSetThreadActivity(th, ThreadActivity_Runnable);
            }
            if (!r) continue;
            if (hi < 8) host_pcs[hi] = r;
            for (uint32_t h = (uint32_t)(((r ^ (uint64_t)ni << 40) * 0x9E3779B97F4A7C15ULL) >> 52), k = 0; k < PROF_SLOTS; k++, h = (h + 1) & (PROF_SLOTS - 1)) {
                if (hits[h] && rva[h] == r && who[h] == ni) { hits[h]++; break; }
                if (!hits[h]) { rva[h] = r; who[h] = (uint8_t)ni; hits[h] = 1; break; }
            }
        }
        /* the GPU thread too (session 218: what its ~50 ms of recording a frame go to), in the PC
         * histogram under "thread_gpu", outside the totals of the [PERFIL] line */
        {
            static const char gpu_name[] = "thread_gpu";
            const Handle th = gpu_thread_handle();
            int ni = -1;
            for (int i = 0; th && i < PROF_NAMES; i++) {
                if (names[i] == gpu_name || !names[i]) { names[i] = gpu_name; ni = i; break; }
            }
            ThreadContext tc;
            uint64_t r = 0;
            if (ni >= 0 && R_SUCCEEDED(svcSetThreadActivity(th, ThreadActivity_Paused))) {
                if (R_SUCCEEDED(svcGetThreadContext3(&tc, th))) {
                    r = tc.pc.x - text_base;
                    gpu_stack_sample(&tc, text_base); /* the stack read while the thread is paused */
                }
                svcSetThreadActivity(th, ThreadActivity_Runnable);
            }
            for (uint32_t h = (uint32_t)(((r ^ (uint64_t)ni << 40) * 0x9E3779B97F4A7C15ULL) >> 52), k = 0; r && k < PROF_SLOTS; k++, h = (h + 1) & (PROF_SLOTS - 1)) {
                if (hits[h] && rva[h] == r && who[h] == ni) { hits[h]++; break; }
                if (!hits[h]) { rva[h] = r; who[h] = (uint8_t)ni; hits[h] = 1; break; }
            }
        }
        /* A288: the audio decoder's queue thread (hle_thread.c, core 1 above the GPU thread since A266) under "thread_ajm",
         * only while it decodes (waiting on its condvar it is no sample) */
        {
            static const char ajm_name[] = "thread_ajm";
            const Handle th = hle_ajm_thread_handle();
            int ni = -1;
            for (int i = 0; th && i < PROF_NAMES; i++) {
                if (names[i] == ajm_name || !names[i]) { names[i] = ajm_name; ni = i; break; }
            }
            ThreadContext tc;
            uint64_t r = 0;
            if (ni >= 0 && hle_ajm_thread_busy() && R_SUCCEEDED(svcSetThreadActivity(th, ThreadActivity_Paused))) {
                if (R_SUCCEEDED(svcGetThreadContext3(&tc, th))) r = tc.pc.x - text_base;
                svcSetThreadActivity(th, ThreadActivity_Runnable);
            }
            for (uint32_t h = (uint32_t)(((r ^ (uint64_t)ni << 40) * 0x9E3779B97F4A7C15ULL) >> 52), k = 0; r && k < PROF_SLOTS; k++, h = (h + 1) & (PROF_SLOTS - 1)) {
                if (hits[h] && rva[h] == r && who[h] == ni) { hits[h]++; break; }
                if (!hits[h]) { rva[h] = r; who[h] = (uint8_t)ni; hits[h] = 1; break; }
            }
        }
        if (armTicksToNs(armGetSystemTick() - last_status) >= 1000000000ULL) {
            last_status = armGetSystemTick();
            write_status(armTicksToNs(last_status - boot) / 1000000000ULL, host_names, host_pcs);
        }
        if (armTicksToNs(armGetSystemTick() - last_cores) >= 10000000000ULL) {
            last_cores = armGetSystemTick();
            core_report();
        }
        if (armTicksToNs(armGetSystemTick() - start) < 30000000000ULL || !g_gow3_log_file || !total) continue;
        {
            /* also in live.txt (session 218) */
            char pl[1024];
            int n = snprintf(pl, sizeof(pl), "[PERFIL] %llu amostras em %d nucleo(s), ocioso %llu%%; threads:", (unsigned long long)total,
                             hle_host_count(), (unsigned long long)(idle * 100 / total));
            for (int i = 0; i < PROF_NAMES && names[i] && n > 0 && n < (int)sizeof(pl); i++)
                if (name_hits[i] * 100 >= total)
                    n += snprintf(pl + n, sizeof(pl) - n, " %s=%llu%%", names[i], (unsigned long long)(name_hits[i] * 100 / total));
            fprintf(g_gow3_log_file, "%s", pl);
            gpu_live_note("", pl);
        }
        /* every sampled PC with its guest thread, for addr2line offline (tools/perfil_funcoes.py) */
        FILE *pf = fopen("sdmc:/switch/gow3/perfil.txt", window ? "a" : "w");
        if (pf) {
            fprintf(pf, "janela %u amostras %llu ocioso %llu\n", window, (unsigned long long)total, (unsigned long long)idle);
            for (int i = 0; i < PROF_SLOTS; i++)
                if (hits[i]) fprintf(pf, "%s 0x%llx %llu\n", names[who[i]] ? names[who[i]] : "?", (unsigned long long)rva[i], (unsigned long long)hits[i]);
            fclose(pf);
        }
        FILE *lf = fopen("sdmc:/switch/gow3/perfil_travas.txt", window ? "a" : "w");
        if (lf) {
            fprintf(lf, "janela %u amostras %llu\n", window, (unsigned long long)total);
            for (int i = 0; i < LOCK_SLOTS; i++)
                if (s_lock_hits[i])
                    fprintf(lf, "%s %llu 0x%llx 0x%llx 0x%llx 0x%llx\n", names[s_lock_who[i]] ? names[s_lock_who[i]] : "?",
                            (unsigned long long)s_lock_hits[i], (unsigned long long)s_lock_site[i][0], (unsigned long long)s_lock_site[i][1],
                            (unsigned long long)s_lock_site[i][2], (unsigned long long)s_lock_site[i][3]);
            fclose(lf);
        }
        memset(s_lock_hits, 0, sizeof(s_lock_hits));
        FILE *gf = fopen("sdmc:/switch/gow3/perfil_gpu_pilhas.txt", window ? "a" : "w");
        if (gf) {
            fprintf(gf, "janela %u\n", window);
            for (int i = 0; i < GPU_STACK_SLOTS; i++)
                if (s_gpu_stack_hits[i])
                    fprintf(gf, "%llu 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n", (unsigned long long)s_gpu_stack_hits[i],
                            (unsigned long long)s_gpu_stack[i][0], (unsigned long long)s_gpu_stack[i][1], (unsigned long long)s_gpu_stack[i][2],
                            (unsigned long long)s_gpu_stack[i][3], (unsigned long long)s_gpu_stack[i][4]);
            fclose(gf);
        }
        memset(s_gpu_stack_hits, 0, sizeof(s_gpu_stack_hits));
        FILE *mf = fopen("sdmc:/switch/gow3/perfil_main_pilhas.txt", window ? "a" : "w");
        if (mf) {
            fprintf(mf, "janela %u\n", window);
            for (int i = 0; i < MAIN_STACK_SLOTS; i++) {
                if (!s_main_stack_hits[i]) continue;
                fprintf(mf, "%llu", (unsigned long long)s_main_stack_hits[i]);
                for (int d = 0; d < MAIN_STACK_DEPTH; d++) fprintf(mf, " 0x%llx", (unsigned long long)s_main_stack[i][d]);
                fprintf(mf, "\n");
            }
            fclose(mf);
        }
        memset(s_main_stack_hits, 0, sizeof(s_main_stack_hits));
        window++;
        fprintf(g_gow3_log_file, "\n[PERFIL] pc_elf (todos os nucleos):");
        for (int top = 0; top < 64; top++) {
            int best = -1;
            for (int i = 0; i < PROF_SLOTS; i++) if (hits[i] && (best < 0 || hits[i] > hits[best])) best = i;
            if (best < 0) break;
            fprintf(g_gow3_log_file, " 0x%llx=%llu.%llu%%", (unsigned long long)rva[best],
                    (unsigned long long)(hits[best] * 100 / total), (unsigned long long)(hits[best] * 1000 / total % 10));
            hits[best] = 0;
        }
        fprintf(g_gow3_log_file, "\n");
        gow3_log_flush();
        memset(hits, 0, sizeof(hits));
        memset(names, 0, sizeof(names));
        memset(name_hits, 0, sizeof(name_hits));
        total = idle = 0;
        start = armGetSystemTick();
    }
}

void x64_watchdog_start(X64Ctx *ctx) {
    {
        FILE *f;
        if ((f = fopen("sdmc:/switch/gow3/gfx_com_sombras", "r"))) { g_gfx_shadows = 1; fclose(f); }
        if ((f = fopen("sdmc:/switch/gow3/gfx_com_motion_blur", "r"))) { g_gfx_motion_blur = 1; fclose(f); }
        if ((f = fopen("sdmc:/switch/gow3/motor_passo_max", "r"))) {
            int max = 0;
            if (fscanf(f, "%d", &max) == 1 && max >= 1 && max <= 4) g_engine_step[0] = 100.0f * max, g_engine_step[1] = (float)max;
            fclose(f);
        }
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[INFO] graficos: sombras %s, motion blur %s; passo maximo do motor %.0f quadros\n",
                    g_gfx_shadows ? "ligadas" : "desligadas", g_gfx_motion_blur ? "ligado" : "desligado", g_engine_step[1]);
    }
    if (R_SUCCEEDED(threadCreate(&s_prof_thread, x64_profiler_main, NULL, NULL, 0x4000, 0x2B, four_core_background(2))))
        threadStart(&s_prof_thread);
    if (g_gow3_log_file)
        fprintf(g_gow3_log_file, "[NUCLEOS] processo com nucleos 0x%llx; threads de fundo no nucleo %d; %s\n",
                (unsigned long long)four_core_mask(), four_core_background(-1), four_core_status());
    for (int c = 0; c < CORE_SLOTS; c++) {
        if (!(four_core_mask() >> c & 1)) continue;
        const Result rc = threadCreate(&s_idle_thread[c], core_idle_main, (void *)(uintptr_t)c, NULL, 0x2000, 0x24, c);
        if (R_FAILED(rc) || R_FAILED(threadStart(&s_idle_thread[c]))) {
            if (g_gow3_log_file) fprintf(g_gow3_log_file, "[NUCLEOS] falha ao criar o leitor do nucleo %d (0x%x)\n", c, rc);
        }
    }
    s_watchdog_ctx = ctx;
    {
        FILE *f = fopen("sdmc:/switch/gow3/lazy_mem_off", "r");
        s_no_lazy = f != NULL;
        if (f) fclose(f);
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[MEM] build %s %s; memoria direta sob demanda %s\n", __DATE__, __TIME__,
                    s_no_lazy ? "DESLIGADA (lazy_mem_off)" : "ligada");
    }
    if (R_SUCCEEDED(threadCreate(&s_watchdog_thread, x64_watchdog_main, NULL, NULL, 0x4000, 0x2C, four_core_background(1))))
        threadStart(&s_watchdog_thread);
}
#else
void x64_watchdog_start(X64Ctx *ctx) { (void)ctx; }
#endif

/* Guest allocations come from the host heap. Every block carries a 32-byte header just below the
 * user pointer so free/realloc can reject pointers that were not handed out here. */
#define GUEST_ALLOC_MAGIC 0x6775657374616c6cULL /* "guestall" */

typedef struct {
    uint64_t size;
    uint64_t raw;
    uint64_t pad;
    uint64_t magic;
} GuestAllocHeader;


/* switch/gpulib/shim/gow3_guest_blocks.cpp: the live blocks, for the renderer's pointer windows */
void gow3_guest_block_add(uint64_t start, uint64_t size);
void gow3_guest_block_remove(uint64_t start);

/* Blocks in the near region (lazy_mem.c: right after the engine's arena, so the engine's 32-bit
 * relative pointers to them never wrap): first fit over an address-sorted free list. A block's
 * header keeps raw = its start | 1 and pad = its length. */
#define NEAR_MIN ((size_t)64 << 10)
#define NEAR_MAX_FREE 1024
static struct { uintptr_t at; size_t len; } s_near_free[NEAR_MAX_FREE];
static int s_near_free_count = -1; /* -1: the region does not exist (yet) */

/* Nothing but the list is touched under the lock: the block's own memory (its header, the zeroing)
 * may fault in a chunk on demand, and nothing is logged while it is held (log 206: the game froze
 * with every thread stopped, the watchdog included) */
static void *near_alloc(size_t size, size_t alignment) {
    bool first = false;
    uintptr_t first_base = 0;
    size_t first_len = 0;
    uintptr_t block_at = 0, block_stop = 0;
    mutexLock(&s_near_lock);
    if (s_near_free_count < 0 && lazy_mem_near_region(&first_base, &first_len)) {
        s_near_free[0].at = first_base, s_near_free[0].len = first_len, s_near_free_count = 1;
        first = true;
    }
    void *user = NULL;
    for (int i = 0; i < s_near_free_count && !user; i++) {
        const uintptr_t at = s_near_free[i].at, end = at + s_near_free[i].len;
        const uintptr_t u = (at + sizeof(GuestAllocHeader) + alignment - 1) & ~(uintptr_t)(alignment - 1);
        const uintptr_t stop = (u + size + 15) & ~(uintptr_t)15;
        if (stop > end) continue;
        block_at = at, block_stop = stop;
        if (stop == end) {
            memmove(&s_near_free[i], &s_near_free[i + 1], (size_t)(s_near_free_count - i - 1) * sizeof(s_near_free[0]));
            s_near_free_count--;
        } else {
            s_near_free[i].at = stop, s_near_free[i].len = end - stop;
        }
        s_near_bytes += stop - at;
        s_near_blocks++;
        user = (void *)u;
    }
    const bool report_full = !user && s_near_free_count >= 0 && s_near_full++ < 8;
    const uint64_t used_mb = s_near_bytes >> 20, used_blocks = s_near_blocks;
    mutexUnlock(&s_near_lock);
    if (first && g_gow3_log_file) fprintf(g_gow3_log_file, "[MEM] regiao proxima: %zu MB em %p\n", first_len >> 20, (void *)first_base);
    if (report_full && g_gow3_log_file)
        fprintf(g_gow3_log_file, "[MEM] regiao proxima sem lugar para %zu KB (usados %llu MB em %llu blocos): bloco do heap\n",
                size >> 10, (unsigned long long)used_mb, (unsigned long long)used_blocks);
    if (user) {
        GuestAllocHeader *h = (GuestAllocHeader *)((uintptr_t)user - sizeof(GuestAllocHeader));
        h->size = size;
        h->raw = (uint64_t)block_at | 1;
        h->pad = block_stop - block_at;
        h->magic = GUEST_ALLOC_MAGIC;
        memset(user, 0, size);
    }
    return user;
}

static void near_free(uintptr_t at, size_t len) {
    mutexLock(&s_near_lock);
    s_near_bytes -= len;
    s_near_blocks--;
    int i = 0;
    while (i < s_near_free_count && s_near_free[i].at < at) i++;
    const bool join_prev = i > 0 && s_near_free[i - 1].at + s_near_free[i - 1].len == at;
    const bool join_next = i < s_near_free_count && at + len == s_near_free[i].at;
    if (join_prev && join_next) {
        s_near_free[i - 1].len += len + s_near_free[i].len;
        memmove(&s_near_free[i], &s_near_free[i + 1], (size_t)(s_near_free_count - i - 1) * sizeof(s_near_free[0]));
        s_near_free_count--;
    } else if (join_prev) {
        s_near_free[i - 1].len += len;
    } else if (join_next) {
        s_near_free[i].at = at, s_near_free[i].len += len;
    } else if (s_near_free_count < NEAR_MAX_FREE) {
        memmove(&s_near_free[i + 1], &s_near_free[i], (size_t)(s_near_free_count - i) * sizeof(s_near_free[0]));
        s_near_free[i].at = at, s_near_free[i].len = len;
        s_near_free_count++;
    } /* else: the list is full, the space is lost */
    mutexUnlock(&s_near_lock);
}

void* guest_heap_alloc(size_t size, size_t alignment) {
    if (alignment < 16) alignment = 16;
    alignment = (size_t)1 << (64 - __builtin_clzll(alignment - 1)); /* round up to power of two */
    if (size == 0) size = 16;
    /* the engine's arenas (hundreds of MB, mostly untouched for a long while) on demand */
    if (size >= (128u << 20) && !s_no_lazy) {
        const size_t lead = alignment > 0x1000 ? alignment : 0x1000;
        uint8_t *base = (uint8_t *)lazy_mem_reserve(size + lead);
        if (base) {
            GuestAllocHeader *h = (GuestAllocHeader *)(base + lead - sizeof(GuestAllocHeader));
            lazy_mem_commit_range(h, sizeof(*h));
            h->size = size;
            h->raw = 0; /* on demand: never released */
            h->magic = GUEST_ALLOC_MAGIC;
            s_guest_alloc_live_bytes += size;
            gow3_guest_block_add((uint64_t)(uintptr_t)(base + lead), size);
            return base + lead; /* reads as zero until written */
        }
    }
    /* the larger blocks next to the engine's arena (near_alloc): pointers to them never wrap */
    if (size >= NEAR_MIN && !s_no_lazy) {
        void *near = near_alloc(size, alignment);
        if (near) {
            s_guest_alloc_live_bytes += size;
            gow3_guest_block_add((uint64_t)(uintptr_t)near, size);
            return near;
        }
    }
    uint8_t *raw = (uint8_t*)malloc(size + alignment + sizeof(GuestAllocHeader));
    if (!raw) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[ALLOC] falha ao alocar %zu bytes (align %zu, vivos %llu MB)\n",
                    size, alignment, (unsigned long long)(s_guest_alloc_live_bytes >> 20));
            gow3_log_flush();
        }
        return NULL;
    }
    uintptr_t user = ((uintptr_t)raw + sizeof(GuestAllocHeader) + alignment - 1) & ~(uintptr_t)(alignment - 1);
    GuestAllocHeader *h = (GuestAllocHeader*)(user - sizeof(GuestAllocHeader));
    h->size = size;
    h->raw = (uint64_t)(uintptr_t)raw;
    h->magic = GUEST_ALLOC_MAGIC;
    memset((void*)user, 0, size);
    s_guest_alloc_live_bytes += size;
    s_guest_alloc_heap_bytes += size;
    gow3_guest_block_add((uint64_t)user, size);
    return (void*)user;
}

static GuestAllocHeader *guest_alloc_header(void *ptr) {
    if (!ptr || ((uintptr_t)ptr & 15)) return NULL;
    GuestAllocHeader *h = (GuestAllocHeader*)((uintptr_t)ptr - sizeof(GuestAllocHeader));
    return h->magic == GUEST_ALLOC_MAGIC ? h : NULL;
}

void guest_heap_free(void *ptr) {
    GuestAllocHeader *h = guest_alloc_header(ptr);
    if (!h) return; /* not ours (image data, engine heap, NULL): ignore like before */
    h->magic = 0;
    s_guest_alloc_live_bytes -= h->size;
    if (h->raw & 1) {
        gow3_guest_block_remove((uint64_t)(uintptr_t)ptr);
        near_free((uintptr_t)(h->raw & ~1ull), (size_t)h->pad);
    } else if (h->raw) {
        gow3_guest_block_remove((uint64_t)(uintptr_t)ptr);
        s_guest_alloc_heap_bytes -= h->size;
        free((void*)(uintptr_t)h->raw); /* raw 0: reserved on demand, kept (and kept recorded) */
    }
}

void* guest_heap_realloc(void *ptr, size_t size) {
    if (!ptr) return guest_heap_alloc(size, 16);
    GuestAllocHeader *h = guest_alloc_header(ptr);
    void *n = guest_heap_alloc(size, 16);
    if (n && h) memcpy(n, ptr, h->size < size ? h->size : size);
    guest_heap_free(ptr);
    return n;
}

size_t guest_heap_usable_size(void *ptr) {
    GuestAllocHeader *h = guest_alloc_header(ptr);
    return h ? h->size : 0;
}

void* gow3_heap_alloc_block(size_t sz, size_t align) {
    if (align < 16) align = 16;
    if (sz == 0) sz = 16;
    /* GOW3 expects:
       units = ((sz + 7) >> 3) + 2;
       header at *(uint64_t*)(user_ptr - 8) = 0x8000000000000000ULL | (units & 0x7fffffffULL);
       Heap::GetAllocSize (0x18e020) computes: (units - rcx) * 8 - 16 >= sz.
    */
    size_t units = ((sz + 7) >> 3) + 2;
    size_t total_alloc = sz + 32 + align;
    uint8_t *raw = (uint8_t*)guest_heap_alloc(total_alloc, 16);
    if (!raw) return NULL;
    uintptr_t u = ((uintptr_t)raw + 16 + (align - 1)) & ~(uintptr_t)(align - 1);
    uint8_t *user_ptr = (uint8_t*)u;
    uint64_t header_val = 0x8000000000000000ULL | (uint64_t)(units & 0x7fffffffULL);
    *(uint64_t*)(user_ptr - 8) = header_val;
    memset(user_ptr, 0, sz);
    return user_ptr;
}

/* =========================================================================
 * FIOS2 File System Emulation for God of War III Remastered
 * ========================================================================= */

char g_game_base_path[512] = "sdmc:/switch/gow3";

typedef struct {
    int id;
    FILE *fp;
    char path[512];
    uint64_t size;
    bool in_use;
} FiosFileHandle;

#define MAX_FIOS_HANDLES 64
static FiosFileHandle s_fios_handles[MAX_FIOS_HANDLES];
static int s_next_fios_handle = 100;
static uint64_t s_next_fios_op = 1000;
static int64_t s_last_fios_read_count = 1;

/* Resolved paths, kept (log 214): one lookup tries up to 10 candidates with stat() on the SD card,
 * 10-20 ms with the HLE lock held for a file the game probes and does not ship. The game's files
 * do not move while it runs; a file it writes later is under /data (resolved without a lookup). */
#define RESOLVE_SLOTS 4096
static struct { uint64_t hash; char *in, *out; } s_resolved[RESOLVE_SLOTS];
static Mutex s_resolved_lock;
static uint64_t path_hash(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) h = (h ^ (uint8_t)*s++) * 1099511628211ULL;
    return h ? h : 1;
}
bool resolve_ps4_path_cached(const char *in_path, char *out_path, size_t out_size) {
    if (!in_path || !in_path[0]) return false;
    const uint64_t h = path_hash(in_path);
    bool hit = false;
    mutexLock(&s_resolved_lock);
    for (uint32_t k = 0; k < 16 && !hit; k++) {
        const uint32_t i = (uint32_t)((h + k) % RESOLVE_SLOTS);
        if (!s_resolved[i].hash) break;
        if (s_resolved[i].hash == h && !strcmp(s_resolved[i].in, in_path)) {
            snprintf(out_path, out_size, "%s", s_resolved[i].out);
            hit = true;
        }
    }
    mutexUnlock(&s_resolved_lock);
    return hit;
}
static void resolve_keep(const char *in_path, const char *out_path) {
    const uint64_t h = path_hash(in_path);
    mutexLock(&s_resolved_lock);
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t i = (uint32_t)((h + k) % RESOLVE_SLOTS);
        if (s_resolved[i].hash == h && !strcmp(s_resolved[i].in, in_path)) break;
        if (!s_resolved[i].hash) {
            s_resolved[i].in = strdup(in_path);
            s_resolved[i].out = strdup(out_path);
            if (s_resolved[i].in && s_resolved[i].out) s_resolved[i].hash = h;
            break;
        }
    }
    mutexUnlock(&s_resolved_lock);
}
static void resolve_ps4_path_lookup(const char *in_path, char *out_path, size_t out_size);
void resolve_ps4_path(const char *in_path, char *out_path, size_t out_size) {
    if (resolve_ps4_path_cached(in_path, out_path, out_size)) return;
    resolve_ps4_path_lookup(in_path, out_path, out_size);
    if (in_path && in_path[0]) resolve_keep(in_path, out_path);
}

static void resolve_ps4_path_lookup(const char *in_path, char *out_path, size_t out_size) {
    if (!in_path || in_path[0] == '\0') {
        out_path[0] = '\0';
        return;
    }
    const char *rel = in_path;
    if (strncmp(rel, "/app0/", 6) == 0) {
        rel += 6;
    } else if (strncmp(rel, "app0:/", 6) == 0) {
        rel += 6;
    } else if (rel[0] == '/') {
        rel += 1;
    }

    char rel_upper[512];
    size_t rlen = strlen(rel);
    if (rlen >= sizeof(rel_upper)) rlen = sizeof(rel_upper) - 1;
    for (size_t i = 0; i < rlen; i++) {
        char c = rel[i];
        rel_upper[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    rel_upper[rlen] = '\0';

    struct stat st;
    const char *variants[2] = { rel, rel_upper };
    for (int v = 0; v < 2; v++) {
        const char *r = variants[v];
        /* Candidate 1: relative to detected game folder */
        if (g_game_base_path[0] != '\0') {
            snprintf(out_path, out_size, "%.250s/%.250s", g_game_base_path, r);
            if (stat(out_path, &st) == 0) return;
        }

        /* Candidate 2: sdmc:/switch/gow3/game/... */
        snprintf(out_path, out_size, "sdmc:/switch/gow3/game/%.450s", r);
        if (stat(out_path, &st) == 0) return;

        /* Candidate 3: sdmc:/switch/gow3/... */
        snprintf(out_path, out_size, "sdmc:/switch/gow3/%.450s", r);
        if (stat(out_path, &st) == 0) return;

        /* Candidate 4: romfs:/... */
        snprintf(out_path, out_size, "romfs:/%.450s", r);
        if (stat(out_path, &st) == 0) return;

        /* Candidate 5: ./... */
        snprintf(out_path, out_size, "./%.450s", r);
        if (stat(out_path, &st) == 0) return;
    }

    /* Fallback default path */
    if (g_game_base_path[0] != '\0') {
        snprintf(out_path, out_size, "%.250s/%.250s", g_game_base_path, rel_upper);
    } else {
        snprintf(out_path, out_size, "sdmc:/switch/gow3/%.450s", rel_upper);
    }
}

static bool fios_has_real_fp(int fh) {
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            return s_fios_handles[i].fp != NULL;
        }
    }
    return false;
}

int fios_open_file(const char *path, uint64_t *out_size) {
    if (!path) return -1;
    char resolved[512];
    resolve_ps4_path(path, resolved, sizeof(resolved));

    FILE *fp = (resolved[0] != '\0') ? fopen(resolved, "rb") : NULL;
    int handle_id = s_next_fios_handle++;
    int slot = handle_id % MAX_FIOS_HANDLES;
    if (s_fios_handles[slot].fp) {
        fclose(s_fios_handles[slot].fp);
        s_fios_handles[slot].fp = NULL;
    }
    s_fios_handles[slot].id = handle_id;
    s_fios_handles[slot].fp = fp;
    snprintf(s_fios_handles[slot].path, sizeof(s_fios_handles[slot].path), "%s", resolved);
    s_fios_handles[slot].in_use = true;

    uint64_t sz = 0;
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (uint64_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
    } else {
        /* Fallback: if file not found, use safe dummy size (128 bytes) so allocator succeeds */
        sz = 128;
    }
    s_fios_handles[slot].size = sz;
    if (out_size) *out_size = sz;

    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[FIOS2] Open '%s' -> '%s' (fh=%d, fp=%p, size=%llu)\n",
                path, resolved, handle_id, fp, (unsigned long long)sz);
        gow3_log_flush();
    }
    return handle_id;
}

uint64_t fios_get_size(int fh) {
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[FIOS2] sceFiosFHGetSize(fh=%d) -> %llu bytes\n",
                        fh, (unsigned long long)s_fios_handles[i].size);
                gow3_log_flush();
            }
            return s_fios_handles[i].size;
        }
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[FIOS2 AVISO] sceFiosFHGetSize para fh=%d nao encontrado, retornando 128\n", fh);
        gow3_log_flush();
    }
    return 128;
}

size_t fios_read_file(uint64_t file_obj, void *buf, size_t size) {
    int fh = 0;
    if (file_obj) {
        uint64_t fh_struct = *(uint64_t*)(file_obj + 8);
        if (fh_struct) {
            fh = (int)*(uint32_t*)(fh_struct + 0x10);
        }
    }
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            if (s_fios_handles[i].fp) {
                fseek(s_fios_handles[i].fp, 0, SEEK_SET);
                lazy_mem_commit_range(buf, size);
                size_t n = fread(buf, 1, size, s_fios_handles[i].fp);
                s_last_fios_read_count = (int64_t)n;
                if (g_gow3_log_file) {
                    fprintf(g_gow3_log_file, "[FIOS2] Read fh=%d: %zu/%zu bytes de '%s'\n",
                            fh, n, size, s_fios_handles[i].path);
                    gow3_log_flush();
                }
                return n;
            }
            break;
        }
    }
    memset(buf, 0, size);
    s_last_fios_read_count = (int64_t)size;
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[FIOS2] Read fh=%d: arquivo nao aberto no disco, %zu bytes zerados no buffer\n",
                fh, size);
        gow3_log_flush();
    }
    return size;
}

static int64_t fios_read_sync(int fh, void *buf, size_t sz, int64_t offset) {
    if (!buf || sz == 0) return 0;
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            if (s_fios_handles[i].fp) {
                if (offset >= 0) fseek(s_fios_handles[i].fp, offset, SEEK_SET);
                lazy_mem_commit_range(buf, sz);
                size_t n = fread(buf, 1, sz, s_fios_handles[i].fp);
                s_last_fios_read_count = (int64_t)n;
                return (int64_t)n;
            }
            break;
        }
    }
    memset(buf, 0, sz);
    s_last_fios_read_count = (int64_t)sz;
    return (int64_t)sz;
}

static int64_t fios_seek(int fh, int64_t offset, int whence) {
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            if (s_fios_handles[i].fp) {
                fseek(s_fios_handles[i].fp, offset, whence);
                return (int64_t)ftell(s_fios_handles[i].fp);
            }
            break;
        }
    }
    return 0;
}

void fios_close_file(int fh) {
    for (int i = 0; i < MAX_FIOS_HANDLES; i++) {
        if (s_fios_handles[i].in_use && s_fios_handles[i].id == fh) {
            if (s_fios_handles[i].fp) {
                fclose(s_fios_handles[i].fp);
                s_fios_handles[i].fp = NULL;
            }
            s_fios_handles[i].in_use = false;
            break;
        }
    }
}

static size_t guest_format_string(X64Ctx *ctx, char *dst, size_t max_len, const char *fmt, bool is_snprintf) {
    if (!dst || max_len == 0) return 0;
    if (!fmt || (uintptr_t)fmt < 0x1000) {
        dst[0] = '\0';
        return 0;
    }

    uint64_t gp_args[8] = {0};
    if (is_snprintf) {
        gp_args[0] = ctx->rcx;
        gp_args[1] = ctx->r8;
        gp_args[2] = ctx->r9;
        for (int i = 0; i < 5; i++) {
            uint64_t sp = ctx->rsp + 8 + (uint64_t)i * 8;
            if (sp >= ctx->stack_bottom && sp + 8 <= ctx->stack_top) {
                gp_args[3 + i] = *(uint64_t*)(uintptr_t)sp;
            }
        }
    } else {
        gp_args[0] = ctx->rdx;
        gp_args[1] = ctx->rcx;
        gp_args[2] = ctx->r8;
        gp_args[3] = ctx->r9;
        for (int i = 0; i < 4; i++) {
            uint64_t sp = ctx->rsp + 8 + (uint64_t)i * 8;
            if (sp >= ctx->stack_bottom && sp + 8 <= ctx->stack_top) {
                gp_args[4 + i] = *(uint64_t*)(uintptr_t)sp;
            }
        }
    }

    int gp_idx = 0;
    int fp_idx = 0;
    size_t out_pos = 0;
    const char *p = fmt;

    while (*p && out_pos + 1 < max_len) {
        if (*p != '%') {
            dst[out_pos++] = *p++;
            continue;
        }
        if (p[1] == '%') {
            dst[out_pos++] = '%';
            p += 2;
            continue;
        }

        const char *spec_start = p++;
        /* Flags */
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
        /* Width */
        if (*p == '*') {
            p++;
            if (gp_idx < 8) gp_idx++;
        } else {
            while (*p >= '0' && *p <= '9') p++;
        }
        /* Precision */
        if (*p == '.') {
            p++;
            if (*p == '*') {
                p++;
                if (gp_idx < 8) gp_idx++;
            } else {
                while (*p >= '0' && *p <= '9') p++;
            }
        }
        /* Length modifier */
        bool is_long = false;
        while (*p == 'h' || *p == 'l' || *p == 'j' || *p == 'z' || *p == 't' || *p == 'L') {
            if (*p == 'l' || *p == 'j' || *p == 'z' || *p == 't') is_long = true;
            p++;
        }

        char conv = *p;
        if (!conv) break;
        p++;

        size_t spec_len = (size_t)(p - spec_start);
        char spec[64];
        if (spec_len >= sizeof(spec)) spec_len = sizeof(spec) - 1;
        memcpy(spec, spec_start, spec_len);
        spec[spec_len] = '\0';

        char chunk[512];
        chunk[0] = '\0';

        if (conv == 's') {
            uint64_t s_ptr = (gp_idx < 8) ? gp_args[gp_idx++] : 0;
            const char *s_val = "";
            if (s_ptr >= 0x10000ULL && s_ptr < 0x10000000000ULL) {
                s_val = (const char*)(uintptr_t)s_ptr;
            }
            snprintf(chunk, sizeof(chunk), spec, s_val);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G') {
            double f_val = (fp_idx < 8) ? ctx->vec[fp_idx++].f64[0] : 0.0;
            snprintf(chunk, sizeof(chunk), spec, f_val);
        } else if (conv == 'd' || conv == 'i') {
            uint64_t v = (gp_idx < 8) ? gp_args[gp_idx++] : 0;
            if (is_long) snprintf(chunk, sizeof(chunk), spec, (long long)(int64_t)v);
            else snprintf(chunk, sizeof(chunk), spec, (int)(int32_t)v);
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            uint64_t v = (gp_idx < 8) ? gp_args[gp_idx++] : 0;
            if (is_long) snprintf(chunk, sizeof(chunk), spec, (unsigned long long)v);
            else snprintf(chunk, sizeof(chunk), spec, (unsigned int)(uint32_t)v);
        } else if (conv == 'p') {
            uint64_t v = (gp_idx < 8) ? gp_args[gp_idx++] : 0;
            snprintf(chunk, sizeof(chunk), spec, (void*)(uintptr_t)v);
        } else if (conv == 'c') {
            uint64_t v = (gp_idx < 8) ? gp_args[gp_idx++] : 0;
            snprintf(chunk, sizeof(chunk), spec, (int)(v & 0xff));
        }

        size_t clen = strlen(chunk);
        size_t avail = max_len - 1 - out_pos;
        if (clen > avail) clen = avail;
        if (clen > 0) {
            memcpy(dst + out_pos, chunk, clen);
            out_pos += clen;
        }
    }

    dst[out_pos] = '\0';
    return out_pos;
}

static int guest_call_compar(X64Ctx *ctx, uint64_t compar_addr, const void *a, const void *b) {
    if (!a || !b || (uintptr_t)a < 0x1000 || (uintptr_t)b < 0x1000) return 0;
    uint64_t rva = (ctx->image_base && compar_addr >= ctx->image_base) ? (compar_addr - ctx->image_base) : compar_addr;
    if (rva == 0x1bd150ULL) {
        /* 0x1bd150: unsigned 32-bit key comparison *(uint32_t*)a vs *(uint32_t*)b */
        uint32_t ka = *(const uint32_t*)a;
        uint32_t kb = *(const uint32_t*)b;
        return (ka > kb) ? 1 : ((ka < kb) ? -1 : 0);
    }
    uint64_t saved_rdi = ctx->rdi, saved_rsi = ctx->rsi, saved_rdx = ctx->rdx, saved_rcx = ctx->rcx;
    uint64_t saved_r8  = ctx->r8,  saved_r9  = ctx->r9,  saved_rbx = ctx->rbx, saved_rbp = ctx->rbp;
    uint64_t saved_r12 = ctx->r12, saved_r13 = ctx->r13, saved_r14 = ctx->r14, saved_r15 = ctx->r15;
    uint64_t saved_rsp = ctx->rsp, saved_rip = ctx->rip, saved_rax = ctx->rax;

    ctx->rdi = (uint64_t)(uintptr_t)a;
    ctx->rsi = (uint64_t)(uintptr_t)b;
    ctx->rsp -= 8;
    *(uint64_t*)(uintptr_t)ctx->rsp = 0;
    x64_dispatch(ctx, compar_addr);
    int res = (int)(int32_t)ctx->rax;

    ctx->rdi = saved_rdi; ctx->rsi = saved_rsi; ctx->rdx = saved_rdx; ctx->rcx = saved_rcx;
    ctx->r8  = saved_r8;  ctx->r9  = saved_r9;  ctx->rbx = saved_rbx; ctx->rbp = saved_rbp;
    ctx->r12 = saved_r12; ctx->r13 = saved_r13; ctx->r14 = saved_r14; ctx->r15 = saved_r15;
    ctx->rsp = saved_rsp; ctx->rip = saved_rip; ctx->rax = saved_rax;
    return res;
}

static void guest_qsort(X64Ctx *ctx, void *base, size_t nmemb, size_t size, uint64_t compar_addr) {
    if (!base || (uintptr_t)base < 0x1000 || nmemb <= 1 || size == 0 || size > 4096 || !compar_addr) return;
    uint8_t *arr = (uint8_t*)base;
    uint8_t tmp[256];
    uint8_t *swap_buf = (size <= sizeof(tmp)) ? tmp : (uint8_t*)malloc(size);
    if (!swap_buf) return;

    /* Shellsort (in-place, O(N log^2 N), no recursion depth limits) */
    for (size_t gap = nmemb / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < nmemb; i++) {
            memcpy(swap_buf, arr + i * size, size);
            size_t j = i;
            while (j >= gap && guest_call_compar(ctx, compar_addr, arr + (j - gap) * size, swap_buf) > 0) {
                memcpy(arr + j * size, arr + (j - gap) * size, size);
                j -= gap;
            }
            memcpy(arr + j * size, swap_buf, size);
        }
    }

    if (swap_buf != tmp) free(swap_buf);
}

static void* guest_bsearch(X64Ctx *ctx, const void *key, const void *base, size_t nmemb, size_t size, uint64_t compar_addr) {
    if (!key || !base || (uintptr_t)key < 0x1000 || (uintptr_t)base < 0x1000 || nmemb == 0 || size == 0 || !compar_addr) {
        return NULL;
    }
    const uint8_t *arr = (const uint8_t*)base;
    size_t lo = 0;
    size_t hi = nmemb;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *elem = arr + mid * size;
        int cmp = guest_call_compar(ctx, compar_addr, key, elem);
        if (cmp == 0) {
            return (void*)elem;
        } else if (cmp < 0) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return NULL;
}

static uint64_t s_dispatch_count;
/* every 256 guest calls of a thread: the urgent sleeper first (g_hle_urgent_tick, log 214), and
 * every 4096 the usual turn for the other runnable threads */
static inline void preempt_check(uint32_t tick) {
    g_x64_progress++;
    if ((tick & 0xFFF) == 0) { hle_thread_preempt(); return; }
    const uint64_t due = g_hle_urgent_tick;
    if (due && armGetSystemTick() >= due) hle_thread_preempt_urgent();
}
__attribute__((noinline)) void x64_preempt_point(X64Ctx *ctx) { preempt_check(ctx->preempt_tick); }
/* the inlined leaves count apart (A337: their ticks would leave stale slots in rva_hist), so as many checks as before */
__attribute__((noinline)) void x64_preempt_leaf(X64Ctx *ctx) { preempt_check(ctx->leaf_tick); }


/* Direct and flexible memory taken from the heap (small sceKernelMapDirectMemory and
 * sceKernelMapNamedFlexibleMemory mappings), so that unmapping or releasing gives it back. Each
 * cinematic maps ~100 MB of 4 MB blocks for its decoder and never got them back (log 155: the
 * heap from 574 MB to 38 MB over three cinematics, then the game broke). The large lazy ones
 * (GPU pool, arenas) are never released. */
#define DMAP_MAX 512
const char *runtime_symbol(const char *nid); /* pcrt_bridge.c */
static struct { uintptr_t addr; uint64_t len, phys; int type; } s_dmaps[DMAP_MAX];
/* A264: the memory type the game asked for each direct allocation (sceKernelAllocateDirectMemory: 0 WB_ONION, 3 WC_GARLIC,
 * 10 WB_GARLIC), kept with its mappings: the renderer's statistics tell which pool the textures and vertex ranges the
 * game rewrites live in (gow3_memory_type_at) */
#define DALLOC_MAX 256
static struct { uint64_t phys, len; int type; } s_dallocs[DALLOC_MAX];
static int s_dalloc_count;
static int dalloc_type(uint64_t phys) {
    if (phys == ~0ull) return -2; /* flexible memory */
    for (int i = s_dalloc_count - 1; i >= 0; i--)
        if (phys >= s_dallocs[i].phys && phys < s_dallocs[i].phys + s_dallocs[i].len) return s_dallocs[i].type;
    return -1;
}
static int s_dmap_count;
static Mutex s_dmap_lock;
static uint64_t s_dmap_freed_bytes, s_dmap_freed_count;

/* the large direct mappings made on demand (the GPU pool, the 128 MB one): never released */
#define BIG_DMAP_MAX 16
static struct { uintptr_t addr; uint64_t len; int type; } s_big_dmaps[BIG_DMAP_MAX];
static int s_big_dmap_count;
static volatile uint32_t s_dmap_generation;

static void dmap_add(void *addr, uint64_t len, uint64_t phys) {
    if (!addr) return;
    mutexLock(&s_dmap_lock);
    if (s_dmap_count < DMAP_MAX) {
        s_dmaps[s_dmap_count].addr = (uintptr_t)addr;
        s_dmaps[s_dmap_count].len = len;
        s_dmaps[s_dmap_count].phys = phys;
        s_dmaps[s_dmap_count].type = dalloc_type(phys);
        s_dmap_count++;
    }
    s_dmap_generation++;
    mutexUnlock(&s_dmap_lock);
}

/* For the renderer (log 177): where a vertex stream may live. The game's GPU reads only memory it
 * mapped (direct memory); a stream it stored as a 32-bit offset from far away lands a multiple of
 * 4 GB off, sometimes in readable memory that is not a mapping (the engine's heap, reading zero).
 * 1: inside a block of direct memory mapped from the heap (sceKernelMapDirectMemory), 2:
 * inside a large mapping on demand whose chunk was written, 0: neither */
int gow3_direct_map_at(uint64_t addr, uint64_t size) {
    int kind = 0;
    mutexLock(&s_dmap_lock);
    for (int i = 0; i < s_dmap_count && !kind; i++)
        if (s_dmaps[i].phys != ~0ull && addr >= s_dmaps[i].addr && addr + size <= s_dmaps[i].addr + s_dmaps[i].len) kind = 1;
    /* flexible memory (phys ~0), kind 3: the water's vertex stream lives there (log 205, program
     * 269: the wrapped V# landed in the engine arena, zeros, while its block of flexible memory
     * was left out as "the CPU's only") */
    for (int i = 0; i < s_dmap_count && !kind; i++)
        if (s_dmaps[i].phys == ~0ull && addr >= s_dmaps[i].addr && addr + size <= s_dmaps[i].addr + s_dmaps[i].len) kind = 3;
    for (int i = 0; i < s_big_dmap_count && !kind; i++)
        if (addr >= s_big_dmaps[i].addr && addr + size <= s_big_dmaps[i].addr + s_big_dmaps[i].len) kind = 2;
    mutexUnlock(&s_dmap_lock);
    if (kind == 2 && gow3_guest_data_at(addr, size) != 1) kind = 0; /* never written: reads zero */
    return kind;
}

/* A264: the type of the mapping holding addr (as dalloc_type), -1 when none (for the renderer: once per texture or range) */
int gow3_memory_type_at(uint64_t addr) {
    int type = -1;
    mutexLock(&s_dmap_lock);
    for (int i = 0; i < s_dmap_count && type == -1; i++)
        if (addr >= s_dmaps[i].addr && addr < s_dmaps[i].addr + s_dmaps[i].len) type = s_dmaps[i].type;
    for (int i = 0; i < s_big_dmap_count && type == -1; i++)
        if (addr >= s_big_dmaps[i].addr && addr < s_big_dmaps[i].addr + s_big_dmaps[i].len) type = s_big_dmaps[i].type;
    mutexUnlock(&s_dmap_lock);
    return type;
}

/* Changes whenever a mapping is added or released (the renderer's answers are kept until then) */
uint32_t gow3_direct_map_generation(void) { return s_dmap_generation; }

/* by_phys: the mappings of physical range [start, start + len) (sceKernelReleaseDirectMemory);
 * otherwise the mappings starting inside [start, start + len) (munmap) */
static int dmap_release(uint64_t start, uint64_t len, bool by_phys) {
    int freed = 0;
    mutexLock(&s_dmap_lock);
    for (int i = 0; i < s_dmap_count;) {
        const uint64_t key = by_phys ? s_dmaps[i].phys : s_dmaps[i].addr;
        /* only blocks wholly inside the range: a partial unmap keeps the block */
        if (key != ~0ull && key >= start && key + s_dmaps[i].len <= start + len) {
            guest_heap_free((void *)s_dmaps[i].addr);
            s_dmap_freed_bytes += s_dmaps[i].len;
            s_dmap_freed_count++;
            s_dmaps[i] = s_dmaps[--s_dmap_count];
            s_dmap_generation++;
            freed++;
            continue;
        }
        i++;
    }
    mutexUnlock(&s_dmap_lock);
    if (freed && g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[MEM] %s 0x%llx+0x%llx: %d blocos devolvidos ao heap (total %llu, %llu MB)\n",
                by_phys ? "ReleaseDirect" : "Munmap", (unsigned long long)start, (unsigned long long)len, freed,
                (unsigned long long)s_dmap_freed_count, (unsigned long long)(s_dmap_freed_bytes >> 20));
        gow3_log_flush();
    }
    return freed;
}

/* 1 munmap-like (addr, len), 2 sceKernelReleaseDirectMemory(phys, len), 0 other; by symbol */
static int mem_release_kind(uint64_t import_idx) {
    static int8_t kind[X64_MAX_IMPORTS];
    if (import_idx >= X64_MAX_IMPORTS) return 0;
    if (!kind[import_idx]) {
        const char *sym = runtime_symbol(hle_import_name(import_idx));
        int k = -1;
        if (sym && (!strcmp(sym, "munmap") || !strcmp(sym, "sceKernelMunmap") || !strcmp(sym, "sceKernelReleaseFlexibleMemory"))) k = 1;
        if (sym && (!strcmp(sym, "sceKernelReleaseDirectMemory") || !strcmp(sym, "sceKernelCheckedReleaseDirectMemory"))) k = 2;
        kind[import_idx] = (int8_t)k;
        if (k > 0 && g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[MEM] import %llu (%s) devolve memoria\n", (unsigned long long)import_idx, sym);
            gow3_log_flush();
        }
    }
    return kind[import_idx] > 0 ? kind[import_idx] : 0;
}

static __attribute__((noinline)) void x64_dispatch_slow(X64Ctx *ctx, uint64_t target_addr) {
    uint64_t target_rva = target_addr;
    if (ctx->image_base && target_addr >= ctx->image_base) {
        target_rva = target_addr - ctx->image_base;
    }
    ctx->rva_hist[++ctx->preempt_tick & 31] = target_rva;
#ifdef X64_STRICT_MEM
    {
        /* Deep (runaway) recursion overflows the coroutine's host stack before anything else */
        static int s_stack_reported;
        /* Guest stack nearly exhausted: runaway recursion would next overwrite whatever
           lies below the stack (for the main thread, the game image) */
        static int s_guest_stack_reported;
        if (!s_guest_stack_reported && ctx->stack_bottom && ctx->rsp < ctx->stack_bottom + (ctx->stack_top - ctx->stack_bottom) / 16 && g_gow3_log_file) {
            s_guest_stack_reported = 1;
            fprintf(g_gow3_log_file, "[STACK] pilha guest quase esgotada em RVA 0x%llx (rsp=0x%llx base=0x%llx)\n",
                    (unsigned long long)target_rva, (unsigned long long)ctx->rsp, (unsigned long long)ctx->stack_bottom);
            fprintf(g_gow3_log_file, "  rdi=%llx rsi=%llx rdx=%llx rcx=%llx\n  [rdi]:", (unsigned long long)ctx->rdi,
                    (unsigned long long)ctx->rsi, (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx);
            if (ctx->rdi > 0x10000)
                for (int k = 0; k < 0x1a0 / 8; k++)
                    fprintf(g_gow3_log_file, "%s%llx", k % 8 ? " " : "\n   ", (unsigned long long)((uint64_t*)ctx->rdi)[k]);
            fprintf(g_gow3_log_file, "\n  ultimos RVAs:");
            for (int k = 0; k < 32; k++)
                fprintf(g_gow3_log_file, " 0x%llx", (unsigned long long)ctx->rva_hist[(ctx->preempt_tick + 1 + k) & 31]);
            fprintf(g_gow3_log_file, "\n");
            gow3_log_flush();
        }
        uintptr_t lo = hle_thread_host_stack_lo();
        uintptr_t here = (uintptr_t)__builtin_frame_address(0);
        if (lo && here - lo < 0x10000 && !s_stack_reported && g_gow3_log_file) {
            s_stack_reported = 1;
            fprintf(g_gow3_log_file, "[STACK] pilha do host quase cheia em RVA 0x%llx (guest rsp=0x%llx)\n",
                    (unsigned long long)target_rva, (unsigned long long)ctx->rsp);
            fprintf(g_gow3_log_file, "  rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
                    (unsigned long long)ctx->rax, (unsigned long long)ctx->rbx, (unsigned long long)ctx->rcx,
                    (unsigned long long)ctx->rdx, (unsigned long long)ctx->rsi, (unsigned long long)ctx->rdi,
                    (unsigned long long)ctx->r12, (unsigned long long)ctx->r13, (unsigned long long)ctx->r14,
                    (unsigned long long)ctx->r15);
            fprintf(g_gow3_log_file, "  ultimos RVAs:");
            for (int k = 0; k < 32; k++)
                fprintf(g_gow3_log_file, " 0x%llx", (unsigned long long)ctx->rva_hist[(ctx->preempt_tick + 1 + k) & 31]);
            fprintf(g_gow3_log_file, "\n");
            gow3_log_flush();
        }
    }
#endif

    /* Guard against spurious non-code addresses (e.g. guest heap or data pointers) */
    if (target_rva >= 0x10000000ULL && !(target_addr >= 0x70000000ULL && target_addr < 0x80000000ULL)) {
        static uint64_t s_last_spurious = 0;
        if (s_last_spurious != target_addr && g_gow3_log_file) {
            s_last_spurious = target_addr;
            fprintf(g_gow3_log_file, "[X64 DESPACHO] Ignorando dispatch espurio em endereco nao-codigo: 0x%llx (RVA 0x%llx, RIP=0x%llx)\n",
                    (unsigned long long)target_addr, (unsigned long long)target_rva, (unsigned long long)ctx->rip);
            gow3_log_flush();
        }
        if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
            uint64_t ret_addr = *(uint64_t*)ctx->rsp;
            if (ctx->image_base && ret_addr >= ctx->image_base && ret_addr < ctx->image_base + 0x4000000ULL) {
                ctx->rsp += 8;
                ctx->rip = ret_addr;
                ctx->rax = 0;
            }
        }
        return;
    }

    /* libc module (still HLE): selected functions are emulated here. libSceFios2 (0x1c30000+) is
       recompiled and goes through the dispatch table like game code. */
    if (target_rva >= 0x1b50000ULL && target_rva < 0x1c30000ULL) {
        uint64_t ret_val = 0;
        bool handled = true;

        if (target_rva == 0x1b7fed0ULL) {
            /* memcpy(dest, src, n) */
            if (ctx->rdi && ctx->rsi && ctx->rdx) {
                memcpy((void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (target_rva == 0x1b7ffd0ULL) {
            /* memset(dest, c, n) */
            if (ctx->rdi && ctx->rdx) {
                memset((void*)(uintptr_t)ctx->rdi, (int)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (target_rva == 0x1b7ff50ULL) {
            /* memmove(dest, src, n) */
            if (ctx->rdi && ctx->rsi && ctx->rdx) {
                memmove((void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (target_rva == 0x1b7fe90ULL) {
            /* memcmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi && ctx->rdx) ? (uint64_t)(int64_t)memcmp((const void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (target_rva == 0x1b7f970ULL) {
            /* strlen(s) */
            ret_val = ctx->rdi ? (uint64_t)strlen((const char*)(uintptr_t)ctx->rdi) : 0;
        } else if (target_rva == 0x1b801f0ULL) {
            /* strcpy(dest, src) */
            if (ctx->rdi && ctx->rsi) {
                strcpy((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi);
            }
            ret_val = ctx->rdi;
        } else if (target_rva == 0x1b5b540ULL) {
            /* strncpy(dest, src, n) */
            if (ctx->rdi && ctx->rsi) {
                strncpy((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (target_rva == 0x1b80160ULL) {
            /* strcmp(s1, s2) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strcmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (target_rva == 0x1b5b500ULL) {
            /* strncmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strncmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (target_rva == 0x1b67090ULL) {
            /* strcasecmp(s1, s2) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strcasecmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (target_rva == 0x1b67190ULL) {
            /* strncasecmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strncasecmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (target_rva == 0x1b5b670ULL) {
            /* strstr(haystack, needle) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(uintptr_t)strstr((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (target_rva == 0x1b5b280ULL) {
            /* strchr(s, c) */
            ret_val = ctx->rdi ? (uint64_t)(uintptr_t)strchr((const char*)(uintptr_t)ctx->rdi, (int)ctx->rsi) : 0;
        } else if (target_rva == 0x1b6f850ULL) {
            /* malloc(size) */
            size_t sz = ctx->rdi ? ctx->rdi : 16;
            ret_val = (uint64_t)(uintptr_t)guest_heap_alloc(sz, 16);
        } else if (target_rva == 0x1b6f860ULL) {
            /* free(ptr) */
            guest_heap_free((void*)(uintptr_t)ctx->rdi);
            ret_val = 0;
        } else if (target_rva == 0x1b6f890ULL) {
            /* memalign(alignment, size) */
            size_t align = (ctx->rdi >= 16) ? ctx->rdi : 16;
            size_t sz = ctx->rsi ? ctx->rsi : 16;
            ret_val = (uint64_t)(uintptr_t)guest_heap_alloc(sz, align);
        } else if (target_rva == 0x1b99060ULL) {
            /* __cxa_guard_acquire(guard) */
            if (ctx->rdi) {
                int64_t *g = (int64_t*)(uintptr_t)ctx->rdi;
                if (*g == 0) {
                    *g = 1;
                    ret_val = 1;
                } else {
                    ret_val = 0;
                }
            } else {
                ret_val = 0;
            }
        } else if (target_rva == 0x1b990d0ULL) {
            /* __cxa_guard_release(guard) */
            if (ctx->rdi) {
                *(int64_t*)(uintptr_t)ctx->rdi = 1;
            }
            ret_val = 0;
        } else if (target_rva == 0x1bafef0ULL || target_rva == 0x1b7f110ULL || target_rva == 0x1b7f290ULL) {
            /* _init_env, atexit, __cxa_atexit */
            ret_val = 0;
        } else if (target_rva == 0x1b5af60ULL) {
            /* snprintf(str, size, format, ...) */
            ret_val = (uint64_t)guest_format_string(ctx, (char*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi,
                                                    (const char*)(uintptr_t)ctx->rdx, true);
        } else if (target_rva == 0x1b5b080ULL) {
            /* sprintf(str, format, ...) */
            ret_val = (uint64_t)guest_format_string(ctx, (char*)(uintptr_t)ctx->rdi, 1024,
                                                    (const char*)(uintptr_t)ctx->rsi, false);
        } else if (target_rva == 0x1b50710ULL) {
            /* NesIgTmfF0Q#libc: bsearch(key, base, nmemb, size, compar) */
            ret_val = (uint64_t)(uintptr_t)guest_bsearch(ctx, (const void*)(uintptr_t)ctx->rdi,
                                                         (const void*)(uintptr_t)ctx->rsi,
                                                         (size_t)ctx->rdx, (size_t)ctx->rcx, ctx->r8);
        } else if (target_rva == 0x1b59d90ULL) {
            /* AEJdIVZTEmo#libc: qsort(base, nmemb, size, compar) */
            guest_qsort(ctx, (void*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi, (size_t)ctx->rdx, ctx->rcx);
            ret_val = 0;
        } else if (target_rva == 0x1c3ac90ULL) {
            /* b44anV2D7K0#libSceFios2: sceFiosFHOpenSync(attr, out_fh, path, params) */
            const char *path = NULL;
            int32_t *p_fh = NULL;
            if (ctx->rdx >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rdx;
                p_fh = (int32_t*)(uintptr_t)ctx->rsi;
            } else if (ctx->rsi >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rsi;
                p_fh = (int32_t*)(uintptr_t)ctx->rcx;
            }
            uint64_t sz = 0;
            int fh = fios_open_file(path, &sz);
            if (p_fh) {
                *p_fh = fh;
            }
            ret_val = fios_has_real_fp(fh) ? 0 : (uint64_t)-1;
        } else if (target_rva == 0x1c33300ULL) {
            /* er6TkQFUvp0#libSceFios2: sceFiosFHOpen(params, out_fh, path, flags) */
            const char *path = NULL;
            int32_t *p_fh = NULL;
            if (ctx->rdx >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rdx;
                p_fh = (int32_t*)(uintptr_t)ctx->rsi;
            } else if (ctx->rsi >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rsi;
                p_fh = (int32_t*)(uintptr_t)ctx->rcx;
            }
            uint64_t sz = 0;
            int fh = fios_open_file(path, &sz);
            if (p_fh) {
                *p_fh = fh;
            }
            ret_val = s_next_fios_op++;
        } else if (target_rva == 0x1c33d00ULL) {
            /* rR8wq7YFRZs#libSceFios2: sceFiosFHRead(attr, fh, buf, size) */
            int fh = (int)ctx->rsi;
            void *buf = (void*)(uintptr_t)ctx->rdx;
            size_t sz = (size_t)ctx->rcx;
            fios_read_sync(fh, buf, sz, -1);
            ret_val = s_next_fios_op++;
        } else if (target_rva == 0x1c341e0ULL) {
            /* FdjoqFQOlt0#libSceFios2: sceFiosFHGetSize(fh) */
            ret_val = fios_get_size((int)ctx->rdi);
        } else if (target_rva == 0x1c35430ULL) {
            /* bfgo2Otmqz0#libSceFios2: sceFiosOpIsDone(op) -> 1 (true) */
            ret_val = 1;
        } else if (target_rva == 0x1c35470ULL) {
            /* SnoQQWnGK9I#libSceFios2: sceFiosOpWait(op) */
            ret_val = 0;
        } else if (target_rva == 0x1c3bf40ULL) {
            /* AOujSGqU+ms#libSceFios2: sceFiosFHCloseSync(attr, fh) */
            int fh = (int)ctx->rsi ? (int)ctx->rsi : (int)ctx->rdi;
            fios_close_file(fh);
            ret_val = 0;
        } else if (target_rva == 0x1c35e80ULL) {
            /* +FRvKknUj1I#libSceFios2: sceFiosOpGetActualCount(op) */
            ret_val = (uint64_t)(s_last_fios_read_count > 0 ? s_last_fios_read_count : 1);
        } else if (target_rva == 0x1c3b150ULL) {
            /* Bn2ZF4ZjeuQ#libSceFios2: sceFiosFHReadSync(attr, fh, buf, size, offset) */
            int fh = (int)ctx->rsi;
            void *buf = (void*)(uintptr_t)ctx->rdx;
            size_t sz = (size_t)ctx->rcx;
            int64_t offset = (int64_t)ctx->r8;
            ret_val = (uint64_t)fios_read_sync(fh, buf, sz, offset);
        } else if (target_rva == 0x1c3be10ULL) {
            /* xReSebwKApA#libSceFios2: sceFiosFHSeek(attr, fh, offset, whence) */
            int fh = (int)ctx->rsi;
            int64_t offset = (int64_t)ctx->rdx;
            int whence = (int)ctx->rcx;
            ret_val = (uint64_t)fios_seek(fh, offset, whence);
        } else if (target_rva == 0x1b5d0c0ULL) {
            /* Debug log / print output from game */
            if (ctx->rdi && g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[GAME LOG] %s\n", (const char*)(uintptr_t)ctx->rdi);
                gow3_log_flush();
            }
        } else if (target_rva == 0x1b57e10ULL) {
            /* fffwELXNVFA#libc: fprintf(stream, fmt, ...) */
            if (ctx->rsi && g_gow3_log_file) {
                const char *fmt = (const char*)(uintptr_t)ctx->rsi;
                if (strstr(fmt, "%-20s") && ctx->rdx > 0x1000) {
                    fprintf(g_gow3_log_file, "[GAME fprintf] WAD_STATS: WAD %s (fSize=%llu)\n",
                            (const char*)(uintptr_t)ctx->rdx, (unsigned long long)ctx->rcx);
                } else {
                    fprintf(g_gow3_log_file, "[GAME fprintf] %s\n", fmt);
                }
                gow3_log_flush();
            }
            ret_val = 0;
        } else {
            handled = false;
        }

        if (handled) {
            uint64_t caller_rip = 0;
            if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
                caller_rip = *(uint64_t*)ctx->rsp;
            }
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[LIBC/FIOS2] RVA 0x%llx chamado (ret=0x%llx, caller RIP=0x%llx)\n",
                        (unsigned long long)target_rva, (unsigned long long)ret_val, (unsigned long long)caller_rip);
                gow3_log_flush();
            }
            if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
                ctx->rip = *(uint64_t*)ctx->rsp;
                ctx->rsp += 8;
                ctx->rax = ret_val;
            }
            return;
        }
    }

    /* Check for synthetic HLE stubs:
       1) Direct GOT synthetic addresses: 0x70000000 + import_index
       2) PLT stubs in range 0x2e9c90 .. 0x2eae40: import_index = (target_rva - 0x2e9c90) / 0x10 */
    uint64_t import_idx = UINT64_MAX;
    if (target_addr >= 0x70000000ULL && target_addr < 0x80000000ULL) {
        import_idx = target_addr - 0x70000000ULL;
    } else if (target_rva >= 0x2e9c90ULL && target_rva <= 0x2eae40ULL && ((target_rva - 0x2e9c90ULL) % 0x10 == 0)) {
        import_idx = (target_rva - 0x2e9c90ULL) / 0x10;
    }

    if (import_idx != UINT64_MAX) {
        /* Imports bound to a recompiled module export (libSceFios2) run the module's own code */
        if (import_idx < X64_MAX_IMPORTS && g_import_redirect[import_idx]) {
            x64_dispatch(ctx, ctx->image_base + g_import_redirect[import_idx]);
            return;
        }

        uint64_t ret_val = 0; /* default SCE_OK */
        /* sampled (log 214): a shared counter per call of _FSin/memcpy (~10^5 a second from
         * several threads) bounced its cache line between the cores */
        if (import_idx < X64_MAX_IMPORTS && !(ctx->preempt_tick & 7)) g_import_calls[import_idx] += 8;

        /* Loops that only call imports must also let other guest threads run (per thread) */
        if (__builtin_expect((ctx->preempt_tick & 0x3FF) == 0, 0)) hle_thread_preempt();
        bool import_known = true;
        HleFn hle_fn = hle_lookup(import_idx);
        const int release_kind = mem_release_kind(import_idx);
        if (release_kind) {
            dmap_release(ctx->rdi, ctx->rsi, release_kind == 2);
            ret_val = 0;
        } else if (hle_fn) {
            ret_val = hle_fn(ctx);
        } else if (hle_pc_call(import_idx, ctx, &ret_val)) {
            /* served by the PC runtime sources */
        } else if (import_idx == 0) {
            /* pO96TwzOm5E#libkernel: sceKernelGetDirectMemorySize() -> returns total available direct memory */
            ret_val = 512 * 1024 * 1024ULL; /* 512 MB */
        } else if (import_idx == 1) {
            /* rTXw65xmLIA#libkernel: sceKernelAllocateDirectMemory(low, high, size, align, type, out_phys) */
            static uint64_t s_direct_phys_alloc = 0;
            uint64_t align = ctx->rcx ? ctx->rcx : 0x200000ULL;
            s_direct_phys_alloc = (s_direct_phys_alloc + (align - 1)) & ~(align - 1);
            if (ctx->r9) {
                *(int64_t*)(uintptr_t)ctx->r9 = (int64_t)s_direct_phys_alloc;
            }
            mutexLock(&s_dmap_lock);
            if (s_dalloc_count < DALLOC_MAX) {
                s_dallocs[s_dalloc_count].phys = s_direct_phys_alloc;
                s_dallocs[s_dalloc_count].len = ctx->rdx;
                s_dallocs[s_dalloc_count].type = (int)ctx->r8;
                s_dalloc_count++;
            }
            mutexUnlock(&s_dmap_lock);
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[MEM] AllocDirect len=0x%llx align=0x%llx type=%llu -> phys=0x%llx\n",
                        (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx, (unsigned long long)ctx->r8,
                        (unsigned long long)s_direct_phys_alloc);
                gow3_log_flush();
            }
            s_direct_phys_alloc += ctx->rdx;
            ret_val = 0;
        } else if (import_idx == 2) {
            /* L-Q3LEjIbgA#libkernel: sceKernelMapDirectMemory(out_addr, length, prot, flags, phys, align) */
            size_t map_sz = ctx->rsi ? ctx->rsi : 0x200000ULL;
            size_t map_align = ctx->r9 ? ctx->r9 : 0x200000ULL;
            /* the GPU pool and other large mappings get memory as they are touched (lazy_mem.c) */
            void *mapped_ptr = map_sz >= (64u << 20) && !s_no_lazy ? lazy_mem_reserve(map_sz) : NULL;
            if (mapped_ptr) {
                mutexLock(&s_dmap_lock);
                if (s_big_dmap_count < BIG_DMAP_MAX) {
                    s_big_dmaps[s_big_dmap_count].addr = (uintptr_t)mapped_ptr;
                    s_big_dmaps[s_big_dmap_count].len = map_sz;
                    s_big_dmaps[s_big_dmap_count].type = dalloc_type(ctx->r8);
                    s_big_dmap_count++;
                }
                s_dmap_generation++;
                mutexUnlock(&s_dmap_lock);
            }
            if (!mapped_ptr) {
                mapped_ptr = guest_heap_alloc(map_sz, map_align);
                dmap_add(mapped_ptr, map_sz, ctx->r8);
            }
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[MEM] MapDirect len=0x%llx prot=0x%llx flags=0x%llx phys=0x%llx align=0x%llx hint=0x%llx -> %p\n",
                        (unsigned long long)ctx->rsi, (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx,
                        (unsigned long long)ctx->r8, (unsigned long long)ctx->r9,
                        ctx->rdi ? (unsigned long long)*(uint64_t*)(uintptr_t)ctx->rdi : 0ULL, mapped_ptr);
                gow3_log_flush();
            }
            if (ctx->rdi) {
                *(uint64_t*)(uintptr_t)ctx->rdi = (uintptr_t)mapped_ptr;
            }
            ret_val = mapped_ptr ? 0 : 0x8002000cULL; /* SCE_KERNEL_ERROR_ENOMEM */
        } else if (import_idx == 313) {
            /* mL8NDH86iQI#libkernel: sceKernelMapNamedFlexibleMemory(addr_inout, len, prot, flags, name) */
            void *mapped_ptr = guest_heap_alloc(ctx->rsi ? ctx->rsi : 0x4000, 0x4000);
            dmap_add(mapped_ptr, ctx->rsi ? ctx->rsi : 0x4000, ~0ull);
            if (ctx->rdi) *(uint64_t*)(uintptr_t)ctx->rdi = (uintptr_t)mapped_ptr;
            ret_val = mapped_ptr ? 0 : 0x8002000cULL;
        } else if (import_idx == 312) {
            /* cQke9UuBQOk#libkernel: sceKernelMunmap(addr, len) */
            dmap_release(ctx->rdi, ctx->rsi, false);
            ret_val = 0;
        } else if (import_idx == 4) {
            /* Ou3iL1abvng#libkernel: __stack_chk_fail() */
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[WARN] __stack_chk_fail chamado (caller RIP=0x%llx, RBP=0x%llx)! Unwinding stack frame para continuar com seguranca.\n",
                        (unsigned long long)ctx->rip, (unsigned long long)ctx->rbp);
                gow3_log_flush();
            }
            if (ctx->rbp >= ctx->stack_bottom && ctx->rbp + 16 <= ctx->stack_top) {
                uint64_t saved_rbp = *(uint64_t*)(uintptr_t)ctx->rbp;
                uint64_t caller_rip = *(uint64_t*)(uintptr_t)(ctx->rbp + 8);
                ctx->rsp = ctx->rbp + 16;
                ctx->rbp = saved_rbp;
                ctx->rip = caller_rip;
                ctx->rax = 0;
                return;
            }
            ret_val = 0;
        } else if (import_idx == 26) {
            /* ZtjspkJQ+vw#libc: _FSin(x) */
            ctx->vec[0].f32[0] = sinf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 16 || import_idx == 383) {
            /* gQX+4GDQjpM#libc: malloc(size) */
            size_t sz = ctx->rdi ? ctx->rdi : 16;
            ret_val = (uint64_t)(uintptr_t)guest_heap_alloc(sz, 16);
        } else if (import_idx == 18 || import_idx == 384) {
            /* tIhsqj0qsFE#libc: free(ptr) */
            guest_heap_free((void*)(uintptr_t)ctx->rdi);
            ret_val = 0;
        } else if (import_idx == 20) {
            /* j4ViWNHEgww#libc: strlen(s) */
            ret_val = ctx->rdi ? (uint64_t)strlen((const char*)(uintptr_t)ctx->rdi) : 0;
        } else if (import_idx == 21 || import_idx == 348) {
            /* Q3VBxCXhUHs#libc: memcpy(dest, src, n) */
            if (ctx->rdi && ctx->rsi && ctx->rdx) {
                memcpy((void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 24) {
            /* 6sJWiWSRuqk#libc: strncpy(dest, src, n) */
            if (ctx->rdi && ctx->rsi) {
                strncpy((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 25) {
            /* +P6FRGH4LfA#libc: memmove(dest, src, n) */
            if (ctx->rdi && ctx->rsi && ctx->rdx) {
                memmove((void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 27 || import_idx == 73) {
            /* tsvEmnenz48#libc: __cxa_atexit, atexit */
            ret_val = 0;
        } else if (import_idx == 28) {
            /* QI-x0SL8jhw#libc: acosf(x) */
            ctx->vec[0].f32[0] = acosf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 29 || import_idx == 349) {
            /* 8zTFvBIAIN8#libc: memset(dest, c, n) */
            if (ctx->rdi && ctx->rdx) {
                memset((void*)(uintptr_t)ctx->rdi, (int)ctx->rsi, (size_t)ctx->rdx);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 30) {
            /* kiZSXIWd9vg#libc: strcpy(dest, src) */
            if (ctx->rdi && ctx->rsi) {
                strcpy((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 31) {
            /* AV6ipCNa4Rw#libc: strcasecmp(s1, s2) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strcasecmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (import_idx == 32) {
            /* aesyjrHVWy4#libc: strncmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strncmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (import_idx == 33) {
            /* 3GPpjQdAMTw#libc: __cxa_guard_acquire(guard) */
            if (ctx->rdi) {
                int64_t *g = (int64_t*)(uintptr_t)ctx->rdi;
                if (*g == 0) {
                    *g = 1;
                    ret_val = 1;
                } else {
                    ret_val = 0;
                }
            } else {
                ret_val = 0;
            }
        } else if (import_idx == 34) {
            /* 9rAeANT2tyE#libc: __cxa_guard_release(guard) */
            if (ctx->rdi) {
                *(int64_t*)(uintptr_t)ctx->rdi = 1;
            }
            ret_val = 0;
        } else if (import_idx == 35) {
            /* weDug8QD-lE#libc: atanf(x) */
            ctx->vec[0].f32[0] = atanf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 36) {
            /* pXvbDfchu6k#libc: strncasecmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strncasecmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (import_idx == 37) {
            /* mXlxhmLNMPg#libc: strtol(str, endptr, base) */
            ret_val = ctx->rdi ? (uint64_t)strtol((const char*)(uintptr_t)ctx->rdi, (char**)(uintptr_t)ctx->rsi, (int)ctx->rdx) : 0;
        } else if (import_idx == 38) {
            /* Ovb2dSJOAuE#libc: strcmp(s1, s2) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strcmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (import_idx == 40) {
            /* ob5xAW4ln-0#libc: strchr(s, c) */
            ret_val = ctx->rdi ? (uint64_t)(uintptr_t)strchr((const char*)(uintptr_t)ctx->rdi, (int)ctx->rsi) : 0;
        } else if (import_idx == 41) {
            /* tcVi5SivF7Q#libc: sprintf(str, format, ...) */
            ret_val = (uint64_t)guest_format_string(ctx, (char*)(uintptr_t)ctx->rdi, 1024,
                                                    (const char*)(uintptr_t)ctx->rsi, false);
        } else if (import_idx == 42) {
            /* GZWjF-YIFFk#libc: asinf(x) */
            ctx->vec[0].f32[0] = asinf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 43) {
            /* jjjRS7l1MPM#libc: _FLog(x) */
            ctx->vec[0].f32[0] = logf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 44) {
            /* 8zsu04XNsZ4#libc: expf(x) */
            ctx->vec[0].f32[0] = expf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 45) {
            /* cpCOXWMgha0#libc: rand() */
            ret_val = (uint64_t)rand();
        } else if (import_idx == 46) {
            /* EH-x713A99c#libc: atan2f(y, x) */
            ctx->vec[0].f32[0] = atan2f(ctx->vec[0].f32[0], ctx->vec[1].f32[0]);
            ret_val = 0;
        } else if (import_idx == 49) {
            /* -2IRUCO--PM#libkernel: sceKernelReadTsc() */
            ret_val = armGetSystemTick();
        } else if (import_idx == 50) {
            /* 1j3S3n-tTW4#libkernel: sceKernelGetTscFrequency() */
            ret_val = armGetSystemTickFreq();
        } else if (import_idx == 57) {
            /* eLdDw6l0-bU#libc: snprintf(str, size, format, ...) */
            ret_val = (uint64_t)guest_format_string(ctx, (char*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi,
                                                    (const char*)(uintptr_t)ctx->rdx, true);
        } else if (import_idx == 58) {
            /* Ls4tzzhimqQ#libc: strcat(dest, src) */
            if (ctx->rdi && ctx->rsi) {
                strcat((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi);
            }
            ret_val = ctx->rdi;
        } else if (import_idx == 59) {
            /* DfivPArhucg#libc: memcmp(s1, s2, n) */
            ret_val = (ctx->rdi && ctx->rsi && ctx->rdx) ? (uint64_t)(int64_t)memcmp((const void*)(uintptr_t)ctx->rdi, (const void*)(uintptr_t)ctx->rsi, (size_t)ctx->rdx) : 0;
        } else if (import_idx == 63) {
            /* viiwFMaNamA#libc: strstr(haystack, needle) */
            ret_val = (ctx->rdi && ctx->rsi) ? (uint64_t)(uintptr_t)strstr((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
        } else if (import_idx == 64) {
            /* NesIgTmfF0Q#libc: bsearch(key, base, nmemb, size, compar) */
            ret_val = (uint64_t)(uintptr_t)guest_bsearch(ctx, (const void*)(uintptr_t)ctx->rdi,
                                                         (const void*)(uintptr_t)ctx->rsi,
                                                         (size_t)ctx->rdx, (size_t)ctx->rcx, ctx->r8);
        } else if (import_idx == 65) {
            /* AEJdIVZTEmo#libc: qsort(base, nmemb, size, compar) */
            guest_qsort(ctx, (void*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi, (size_t)ctx->rdx, ctx->rcx);
            ret_val = 0;
        } else if (import_idx == 67) {
            /* xeYO4u7uyJ0#libc: fopen(path, mode) */
            const char *path = (const char*)(uintptr_t)ctx->rdi;
            const char *mode = (const char*)(uintptr_t)ctx->rsi;
            char resolved[512];
            resolve_ps4_path(path, resolved, sizeof(resolved));
            ret_val = (uint64_t)(uintptr_t)fopen(resolved, mode ? mode : "rb");
        } else if (import_idx == 70) {
            /* uodLYyUip20#libc: fclose(fp) */
            if (ctx->rdi) fclose((FILE*)(uintptr_t)ctx->rdi);
            ret_val = 0;
        } else if (import_idx == 71) {
            /* ZE6RNL+eLbk#libc: tanf(x) */
            ctx->vec[0].f32[0] = tanf(ctx->vec[0].f32[0]);
            ret_val = 0;
        } else if (import_idx == 72) {
            /* bzQExy189ZI#libc: _init_env */
            ret_val = 0;
        } else if (import_idx == 100) {
            /* 1D0H2KNjshE#libc: powf(x, y) */
            ctx->vec[0].f32[0] = powf(ctx->vec[0].f32[0], ctx->vec[1].f32[0]);
            ret_val = 0;
        } else if (import_idx == 89) {
            /* NVadfnzQhHQ#libc: exp(x) */
            ctx->vec[0].f64[0] = exp(ctx->vec[0].f64[0]);
            ret_val = 0;
        } else if (import_idx == 90) {
            /* Ujf3KzMvRmI#libc: memalign(align, size) */
            size_t align = (ctx->rdi >= 16) ? ctx->rdi : 16;
            size_t sz = ctx->rsi ? ctx->rsi : 16;
            ret_val = (uint64_t)(uintptr_t)guest_heap_alloc(sz, align);
        } else if (import_idx == 262) {
            /* 4J2sUJmuHZQ#libkernel: sceKernelGetProcessTime() */
            ret_val = armTicksToNs(armGetSystemTick()) / 1000ULL;
        } else if (import_idx == 169) {
            /* 88Vv-AzHVj8#libc: fmodf(x, y) */
            ctx->vec[0].f32[0] = fmodf(ctx->vec[0].f32[0], ctx->vec[1].f32[0]);
            ret_val = 0;
        } else if (import_idx == 194 || import_idx == 356) {
            /* wLlFkwG9UcQ#libc: time(tloc) */
            time_t cur_t = time(NULL);
            if (ctx->rdi) {
                *(int64_t*)(uintptr_t)ctx->rdi = (int64_t)cur_t;
            }
            ret_val = (uint64_t)cur_t;
        } else if (import_idx == 195 || import_idx == 357) {
            /* efhK-YSUYYQ#libc: localtime(tloc) */
            static struct tm s_local_tm;
            time_t cur_t = ctx->rdi ? *(time_t*)(uintptr_t)ctx->rdi : time(NULL);
            struct tm *res_tm = localtime(&cur_t);
            if (res_tm) s_local_tm = *res_tm;
            ret_val = (uint64_t)(uintptr_t)&s_local_tm;
        } else if (import_idx == 285) {
            /* zr094EQ39Ww#libc: __cxa_pure_virtual */
            if (g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[WARN] __cxa_pure_virtual chamado! Retornando com seguranca.\n");
                gow3_log_flush();
            }
            ret_val = 0;
        } else if (import_idx == 213) {
            /* DYhhWbJSeRg#libSceVideoOut: sceVideoOutColorSettingsSetGamma(settings, gamma): the three channels' gamma
             * (A297: it wrote nothing, and sceVideoOutAdjustColor below read what the game left there) */
            const float gamma = ctx->vec[0].f32[0];
            if (ctx->rdi && gamma >= 0.1f && gamma <= 2.0f) {
                float *settings = (float *)(uintptr_t)ctx->rdi;
                settings[0] = settings[1] = settings[2] = gamma;
                ret_val = 0;
            } else {
                ret_val = 0x80290001; /* SCE_VIDEO_OUT_ERROR_INVALID_VALUE */
            }
        } else if (import_idx == 214) {
            /* pv9CI5VC+R0#libSceVideoOut: sceVideoOutAdjustColor(handle, settings). The game's brightness option (0 to
             * 100) sends gamma 1.2 to 0.8 and draws nothing for it itself (GOW3rehooked 49b77cf): the presentation
             * applies it (A297, gow3_render_dk.cpp PresentWithGamma) */
            extern void gow3_dk_set_gamma(float gamma);
            if (ctx->rsi) gow3_dk_set_gamma(((const float *)(uintptr_t)ctx->rsi)[0]);
            ret_val = 0;
        } else if (import_idx == 170) {
            /* rPo6tV8D9bM#libSceSystemService: sceSystemServiceGetStatus(status) */
            if (ctx->rdi) {
                memset((void*)(uintptr_t)ctx->rdi, 0, 32);
            }
            ret_val = 0;
        } else if (import_idx == 215) {
            /* Up36PTk687E#libSceVideoOut: sceVideoOutOpen(userId, busType, index, param)
               Returns video handle (1) */
            ret_val = 1;
        } else if (import_idx == 216) {
            /* 6kPnj51T62Y#libSceVideoOut: sceVideoOutGetResolutionStatus(handle, status). The game writes 1920x1080
             * into its own record right after (f_0x1f0c..); the rest of the record is filled as shadPS4 does (A357) */
            if (ctx->rsi) {
                int32_t *res = (int32_t*)(uintptr_t)ctx->rsi;
                memset(res, 0, 44);
                res[0] = 1280; /* full_width */
                res[1] = 720;  /* full_height */
                res[2] = 1280; /* pane_width */
                res[3] = 720;  /* pane_height */
                *(uint64_t *)(res + 4) = 3; /* refresh_rate: SCE_VIDEO_OUT_REFRESH_RATE_59_94HZ */
                const float inches = 50.0f; /* screen_size_in_inch; flags and reserved stay 0 */
                memcpy(res + 6, &inches, 4);
            }
            ret_val = 0;
        } else if (import_idx == 102) {
            /* HXzjK9yI30k#libSceVideoOut: sceVideoOutAddFlipEvent(eq, handle, udata) */
            gnm_add_flip_event((int32_t)ctx->rdi, ctx->rdx);
            ret_val = 0;
        } else if (import_idx == 104) {
            /* U46NwOiJpys#libSceVideoOut: sceVideoOutSubmitFlip(handle, index, flipMode, flipArg) */
            {
                static int s_where_logged;
                if (s_where_logged < 3 && g_gow3_log_file) {
                    int host = -1;
                    const char *who = hle_thread_where(&host);
                    fprintf(g_gow3_log_file, "[GPU] sceVideoOutSubmitFlip pela thread %s no host %d\n", who, host);
                    s_where_logged++;
                }
            }
            gnm_flip((int64_t)ctx->rcx);
            runtime_file_skip_video_tick(ctx);
#ifdef __SWITCH__
            gpu_present((int)ctx->rsi);
#endif
            if (g_gow3_log_file) {
                static uint32_t s_flip_count = 0;
                if (++s_flip_count <= 20 || (s_flip_count % 60 == 0)) {
                    fprintf(g_gow3_log_file, "[GPU PRESENT] Frame apresentado via sceVideoOutSubmitFlip! (flip=%u, buf=%d)\n",
                            s_flip_count, (int)ctx->rsi);
                    gow3_log_flush();
                }
            }
            ret_val = 0;
        } else if (import_idx == 105) {
            /* i6-sR91Wt-4#libSceVideoOut: sceVideoOutSetBufferAttribute(attr, pixelFormat, tilingMode, aspectRatio,
             * width, height, pitchInPixel) fills the 40-byte attribute the game then passes to RegisterBuffers (A357:
             * it wrote nothing, so RegisterBuffers read stack leftovers; as shadPS4 video_out.cpp) */
            uint32_t *attr = (uint32_t *)(uintptr_t)ctx->rdi;
            if (attr) {
                const uint64_t *stack = (const uint64_t *)(uintptr_t)ctx->rsp; /* [rsp] is the return address */
                memset(attr, 0, 40);
                attr[0] = (uint32_t)ctx->rsi; /* pixel format */
                attr[1] = (uint32_t)ctx->rdx; /* tiling mode */
                attr[2] = (uint32_t)ctx->rcx; /* aspect ratio */
                attr[3] = (uint32_t)ctx->r8;  /* width */
                attr[4] = (uint32_t)ctx->r9;  /* height */
                attr[5] = (uint32_t)stack[1]; /* pitch in pixels */
            }
            ret_val = 0;
        } else if (import_idx == 106) {
            /* w3BY+tAEiQY#libSceVideoOut: sceVideoOutRegisterBuffers(handle, start, addresses, count, attribute) */
#ifdef __SWITCH__
            const uint32_t *attr = (const uint32_t*)(uintptr_t)ctx->r8; /* format, tiling, aspect, width, height, pitch */
            if (attr && g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[GPU] atributo de video: %08x %08x %08x %08x %08x %08x %08x %08x\n", attr[0], attr[1],
                        attr[2], attr[3], attr[4], attr[5], attr[6], attr[7]);
                gow3_log_flush();
            }
            if (ctx->rdx)
                gpu_register_buffers((int)ctx->rsi, (const uint64_t*)(uintptr_t)ctx->rdx, (int)ctx->rcx,
                                     attr ? attr[3] : 0, attr ? attr[4] : 0);
#endif
            ret_val = 0;
        } else if (import_idx == 273) {
            /* sceAudioOutInit() */
            ret_val = (uint64_t)(int64_t)audio_out_init();
        } else if (import_idx == 274) {
            /* sceAudioOutOpen(user, type, index, length, freq, param) */
            ret_val = (uint64_t)(int64_t)audio_out_open((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx,
                                                        (uint32_t)ctx->rcx, (uint32_t)ctx->r8, (uint32_t)ctx->r9);
        } else if (import_idx == 275) {
            /* sceAudioOutSetVolume(handle, flags, volume[]) */
            ret_val = (uint64_t)(int64_t)audio_out_set_volume((int32_t)ctx->rdi, (int32_t)ctx->rsi, (const int32_t*)(uintptr_t)ctx->rdx);
        } else if (import_idx == 276) {
            /* sceAudioOutGetPortState(handle, state) */
            ret_val = (uint64_t)(int64_t)audio_out_get_port_state((int32_t)ctx->rdi, (void*)(uintptr_t)ctx->rsi);
        } else if (import_idx == 277) {
            /* sceAudioOutClose(handle) */
            ret_val = (uint64_t)(int64_t)audio_out_close((int32_t)ctx->rdi);
        } else if (import_idx == 278) {
            /* sceAudioOutOutputs(params, count) */
            ret_val = (uint64_t)(int64_t)audio_out_outputs((const void*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi);
        } else if (import_idx == 244) {
            /* sceGnmDrawInitDefaultHardwareState200(cmdbuf, size) */
            ret_val = gnm_init_default_hw_state((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi);
        } else if (import_idx == 245) {
            /* sceGnmSetPsShader(cmdbuf, size, ps_regs) */
            ret_val = (uint64_t)(int64_t)gnm_set_ps_shader((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi, (const uint32_t*)(uintptr_t)ctx->rdx);
        } else if (import_idx == 246) {
            /* sceGnmSetVsShader(cmdbuf, size, vs_regs, modifier) */
            ret_val = (uint64_t)(int64_t)gnm_set_vs_shader((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi, (const uint32_t*)(uintptr_t)ctx->rdx, (uint32_t)ctx->rcx);
        } else if (import_idx == 247) {
            /* sceGnmSetCsShader(cmdbuf, size, cs_regs) */
            ret_val = (uint64_t)(int64_t)gnm_set_cs_shader((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi, (const uint32_t*)(uintptr_t)ctx->rdx);
        } else if (import_idx == 248 || import_idx == 249) {
            /* sceGnmInsertSetMarker / sceGnmInsertPushMarker(cmdbuf, size, marker) */
            ret_val = (uint64_t)(int64_t)gnm_insert_marker((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi, (const char*)(uintptr_t)ctx->rdx,
                                                           import_idx == 248 ? 0x68750003u : 0x68750001u);
        } else if (import_idx == 250) {
            /* sceGnmInsertPopMarker(cmdbuf, size) */
            ret_val = (uint64_t)(int64_t)gnm_insert_pop_marker((uint32_t*)(uintptr_t)ctx->rdi, (uint32_t)ctx->rsi);
        } else if (import_idx == 251) {
            /* sceGnmSubmitCommandBuffers(count, dcb_addrs, dcb_sizes, ccb_addrs, ccb_sizes) */
            ret_val = (uint64_t)(int64_t)gnm_submit((uint32_t)ctx->rdi, (const uint64_t*)(uintptr_t)ctx->rsi, (const uint32_t*)(uintptr_t)ctx->rdx,
                                                    (const uint64_t*)(uintptr_t)ctx->rcx, (const uint32_t*)(uintptr_t)ctx->r8);
        } else if (import_idx == 252) {
            /* sceGnmAddEqEvent(eq, id, udata) */
            gnm_add_eq_event((int32_t)ctx->rdi, ctx->rsi, ctx->rdx);
            ret_val = 0;
        } else if (import_idx == 253) {
            /* sceGnmSubmitDone() */
            ret_val = 0;
        } else if (import_idx == 254) {
            /* sceGnmIsUserPaEnabled() */
            ret_val = 0;
        } else if (import_idx == 103) {
            /* fzyMKs9kim0#libkernel: sceKernelWaitEqueue(eq, events, num, out_count, timeout) */
            ret_val = (uint64_t)(int64_t)gnm_wait_equeue((int32_t)ctx->rdi, (void*)(uintptr_t)ctx->rsi, (int)ctx->rdx, (int32_t*)(uintptr_t)ctx->rcx, (uint32_t*)(uintptr_t)ctx->r8);
        } else if (import_idx == 218) {
            /* fffwELXNVFA#libc: fprintf(stream, fmt, ...) */
            if (ctx->rsi && g_gow3_log_file) {
                const char *fmt = (const char*)(uintptr_t)ctx->rsi;
                if (strstr(fmt, "%-20s") && ctx->rdx > 0x1000) {
                    fprintf(g_gow3_log_file, "[GAME fprintf] WAD_STATS: WAD %s (fSize=%llu)\n",
                            (const char*)(uintptr_t)ctx->rdx, (unsigned long long)ctx->rcx);
                } else {
                    fprintf(g_gow3_log_file, "[GAME fprintf] %s\n", fmt);
                }
                gow3_log_flush();
            }
            ret_val = 0;
        } else if (import_idx == 48) {
            /* 1n37q1Bvc5Y#libSceSystemService: sceSystemServiceGetDisplaySafeAreaInfo(info) */
            if (ctx->rdi) {
                *(float*)(uintptr_t)ctx->rdi = 1.0f; /* 100% full screen for Switch */
            }
            ret_val = 0;
        } else if (import_idx == 93) {
            /* 6UgtwV+0zb4#libkernel: scePthreadCreate(thread, attr, entry, arg, name) */
            static uint64_t s_thread_seq = 1;
            const char *th_name = ctx->r8 ? (const char*)(uintptr_t)ctx->r8 : "unnamed";
            bool is_autosave = false;
            if (ctx->image_base && ctx->rdi == (ctx->image_base + 0x14fab98ULL)) {
                is_autosave = true;
            } else if (th_name && (strstr(th_name, "LoadUnlocksPrefs") || strstr(th_name, "AutoSave") || strstr(th_name, "SaveUnlocksPrefs"))) {
                is_autosave = true;
            }

            if (is_autosave) {
                if (ctx->rdi) {
                    *(uint64_t*)(uintptr_t)ctx->rdi = 0; /* thread finished */
                }
                if (ctx->image_base) {
                    *(uint64_t*)(ctx->image_base + 0x14fab98ULL) = 0;
                    uint64_t *status_ptr_addr = (uint64_t*)(ctx->image_base + 0x14faac0ULL);
                    if (*status_ptr_addr) {
                        *(uint32_t*)(*status_ptr_addr) = 1;
                    }
                    *(uint32_t*)(ctx->image_base + 0x44dfd8ULL) = 1;
                    *(uint32_t*)(ctx->image_base + 0x14faadcULL) = 0;
                    *(uint32_t*)(ctx->image_base + 0x14faaccULL) = 0;
                }
                if (g_gow3_log_file) {
                    fprintf(g_gow3_log_file, "[HLE PTHREAD] scePthreadCreate: Thread '%s' marcada como concluida imediatamente\n", th_name);
                    gow3_log_flush();
                }
            } else {
                if (ctx->rdi) {
                    *(uint64_t*)(uintptr_t)ctx->rdi = 0x5000 + (s_thread_seq++);
                }
            }
            ret_val = 0;
        } else if (import_idx == 81) {
            /* aI+OeCz8xrQ#libkernel: scePthreadSelf() */
            ret_val = 0x5001;
        } else if (import_idx == 91) {
            /* fZo48un7LK4#libSceSystemService: sceSystemServiceParamGetInt(paramId, value) */
            if (ctx->rsi) {
                *(int32_t*)(uintptr_t)ctx->rsi = 0;
            }
            ret_val = 0;
        } else if (import_idx == 101) {
            /* D0OdFMjp46I#libkernel: sceKernelCreateEqueue(eq, name) */
            static int32_t s_equeue_id = 1;
            if (ctx->rdi) {
                *(int32_t*)(uintptr_t)ctx->rdi = s_equeue_id++;
            }
            ret_val = 0;
        } else if (import_idx == 161) {
            /* bfgo2Otmqz0#libSceFios2: sceFiosOpIsDone(op) -> 1 (true) */
            ret_val = 1;
        } else if (import_idx == 164) {
            /* er6TkQFUvp0#libSceFios2: sceFiosFHOpen(params, out_fh, path, flags) */
            const char *path = NULL;
            int32_t *p_fh = NULL;
            if (ctx->rdx >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rdx;
                p_fh = (int32_t*)(uintptr_t)ctx->rsi;
            } else if (ctx->rsi >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rsi;
                p_fh = (int32_t*)(uintptr_t)ctx->rcx;
            }
            uint64_t sz = 0;
            int fh = fios_open_file(path, &sz);
            if (p_fh) {
                *p_fh = fh;
            }
            ret_val = s_next_fios_op++;
        } else if (import_idx == 173) {
            /* FdjoqFQOlt0#libSceFios2: sceFiosFHGetSize(fh) */
            ret_val = fios_get_size((int)ctx->rdi);
        } else if (import_idx == 85) {
            /* rR8wq7YFRZs#libSceFios2: sceFiosFHRead(attr, fh, buf, size) */
            int fh = (int)ctx->rsi;
            void *buf = (void*)(uintptr_t)ctx->rdx;
            size_t sz = (size_t)ctx->rcx;
            fios_read_sync(fh, buf, sz, -1);
            ret_val = s_next_fios_op++;
        } else if (import_idx == 86) {
            /* SnoQQWnGK9I#libSceFios2: sceFiosOpWait(op) */
            ret_val = 0;
        } else if (import_idx == 79) {
            /* b44anV2D7K0#libSceFios2: sceFiosFHOpenSync(attr, out_fh, path, params) */
            const char *path = NULL;
            int32_t *p_fh = NULL;
            if (ctx->rdx >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rdx;
                p_fh = (int32_t*)(uintptr_t)ctx->rsi;
            } else if (ctx->rsi >= 0x1000) {
                path = (const char*)(uintptr_t)ctx->rsi;
                p_fh = (int32_t*)(uintptr_t)ctx->rcx;
            }
            uint64_t sz = 0;
            int fh = fios_open_file(path, &sz);
            if (p_fh) {
                *p_fh = fh;
            }
            ret_val = fios_has_real_fp(fh) ? 0 : (uint64_t)-1;
        } else if (import_idx == 80) {
            /* AOujSGqU+ms#libSceFios2: sceFiosFHCloseSync(attr, fh) */
            int fh = (int)ctx->rsi ? (int)ctx->rsi : (int)ctx->rdi;
            fios_close_file(fh);
            ret_val = 0;
        } else if (import_idx == 87) {
            /* +FRvKknUj1I#libSceFios2: sceFiosOpGetActualCount(op) */
            ret_val = (uint64_t)(s_last_fios_read_count > 0 ? s_last_fios_read_count : 1);
        } else if (import_idx == 168) {
            /* Bn2ZF4ZjeuQ#libSceFios2: sceFiosFHReadSync(attr, fh, buf, size, offset) */
            int fh = (int)ctx->rsi;
            void *buf = (void*)(uintptr_t)ctx->rdx;
            size_t sz = (size_t)ctx->rcx;
            int64_t offset = (int64_t)ctx->r8;
            ret_val = (uint64_t)fios_read_sync(fh, buf, sz, offset);
        } else if (import_idx == 167) {
            /* xReSebwKApA#libSceFios2: sceFiosFHSeek(attr, fh, offset, whence) */
            int fh = (int)ctx->rsi;
            int64_t offset = (int64_t)ctx->rdx;
            int whence = (int)ctx->rcx;
            ret_val = (uint64_t)fios_seek(fh, offset, whence);
        } else if (import_idx == 255 || import_idx == 347) {
            /* Q2V+iqvjgC0#libc: vsnprintf(str, size, format, ap) */
            char *buf = (char*)(uintptr_t)ctx->rdi;
            size_t max_sz = (size_t)ctx->rsi;
            const char *fmt = (const char*)(uintptr_t)ctx->rdx;
            if (buf && max_sz > 0) {
                if (fmt && ctx->image_base && (uintptr_t)fmt >= ctx->image_base && (uintptr_t)fmt < ctx->image_base + 0x10000000ULL) {
                    uint32_t *va_struct = (uint32_t*)(uintptr_t)ctx->rcx;
                    if (va_struct && ctx->rcx >= ctx->stack_bottom && ctx->rcx <= ctx->stack_top) {
                        uint32_t gp_offset = va_struct[0];
                        uintptr_t reg_save = *(uintptr_t*)(uintptr_t)(ctx->rcx + 16);
                        if (!strchr(fmt, '%')) {
                            strncpy(buf, fmt, max_sz - 1);
                            buf[max_sz - 1] = '\0';
                        } else if (reg_save && reg_save >= ctx->stack_bottom && reg_save <= ctx->stack_top) {
                            uint64_t *arg_regs = (uint64_t*)(reg_save + gp_offset);
                            snprintf(buf, max_sz, fmt, arg_regs[0], arg_regs[1], arg_regs[2], arg_regs[3]);
                            buf[max_sz - 1] = '\0';
                        } else {
                            strncpy(buf, fmt, max_sz - 1);
                            buf[max_sz - 1] = '\0';
                        }
                    } else {
                        strncpy(buf, fmt, max_sz - 1);
                        buf[max_sz - 1] = '\0';
                    }
                    ret_val = (uint64_t)strlen(buf);
                    if (g_gow3_log_file && buf[0]) {
                        fprintf(g_gow3_log_file, "[GAME LOG] %s\n", buf);
                        gow3_log_flush();
                    }
                } else {
                    buf[0] = '\0';
                    ret_val = 0;
                }
            } else {
                ret_val = 0;
            }
        } else {
            import_known = false;
        }

        bool is_quiet_libc = (import_idx == 255 || import_idx == 20 || import_idx == 21 ||
                              import_idx == 24 || import_idx == 25 || import_idx == 29 ||
                              import_idx == 30 || import_idx == 31 || import_idx == 32 ||
                              import_idx == 36 || import_idx == 37 || import_idx == 38 ||
                              import_idx == 40 || import_idx == 41 || import_idx == 45 ||
                              import_idx == 49 || import_idx == 50 || import_idx == 57 ||
                              import_idx == 58 || import_idx == 59 || import_idx == 63 ||
                              import_idx == 97 || import_idx == 98 || import_idx == 99 ||
                              import_idx == 194 || import_idx == 262 || import_idx == 170);
        /* Only imports without an implementation are logged: the first calls of each one, then a
         * count at every power of two. Each line is an SD card write on the console, and stubs
         * called every frame (Ajm) used to cost more time than the game itself. */
        if (g_gow3_log_file && !is_quiet_libc && !import_known && import_idx < X64_MAX_IMPORTS) {
            static uint64_t s_stub_calls[X64_MAX_IMPORTS];
            uint64_t n = ++s_stub_calls[import_idx];
            if (n <= 3) {
                fprintf(g_gow3_log_file, "[HLE SCE] Stub chamada (idx=%llu, RVA=0x%llx, RIP=0x%llx), retornando 0x%llx\n",
                        (unsigned long long)import_idx, (unsigned long long)target_rva,
                        (unsigned long long)ctx->rip, (unsigned long long)ret_val);
                gow3_log_flush();
            } else if (n >= 1024 && !(n & (n - 1))) {
                fprintf(g_gow3_log_file, "[HLE SCE] Stub idx=%llu ja chamado %llu vezes\n",
                        (unsigned long long)import_idx, (unsigned long long)n);
                gow3_log_flush();
            }
        }
        if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
            ctx->rip = *(uint64_t*)ctx->rsp;
            ctx->rsp += 8;
            ctx->rax = ret_val;
        }
        return;
    }

    if (!ctx->dispatch_table || ctx->dispatch_count == 0) {
        if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[X64 ERRO] Nenhuma tabela de despacho para RVA 0x%llx\n", (unsigned long long)target_addr);
            gow3_log_flush();
        }
        fprintf(stderr, "X64 Dispatch Error: no dispatch table configured for target 0x%llx\n",
                (unsigned long long)target_addr);
        ctx->terminated = true;
        return;
    }
    /* Binary search in sorted dispatch table */
    size_t lo = 0;
    size_t hi = ctx->dispatch_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ctx->dispatch_table[mid].rva == target_rva) {
            ctx->rip = target_addr;
            s_dispatch_count++;
            if ((s_dispatch_count <= 50 || (s_dispatch_count & 0xFFFFF) == 0) && g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[X64 HEARTBEAT #%llu] Despachando RVA 0x%llx (caller RIP=0x%llx)\n",
                        (unsigned long long)s_dispatch_count, (unsigned long long)target_rva,
                        (unsigned long long)(ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top ? *(uint64_t*)ctx->rsp : 0));
                gow3_log_flush();
            }
            /* Guest function calls are the preemption points between guest threads */
            if (__builtin_expect((ctx->preempt_tick & 0xFF) == 0, 0)) x64_preempt_point(ctx);
            uint64_t entry_rsp = ctx->rsp;
            x64_watch_check(ctx, ctx->dispatch_table[mid].rva | 0x80000000ULL);
            int tslot = s_trace_count ? x64_trace_slot(target_rva) : -1;
            uint64_t tret = 0;
            if (tslot >= 0 && g_gow3_log_file) {
                s_trace_calls[tslot]++;
                tret = *(uint64_t*)ctx->rsp - ctx->image_base;
                fprintf(g_gow3_log_file, "[TRACE] -> f_0x%llx(rdi=0x%llx, rsi=0x%llx, rdx=0x%llx, rcx=0x%llx, r8=0x%llx) ret=0x%llx\n",
                        (unsigned long long)target_rva, (unsigned long long)ctx->rdi, (unsigned long long)ctx->rsi,
                        (unsigned long long)ctx->rdx, (unsigned long long)ctx->rcx, (unsigned long long)ctx->r8,
                        (unsigned long long)tret);
            }
#ifdef X64_STRICT_MEM
            uint64_t saved_callee[6] = {ctx->rbx, ctx->rbp, ctx->r12, ctx->r13, ctx->r14, ctx->r15};
#endif
            ctx->dispatch_table[mid].func(ctx);
#ifdef X64_STRICT_MEM
            /* System V: functions preserve rbx, rbp, r12-r15 (a translation bug otherwise) */
            if (ctx->rsp == entry_rsp + 8 &&
                (saved_callee[0] != ctx->rbx || saved_callee[1] != ctx->rbp || saved_callee[2] != ctx->r12 ||
                 saved_callee[3] != ctx->r13 || saved_callee[4] != ctx->r14 || saved_callee[5] != ctx->r15)) {
                static uint32_t s_callee_reports;
                if (s_callee_reports < 32 && g_gow3_log_file) {
                    s_callee_reports++;
                    static const char *names[6] = {"rbx", "rbp", "r12", "r13", "r14", "r15"};
                    uint64_t now[6] = {ctx->rbx, ctx->rbp, ctx->r12, ctx->r13, ctx->r14, ctx->r15};
                    for (int k = 0; k < 6; k++)
                        if (saved_callee[k] != now[k])
                            fprintf(g_gow3_log_file, "[CALLEE-SAVED] RVA 0x%llx alterou %s: 0x%llx -> 0x%llx\n",
                                    (unsigned long long)target_rva, names[k],
                                    (unsigned long long)saved_callee[k], (unsigned long long)now[k]);
                    gow3_log_flush();
                }
            }
#endif
            x64_watch_check(ctx, ctx->dispatch_table[mid].rva);
            if (tslot >= 0 && g_gow3_log_file) {
                fprintf(g_gow3_log_file, "[TRACE] <- f_0x%llx = 0x%llx\n", (unsigned long long)target_rva, (unsigned long long)ctx->rax);
                gow3_log_flush();
            }
            /* Every call/tail-call pops exactly its return address: anything else is a translation bug */
            if (ctx->rsp != entry_rsp + 8 && g_gow3_log_file) {
                static uint32_t s_imbalance_logs = 0;
                if (s_imbalance_logs < 200) {
                    s_imbalance_logs++;
                    fprintf(g_gow3_log_file, "[STACK IMBALANCE] RVA 0x%llx: rsp delta=%lld (esperado +8), ret=0x%llx\n",
                            (unsigned long long)target_rva, (long long)(ctx->rsp - entry_rsp),
                            (unsigned long long)(ctx->rip - ctx->image_base));
                    gow3_log_flush();
                }
            }
            return;
        } else if (ctx->dispatch_table[mid].rva < target_rva) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    if (g_gow3_log_file) {
        #define UNMAPPED_CACHE_SIZE 256
        static struct {
            uint64_t rva;
            uint32_t count;
        } s_unmapped_history[UNMAPPED_CACHE_SIZE];
        
        uint32_t slot = (uint32_t)((target_rva ^ (target_rva >> 8)) % UNMAPPED_CACHE_SIZE);
        uint32_t count = 0;
        if (s_unmapped_history[slot].rva == target_rva) {
            count = ++s_unmapped_history[slot].count;
        } else {
            s_unmapped_history[slot].rva = target_rva;
            s_unmapped_history[slot].count = 1;
            count = 1;
        }

        if (count <= 3) {
            fprintf(g_gow3_log_file, "[X64 DESPACHO] RVA 0x%llx nao mapeado na tabela estatica (RIP=0x%llx, #%u)\n",
                    (unsigned long long)target_rva, (unsigned long long)ctx->rip, count);
            gow3_log_flush();
        } else if (count == 4) {
            fprintf(g_gow3_log_file, "[X64 DESPACHO] RVA 0x%llx repetindo continuamente... suprimindo repeticoes.\n",
                    (unsigned long long)target_rva);
            gow3_log_flush();
        }
    }
    /* If called as a function (return address is on the guest stack),
       pop return address and return 0 (success) to keep execution alive and stack balanced */
    if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
        uint64_t ret_addr = *(uint64_t*)ctx->rsp;
        if (ctx->image_base && ret_addr >= ctx->image_base && ret_addr < ctx->image_base + 0x4000000ULL) {
            ctx->rsp += 8;
            ctx->rip = ret_addr;
            ctx->rax = 0; /* default success return code */
            return;
        }
    }

    if (target_rva == 0) {
        ctx->terminated = true;
        return;
    }
}

/* Fast path for calls between recompiled functions (game code and libSceFios2): a direct-mapped
 * cache in front of the table lookup, and none of the import/HLE handling of the slow path.
 * Debug features (strict checks, watchpoints, traces, heartbeat logs) stay on the slow path. */
#define DISPATCH_CACHE 8192
/* A286 (plan B): one 64-bit word per slot, so threads on other cores never see a torn entry: the rva in the low half,
 * the function as a signed offset from x64_dispatch in the high half (the NRO's text is ~36 MB). One load instead of a
 * pointer to the table's entry and two loads behind it (the table is ~0.5 MB: its entries miss the L1) */
static uint64_t s_dispatch_cache[DISPATCH_CACHE];

/* A328: the imports that run without the HLE lock (memcpy/memset, _FSin, the mutexes, the Gnm shader setters...) are
 * ~1 million calls a second in fights, and each went through the slow path: calls into hle.c and pcrt_bridge.c, the
 * range checks, the chain of import_idx tests (memset is the 30th) and the quiet-libc list. Each import is classed on
 * its first call with the slow path's own tests, in its order: a fast one then does only what the slow path would (the
 * RVA history, the sampled call count, the preemption tick, the handler and the return). One function pointer per
 * import: a single load, and threads never see half a classification. Console (Olympia), "impfast 1" against 0 in the
 * same session: 52.01 against 51.74 fps in the cave (four rounds of five), 28.90 against 27.44 in the fight. */
int g_gow3_impfast = 1;
static HleFn s_imp_fast[X64_MAX_IMPORTS]; /* NULL: not classed yet */

uint8_t g_imp_direct[X64_MAX_IMPORTS]; /* A338 (x64ctx.h) */
static int imp_direct_ok(uint64_t idx, HleFn fn);
static const uint16_t s_imp_direct_idx[] = {20, 21, 25, 26, 28, 29, 35, 42, 44, 46}; /* scripts/import_calls.py MODELS */

void gow3_set_impfast(int mode) {
    g_gow3_impfast = mode;
    for (size_t k = 0; k < sizeof(s_imp_direct_idx) / sizeof(s_imp_direct_idx[0]); k++) {
        const uint64_t idx = s_imp_direct_idx[k];
        const HleFn fn = __atomic_load_n(&s_imp_fast[idx], __ATOMIC_RELAXED);
        __atomic_store_n(&g_imp_direct[idx], (uint8_t)(fn && imp_direct_ok(idx, fn)), __ATOMIC_RELAXED);
    }
}

static uint64_t imp_slow(X64Ctx *ctx) { (void)ctx; return 0; } /* marker only, never called */

/* the slow path's chain branches, unchanged; A338: their work in the x64_imp_* the translated code also calls */
uint64_t x64_imp_memcpy(uint64_t dst, uint64_t src, uint64_t n) {
    if (dst && src && n) memcpy((void*)(uintptr_t)dst, (const void*)(uintptr_t)src, (size_t)n);
    return dst;
}
uint64_t x64_imp_memmove(uint64_t dst, uint64_t src, uint64_t n) {
    if (dst && src && n) memmove((void*)(uintptr_t)dst, (const void*)(uintptr_t)src, (size_t)n);
    return dst;
}
uint64_t x64_imp_memset(uint64_t dst, uint64_t c, uint64_t n) {
    if (dst && n) memset((void*)(uintptr_t)dst, (int)c, (size_t)n);
    return dst;
}
uint64_t x64_imp_strlen(uint64_t s) { return s ? (uint64_t)strlen((const char*)(uintptr_t)s) : 0; }
static uint64_t imp_memcpy(X64Ctx *ctx) { return x64_imp_memcpy(ctx->rdi, ctx->rsi, ctx->rdx); }
static uint64_t imp_memmove(X64Ctx *ctx) { return x64_imp_memmove(ctx->rdi, ctx->rsi, ctx->rdx); }
static uint64_t imp_memset(X64Ctx *ctx) { return x64_imp_memset(ctx->rdi, ctx->rsi, ctx->rdx); }

static uint64_t imp_strlen(X64Ctx *ctx) { return x64_imp_strlen(ctx->rdi); }
static uint64_t imp_strcmp(X64Ctx *ctx) {
    return (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strcmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi) : 0;
}
static uint64_t imp_strncmp(X64Ctx *ctx) {
    return (ctx->rdi && ctx->rsi) ? (uint64_t)(int64_t)strncmp((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi,
                                                              (size_t)ctx->rdx) : 0;
}
static uint64_t imp_acosf(X64Ctx *ctx) { ctx->vec[0].f32[0] = acosf(ctx->vec[0].f32[0]); return 0; }
static uint64_t imp_asinf(X64Ctx *ctx) { ctx->vec[0].f32[0] = asinf(ctx->vec[0].f32[0]); return 0; }
static uint64_t imp_atanf(X64Ctx *ctx) { ctx->vec[0].f32[0] = atanf(ctx->vec[0].f32[0]); return 0; }
static uint64_t imp_expf(X64Ctx *ctx) { ctx->vec[0].f32[0] = expf(ctx->vec[0].f32[0]); return 0; }
static uint64_t imp_atan2f(X64Ctx *ctx) { ctx->vec[0].f32[0] = atan2f(ctx->vec[0].f32[0], ctx->vec[1].f32[0]); return 0; }
/* A338: the same on the caller's registers (lane 0 replaced, lanes 1-3 kept, as the stores above leave them) */
static inline xv128 lane0(xv128 v, float f) { xv_f32 r = (xv_f32)v; r[0] = f; return (xv128)r; }
xv128 x64_imp_acosf(xv128 x) { return lane0(x, acosf(((xv_f32)x)[0])); }
xv128 x64_imp_asinf(xv128 x) { return lane0(x, asinf(((xv_f32)x)[0])); }
xv128 x64_imp_atanf(xv128 x) { return lane0(x, atanf(((xv_f32)x)[0])); }
xv128 x64_imp_expf(xv128 x) { return lane0(x, expf(((xv_f32)x)[0])); }
xv128 x64_imp_atan2f(xv128 y, xv128 x) { return lane0(y, atan2f(((xv_f32)y)[0], ((xv_f32)x)[0])); }
int hle_libc_is_fsin(HleFn fn); /* hle_libc.c */
/* the function each import of s_imp_direct_idx must be bound to for its call sites to do its work themselves */
static int imp_direct_ok(uint64_t idx, HleFn fn) {
    if (!g_gow3_impfast || g_import_redirect[idx]) return 0;
    switch (idx) {
    case 20: return fn == imp_strlen;
    case 21: return fn == imp_memcpy;
    case 25: return fn == imp_memmove;
    case 26: return hle_libc_is_fsin(fn);
    case 28: return fn == imp_acosf;
    case 29: return fn == imp_memset;
    case 35: return fn == imp_atanf;
    case 42: return fn == imp_asinf;
    case 44: return fn == imp_expf;
    case 46: return fn == imp_atan2f;
    default: return 0;
    }
}
static uint64_t imp_read_tsc(X64Ctx *ctx) { (void)ctx; return armGetSystemTick(); }
static uint64_t imp_tsc_freq(X64Ctx *ctx) { (void)ctx; return armGetSystemTickFreq(); }

static __attribute__((noinline)) HleFn imp_classify(uint64_t idx) {
    HleFn fn = imp_slow;
    /* x64_dispatch: the lock unless redirected or pure; slow path: redirect, memory release, HLE function, PC runtime
     * (never libc or libkernel), the chain (each index below in a branch of its own there) */
    if (!g_import_redirect[idx] && hle_import_is_pure(idx) && !mem_release_kind(idx)) {
        const char *name = hle_import_name(idx);
        HleFn hle = hle_lookup(idx);
        if (hle) fn = hle;
        else if (name && (strstr(name, "#libc") || strstr(name, "#libSceLibcInternal") || strstr(name, "#libkernel"))) {
            if (idx == 21 || idx == 348) fn = imp_memcpy;
            else if (idx == 25) fn = imp_memmove;
            else if (idx == 29 || idx == 349) fn = imp_memset;
            else if (idx == 20) fn = imp_strlen;
            else if (idx == 38) fn = imp_strcmp;
            else if (idx == 32) fn = imp_strncmp;
            else if (idx == 28) fn = imp_acosf;
            else if (idx == 42) fn = imp_asinf;
            else if (idx == 35) fn = imp_atanf;
            else if (idx == 44) fn = imp_expf;
            else if (idx == 46) fn = imp_atan2f;
            else if (idx == 49) fn = imp_read_tsc;
            else if (idx == 50) fn = imp_tsc_freq;
        }
    }
    __atomic_store_n(&s_imp_fast[idx], fn, __ATOMIC_RELAXED);
    if (imp_direct_ok(idx, fn)) __atomic_store_n(&g_imp_direct[idx], 1, __ATOMIC_RELAXED);
    return fn;
}

static inline void imp_call(X64Ctx *ctx, uint64_t target_addr, uint64_t idx, HleFn fn) {
    const uint32_t tick = ++ctx->preempt_tick;
    ctx->rva_hist[tick & 31] =
        ctx->image_base && target_addr >= ctx->image_base ? target_addr - ctx->image_base : target_addr;
    if (!(tick & 7)) g_import_calls[idx] += 8;
    if (__builtin_expect((tick & 0x3FF) == 0, 0)) hle_thread_preempt();
    const uint64_t ret_val = fn(ctx);
    if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
        ctx->rip = *(uint64_t*)ctx->rsp;
        ctx->rsp += 8;
        ctx->rax = ret_val;
    }
}

void x64_dispatch(X64Ctx *ctx, uint64_t target_addr) {
#ifndef X64_STRICT_MEM
    uint64_t rva = ctx->image_base && target_addr >= ctx->image_base ? target_addr - ctx->image_base : target_addr;
    if (((rva >= 0x100 && rva < 0x2e9c90ULL) || (rva >= 0x1c30000ULL && rva < 0x1db0000ULL)) &&
        !s_watch_ptr && !s_trace_count) {
        uint32_t slot = (uint32_t)(rva >> 4) & (DISPATCH_CACHE - 1);
        const uint64_t packed = __atomic_load_n(&s_dispatch_cache[slot], __ATOMIC_RELAXED);
        X64Func func = (uint32_t)packed == (uint32_t)rva
                           ? (X64Func)((uintptr_t)&x64_dispatch + (uintptr_t)(intptr_t)(int32_t)(uint32_t)(packed >> 32))
                           : NULL;
        if (!func) {
            size_t lo = 0, hi = ctx->dispatch_count;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (ctx->dispatch_table[mid].rva < rva) lo = mid + 1;
                else hi = mid;
            }
            if (lo < ctx->dispatch_count && ctx->dispatch_table[lo].rva == rva) {
                func = ctx->dispatch_table[lo].func;
                const intptr_t off = (intptr_t)((uintptr_t)func - (uintptr_t)&x64_dispatch);
                if (off == (intptr_t)(int32_t)off)
                    __atomic_store_n(&s_dispatch_cache[slot], (uint64_t)(uint32_t)(int32_t)off << 32 | (uint32_t)rva, __ATOMIC_RELAXED);
            }
        }
        if (func) {
            const uint32_t tick = ++ctx->preempt_tick;
            ctx->rva_hist[tick & 31] = rva;
            ctx->rip = target_addr;
            if (__builtin_expect((tick & 0xFF) == 0, 0)) x64_preempt_point(ctx);
            func(ctx);
            return;
        }
    }
#endif
    /* HLE code (imports, the libc module) runs under the HLE lock, recompiled code without it */
    uint64_t idx = UINT64_MAX;
    if (target_addr >= 0x70000000ULL && target_addr < 0x70000000ULL + X64_MAX_IMPORTS) {
        idx = target_addr - 0x70000000ULL;
    } else {
        uint64_t r = ctx->image_base && target_addr >= ctx->image_base ? target_addr - ctx->image_base : target_addr;
        if (r >= 0x2e9c90ULL && r <= 0x2eae40ULL && !((r - 0x2e9c90ULL) & 0xf)) idx = (r - 0x2e9c90ULL) >> 4;
        else if (r >= 0x1b50000ULL && r < 0x1c30000ULL) idx = X64_MAX_IMPORTS; /* libc module */
    }
    if (idx < X64_MAX_IMPORTS && g_gow3_impfast) {
        HleFn fast = __atomic_load_n(&s_imp_fast[idx], __ATOMIC_RELAXED);
        if (__builtin_expect(!fast, 0)) fast = imp_classify(idx);
        if (fast != imp_slow && !g_import_redirect[idx]) {
            imp_call(ctx, target_addr, idx, fast);
            return;
        }
    }
    bool locked = idx != UINT64_MAX && !(idx < X64_MAX_IMPORTS && (g_import_redirect[idx] || hle_import_is_pure(idx)));
    if (locked) {
        hle_lock_site(idx < X64_MAX_IMPORTS ? (uint32_t)idx : HLE_SITE_OTHER);
        hle_lock();
    }
    x64_dispatch_slow(ctx, target_addr);
    if (locked) hle_unlock();
}

void x64_unimpl(X64Ctx *ctx, uint64_t rva, const char *mnemonic) {
    /* Rate-limit: log each unimplemented RVA at most 3 times */
    static struct { uint64_t rva; uint32_t count; } s_unimpl_hist[128];
    uint32_t slot = (uint32_t)((rva ^ (rva >> 7)) % 128);
    if (s_unimpl_hist[slot].rva == rva) {
        if (++s_unimpl_hist[slot].count > 3) return;
    } else {
        s_unimpl_hist[slot].rva = rva;
        s_unimpl_hist[slot].count = 1;
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[X64 UNIMPL] Instrucao '%s' no RVA 0x%llx (RIP=0x%llx)\n",
                mnemonic ? mnemonic : "unknown", (unsigned long long)rva, (unsigned long long)ctx->rip);
        gow3_log_flush();
    }
    fprintf(stderr, "X64 Recomp Warning: Unimplemented instruction '%s' at RVA 0x%llx (RIP=0x%llx)\n",
            mnemonic ? mnemonic : "unknown",
            (unsigned long long)rva,
            (unsigned long long)ctx->rip);
    /* Allow execution to proceed without killing the engine */
}
