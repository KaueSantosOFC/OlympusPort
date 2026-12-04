/* A267: a native version of the game's f_0x1fbbc0 (scripts/game_hooks.py hooks its entry).

   What it is (x86 0x1fbbc0-0x1fc789): the depth range of the objects inside each screen tile. A grid of
   tiles_x * tiles_y sub-frustums is interpolated from 8 corners (4 near, 4 far); for each tile f_0x1fb880 builds 6
   planes from its 8 points, every object's box (min, max: 32 bytes) is tested with its p-vertex against the 6 planes,
   and the tile keeps the largest distance to plane 0 of the boxes inside and the smallest of their n-vertices. Tiles
   with a box get their rectangle in pixels (4 u16) and the range (2 floats) in the output; the count is returned.
   The objects come from a u16 index list (count at +0x200) or from a visibility bitmask over a box array.

   The translated code spends most of its time on the horizontal sums (movhlps/pshufd/addss become lane moves) and on
   the loop counter in memory: ~13% of the workers' samples in the Pos050 fight. This one does the same float
   operations in the same order (the game code is built with -ffp-contract=off too, and maxps/minps/cvttss2si as the
   translator writes them), so the bytes come out the same; "ntiles 2" checks that on the console.

   Arguments (System V): edi boxes in the bitmask form, rsi the box array, rdx the bitmask, ecx and r8d the screen
   size in pixels, r9d tiles_x, xmm0/xmm1 the depth range (xmm1 - xmm0); on the stack (entry rsp + 8...) tiles_y, the
   output, the 8 corners, two unused words, the form (byte: 1 = index list) and the index list. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <switch.h>
#include <arm_neon.h>
#include "../include/x64ctx.h"
#include "game/game_funcs.h"

extern FILE *g_gow3_log_file;
void gpu_sd_write(FILE *file, const void *data, size_t size, int flush); /* gpu_gl.c */

/* 0 the translated code, 1 this one, 2 both (the translated one's output kept) and their bytes compared.
   live_cmd "ntiles 0|1|2" */
volatile int g_gow3_ntiles = 1;
void gow3_set_ntiles(int mode) { g_gow3_ntiles = mode < 0 ? 0 : mode > 2 ? 2 : mode; }

static uint64_t s_calls, s_native_ticks, s_orig_ticks, s_orig_calls, s_checked, s_diff, s_fallback, s_since;
static int s_logged_diffs;

typedef struct { float v[4]; } V4;

static inline V4 ld4(uint64_t a) { V4 r; memcpy(r.v, (const void *)a, 16); return r; }
static inline void st4(uint64_t a, V4 x) { memcpy((void *)a, x.v, 16); }
/* lerp as the game writes it: base + t * (end - base), lane by lane */
static inline V4 lerp4(V4 base, V4 end, float t) {
    V4 r;
    for (int i = 0; i < 4; i++) {
        const float d = end.v[i] - base.v[i];
        const float m = t * d;
        r.v[i] = base.v[i] + m;
    }
    return r;
}
static inline V4 sub4(V4 a, V4 b) {
    V4 r;
    for (int i = 0; i < 4; i++) r.v[i] = a.v[i] - b.v[i];
    return r;
}
/* hsum of n * (p - q) over x, y, z: (z + x) + y, as movhlps/addss/pshufd/addss */
static inline float plane_dist(const float n[4], const float p[3], const float q[4]) {
    const float m0 = n[0] * (p[0] - q[0]);
    const float m1 = n[1] * (p[1] - q[1]);
    const float m2 = n[2] * (p[2] - q[2]);
    const float s = m2 + m0;
    return m1 + s;
}

typedef struct {
    float n[6][4];    /* the planes from f_0x1fb880 */
    float q[6][4];    /* the point each plane's distance is measured from */
    uint8_t pos[6][3]; /* 0 < n per component: the p-vertex takes max there */
} Tile;

/* The boxes of a call transposed once (the same list serves every tile): x, y, z of min, then of max, in groups of 4
   (the last group padded with NaN, which is never inside). Tested 4 at a time with the same float operations per lane
   as the scalar code, and a group left at the first plane none of its 4 is inside: the result only depends on all 6
   distances being positive, so the order of the planes does not change it; the boxes that pass go through in their
   original order (the min/max of the range as the game does it) */
typedef struct {
    float *c[6];
    uint32_t n, groups;
    void *mem;
} Boxes;

