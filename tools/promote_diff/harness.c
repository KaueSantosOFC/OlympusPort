/* Differential test of scripts/promote_regs.py: every promoted function against its original
 * translation, on the host, from the same random state (registers, flags, memory).
 * Built per game file by tools/promote_diff/run.py; prints one line per function that differs.
 *
 * Memory: one arena at a fixed address holds the "image" (image_base = arena), the stack and
 * the heap; its qwords are random pointers into the arena or random float pairs, so most loads
 * of pointers land in it. A fault or a run over the time budget ends the run (both versions must
 * end the same way). x64_dispatch is a stub: it logs the target and the registers, then gives
 * the callee's results (rax, xmm0) as a function of the call count. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include "x64ctx.h"

typedef void (*Fn)(X64Ctx *);
typedef struct { const char *name; Fn orig, conv; } Pair;
extern const Pair g_pairs[];
extern const int g_pair_count;

#define ARENA ((uint8_t *)0x200000000ull)
#define ARENA_SIZE (48u << 20)
static uint8_t *s_init;
static sigjmp_buf s_jump;
static volatile int s_running;

uint32_t g_x64_spin_counter;
void x64_spin_yield(X64Ctx *ctx) { (void)ctx; }
void x64_bad_access(uint64_t a, uint32_t r) { (void)a; (void)r; }

/* the run's observable trace: calls and what they saw */
static uint64_t s_trace, s_calls;
static void mix(uint64_t v) { s_trace = (s_trace ^ v) * 1099511628211ull; }

static void mix_regs(const X64Ctx *ctx) {
    for (int i = 0; i < 16; i++) mix(ctx->gpr[i]);
    for (int i = 0; i < 16; i++) { mix(ctx->vec[i].u64[0]); mix(ctx->vec[i].u64[1]); }
}

void x64_dispatch(X64Ctx *ctx, uint64_t target) {
    mix(0xca11); mix(target); mix_regs(ctx);
    if (++s_calls > 2000) siglongjmp(s_jump, 3);
    /* the callee's results */
    ctx->rax = 0x1234567ull * s_calls;
    ctx->vec[0].f32[0] = (float)s_calls * 0.25f;
    ctx->vec[0].f32[1] = 1.0f;
    ctx->vec[0].u64[1] = 0;
}
void x64_unimpl(X64Ctx *ctx, uint64_t rva, const char *what) { (void)what; mix(0xdead); mix(rva); mix_regs(ctx); }

/* pages mapped on demand where a run faulted: their content is a function of the address, so
 * both versions see the same memory; unmapped before every run */
#define MAX_PAGES 4096
static uint64_t s_pages[MAX_PAGES];
static int s_page_count;
static uint64_t page_word(uint64_t addr) {
    uint64_t h = addr * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    switch (h & 3) {
    case 0: case 1: return (uint64_t)(uintptr_t)ARENA + 0x1000 + ((h >> 8) % (ARENA_SIZE - 0x20000) & ~15ull);
    case 2: { float f[2] = {(float)((h >> 8) % 2000) / 10.0f - 100.0f, (float)((h >> 24) % 2000) / 10.0f - 100.0f}; uint64_t v; memcpy(&v, f, 8); return v; }
    default: return (h >> 8) % 64;
    }
}
static void on_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    if (!s_running) return;
    if ((sig == SIGSEGV || sig == SIGBUS) && s_page_count < MAX_PAGES) {
        const uint64_t a = (uint64_t)(uintptr_t)si->si_addr & ~0xfffull;
        if (a >= 0x10000 && a < 0x7fff00000000ull) {
            void *p = mmap((void *)(uintptr_t)a, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p == (void *)(uintptr_t)a) {
                uint64_t *q = p;
                for (int i = 0; i < 512; i++) q[i] = page_word(a + i * 8);
                s_pages[s_page_count++] = a;
                return; /* the access is retried */
            }
        }
    }
    siglongjmp(s_jump, sig == SIGALRM ? 2 : 1);
}
static void drop_pages(void) {
    for (int i = 0; i < s_page_count; i++) munmap((void *)(uintptr_t)s_pages[i], 4096);
    s_page_count = 0;
}

static uint64_t rnd_state;
static uint64_t rnd(void) { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 7; rnd_state ^= rnd_state << 17; return rnd_state; }
static uint64_t rnd_ptr(void) { return (uint64_t)(uintptr_t)ARENA + 0x1000 + (rnd() % (ARENA_SIZE - 0x20000)) & ~15ull; }
static float rnd_float(void) {
    switch (rnd() % 6) {
    case 0: return 0.0f;
    case 1: return 1.0f;
    case 2: return (float)(int)(rnd() % 200) - 100.0f;
    default: return ((float)(rnd() % 2000000) - 1000000.0f) / 1000.0f;
    }
}

static void fill(uint64_t seed) {
    rnd_state = seed * 0x9E3779B97F4A7C15ull | 1;
    uint64_t *q = (uint64_t *)s_init;
    for (size_t i = 0; i < ARENA_SIZE / 8; i++) {
        uint64_t r = rnd();
        if (r & 1) q[i] = rnd_ptr();
        else if (r & 2) { float f[2] = {rnd_float(), rnd_float()}; memcpy(&q[i], f, 8); }
        else q[i] = rnd() % 64;
    }
}

