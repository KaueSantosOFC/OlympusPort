#ifndef X64CTX_H
#define X64CTX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 256-bit Vector / XMM / YMM Register Representation */
typedef union {
    uint8_t  u8[32];
    uint16_t u16[16];
    uint32_t u32[8];
    uint64_t u64[4];
    int8_t   s8[32];
    int16_t  s16[16];
    int32_t  s32[8];
    int64_t  s64[4];
    float    f32[8];
    double   f64[4];
} X64Vec;

struct X64Ctx;
typedef void (*X64Func)(struct X64Ctx *ctx);

typedef struct {
    uint64_t rva;
    X64Func  func;
} X64DispatchEntry;

typedef struct X64Ctx {
    /* 16 General Purpose 64-bit Registers */
    union {
        struct {
            uint64_t rax, rcx, rdx, rbx;
            uint64_t rsp, rbp, rsi, rdi;
            uint64_t r8,  r9,  r10, r11;
            uint64_t r12, r13, r14, r15;
        };
        uint64_t gpr[16];
    };

    /* Instruction Pointer */
    uint64_t rip;

    /* Architectural Arithmetic Flags (Explicitly computed) */
    uint8_t cf; /* Carry */
    uint8_t pf; /* Parity (least significant byte) */
    uint8_t af; /* Auxiliary carry (BCD) */
    uint8_t zf; /* Zero */
    uint8_t sf; /* Sign */
    uint8_t of; /* Overflow */
    uint8_t df; /* Direction flag (0 = increment, 1 = decrement) */

    /* SSE / AVX Registers */
    X64Vec vec[16];

    /* Segment Bases */
    uint64_t fs_base;
    uint64_t gs_base;

    /* Relocation and Environment Base */
    uintptr_t image_base;
    uintptr_t stack_bottom;
    uintptr_t stack_top;

    /* Execution State */
    bool terminated;
    int32_t exit_code;

    /* Dispatcher for indirect calls/jumps */
    const X64DispatchEntry *dispatch_table;
    size_t dispatch_count;

    /* User data / Runtime hook pointer */
    void *user_data;

    /* scripts/game_hooks.py: a hook's choice kept across the guest call between its two halves
     * (the job queue's unlock-first, read once so a live toggle cannot split it) */
    uint32_t hook_flag;
    /* loop back-edges count here (X64_SPIN_POINT, promote_regs.py): per guest thread. A single
     * global counter, incremented by every loop of every thread, bounced its cache line between
     * the cores on each iteration (log 212: the back-edges were 66% of f_0x1e3840's samples) */
    uint32_t spin_counter;
    /* guest calls of this thread (log 214): every 256 a preemption check, and the slot of the last one in rva_hist (A337:
     * one counter for both, where a second index cost each call a load and a store) */
    uint32_t preempt_tick;
    uint32_t leaf_tick; /* the same count for the inlined leaves (X64_LEAF_TICK), which do not enter rva_hist */
    /* the last 32 targets this thread dispatched (crash reports, the watchdog), the newest at preempt_tick & 31: one
     * global history written by every call of every thread bounced its cache line between the cores (log 214:
     * x64_dispatch 6.4% of all samples in fights) */
    uint64_t rva_hist[32];
} X64Ctx;

/* Initialize context with stack and base */
void x64_ctx_init(X64Ctx *ctx, uintptr_t image_base, void *stack_mem, size_t stack_size);

/* Flag calculation helpers */
static inline uint8_t x64_compute_pf(uint8_t val) {
    /* Parity flag is 1 if low byte has even number of 1 bits */
    val ^= val >> 4;
    val ^= val >> 2;
    val ^= val >> 1;
    return (~val) & 1;
}

/* Pack/Unpack RFLAGS */
uint64_t x64_get_rflags(const X64Ctx *ctx);
void x64_set_rflags(X64Ctx *ctx, uint64_t rflags);