static int boxes_load(Boxes *b, uint64_t boxes, int indexed, const uint16_t *idx, uint32_t list_n, const uint8_t *bm, uint32_t boxes_n) {
    const uint32_t most = indexed ? list_n : boxes_n;
    const uint32_t cap = (most + 3) & ~3u;
    b->mem = malloc((size_t)cap * 6 * sizeof(float) + 16);
    if (!b->mem) return 0;
    float *base = (float *)(((uintptr_t)b->mem + 15) & ~(uintptr_t)15);
    for (int k = 0; k < 6; k++) b->c[k] = base + (size_t)k * cap;
    uint32_t n = 0;
    for (uint32_t i = 0; i < most; i++) {
        uint32_t box;
        if (indexed) {
            box = idx[i];
        } else {
            if (!(bm[i >> 3] >> (i & 7) & 1)) continue;
            box = i;
        }
        const float *f = (const float *)(boxes + ((uint64_t)box << 5));
        b->c[0][n] = f[0], b->c[1][n] = f[1], b->c[2][n] = f[2];
        b->c[3][n] = f[4], b->c[4][n] = f[5], b->c[5][n] = f[6];
        n++;
    }
    b->n = n;
    b->groups = (n + 3) / 4;
    for (uint32_t i = n; i < b->groups * 4; i++)
        for (int k = 0; k < 6; k++) b->c[k][i] = __builtin_nanf("");
    return 1;
}

/* one tile over every box: 1 when some box is inside, the range accumulated in far_d / near_d */
static int tile_boxes(const Tile *t, const Boxes *b, float *far_d, float *near_d) {
    static const int order[6] = {2, 3, 4, 5, 1, 0};
    float32x4_t N[6][3], Q[6][3];
    const float *src[6][3];
    for (int j = 0; j < 6; j++)
        for (int c = 0; c < 3; c++) {
            N[j][c] = vdupq_n_f32(t->n[j][c]);
            Q[j][c] = vdupq_n_f32(t->q[j][c]);
            src[j][c] = b->c[(t->pos[j][c] ? 3 : 0) + c];
        }
    const float32x4_t zero = vdupq_n_f32(0.0f);
    int any = 0;
    for (uint32_t g = 0; g < b->groups; g++) {
        const uint32_t at = g * 4;
        uint32x4_t pass = vdupq_n_u32(~0u);
        float32x4_t d0 = zero;
        int k = 0;
        for (; k < 6; k++) {
            const int j = order[k];
            const float32x4_t m0 = vmulq_f32(N[j][0], vsubq_f32(vld1q_f32(src[j][0] + at), Q[j][0]));
            const float32x4_t m1 = vmulq_f32(N[j][1], vsubq_f32(vld1q_f32(src[j][1] + at), Q[j][1]));
            const float32x4_t m2 = vmulq_f32(N[j][2], vsubq_f32(vld1q_f32(src[j][2] + at), Q[j][2]));
            const float32x4_t d = vaddq_f32(m1, vaddq_f32(m2, m0));
            if (j == 0) d0 = d;
            pass = vandq_u32(pass, vcgtq_f32(d, zero));
            if (!vmaxvq_u32(pass)) break;
        }
        if (k < 6) continue;
        uint32_t ok[4];
        float dp[4];
        vst1q_u32(ok, pass);
        vst1q_f32(dp, d0);
        for (int l = 0; l < 4; l++) {
            if (!ok[l]) continue;
            const uint32_t i = at + (uint32_t)l;
            float nv[3];
            for (int c = 0; c < 3; c++) nv[c] = t->pos[0][c] ? b->c[c][i] : b->c[3 + c][i];
            const float dn = plane_dist(t->n[0], nv, t->q[0]);
            *far_d = *far_d > dp[l] ? *far_d : dp[l];
            *near_d = *near_d < dn ? *near_d : dn;
            any = 1;
        }
    }
    return any;
}

/* The function on ctx's arguments; its output to `out` (the guest's or a scratch one). The guest stack below the
   entry rsp is used as the translated code uses it (the 8 points and 6 planes for f_0x1fb880). Returns the count, or
   -1 when a constant is not what this was written for (the translated code runs then). */
