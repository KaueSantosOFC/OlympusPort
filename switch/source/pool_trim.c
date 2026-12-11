/* A276 (step 3 of the memory work, 2026-12-06): gives the heap back the level pool's memory the game no longer uses.
 *
 * The engine carves almost all of its Video Arena (inside the GPU pool, memory on demand in lazy_mem.c) into one pool
 * for the levels' resources (f_0x1ea380 -> f_0x1c9ec0: base u64 IMG+0x14f7228, used u32 IMG+0x14f7230, size u32
 * IMG+0x14f7234). f_0x1c8a90 allocates by raising the used mark; f_0x1c9060 (from f_0x1c99b0, after waiting on a GPU
 * label) compacts it, copying blocks down with the CPU, and lowers the mark. What lies above the mark is free. On the
 * PS4 that costs nothing; here every 2 MB chunk touched once stays mapped from the heap (log of 2026-12-06: the game's
 * memory on demand grew from 0 to 1582 MB in 24 minutes, ~310 MB more than a fresh load of the same place).
 *
 * gow3_pool_trim runs in the engine's frame (f_0x1ea670, right after f_0x1c99b0, so never during a compaction) and
 * every 60 frames gives back the chunks that stayed above the mark for the last 30 s (A276d; A276c waited 2 s, and
 * the next level's streaming mapped most of them again). gow3_pool_alloc_seen (f_0x1c8a90) counts allocations
 * made by another thread: one of those could write above the mark while a chunk is being unmapped, so giving back
 * then stops. OFF by default (2026-12-11): a session with it on crashed loading OLY230 (2026-12-06, the game's memcpy
 * into a chunk lazy_mem could not map again) and the tested setup since then has it off. On: sdmc:/switch/gow3/
 * devolver_on, or live_cmd "devolver 1".
 *
 * The watchdog's report (gow3_pool_report) also measures, read-only, the engine's other free memory that stays
 * mapped: the free blocks of its two CPU heaps and the Video Arena's own free blocks outside the pool. */
#include <switch.h>
#include <stdio.h>
#include <sys/stat.h>
#include "../include/x64ctx.h"
#include "../include/lazy_mem.h"

volatile int g_gow3_pool_trim = -1; /* -1: flag file not read yet, 0 off, 1 on */
static X64Ctx *s_frame_ctx;
static volatile uint64_t s_allocs, s_foreign_allocs;
static uint64_t s_frames, s_prev_base, s_img;
/* the pool's end of use in the last passes (A276d: 15 = 30 s; with one pass, 2 s, 574 of the 978 MB given back in a
 * session mapped again soon after, while the next level streamed in) */
#define QUARANTINE 15
static uint64_t s_ends[QUARANTINE];
static int s_ends_n, s_ends_at;
static volatile uint64_t s_base, s_size, s_top; /* the pool as last seen (the report, the fault callback) */
static volatile uint64_t s_back_above, s_back_below;
static volatile int s_stopped_stale; /* something touched a chunk given back while above the mark: giving back stops */
static volatile uint64_t s_stale_addr[8], s_stale_pc[8];
static volatile uint32_t s_stale_n;
static double s_ms_max;

#define CHUNK_MB 2

/* From the fault handler (no locks, no I/O): a chunk given back was touched again. Below the mark as it is now (read
 * live: the pass's copy is up to 60 frames old, log of A276 3997c6bb) the pool grew over it again, which is normal.
 * Above it: something read or wrote memory the pool does not use; on the PS4 it would have found the old bytes there,
 * so giving back stops */
static void came_back(uint64_t addr, uint64_t pc) {
    const uint64_t base = s_base, img = s_img;
    if (!base || !img || addr < base || addr >= base + s_size) return;
    const uint64_t used = (*(volatile const uint32_t *)(img + 0x14f7230ULL) + 0xffu) & ~0xffull;
    if (addr >= base + used) {
        s_back_above++;
        s_stopped_stale = 1;
        const uint32_t i = s_stale_n;
        if (i < 8) {
            s_stale_addr[i] = addr;
            s_stale_pc[i] = pc;
            s_stale_n = i + 1;
        }
    } else {
        s_back_below++;
    }
}

void gow3_pool_alloc_seen(X64Ctx *ctx) {
    s_allocs++;
    if (s_frame_ctx && ctx != s_frame_ctx) s_foreign_allocs++;
}

