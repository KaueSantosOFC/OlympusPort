/* A325: what the alignment of the heap blocks behind the on-demand chunks costs per memory access. lazy_mem mapped
 * each 2 MB chunk from memalign(0x1000, 2 MB): the kernel maps such an alias with 4 KB pages (the heap block is only
 * 4 KB aligned), and the A57's TLB (1024 entries) covers 4 MB of the game's ~1.2 GB. Pointer chase over 64 MB each way
 * (one line per step, random order), at start-up, only when sdmc:/switch/gow3/tlb_teste exists. On the console
 * (2026-12-17): random lines 170 ns from 4 KB aligned blocks, 138 ns from 2 MB aligned ones; one line per 4 KB page
 * (the data in the L2) 61 ns against 16 ns. lazy_mem now takes its blocks 2 MB aligned (src_alloc). */
#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern FILE *g_gow3_log_file;
void gow3_log_flush(void);

#define T_CHUNK (2u << 20)
#define T_SIZE (64u << 20)
#define T_CHUNKS (T_SIZE / T_CHUNK)

static uint64_t s_rng = 0x9e3779b97f4a7c15ULL;
static uint32_t rnd(void) {
    s_rng ^= s_rng << 13, s_rng ^= s_rng >> 7, s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 16);
}

/* nodes at base + i*stride + a line of the page picked by a hash of i (the lines of the page test on all cache sets;
 * a line picked from i alone fell on 64 sets with 2 MB pages, where the set index takes bits 12-16 from i too) */
static double chase(uint8_t *base, size_t bytes, size_t stride, uint64_t steps) {
    const uint32_t n = (uint32_t)(bytes / stride);
    uint32_t *perm = malloc(n * sizeof(uint32_t));
    if (!perm) return -1;
    for (uint32_t i = 0; i < n; i++) perm[i] = i;
    for (uint32_t i = n - 1; i > 0; i--) {
        const uint32_t j = rnd() % (i + 1), t = perm[i];
        perm[i] = perm[j], perm[j] = t;
    }
#define NODE(i) ((uintptr_t *)(base + (size_t)(i) * stride + (stride > 64 ? (size_t)((((uint32_t)(i) * 2654435761u) >> 20) % (stride / 64)) * 64 : 0)))
    for (uint32_t i = 0; i < n; i++) *NODE(perm[i]) = (uintptr_t)NODE(perm[(i + 1) % n]);
    uintptr_t *p = NODE(perm[0]);
#undef NODE
    free(perm);
    for (uint64_t k = 0; k < n; k++) p = (uintptr_t *)*p; /* warm up: one lap */
    const uint64_t t0 = armGetSystemTick();
    for (uint64_t k = 0; k < steps; k++) p = (uintptr_t *)*p;
    const uint64_t t1 = armGetSystemTick();
    __asm__ volatile("" ::"r"(p));
    return (double)armTicksToNs(t1 - t0) / (double)steps;
}

static void measure(const char *what, uint8_t *base) {
    const double lines = chase(base, T_SIZE, 64, 2000000);
    const double pages = chase(base, T_SIZE, 4096, 2000000);
    const double pages16 = chase(base, 16u << 20, 4096, 2000000);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file,
                "[TLB] %s: linhas ao acaso em 64 MB %.1f ns; uma linha por pagina de 4 KB em 64 MB %.1f ns, em 16 MB %.1f ns\n",
                what, lines, pages, pages16);
        gow3_log_flush();
    }
}