/* Indirect dispatch */
void x64_dispatch(X64Ctx *ctx, uint64_t target_addr);
/* Import index -> RVA of a recompiled module export that implements it (0 = HLE) */
#define X64_MAX_IMPORTS 1024
extern uint64_t g_import_redirect[X64_MAX_IMPORTS];
void x64_watchdog_start(X64Ctx *ctx);
X64Ctx *x64_current_ctx(void);
uint64_t x64_call(X64Ctx *ctx, uint64_t rva);
void x64_watch_init(X64Ctx *ctx);
/* /app0/... game path -> sdmc path (case-insensitive lookup of the dumped game folder) */
void resolve_ps4_path(const char *in_path, char *out_path, size_t out_size);

/* Fallback for unhandled instructions */
void x64_unimpl(X64Ctx *ctx, uint64_t rva, const char *mnemonic);

#include <stdio.h>

/* Recompiled dispatch table and entry point */
extern const X64DispatchEntry g_x64_dispatch_table[];
extern const size_t g_x64_dispatch_count;
void f_0x144060(X64Ctx *ctx);
void f_0x1e6660(X64Ctx *ctx);
void f_0x1e5d20(X64Ctx *ctx);
extern FILE *g_gow3_log_file;
extern uint8_t *g_primary_guest_heap;
void* guest_heap_alloc(size_t size, size_t alignment);
void guest_heap_free(void *ptr);
void* guest_heap_realloc(void *ptr, size_t size);
size_t guest_heap_usable_size(void *ptr);
void* gow3_heap_alloc_block(size_t sz, size_t align);
/* the dispatch history (oldest first, i = 0..31) of the calling guest thread, of the main thread
 * elsewhere (watchdog); a counter that grows while guest code runs */
uint64_t x64_rva_hist(int i);
/* every 256 guest calls of a thread, and every 256 inlined leaves (x64ctx.c) */
void x64_preempt_point(X64Ctx *ctx);
void x64_preempt_leaf(X64Ctx *ctx);
/* a call with a constant target to a recompiled function of the game (scripts/direct_calls.py,
 * log 214): x64_dispatch's fast path without the lookup and the call through a pointer. A337: no ctx->rip store (only
 * printed, and this one an RVA where the readers expect an address) and one counter for the history and the
 * preemption check: the call bookkeeping was ~730 of the 2087 samples of the call sequences (Olympia, 2026-12-19) */
#define X64_CALL_DIRECT(ctx, rva, fn) do { \
        const uint32_t x64_tick_ = ++(ctx)->preempt_tick; \
        (ctx)->rva_hist[x64_tick_ & 31] = (rva); \
        if (__builtin_expect((x64_tick_ & 0xFF) == 0, 0)) x64_preempt_point(ctx); \
        fn(ctx); \
    } while (0)
/* the preemption count X64_CALL_DIRECT keeps, for a call replaced by an inlined copy of a leaf (scripts/inline_leaves.py).
 * A wait loop whose only call is to a leaf has no spin point (its call yielded): IntroLoaderThread polling the flip
 * counter through f_0x1a1500 (0x185510) never gave host 2 up without it, and brbDriver, pinned there, did not start for
 * ~10 s (A279 boot crash in f_0x266a40, 2026-12-07) */
#define X64_LEAF_TICK(ctx) do { \
        if (__builtin_expect((++(ctx)->leaf_tick & 0xFF) == 0, 0)) x64_preempt_leaf(ctx); \
    } while (0)
extern volatile uint32_t g_x64_progress;
void gow3_log_flush(void);

/* FIOS2 File System Emulation */
extern char g_game_base_path[512];
int fios_open_file(const char *path, uint64_t *out_size);
uint64_t fios_get_size(int fh);
size_t fios_read_file(uint64_t file_obj, void *buf, size_t size);
void fios_close_file(int fh);

#ifdef __cplusplus
}
#endif