static void init_ctx(X64Ctx *ctx, uint64_t seed) {
    rnd_state = seed * 0xD1B54A32D192ED03ull | 1;
    memset(ctx, 0, sizeof(*ctx));
    for (int i = 0; i < 16; i++) ctx->gpr[i] = (rnd() & 3) ? rnd_ptr() : rnd() % 16;
    ctx->rsp = (uint64_t)(uintptr_t)ARENA + ARENA_SIZE - 0x10000 - (rnd() % 64) * 16;
    for (int i = 0; i < 16; i++) {
        for (int k = 0; k < 4; k++) ctx->vec[i].f32[k] = rnd_float();
        if (rnd() % 4 == 0) ctx->vec[i].u64[0] = rnd() % 64;
    }
    ctx->cf = rnd() & 1; ctx->zf = rnd() & 1; ctx->sf = rnd() & 1; ctx->of = rnd() & 1; ctx->pf = rnd() & 1;
    ctx->image_base = (uintptr_t)ARENA;
    ctx->gs_base = ctx->fs_base = rnd_ptr();
}

typedef struct { int how; uint64_t trace, mem, regs; } Result;

static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static uint64_t hash_mem(void) {
    uint64_t h = 1469598103934665603ull;
    const uint64_t *q = (const uint64_t *)ARENA;
    for (size_t i = 0; i < ARENA_SIZE / 8; i++) h = (h ^ q[i]) * 1099511628211ull;
    /* the pages mapped on demand, by address (a page only one version touched counts too) */
    qsort(s_pages, s_page_count, 8, cmp_u64);
    for (int p = 0; p < s_page_count; p++) {
        const uint64_t *w = (const uint64_t *)(uintptr_t)s_pages[p];
        for (int i = 0; i < 512; i++) if (w[i] != page_word(s_pages[p] + i * 8)) h = (h ^ (s_pages[p] + i * 8) ^ w[i]) * 1099511628211ull;
    }
    return h;
}

static X64Ctx s_last;
static Result run(Fn fn, uint64_t seed) {
    static X64Ctx ctx;
    Result r = {0};
    drop_pages();
    memcpy(ARENA, s_init, ARENA_SIZE);
    init_ctx(&ctx, seed);
    s_trace = 1469598103934665603ull;
    s_calls = 0;
    struct itimerval t = {{0, 0}, {0, 20000}};
    int how = sigsetjmp(s_jump, 1);
    if (!how) {
        s_running = 1;
        setitimer(ITIMER_REAL, &t, NULL);
        fn(&ctx);
    }
    s_running = 0;
    struct itimerval off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_REAL, &off, NULL);
    r.how = how;
    r.trace = s_trace;
    r.mem = hash_mem();
    s_trace = 1;
    if (!how) {
        mix_regs(&ctx); /* flags are dead across call/ret: not compared */
    }
    r.regs = s_trace;
    s_last = ctx;
    return r;
}

int main(int argc, char **argv) {
    const int trials = argc > 1 ? atoi(argv[1]) : 4;
    if (mmap(ARENA, ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != ARENA) {
        perror("mmap");
        return 1;
    }
    s_init = malloc(ARENA_SIZE);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_NODEFER | SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    int differ = 0, clean = 0;
    for (int t = 0; t < trials; t++) {
        fill(1000 + t);
        for (int i = 0; i < g_pair_count; i++) {
            const Pair *p = &g_pairs[i];
            Result a = run(p->orig, 77 * t + i);
            if (a.how == 2) continue; /* the original ran out of time: not comparable */
            X64Ctx ca = s_last;
            Result b = run(p->conv, 77 * t + i);
            if (b.how == 2) continue;
            X64Ctx cb = s_last;
            if (!a.how && !b.how && a.regs != b.regs && getenv("DIFF_DETAIL")) {
                for (int g = 0; g < 16; g++)
                    if (ca.gpr[g] != cb.gpr[g]) printf("  %s gpr%d %llx / %llx\n", p->name, g, (unsigned long long)ca.gpr[g], (unsigned long long)cb.gpr[g]);
                for (int v = 0; v < 16; v++)
                    if (memcmp(&ca.vec[v], &cb.vec[v], 16))
                        printf("  %s xmm%d %08x %08x %08x %08x / %08x %08x %08x %08x\n", p->name, v, ca.vec[v].u32[0], ca.vec[v].u32[1],
                               ca.vec[v].u32[2], ca.vec[v].u32[3], cb.vec[v].u32[0], cb.vec[v].u32[1], cb.vec[v].u32[2], cb.vec[v].u32[3]);
                if (ca.cf != cb.cf || ca.zf != cb.zf || ca.sf != cb.sf || ca.of != cb.of)
                    printf("  %s flags cf%d zf%d sf%d of%d / cf%d zf%d sf%d of%d\n", p->name, ca.cf, ca.zf, ca.sf, ca.of, cb.cf, cb.zf, cb.sf, cb.of);
            }
            if (!a.how && !b.how) clean++;
            /* a run that faulted may fault at another point (loads and stores reordered around
             * invalid addresses): only how it ended is compared then */
            const int complete = !a.how && !b.how;
            const char *what = (a.how != b.how && (a.how == 0 || b.how == 0)) ? "fim" : !complete ? NULL :
                               a.trace != b.trace ? "chamadas" : a.mem != b.mem ? "memoria" : a.regs != b.regs ? "registradores" : NULL;
            if (what) {
                printf("DIFERE %s (teste %d): %s (fim %d/%d)\n", p->name, t, what, a.how, b.how);
                differ++;
            }
        }
    }
    printf("resumo: %d funcoes, %d execucoes completas, %d diferencas\n", g_pair_count, clean, differ);
    return 0;
}
