/* A324: a native version of the game's f_0x1fc7c0 (scripts/game_hooks.py hooks its entry and its ret).

   What it is (x86 0x1fc7c0-0x1fca97): one object of the tile/visibility module (the task f_0x1ae600 > f_0x1ffc50 >
   f_0x1fcf30, sibling of f_0x1fbbc0 in native_tiles.c) against a block of grid cells. The block is packed in a word
   (info + 2): the first cell x0, y0, z0 (5 bits each) and the extent dx, dy, dz (5 bits each), the cell index of the
   first one a u16 (info + 0). For every cell of the block whose bit is set in the visibility bitmask, the object's box
   clipped to the cell's box (boxes, 32 bytes a cell: min, max) must be non-empty; then the object's box clipped to the
   cell's own bounds (origin + (x, y, z) * size .. + size) widens the cell's accumulated box (acc, 32 bytes a cell).
   Returns 1 when some cell passed the first test.

   The translated loop goes over every cell of the block one bit at a time, and a clear bit (most of them) is a
   mispredicted branch: ~60% of its time, ~3% of all the game threads' samples in the Olympia fight. This one takes
   the bits of a row at once and visits only the set ones, with the same float operations in the same order (maxps and
   minps as the translator writes them, no fused multiply-add), so the cells come out the same; "ngrid 2" checks that
   on the console.

   Arguments (System V): rdi the cell boxes, rsi the accumulated boxes, rdx the block (u16 first index, u32 packed),
   ecx the row stride and r8d the plane stride in cells, xmm0 the cell size, xmm1 the grid origin, xmm2/xmm3 the
   object's box (lanes x, y, z); on the stack (entry rsp + 8) the bitmask. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <switch.h>
#include <arm_neon.h>

extern FILE *g_gow3_log_file;
void gpu_sd_write(FILE *file, const void *data, size_t size, int flush); /* gpu_gl.c */

typedef uint32_t gow3_v4 __attribute__((vector_size(16)));

/* 0 the translated code, 1 this one, 2 both (the translated one's result kept) and their cells compared.
   live_cmd "ngrid 0|1|2" */
volatile int g_gow3_ngrid = 1;
void gow3_set_ngrid(int mode) { g_gow3_ngrid = mode < 0 ? 0 : mode > 2 ? 2 : mode; }

static uint64_t s_calls, s_cells, s_native_ticks, s_orig_ticks, s_orig_calls, s_checked, s_diff, s_skipped, s_since;
static int s_logged_diffs;

/* x86 maxps/minps: the second operand when the first is not greater/smaller (NaN, equal zeros) */
static inline float32x4_t x86_max(float32x4_t a, float32x4_t b) { return vbslq_f32(vcgtq_f32(a, b), a, b); }
static inline float32x4_t x86_min(float32x4_t a, float32x4_t b) { return vbslq_f32(vcltq_f32(a, b), a, b); }
/* cmpltps + movmskps of (x, y, z, z) == 0xf */
static inline int lt3(float32x4_t a, float32x4_t b) {
    const uint32x4_t m = vcltq_f32(a, b);
    return (vgetq_lane_u32(m, 0) & vgetq_lane_u32(m, 1) & vgetq_lane_u32(m, 2)) != 0;
}

typedef struct {
    const uint8_t *boxes, *mask;
    uint8_t *acc;
    uint32_t base, word, x0, y0, z0, dx, dy, dz, stride_y, stride_z;
    float32x4_t cell, origin, qmin, qmax;
} Grid;

static void grid_setup(Grid *g, uint64_t boxes, uint64_t acc, uint64_t info, uint64_t stride_y, uint64_t stride_z,
                       uint64_t rsp, gow3_v4 cell, gow3_v4 origin, gow3_v4 qmin, gow3_v4 qmax) {
    uint32_t p;
    uint16_t base;
    memcpy(&base, (const void *)info, 2);
    memcpy(&p, (const void *)(info + 2), 4);
    g->boxes = (const uint8_t *)boxes;
    g->acc = (uint8_t *)acc;
    g->mask = (const uint8_t *)*(const uint64_t *)(rsp + 8);
    g->base = base, g->word = p;
    g->x0 = p & 31, g->y0 = p >> 5 & 31, g->z0 = p >> 10 & 31;
    g->dx = p >> 16 & 31, g->dy = p >> 21 & 31, g->dz = p >> 26 & 31;
    g->stride_y = (uint32_t)stride_y, g->stride_z = (uint32_t)stride_z;
    g->cell = (float32x4_t)cell, g->origin = (float32x4_t)origin;
    /* the box's w lane is zero (vmovss + vshufps 0x24) */
    g->qmin = vsetq_lane_f32(0.0f, (float32x4_t)qmin, 3);
    g->qmax = vsetq_lane_f32(0.0f, (float32x4_t)qmax, 3);
}

/* the block's rows in the translated order; per row the set bits of [start, start + dx], then fn per cell index.
   Returns the translated function's al. With list != NULL only the indices of the cells visited are collected (up
   to max; -1 past it) and nothing is computed. */