void gow3_pool_trim(X64Ctx *ctx) {
    s_frame_ctx = ctx;
    if (++s_frames % 60) return;
    if (g_gow3_pool_trim < 0) {
        struct stat st;
        g_gow3_pool_trim = stat("sdmc:/switch/gow3/devolver_on", &st) == 0;
        lazy_mem_on_came_back(came_back);
    }
    s_img = ctx->image_base;
    const uint8_t *img = (const uint8_t *)ctx->image_base;
    const uint64_t base = *(const uint64_t *)(img + 0x14f7228ULL);
    const uint32_t used = *(const uint32_t *)(img + 0x14f7230ULL), size = *(const uint32_t *)(img + 0x14f7234ULL);
    if (!base || !size || used > size) return;
    if (base != s_prev_base) {
        s_prev_base = base;
        s_ends_n = s_ends_at = 0;
        if (g_gow3_log_file)
            fprintf(g_gow3_log_file, "[MEM] pool de nivel em 0x%llx, %u MB (%s)\n", (unsigned long long)base, size >> 20,
                    g_gow3_pool_trim ? "memoria acima do topo volta ao heap" : "devolucao desligada");
    }
    s_size = size;
    s_top = (used + 0xffu) & ~0xffull;
    s_base = base;
    const uint64_t end = base + s_top;
    s_ends[s_ends_at] = end;
    s_ends_at = (s_ends_at + 1) % QUARANTINE;
    if (s_ends_n < QUARANTINE) s_ends_n++;
    if (s_ends_n < QUARANTINE) return; /* the pool not watched for 30 s yet */
    uint64_t from = end;
    for (int i = 0; i < QUARANTINE; i++)
        if (s_ends[i] > from) from = s_ends[i];
    if (g_gow3_pool_trim <= 0 || s_foreign_allocs || s_stopped_stale || from >= base + size) return;
    const uint64_t t0 = armGetSystemTick();
    const int n = lazy_mem_give_back(from, base + size, 32); /* 64 MB at most per pass (one long frame at worst) */
    if (!n) return;
    const double ms = armTicksToNs(armGetSystemTick() - t0) / 1e6;
    if (ms > s_ms_max) s_ms_max = ms;
    if (g_gow3_log_file)
        fprintf(g_gow3_log_file, "[MEM] pool de nivel: topo %llu de %u MB; %d MB acima dele devolvidos ao heap (%.1f ms)\n",
                (unsigned long long)(s_top >> 20), size >> 20, n * CHUNK_MB, ms);
}

/* The free blocks of one of the engine's CPU heaps (boundary tags: a free block is size in words, next, prev ... size;
 * the list is circular through the heap's own header). Read while the game runs: any inconsistency ends the walk */
static int heap_free(uint64_t heap, uint64_t *free_bytes, uint32_t *blocks, uint32_t *chunks) {
    if (heap < 0x10000 || !gow3_guest_data_at(heap, 0x200) || *(const uint32_t *)heap != 0xc0de1111u) return 0;
    const uint64_t lo = *(const uint64_t *)(heap + 0x28), hi = *(const uint64_t *)(heap + 0x30);
    uint64_t p = *(const uint64_t *)(heap + 8);
    for (int i = 0; i < 200000; i++) {
        if (p == heap) return 1;
        if (p < lo || p >= hi || (p & 7) || !gow3_guest_data_at(p, 24)) return 0;
        const uint64_t w = *(const uint64_t *)p, bytes = (w & 0x7fffffffULL) * 8;
        if ((w >> 63) || bytes < 32 || p + bytes > hi + 8) return 0;
        *free_bytes += bytes;
        (*blocks)++;
        *chunks += lazy_mem_mapped_in(p + 24, p + bytes - 8); /* the block's own tags stay */
        p = *(const uint64_t *)(p + 8);
    }
    return 0;
}

/* The Video Arena's free blocks (the main heap's bitmap allocator, f_0x18ecf0 / f_0x18e140: 2 bits per KB; a block's
 * length is written from its first KB on as continuation cells (bit 1) carrying one bit each (bit 0) and an implicit
 * leading one; the last cell's bit 0 says it is in use) */
