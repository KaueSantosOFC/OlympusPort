/* A memory search over the game's memory and values held in it (A198), for test runs: Kratos' health held full, so
 * a crowded fight lasts as long as a measurement needs. Local testing only, through live_cmd.txt:
 *
 *   busca f32 <min> <max> [r]  new search: every 4-aligned float in [min, max] in the memory the game wrote (only in
 *                           reservation r if given; the candidates per reservation are listed)
 *   busca i32 <min> <max>   the same for 32-bit integers
 *   busca menor|maior|igual|mudou   keep the candidates whose value went down / up / stayed / changed since the
 *                                   last step (take a hit, then "menor"; stand still, then "igual"; ...)
 *   busca faixa <min> <max> keep the candidates now in [min, max]
 *   busca lista             the first candidates and their values in the log (and live.txt)
 *   busca fim               the list freed
 *   trava <0xaddr> f32|i32 <value>   the value written there 100 times a second (up to 8)
 *   trava 0                 every value let go
 *
 * The search reads only the chunks of the on-demand reservations mapped so far (lazy_mem.c): the engine's arenas,
 * where its objects live; an unmapped chunk is never touched (that would map it). It runs on the watchdog thread
 * (core 3, where live_cmd.txt is read): ~1-2 s for a first search. */
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

extern FILE *g_gow3_log_file;
void gow3_log_flush(void);
void gpu_live_note(const char *prefix, const char *message);
void lazy_mem_for_each_mapped(void (*fn)(uint64_t base, uint64_t size, int region, void *arg), void *arg);
int lazy_mem_region_info(int r, uint64_t *base, uint64_t *size, uint64_t *mapped_mb);
int gow3_guest_data_at(uint64_t addr, uint64_t size);

#define MAX_CANDIDATES (1u << 21) /* 2 M: 24 MB */
typedef struct { uint64_t addr; uint32_t last; } Candidate;
static Candidate *s_cand;
static uint32_t s_count;
static int s_float; /* the kind of the current search */
static int s_overflow;

typedef struct { uint64_t addr; uint32_t bits; } Hold;
static Hold s_hold[8];
static volatile int s_holds;
static Mutex s_hold_lock;

static void say(const char *msg) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[BUSCA] %s\n", msg);
        gow3_log_flush();
    }
    gpu_live_note("[BUSCA] ", msg);
}

static int in_range(uint32_t bits, int is_float, double lo, double hi) {
    if (is_float) {
        float f;
        memcpy(&f, &bits, 4);
        return f == f && f >= lo && f <= hi;
    }
    const int32_t v = (int32_t)bits;
    return v >= lo && v <= hi;
}

typedef struct { double lo, hi; int only; uint32_t per_region[16]; } Range;
static void scan_span(uint64_t base, uint64_t size, int region, void *arg) {
    Range *r = arg;
    if (r->only >= 0 && region != r->only) return;
    const uint32_t before = s_count;
    const uint32_t *p = (const uint32_t *)(uintptr_t)base, *end = p + size / 4;
    if (s_float) {
        const float lo = (float)r->lo, hi = (float)r->hi;
        for (; p < end; p++) {
            float f;
            memcpy(&f, p, 4);
            if (f >= lo && f <= hi) {
                if (s_count >= MAX_CANDIDATES) { s_overflow = 1; break; }
                s_cand[s_count++] = (Candidate){(uint64_t)(uintptr_t)p, *p};
            }
        }
    } else {
        const int32_t lo = (int32_t)r->lo, hi = (int32_t)r->hi;
        for (; p < end; p++) {
            const int32_t v = (int32_t)*p;
            if (v >= lo && v <= hi) {
                if (s_count >= MAX_CANDIDATES) { s_overflow = 1; break; }
                s_cand[s_count++] = (Candidate){(uint64_t)(uintptr_t)p, *p};
            }
        }
    }
    if (region >= 0 && region < 16) r->per_region[region] += s_count - before;
}

static void list(void) {
    char msg[160];
    for (uint32_t i = 0; i < s_count && i < 16; i++) {
        const uint32_t now = *(volatile const uint32_t *)(uintptr_t)s_cand[i].addr;
        float f;
        memcpy(&f, &now, 4);
        if (s_float) snprintf(msg, sizeof(msg), "0x%llx = %g", (unsigned long long)s_cand[i].addr, (double)f);
        else snprintf(msg, sizeof(msg), "0x%llx = %d", (unsigned long long)s_cand[i].addr, (int32_t)now);
        say(msg);
    }
}