static int grid_run(const Grid *g, uint32_t *list, int max, int *count) {
    int res = 0, n = 0;
    for (uint32_t z = 0; z <= g->dz; z++) {
        const uint32_t plane = z * g->stride_z;
        const float fz = (float)(z + g->z0);
        for (uint32_t y = 0; y <= g->dy; y++) {
            const uint32_t start = (y + plane) * g->stride_y + g->base;
            /* add r14d, ebp; jb: a row that wraps is skipped */
            if ((uint64_t)start + g->dx > 0xffffffffULL) continue;
            const uint32_t end = start + g->dx;
            if (list) {
                for (uint32_t i = start;; i++) {
                    if (n >= max) return -1;
                    list[n++] = i;
                    if (i == end) break;
                }
                continue;
            }
            /* the row's bits: at most 32 of them over at most 5 bytes, the same bytes the translated loop reads */
            uint64_t w = 0;
            for (uint32_t b = start >> 3, s = 0; b <= end >> 3; b++, s += 8) w |= (uint64_t)g->mask[b] << s;
            w >>= start & 7;
            w &= (2ULL << g->dx) - 1;
            const float fy = (float)(y + g->y0);
            while (w) {
                const uint32_t k = (uint32_t)__builtin_ctzll(w);
                w &= w - 1;
                const uint32_t i = start + k;
                const uint8_t *box = g->boxes + (uint64_t)i * 32;
                const float32x4_t t4 = x86_max(g->qmin, vld1q_f32((const float *)box));
                const float32x4_t t7 = x86_min(g->qmax, vld1q_f32((const float *)(box + 16)));
                if (!lt3(t4, t7)) continue;
                res = 1;
                float32x4_t c = vdupq_n_f32(0.0f);
                c = vsetq_lane_f32((float)(g->x0 + k), c, 0);
                c = vsetq_lane_f32(fy, c, 1);
                c = vsetq_lane_f32(fz, c, 2);
                const float32x4_t cmin = vaddq_f32(vmulq_f32(c, g->cell), g->origin);
                const float32x4_t cmax = vaddq_f32(cmin, g->cell);
                const float32x4_t u4 = x86_max(g->qmin, cmin), u7 = x86_min(g->qmax, cmax);
                if (!lt3(u4, u7)) continue;
                float *a = (float *)(g->acc + (uint64_t)i * 32);
                vst1q_f32(a, x86_min(u4, vld1q_f32(a)));
                vst1q_f32(a + 4, x86_max(u7, vld1q_f32(a + 4)));
            }
        }
    }
    if (count) *count = n;
    return res;
}