static inline uint32_t cell(const uint8_t *bm, uint32_t u) { return (bm[u >> 2] >> ((u * 2) & 6)) & 3; }
static int arena_free(uint64_t heap, uint64_t *free_bytes, uint32_t *blocks, uint32_t *chunks, uint64_t *vbase,
                      uint32_t *vmb) {
    if (heap < 0x10000 || !gow3_guest_data_at(heap, 0x200) || !*(const uint32_t *)(heap + 0x48)) return 0;
    const uint8_t *bm = *(const uint8_t *const *)(heap + 0x50);
    const uint64_t base = *(const uint64_t *)(heap + 0x40);
    const uint32_t units = *(const uint32_t *)(heap + 0x4c) >> 10;
    *vbase = base;
    *vmb = units >> 10;
    if (!bm || !units || !gow3_guest_data_at((uint64_t)(uintptr_t)bm, units / 4)) return 0;
    for (uint32_t u = 0; u < units;) {
        uint32_t c = cell(bm, u), bits = 0, k = 0, j = u;
        while (c & 2) {
            bits |= (c & 1) << k;
            if (++k > 30 || ++j >= units) return 0;
            c = cell(bm, j);
        }
        const uint32_t len = (1u << k) | bits;
        if (len > units - u) return 0;
        if (!(c & 1)) {
            *free_bytes += (uint64_t)len << 10;
            (*blocks)++;
            *chunks += lazy_mem_mapped_in(base + ((uint64_t)u << 10), base + ((uint64_t)(u + len) << 10));
        }
        u += len;
    }
    return 1;
}

/* The watchdog's report (every 30 s) */
void gow3_pool_report(FILE *out) {
    if (!out || !s_base || !s_img) return;
    const uint64_t base = s_base, top = s_top, size = s_size;
    fprintf(out, "[MEM] pool de nivel: topo %llu de %llu MB, %u MB mapeados acima dele; alocacoes %llu (de outra thread "
                 "%llu); devolucao %s, pior passada %.1f ms; voltaram depois de devolvidos: %llu chunks abaixo do topo, %llu "
                 "acima",
            (unsigned long long)(top >> 20), (unsigned long long)(size >> 20), lazy_mem_mapped_in(base + top, base + size) * CHUNK_MB,
            (unsigned long long)s_allocs, (unsigned long long)s_foreign_allocs,
            g_gow3_pool_trim <= 0 ? "desligada" : s_foreign_allocs ? "PARADA (outra thread aloca)"
                                  : s_stopped_stale ? "PARADA (acesso acima do topo)" : "ligada", s_ms_max,
            (unsigned long long)s_back_below, (unsigned long long)s_back_above);
    MemoryInfo mi = {0};
    u32 pi;
    const uint64_t nro = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (uint64_t)(uintptr_t)&gow3_pool_report)) ? mi.addr : 0;
    for (uint32_t i = 0; i < s_stale_n && i < 8; i++) /* pc_elf: addr2line on the .elf */
        fprintf(out, " [0x%llx pc_elf 0x%llx]", (unsigned long long)s_stale_addr[i],
                s_stale_pc[i] ? (unsigned long long)(s_stale_pc[i] - nro) : 0ULL);
    fprintf(out, "\n");
    const uint64_t main_heap = *(const uint64_t *)(s_img + 0x4762f8ULL), levels = *(const uint64_t *)(s_img + 0x46fe98ULL);
    uint64_t fb[3] = {0}, vbase = 0;
    uint32_t bl[3] = {0}, ch[3] = {0}, vmb = 0;
    const int ok0 = heap_free(main_heap, &fb[0], &bl[0], &ch[0]);
    const int ok1 = heap_free(levels, &fb[1], &bl[1], &ch[1]);
    const int ok2 = arena_free(main_heap, &fb[2], &bl[2], &ch[2], &vbase, &vmb);
    fprintf(out, "[MEM] livre nos heaps do motor (livre em blocos, mapeado dentro): principal %s%llu MB em %u, %u MB; Levels "
                 "%s%llu MB em %u, %u MB; Video Arena 0x%llx (%u MB) %s%llu MB em %u, %u MB\n",
            ok0 ? "" : "(lido pela metade) ", (unsigned long long)(fb[0] >> 20), bl[0], ch[0] * CHUNK_MB, ok1 ? "" : "(lido pela metade) ",
            (unsigned long long)(fb[1] >> 20), bl[1], ch[1] * CHUNK_MB, (unsigned long long)vbase, vmb,
            ok2 ? "" : "(lido pela metade) ", (unsigned long long)(fb[2] >> 20), bl[2], ch[2] * CHUNK_MB);
}