void cheat_command(const char *line) {
    char msg[200], kind[8] = {0}, op[16] = {0};
    double lo = 0, hi = 0;
    if (!strncmp(line, "trava ", 6)) {
        unsigned long long addr = 0;
        double value = 0;
        if (sscanf(line + 6, "%llx %7s %lf", &addr, kind, &value) == 3 && addr) {
            if ((addr & 3) || !gow3_guest_data_at(addr, 4)) {
                snprintf(msg, sizeof(msg), "trava: 0x%llx nao e memoria que o jogo escreveu", addr);
                say(msg);
                return;
            }
            uint32_t bits;
            if (!strcmp(kind, "f32")) { const float f = (float)value; memcpy(&bits, &f, 4); }
            else bits = (uint32_t)(int32_t)value;
            mutexLock(&s_hold_lock);
            int n = s_holds;
            if (n < 8) s_hold[n] = (Hold){addr, bits}, s_holds = n + 1;
            mutexUnlock(&s_hold_lock);
            snprintf(msg, sizeof(msg), "trava 0x%llx %s %g (%d valores travados)", addr, kind, value, s_holds);
        } else {
            mutexLock(&s_hold_lock);
            s_holds = 0;
            mutexUnlock(&s_hold_lock);
            snprintf(msg, sizeof(msg), "travas soltas");
        }
        say(msg);
        return;
    }
    int only = -1;
    if (sscanf(line + 6, "%7s %lf %lf %d", kind, &lo, &hi, &only) >= 3 && (!strcmp(kind, "f32") || !strcmp(kind, "i32"))) {
        if (!s_cand) s_cand = malloc(sizeof(Candidate) * MAX_CANDIDATES);
        if (!s_cand) { say("sem memoria para a lista"); return; }
        s_count = 0;
        s_overflow = 0;
        s_float = kind[0] == 'f';
        const uint64_t t0 = armGetSystemTick();
        Range r = {lo, hi, only, {0}};
        lazy_mem_for_each_mapped(scan_span, &r);
        snprintf(msg, sizeof(msg), "nova busca %s em [%g, %g]%s: %u candidatos%s (%.1f s)", kind, lo, hi, only >= 0 ? " (uma regiao)" : "",
                 s_count, s_overflow ? " (lista cheia: estreite a faixa ou escolha a regiao)" : "",
                 (double)armTicksToNs(armGetSystemTick() - t0) / 1e9);
        say(msg);
        /* per reservation: the GPU pool (textures, vertices: floats everywhere) is not where the game keeps state */
        uint64_t base, size, mb;
        for (int g = 0; g < 16 && lazy_mem_region_info(g, &base, &size, &mb); g++) {
            snprintf(msg, sizeof(msg), "  regiao %d: 0x%llx, %llu MB reservados, %llu MB mapeados, %u candidatos", g,
                     (unsigned long long)base, (unsigned long long)(size >> 20), (unsigned long long)mb, r.per_region[g]);
            say(msg);
        }
        if (s_count <= 16) list();
        return;
    }
    if (sscanf(line + 6, "%15s %lf %lf", op, &lo, &hi) < 1) return;
    if (!strcmp(op, "fim")) {
        free(s_cand);
        s_cand = NULL;
        s_count = 0;
        say("lista livre");
        return;
    }
    if (!s_cand) { say("nenhuma busca: busca f32|i32 <min> <max>"); return; }
    if (!strcmp(op, "lista")) { list(); return; }
    const int faixa = !strcmp(op, "faixa");
    int mode = !strcmp(op, "menor") ? 1 : !strcmp(op, "maior") ? 2 : !strcmp(op, "igual") ? 3 : !strcmp(op, "mudou") ? 4 : faixa ? 5 : 0;
    if (!mode) { say("busca: menor|maior|igual|mudou|faixa|lista|fim"); return; }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < s_count; i++) {
        const uint32_t now = *(volatile const uint32_t *)(uintptr_t)s_cand[i].addr, before = s_cand[i].last;
        int keep;
        if (mode == 5) keep = in_range(now, s_float, lo, hi);
        else if (mode == 3) keep = now == before;
        else if (mode == 4) keep = now != before;
        else if (s_float) {
            float a, b;
            memcpy(&a, &now, 4);
            memcpy(&b, &before, 4);
            keep = mode == 1 ? a < b : a > b;
        } else {
            keep = mode == 1 ? (int32_t)now < (int32_t)before : (int32_t)now > (int32_t)before;
        }
        if (keep) s_cand[kept++] = (Candidate){s_cand[i].addr, now};
    }
    snprintf(msg, sizeof(msg), "%s: %u de %u candidatos ficaram", op, kept, s_count);
    s_count = kept;
    say(msg);
    if (s_count <= 16) list();
}

/* 100 times a second, from the profiler thread */
void cheat_tick(void) {
    if (!s_holds) return;
    mutexLock(&s_hold_lock);
    for (int i = 0; i < s_holds; i++) *(volatile uint32_t *)(uintptr_t)s_hold[i].addr = s_hold[i].bits;
    mutexUnlock(&s_hold_lock);
}