static int64_t tiles_native(X64Ctx *ctx, uint8_t *out, int *last_empty) {
    const uint64_t IMG = ctx->image_base, E = ctx->rsp;
    const uint32_t boxes_n = (uint32_t)ctx->rdi, px_w = (uint32_t)ctx->rcx, px_h = (uint32_t)ctx->r8;
    const uint32_t tiles_x = (uint32_t)ctx->r9, tiles_y = *(const uint32_t *)(E + 8);
    const uint64_t boxes = ctx->rsi, bits = ctx->rdx, corners = *(const uint64_t *)(E + 0x18), list = *(const uint64_t *)(E + 0x38);
    const int indexed = *(const uint8_t *)(E + 0x30) != 0;
    const float range = ctx->vec[1].f32[0] - ctx->vec[0].f32[0];
    float one, half, init_max, init_min;
    memcpy(&one, (const void *)(IMG + 0x35e430), 4);
    memcpy(&half, (const void *)(IMG + 0x35e434), 4);
    memcpy(&init_max, (const void *)(IMG + 0x35e320), 4);
    memcpy(&init_min, (const void *)(IMG + 0x35e310), 4);
    uint32_t ones[4];
    memcpy(ones, (const void *)(IMG + 0x35e330), 16);
    if (ones[0] != 0xFFFFFFFFu || ones[1] != 0xFFFFFFFFu || ones[2] != 0xFFFFFFFFu) return -1; /* the n-vertex's xor */
    *last_empty = 0;
    if (!tiles_y) return 0;
    Boxes bx;
    if (!boxes_load(&bx, boxes, indexed, (const uint16_t *)list, indexed ? *(const uint32_t *)(list + 0x200) : 0, (const uint8_t *)bits,
                    boxes_n))
        return -1;
    const float fw = (float)(int64_t)(uint64_t)px_w, fh = (float)(int64_t)(uint64_t)px_h;
    const float inv_x = one / (float)(int64_t)(uint64_t)tiles_x;
    const float inv_y = one / (float)(int64_t)(uint64_t)tiles_y;
    V4 c[8];
    for (int i = 0; i < 8; i++) c[i] = ld4(corners + 16 * (uint64_t)i);
    /* the translated frame: rbp = E - 8, points at rbp-0xb0, planes at rbp-0x110, the call at rsp = E - 0x2a8 */
    const uint64_t pts = E - 8 - 0xb0, planes = E - 8 - 0x110, call_rsp = E - 0x2a8;
    int64_t count = 0;
    for (uint32_t y = 0; y < tiles_y; y++) {
        if (!tiles_x) continue;
        const float fy0 = inv_y * (float)(int64_t)(uint64_t)y, fy1 = inv_y * (float)(int64_t)(uint64_t)(y + 1);
        const uint16_t row0 = (uint16_t)xv_cvt_f2i32(fh * fy0 + half, 1), row1 = (uint16_t)xv_cvt_f2i32(fh * fy1 + half, 1);
        for (uint32_t x = 0; x < tiles_x; x++) {
            const float fx0 = inv_x * (float)(int64_t)(uint64_t)x, fx1 = inv_x * (float)(int64_t)(uint64_t)(x + 1);
            /* near: c3 + fx (c0 - c3) and c2 + fx (c1 - c2), then between them by fy; far the same from c4..c7 */
            const V4 a0 = lerp4(c[3], c[0], fx0), b0 = lerp4(c[2], c[1], fx0), d0 = sub4(a0, b0);
            const V4 a1 = lerp4(c[3], c[0], fx1), b1 = lerp4(c[2], c[1], fx1), d1 = sub4(a1, b1);
            const V4 fa0 = lerp4(c[7], c[4], fx0), fb0 = lerp4(c[6], c[5], fx0), fd0 = sub4(fa0, fb0);
            const V4 fa1 = lerp4(c[7], c[4], fx1), fb1 = lerp4(c[6], c[5], fx1), fd1 = sub4(fa1, fb1);
            V4 n00, n01, n10, n11, f00, f01, f10, f11;
            for (int i = 0; i < 4; i++) {
                n00.v[i] = b0.v[i] + fy0 * d0.v[i];
                n01.v[i] = b0.v[i] + fy1 * d0.v[i];
                n10.v[i] = b1.v[i] + fy0 * d1.v[i];
                n11.v[i] = b1.v[i] + fy1 * d1.v[i];
                f00.v[i] = fb0.v[i] + fy0 * fd0.v[i];
                f01.v[i] = fb0.v[i] + fy1 * fd0.v[i];
                f10.v[i] = fb1.v[i] + fy0 * fd1.v[i];
                f11.v[i] = fb1.v[i] + fy1 * fd1.v[i];
            }
            st4(pts + 0x00, n11);
            st4(pts + 0x10, n10);
            st4(pts + 0x20, n00);
            st4(pts + 0x30, n01);
            st4(pts + 0x40, f11);
            st4(pts + 0x50, f10);
            st4(pts + 0x60, f00);
            st4(pts + 0x70, f01);
            /* the planes by the game's own (translated) f_0x1fb880: its rsqrtps as the translator does it */
            ctx->rdi = pts;
            ctx->rsi = planes;
            ctx->rsp = call_rsp - 8;
            *(uint64_t *)ctx->rsp = IMG + 0x1fbec6ULL;
            X64_CALL_DIRECT(ctx, 0x1fb880ULL, f_0x1fb880);
            ctx->rsp = E;
            Tile t;
            for (int j = 0; j < 6; j++) {
                memcpy(t.n[j], (const void *)(planes + 16 * (uint64_t)j), 16);
                for (int k = 0; k < 3; k++) t.pos[j][k] = 0.0f < t.n[j][k];
            }
            /* planes 0, 2, 4 from the near (fx1, fy1) point, 1 from the far one, 3 from near (fx0, fy1), 5 from near
               (fx1, fy0) */
            memcpy(t.q[0], n11.v, 16);
            memcpy(t.q[1], f11.v, 16);
            memcpy(t.q[2], n11.v, 16);
            memcpy(t.q[3], n01.v, 16);
            memcpy(t.q[4], n11.v, 16);
            memcpy(t.q[5], n10.v, 16);
            float far_d = init_max, near_d = init_min;
            const int any = tile_boxes(&t, &bx, &far_d, &near_d);
            /* every tile writes its range where the next entry goes; one with a box keeps it */
            const float lo = 0.0f > near_d ? 0.0f : near_d, hi = range < far_d ? range : far_d;
            memcpy(out + 8, &lo, 4);
            memcpy(out + 12, &hi, 4);
            *last_empty = !any;
            if (any) {
                uint16_t w[4] = {(uint16_t)xv_cvt_f2i32(fw * fx0 + half, 1), row0, (uint16_t)xv_cvt_f2i32(fw * fx1 + half, 1), row1};
                memcpy(out, w, 8);
                out += 16;
                count++;
            }
        }
    }
    free(bx.mem);
    return count;
}