static void report(void) {
    if (!g_gow3_log_file) return;
    const double us = 1e6 / 19200000.0;
    char line[512];
    const int len = snprintf(line, sizeof(line),
            "[NATIVO] f_0x1fc7c0 (grade, ngrid %d): %llu chamadas medidas (ngrid 1: 1 em 64), %.1f celulas por chamada, nativo %.2f us/chamada, traduzido %.2f us/chamada "
            "(%llu medidas); comparadas %llu, divergentes %llu, puladas %llu\n",
            g_gow3_ngrid, (unsigned long long)s_calls, s_calls ? (double)s_cells / (double)s_calls : 0.0,
            s_calls ? s_native_ticks * us / (double)s_calls : 0.0, s_orig_calls ? s_orig_ticks * us / (double)s_orig_calls : 0.0,
            (unsigned long long)s_orig_calls, (unsigned long long)s_checked, (unsigned long long)s_diff, (unsigned long long)s_skipped);
    if (len > 0) gpu_sd_write(g_gow3_log_file, line, (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1, 1);
    s_calls = s_cells = s_native_ticks = s_orig_ticks = s_orig_calls = s_checked = s_diff = s_skipped = 0;
}

/* mode 2: what this one left in the cells, until the translated body returns (keyed by the guest rsp at the entry; a
   guest thread may come back on another host thread, and the translated loops may yield) */
#define CHECK_MAX 4096
typedef struct {
    uint64_t rsp, t1;
    uint8_t *acc;
    int res, n;
    uint32_t *idx;
    uint8_t *mine;
} Check;
static Check s_check[16];
static Mutex s_check_lock;

static void check_begin(const Grid *g, uint64_t rsp, uint64_t t0) {
    uint32_t *idx = (uint32_t *)malloc(CHECK_MAX * sizeof(uint32_t));
    if (!idx) return;
    int n = 0;
    if (grid_run(g, idx, CHECK_MAX, &n) < 0) {
        free(idx);
        s_skipped++;
        return;
    }
    uint8_t *before = (uint8_t *)malloc((size_t)n * 32 + 1), *mine = (uint8_t *)malloc((size_t)n * 32 + 1);
    if (!before || !mine) {
        free(idx), free(before), free(mine);
        return;
    }
    for (int k = 0; k < n; k++) memcpy(before + 32 * k, g->acc + (uint64_t)idx[k] * 32, 32);
    const int res = grid_run(g, NULL, 0, NULL);
    for (int k = 0; k < n; k++) memcpy(mine + 32 * k, g->acc + (uint64_t)idx[k] * 32, 32);
    /* back to the cells as they were, for the translated body (in reverse: an index may repeat) */
    for (int k = n - 1; k >= 0; k--) memcpy(g->acc + (uint64_t)idx[k] * 32, before + 32 * k, 32);
    free(before);
    mutexLock(&s_check_lock);
    Check *c = NULL;
    for (int i = 0; i < 16 && !c; i++)
        if (!s_check[i].idx) c = &s_check[i];
    if (c) {
        c->rsp = rsp, c->acc = g->acc, c->res = res, c->n = n, c->idx = idx, c->mine = mine;
        c->t1 = armGetSystemTick();
        s_native_ticks += c->t1 - t0;
        s_calls++;
        s_cells += (uint64_t)n;
    }
    mutexUnlock(&s_check_lock);
    if (!c) free(idx), free(mine);
}

/* from the hook at the ret of the translated body (ngrid 2) */
void gow3_grid_ret(uint64_t rsp, uint64_t rax) {
    const uint64_t t2 = armGetSystemTick();
    mutexLock(&s_check_lock);
    Check c = {0};
    for (int i = 0; i < 16; i++)
        if (s_check[i].idx && s_check[i].rsp == rsp) {
            c = s_check[i];
            memset(&s_check[i], 0, sizeof(s_check[i]));
            break;
        }
    if (c.idx) {
        s_orig_ticks += t2 - c.t1;
        s_orig_calls++;
        s_checked++;
    }
    mutexUnlock(&s_check_lock);
    if (!c.idx) return;
    /* the last write of an index is what both leave in it */
    int bad = -1;
    for (int k = c.n - 1; k >= 0 && bad < 0; k--)
        if (memcmp(c.mine + 32 * k, c.acc + (uint64_t)c.idx[k] * 32, 32)) bad = k;
    if (bad >= 0 || (uint64_t)c.res != rax) {
        s_diff++;
        if (s_logged_diffs++ < 8 && g_gow3_log_file) {
            char line[320];
            int len;
            if (bad >= 0) {
                float m[8], t[8];
                memcpy(m, c.mine + 32 * bad, 32);
                memcpy(t, c.acc + (uint64_t)c.idx[bad] * 32, 32);
                len = snprintf(line, sizeof(line), "[NATIVO] f_0x1fc7c0 divergente: al %llu traduzido, %d nativo; celula %u (%d de %d): "
                               "traduzido %g %g %g %g / %g %g %g %g, nativo %g %g %g %g / %g %g %g %g\n",
                               (unsigned long long)rax, c.res, c.idx[bad], bad, c.n, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
                               m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
            } else {
                len = snprintf(line, sizeof(line), "[NATIVO] f_0x1fc7c0 divergente: al %llu traduzido, %d nativo; %d celulas iguais\n",
                               (unsigned long long)rax, c.res, c.n);
            }
            if (len > 0) gpu_sd_write(g_gow3_log_file, line, (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1, 1);
        }
    }
    free(c.idx), free(c.mine);
}

/* From the hooked entry of f_0x1fc7c0, with the promoted registers: 2 | al when the call is done (the hook then
   returns through the function's own ret), 0 to run the translated body. ~2000 calls a frame from two cores: only 1 in
   64 (by a hash of the block: its address is a fixed stack slot of each worker) is timed and counted, the others write
   nothing shared. */
uint64_t gow3_grid(uint64_t boxes, uint64_t acc, uint64_t info, uint64_t stride_y, uint64_t stride_z, uint64_t rsp,
                   gow3_v4 cell, gow3_v4 origin, gow3_v4 qmin, gow3_v4 qmax) {
    const int mode = g_gow3_ngrid;
    if (!mode) return 0;
    Grid g;
    grid_setup(&g, boxes, acc, info, stride_y, stride_z, rsp, cell, origin, qmin, qmax);
    uint64_t h = ((uint64_t)g.base << 32 | g.word) * 0xff51afd7ed558ccdULL; /* the block's bits mixed (murmur3's finalizer) */
    h = (h ^ h >> 33) * 0xc4ceb9fe1a85ec53ULL;
    if (mode == 1 && __builtin_expect((h ^ h >> 33) >> 58 != 0, 1))
        return 2 | (uint64_t)grid_run(&g, NULL, 0, NULL);
    const uint64_t t0 = armGetSystemTick();
    if (t0 - s_since > 19200000ULL * 20) {
        if (s_since) report();
        s_since = t0;
    }
    if (mode == 2) {
        check_begin(&g, rsp, t0);
        return 0;
    }
    const int res = grid_run(&g, NULL, 0, NULL);
    s_native_ticks += armGetSystemTick() - t0;
    s_calls++;
    s_cells += (uint64_t)(g.dx + 1) * (g.dy + 1) * (g.dz + 1);
    return 2 | (uint64_t)res;
}