/* maps the 2 MB blocks srcs[i] at an aligned span, as lazy_mem's commit does (code memory, then read-write) */
static uint8_t *map_span(Handle self, void **srcs, void **rv_out) {
    virtmemLock();
    void *span = virtmemFindCodeMemory(T_SIZE + T_CHUNK, 0x10000);
    VirtmemReservation *rv = span ? virtmemAddReservation(span, T_SIZE + T_CHUNK) : NULL;
    virtmemUnlock();
    if (!rv) return NULL;
    uint8_t *dst = (uint8_t *)(((uintptr_t)span + T_CHUNK - 1) & ~(uintptr_t)(T_CHUNK - 1));
    for (unsigned i = 0; i < T_CHUNKS; i++) {
        const uint64_t d = (uint64_t)(uintptr_t)(dst + (size_t)i * T_CHUNK);
        Result rc = svcMapProcessCodeMemory(self, d, (uint64_t)(uintptr_t)srcs[i], T_CHUNK);
        if (R_SUCCEEDED(rc)) rc = svcSetProcessMemoryPermission(self, d, T_CHUNK, Perm_Rw);
        if (R_FAILED(rc)) {
            if (g_gow3_log_file) fprintf(g_gow3_log_file, "[TLB] mapear falhou (rc 0x%x, bloco %u)\n", rc, i);
            for (unsigned k = 0; k < i; k++)
                svcUnmapProcessCodeMemory(self, (uint64_t)(uintptr_t)(dst + (size_t)k * T_CHUNK), (uint64_t)(uintptr_t)srcs[k], T_CHUNK);
            virtmemLock(), virtmemRemoveReservation(rv), virtmemUnlock();
            return NULL;
        }
    }
    *rv_out = rv;
    return dst;
}

static void unmap_span(Handle self, uint8_t *dst, void **srcs, void *rv) {
    for (unsigned i = 0; i < T_CHUNKS; i++)
        svcUnmapProcessCodeMemory(self, (uint64_t)(uintptr_t)(dst + (size_t)i * T_CHUNK), (uint64_t)(uintptr_t)srcs[i], T_CHUNK);
    virtmemLock(), virtmemRemoveReservation(rv), virtmemUnlock();
}

void gow3_tlb_teste(void) {
    FILE *f = fopen("sdmc:/switch/gow3/tlb_teste", "rb");
    if (!f) return;
    fclose(f);
    const Handle self = envGetOwnProcessHandle();
    if (self == INVALID_HANDLE) return;
    void *srcs[T_CHUNKS];
    void *rv = NULL;

    /* A: 32 blocks of 2 MB, 4 KB aligned (today's commit) */
    unsigned ok = 0;
    for (; ok < T_CHUNKS; ok++)
        if (!(srcs[ok] = memalign(0x1000, T_CHUNK))) break;
    if (ok == T_CHUNKS) {
        unsigned off2m = 0;
        for (unsigned i = 0; i < T_CHUNKS; i++) {
            memset(srcs[i], 0, T_CHUNK);
            off2m += ((uintptr_t)srcs[i] & (T_CHUNK - 1)) != 0;
        }
        uint8_t *dst = map_span(self, srcs, &rv);
        if (dst) {
            char what[96];
            snprintf(what, sizeof what, "blocos de 4 KB de alinhamento (%u de %u fora de 2 MB)", off2m, T_CHUNKS);
            measure(what, dst);
            unmap_span(self, dst, srcs, rv);
        }
    }
    for (unsigned i = 0; i < ok; i++) free(srcs[i]);

    /* B: one 64 MB block, 2 MB aligned: first read in place (the heap's own mapping), then mapped as 32 chunks */
    uint8_t *big = memalign(T_CHUNK, T_SIZE);
    if (big) {
        memset(big, 0, T_SIZE);
        measure("heap direto (bloco de 64 MB alinhado a 2 MB)", big);
        for (unsigned i = 0; i < T_CHUNKS; i++) srcs[i] = big + (size_t)i * T_CHUNK;
        uint8_t *dst = map_span(self, srcs, &rv);
        if (dst) {
            measure("blocos alinhados a 2 MB (mapeados como hoje)", dst);
            unmap_span(self, dst, srcs, rv);
        }
        free(big);
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[TLB] fim do teste\n");
        gow3_log_flush();
    }
}