/* Memory operands of translated code. Strict builds (make STRICT=1) report accesses to the
 * null page with the guest RVA: emulators silently ignore them, the Switch crashes. */
#ifdef X64_STRICT_MEM
void x64_bad_access(uint64_t addr, uint32_t rva);
#ifdef X64_MEM_WATCH
/* diagnostic builds only (make WATCH=1, A270): every guest access inside [lo, lo+len) reported with its x86 RVA */
extern uint64_t g_x64_watch_lo, g_x64_watch_len;
void x64_watch_hit(uint64_t addr, uint32_t rva);
#endif
static inline uint64_t x64_addr_check(uint64_t addr, uint32_t rva) {
    if (__builtin_expect(addr < 0x10000, 0)) x64_bad_access(addr, rva);
#ifdef X64_MEM_WATCH
    if (__builtin_expect(addr - g_x64_watch_lo < g_x64_watch_len, 0)) x64_watch_hit(addr, rva);
#endif
    return addr;
}
#define X64_ADDR(addr, rva) x64_addr_check((uint64_t)(addr), (rva))
#else
#define X64_ADDR(addr, rva) (addr)
#endif

/* Loop back-edges without calls: every 4096 iterations let other guest threads run, so a
 * spin-wait on a lock held by another (cooperative) guest thread can make progress. */
extern uint32_t g_x64_spin_counter;
/* graphics switches read by patched game code (scripts/game_patches.py): 1 = the game's own */
extern uint8_t g_gfx_shadows, g_gfx_motion_blur;
/* live_cmd "vidainf N" (A199, test runs only): the health store at 0x503fe writes the maximum; bit 0 the player,
 * bit 1 everyone else (A200: the enemies kept alive, a fight's load held while attacking): 1, 2, 3; 0 off */
extern volatile uint8_t g_cheat_health;
extern float g_engine_step[2];
void x64_spin_yield(X64Ctx *ctx);
/* CMPXCHG16B: 128-bit compare-and-swap (the address is 16-byte aligned, as x86 requires).
 * Returns 1 when {lo,hi} matched {cmp_lo,cmp_hi} and was replaced; the old value goes to out. */
static inline int x64_cas128(uint64_t *p, uint64_t cmp_lo, uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi,
                             uint64_t *out_lo, uint64_t *out_hi) {
#ifdef __aarch64__
    uint64_t lo, hi;
    uint32_t fail;
    do {
        __asm__ volatile("ldaxp %0, %1, [%2]" : "=&r"(lo), "=&r"(hi) : "r"(p) : "memory");
        if (lo != cmp_lo || hi != cmp_hi) {
            /* store back what was read to release the exclusive monitor (and keep it atomic) */
            __asm__ volatile("stlxp %w0, %2, %3, [%1]" : "=&r"(fail) : "r"(p), "r"(lo), "r"(hi) : "memory");
            if (fail) continue;
            *out_lo = lo; *out_hi = hi;
            return 0;
        }
        __asm__ volatile("stlxp %w0, %2, %3, [%1]" : "=&r"(fail) : "r"(p), "r"(new_lo), "r"(new_hi) : "memory");
    } while (fail);
    *out_lo = lo; *out_hi = hi;
    return 1;
#else
    unsigned __int128 expected = ((unsigned __int128)cmp_hi << 64) | cmp_lo;
    unsigned __int128 desired = ((unsigned __int128)new_hi << 64) | new_lo;
    int ok = __atomic_compare_exchange_n((unsigned __int128 *)p, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    *out_lo = (uint64_t)expected; *out_hi = (uint64_t)(expected >> 64);
    return ok;
#endif
}

#define X64_SPIN_POINT(ctx) do { if (__builtin_expect((++(ctx)->spin_counter & 0xFFF) == 0, 0)) x64_spin_yield(ctx); } while (0)

#include "x64simd.h"

#endif /* X64CTX_H */