static void report(void) {
    if (!g_gow3_log_file) return;
    const double us = 1e6 / 19200000.0;
    char line[512];
    const int len = snprintf(line, sizeof(line),
            "[NATIVO] f_0x1fbbc0 (ladrilhos, ntiles %d): %llu chamadas, nativo %.1f us/chamada, traduzido %.1f us/chamada (%llu medidas); "
            "comparadas %llu, divergentes %llu, constantes estranhas %llu\n",
            g_gow3_ntiles, (unsigned long long)s_calls, s_calls ? s_native_ticks * us / (double)s_calls : 0.0,
            s_orig_calls ? s_orig_ticks * us / (double)s_orig_calls : 0.0, (unsigned long long)s_orig_calls, (unsigned long long)s_checked,
            (unsigned long long)s_diff, (unsigned long long)s_fallback);
    if (len > 0) gpu_sd_write(g_gow3_log_file, line, (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1, 1);
}

/* the guest contexts running the translated body for mode 2 (a guest thread is a coroutine: it may come back on
   another host thread, so not a thread-local) */
static X64Ctx *volatile s_inside_ctx[16];
static volatile int s_inside_n;
static Mutex s_inside_lock;
static int inside(X64Ctx *c) {
    if (!s_inside_n) return 0;
    int found = 0;
    mutexLock(&s_inside_lock);
    for (int i = 0; i < 16 && !found; i++) found = s_inside_ctx[i] == c;
    mutexUnlock(&s_inside_lock);
    return found;
}
static int enter(X64Ctx *c) {
    mutexLock(&s_inside_lock);
    for (int i = 0; i < 16; i++)
        if (!s_inside_ctx[i]) {
            s_inside_ctx[i] = c;
            s_inside_n++;
            mutexUnlock(&s_inside_lock);
            return 1;
        }
    mutexUnlock(&s_inside_lock);
    return 0;
}
static void leave(X64Ctx *c) {
    mutexLock(&s_inside_lock);
    for (int i = 0; i < 16; i++)
        if (s_inside_ctx[i] == c) {
            s_inside_ctx[i] = NULL;
            s_inside_n--;
            break;
        }
    mutexUnlock(&s_inside_lock);
}

/* From the hooked entry of f_0x1fbbc0: 1 when the call is done (the return address popped), 0 to run the translated
   body. The translated body is also what mode 2 calls, with `inside` set. */
int gow3_tiles(struct X64Ctx *ctx) {
    const int mode = g_gow3_ntiles;
    if (!mode || inside(ctx)) return 0;
    const uint64_t t0 = armGetSystemTick();
    if (t0 - s_since > 19200000ULL * 20) {
        if (s_since) report();
        s_since = t0;
    }
    if (mode == 1) {
        const uint64_t out = *(const uint64_t *)(ctx->rsp + 0x10);
        X64Ctx saved = *ctx;
        int last_empty;
        const int64_t n = tiles_native(ctx, (uint8_t *)out, &last_empty);
        if (n < 0) {
            *ctx = saved;
            s_fallback++;
            return 0;
        }
        /* the callee-saved registers were never touched; rax the count, then ret */
        ctx->rax = (uint64_t)n;
        ctx->rip = *(const uint64_t *)ctx->rsp;
        ctx->rsp += 8;
        s_native_ticks += armGetSystemTick() - t0;
        s_calls++;
        return 1;
    }
    /* mode 2: this one into a scratch buffer, then the translated code into the guest's, the bytes compared */
    const uint64_t out = *(const uint64_t *)(ctx->rsp + 0x10);
    const uint32_t tiles = (uint32_t)ctx->r9 * *(const uint32_t *)(ctx->rsp + 8);
    const size_t size = (size_t)tiles * 16 + 16;
    uint8_t *mine = (uint8_t *)malloc(size);
    if (!mine) return 0;
    if (!enter(ctx)) {
        free(mine);
        return 0;
    }
    memset(mine, 0, size);
    X64Ctx saved = *ctx;
    int last_empty = 0;
    const int64_t n = tiles_native(ctx, mine, &last_empty);
    const uint64_t t1 = armGetSystemTick();
    /* back to the call's state for the translated body */
    memcpy(ctx->gpr, saved.gpr, sizeof(saved.gpr));
    memcpy(ctx->vec, saved.vec, sizeof(saved.vec));
    ctx->cf = saved.cf, ctx->pf = saved.pf, ctx->af = saved.af, ctx->zf = saved.zf, ctx->sf = saved.sf, ctx->of = saved.of;
    f_0x1fbbc0(ctx);
    leave(ctx);
    const uint64_t t2 = armGetSystemTick();
    s_native_ticks += t1 - t0;
    s_orig_ticks += t2 - t1;
    s_calls++;
    s_orig_calls++;
    if (n < 0) {
        s_fallback++;
    } else {
        s_checked++;
        /* the entries written, and the range the last tile left after them when it had no box (with one, nothing is
           written past the last entry: the guest's bytes there are older) */
        const size_t cmp = (size_t)(ctx->rax == (uint64_t)n ? n : 0) * 16;
        const int tail_differs = last_empty && memcmp(mine + cmp + 8, (const uint8_t *)out + cmp + 8, 8);
        if (ctx->rax != (uint64_t)n || memcmp(mine, (const void *)out, cmp) || tail_differs) {
            s_diff++;
            if (s_logged_diffs++ < 8 && g_gow3_log_file) {
                size_t at = 0;
                while (at < cmp + 16 && ((const uint8_t *)out)[at] == mine[at]) at++;
                char line[256];
                const int len = snprintf(line, sizeof(line), "[NATIVO] f_0x1fbbc0 divergente: %llu entradas traduzido, %lld nativo; %s %ux%u ladrilhos; byte %zu\n",
                                         (unsigned long long)ctx->rax, (long long)n, *(const uint8_t *)(saved.rsp + 0x30) ? "lista" : "mascara",
                                         (unsigned)saved.r9, *(const uint32_t *)(saved.rsp + 8), at);
                if (len > 0) gpu_sd_write(g_gow3_log_file, line, (size_t)len < sizeof(line) ? (size_t)len : sizeof(line) - 1, 1);
            }
        }
    }
    free(mine);
    return 1;
}
