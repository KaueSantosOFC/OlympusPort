/* A326: native versions of the game's per-model culling, f_0x204e00 and f_0x2050d0 (with f_0x205ac0, which only
   f_0x2050d0 calls). scripts/game_hooks.py hooks their entries and their rets; live_cmd "ncull 0|1|2".

   Both are called once per skinned model by f_0x2053a0 (main thread and worker), with the same float operations here
   in the same order as the x86 code (no fused multiply-add: the project builds with -ffp-contract=off; rsqrtps through
   the translator's own xv_rsqrt4; maxps/minps as x86 picks the operands), so the results are the same bits; "ncull 2"
   runs both and compares them on the console.

   f_0x204e00 (bone spheres): edi groups, rdx a byte count per group, r8 the bones (16 bytes: x, y, z, a byte matrix
   index low, a byte exponent, a u16 with the index's high bits and the radius mantissa), r9 the matrices (64 bytes).
   Per bone: the position transformed by its matrix, the radius scaled by the matrix's largest row length (the length
   from rsqrtps and one Newton step), stored at rcx[k] (every group starts at rcx again); per group the sphere around
   its bones (centre the middle of their box, radius the farthest bone's reach), stored at rsi[group].

   f_0x2050d0 (sphere culling): edi spheres A (entry rsp + 0x20), esi spheres B (r9), rcx the model's view volume (six
   planes). Bit i of the first mask (entry rsp + 0x10) when sphere A[i] is inside the six planes and f_0x205ac0 says
   it is not inside any of the global frustums (count at 0x1a7f980, 0x60 bytes each from 0x1a7fa00, five planes); bit
   i * m + j of the second mask (entry rsp + 0x18) when A[i] and B[j] overlap.

   Four lanes at a time where the x86 code repeats a scalar chain (the bones' row lengths and radii, four spheres
   against the planes, four B spheres per A): each lane does the same operations in the same order as the x86 code,
   checked offline against a literal transcription of it (600000 random cases, also NaN and denormal inputs) and with
   "ncull 2" on the console. The early exits of the plane tests are only taken when all four lanes are settled (the
   planes have no side effects). Console, save "Cidade de Olimpia": f_0x204e00 5.1-5.6 us per call against 7.3-7.9
   translated, f_0x2050d0 4.8-9.1 against 13.6-23.3; +1.2 and +1.9% fps in the cave with the main thread the limit,
   +2.2% in the fight (two sessions, alternating "ncull 0" and "ncull 1"). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <switch.h>
#include <arm_neon.h>
#include "../include/x64simd.h"

extern FILE *g_gow3_log_file;
void gpu_sd_write(FILE *file, const void *data, size_t size, int flush); /* gpu_gl.c */

typedef struct {
    uint64_t done, rax;
} gow3_ret2;

/* 0 the translated code, 1 this one, 2 both (the translated results kept) and compared */
volatile int g_gow3_ncull = 1;
void gow3_set_ncull(int mode) { g_gow3_ncull = mode < 0 ? 0 : mode > 2 ? 2 : mode; }

static inline float32x4_t ld4(const void *p) { return vld1q_f32((const float *)p); }
/* x86 maxps/minps: the second operand when the first is not greater/smaller (NaN, equal zeros) */
static inline float32x4_t x86_max(float32x4_t a, float32x4_t b) { return vbslq_f32(vcgtq_f32(a, b), a, b); }
static inline float32x4_t x86_min(float32x4_t a, float32x4_t b) { return vbslq_f32(vcltq_f32(a, b), a, b); }
/* vmovhlps + vaddss + vpshufd 1 + vaddss: y + (z + x), the operands in x86's order (the NaN a sum of two NaNs gives is
   its first operand's) */
static inline float hsum3(float32x4_t v) { return vgetq_lane_f32(v, 1) + (vgetq_lane_f32(v, 2) + vgetq_lane_f32(v, 0)); }
static inline float fbits(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

/* ---- statistics (1 call in 64 by the counter's low bits: nothing shared written by the others) ---- */
enum { F_BONES, F_SPHERES, F_COUNT };
static const char *const s_name[F_COUNT] = {"f_0x204e00 (esferas dos ossos)", "f_0x2050d0 (culling das esferas)"};
static uint64_t s_calls[F_COUNT], s_items[F_COUNT], s_items2[F_COUNT], s_native_ticks[F_COUNT], s_orig_ticks[F_COUNT],
    s_orig_calls[F_COUNT], s_checked[F_COUNT], s_diff[F_COUNT], s_nan_only[F_COUNT], s_skipped[F_COUNT], s_since;
static int s_logged_diffs;
static Mutex s_stat_lock;

static void log_line(const char *line, int len) {
    if (len > 0 && g_gow3_log_file) gpu_sd_write(g_gow3_log_file, line, (size_t)len < 512 ? (size_t)len : 511, 1);
}

static void report(void) {
    const double us = 1e6 / 19200000.0;
    for (int f = 0; f < F_COUNT; f++) {
        char line[512];
        const uint64_t c = s_calls[f];
        const int len = snprintf(line, sizeof(line),
                                 "[NATIVO] %s, ncull %d: %llu chamadas medidas (ncull 1: 1 em 64), %.1f / %.1f por chamada (%s), nativo %.2f "
                                 "us/chamada, traduzido %.2f us/chamada (%llu medidas); comparadas %llu, divergentes %llu, so no NaN %llu, puladas %llu\n",
                                 s_name[f], g_gow3_ncull, (unsigned long long)c, c ? (double)s_items[f] / (double)c : 0.0,
                                 c ? (double)s_items2[f] / (double)c : 0.0, f == F_BONES ? "grupos / ossos" : "esferas A / B",
                                 c ? s_native_ticks[f] * us / (double)c : 0.0,
                                 s_orig_calls[f] ? s_orig_ticks[f] * us / (double)s_orig_calls[f] : 0.0,
                                 (unsigned long long)s_orig_calls[f], (unsigned long long)s_checked[f], (unsigned long long)s_diff[f],
                                 (unsigned long long)s_nan_only[f], (unsigned long long)s_skipped[f]);
        log_line(line, len);
        s_calls[f] = s_items[f] = s_items2[f] = s_native_ticks[f] = s_orig_ticks[f] = s_orig_calls[f] = s_checked[f] = s_diff[f] =
            s_nan_only[f] = s_skipped[f] = 0;
    }
}

/* whether this call is timed (and the 20 s report due); t0 its start */
static int sampled(uint64_t *t0) {
    *t0 = armGetSystemTick();
    if (g_gow3_ncull == 1 && (*t0 & 63) != 0) return 0;
    mutexLock(&s_stat_lock);
    if (*t0 - s_since > 19200000ULL * 20) {
        if (s_since) report();
        s_since = *t0;
    }
    mutexUnlock(&s_stat_lock);
    return 1;
}

static void count(int f, uint64_t t0, uint64_t items, uint64_t items2) {
    const uint64_t t1 = armGetSystemTick();
    mutexLock(&s_stat_lock);
    s_calls[f]++;
    s_items[f] += items;
    s_items2[f] += items2;
    s_native_ticks[f] += t1 - t0;
    mutexUnlock(&s_stat_lock);
}

/* ---- f_0x204e00 ---- */

/* the length of a vector whose squared length is h (all lanes): rsqrtps and one Newton step, 0 below FLT_MIN */
static inline float32x4_t length_of(float32x4_t h) {
    const float32x4_t e = (float32x4_t)xv_rsqrt4((xv_u32)h);
    float32x4_t t = vmulq_f32(vmulq_f32(e, e), h);
    t = vaddq_f32(t, vdupq_n_f32(-1.0f));
    t = vmulq_f32(vmulq_f32(e, vdupq_n_f32(0.5f)), t);
    t = vmulq_f32(h, vsubq_f32(e, t));
    const uint32x4_t ok = vcleq_f32(vdupq_n_f32(fbits(0x00800000u)), h);
    return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(t), ok));
}

/* x86 maxss: a > b ? a : b (b when either is NaN) */
static inline float x86_max_s(float a, float b) { return a > b ? a : b; }

/* out_bones may be a scratch buffer (ncull 2); returns the rax the x86 code leaves. The three row lengths of a bone's
   matrix in one vector (the x86 code: one after the other), the group's radius over four bones at a time; the bones'
   matrices prefetched first (scattered: -1 us per call on the console) */
static uint64_t bones_run(uint32_t groups, float *out_groups, const uint8_t *counts, float *out_bones, const uint8_t *in,
                          const uint8_t *mats, uint64_t rax) {
    {
        uint32_t total = 0;
        for (uint32_t g = 0; g < groups; g++) total += counts[g];
        for (uint32_t k = 0; k < total; k++) {
            const uint8_t *b = in + (uint64_t)k * 16;
            const uint16_t hi = (uint16_t)(b[0xe] | b[0xf] << 8);
            __builtin_prefetch(mats + (uint64_t)(((uint32_t)hi >> 6 & 0x300) | b[0xc]) * 64);
        }
    }
    for (uint32_t g = 0; g < groups; g++) {
        const uint32_t n = counts[g];
        float32x4_t mn = vdupq_n_f32(fbits(0x7f7fffffu)), mx = vdupq_n_f32(fbits(0xff7fffffu));
        for (uint32_t k = 0; k < n; k++, in += 16) {
            float x, y, z;
            memcpy(&x, in, 4), memcpy(&y, in + 4, 4), memcpy(&z, in + 8, 4);
            uint16_t hi;
            memcpy(&hi, in + 0xe, 2);
            const uint8_t *m = mats + (uint64_t)(((uint32_t)hi >> 6 & 0x300) | in[0xc]) * 64;
            const float32x4_t r0 = ld4(m), r1 = ld4(m + 16), r2 = ld4(m + 32);
            float32x4_t p = vaddq_f32(vmulq_f32(vdupq_n_f32(x), r0), vmulq_f32(vdupq_n_f32(y), r1));
            p = vaddq_f32(vmulq_f32(vdupq_n_f32(z), r2), p);
            p = vaddq_f32(vmulq_f32(vdupq_n_f32(1.0f), ld4(m + 48)), p);
            /* rows' squares transposed: lane i = row i (lane 3 unused) */
            const float32x4_t q0 = vmulq_f32(r0, r0), q1 = vmulq_f32(r1, r1), q2 = vmulq_f32(r2, r2);
            const float32x4_t lo = vzip1q_f32(q0, q1), hi2 = vzip2q_f32(q0, q1);
            const float32x4_t X = vcombine_f32(vget_low_f32(lo), vget_low_f32(q2));
            const float32x4_t Y = vcombine_f32(vget_high_f32(lo), vget_low_f32(vextq_f32(q2, q2, 1)));
            const float32x4_t Z = vcombine_f32(vget_low_f32(hi2), vget_high_f32(q2));
            const float32x4_t L = length_of(vaddq_f32(Y, vaddq_f32(Z, X)));
            const float scale = x86_max_s(vgetq_lane_f32(L, 2), x86_max_s(vgetq_lane_f32(L, 1), vgetq_lane_f32(L, 0)));
            const float f = fbits((uint32_t)in[0xd] << 23 | ((uint32_t)hi << 9 & 0x7ffe00u));
            const float32x4_t res = vsetq_lane_f32(scale * f, p, 3);
            vst1q_f32(out_bones + 4 * k, res);
            mn = x86_min(mn, res);
            mx = x86_max(mx, res);
        }
        const float32x4_t c = vmulq_f32(vaddq_f32(mn, mx), vdupq_n_f32(0.5f));
        const float32x4_t cx = vdupq_n_f32(vgetq_lane_f32(c, 0)), cy = vdupq_n_f32(vgetq_lane_f32(c, 1)),
                          cz = vdupq_n_f32(vgetq_lane_f32(c, 2));
        float r = 0.0f;
        uint32_t k = 0;
        for (; k + 4 <= n; k += 4) {
            const float32x4x4_t s4 = vld4q_f32(out_bones + 4 * k);
            const float32x4_t dx = vsubq_f32(s4.val[0], cx), dy = vsubq_f32(s4.val[1], cy), dz = vsubq_f32(s4.val[2], cz);
            const float32x4_t h = vaddq_f32(vmulq_f32(dy, dy), vaddq_f32(vmulq_f32(dz, dz), vmulq_f32(dx, dx)));
            const float32x4_t v = vaddq_f32(s4.val[3], length_of(h));
            r = x86_max_s(r, vgetq_lane_f32(v, 0));
            r = x86_max_s(r, vgetq_lane_f32(v, 1));
            r = x86_max_s(r, vgetq_lane_f32(v, 2));
            r = x86_max_s(r, vgetq_lane_f32(v, 3));
        }
        for (; k < n; k++) {
            const float32x4_t s1 = vld1q_f32(out_bones + 4 * k);
            const float32x4_t d = vsubq_f32(s1, c);
            const float32x4_t len = length_of(vdupq_n_f32(hsum3(vmulq_f32(d, d))));
            r = x86_max_s(r, vgetq_lane_f32(s1, 3) + vgetq_lane_f32(len, 0));
        }
        vst1q_f32(out_groups + 4 * g, vsetq_lane_f32(r, c, 3));
        if (n) rax = n;
    }
    return rax;
}

/* ---- f_0x2050d0 / f_0x205ac0 ---- */

static inline void set_bit(uint8_t *mask, uint32_t i) { mask[i >> 3] |= (uint8_t)(1u << (i & 7)); }

typedef struct {
    uint32_t n, m16, n16;
    const uint8_t *a, *b, *volume;
    uint8_t *mask1, *mask2;
    uint64_t img;
} Spheres;

static void spheres_setup(Spheres *c, uint64_t img, uint64_t n, uint64_t m, uint64_t volume, uint64_t b, uint64_t rsp) {
    c->img = img;
    c->n = (uint32_t)n;
    c->m16 = (uint16_t)m, c->n16 = (uint16_t)n;
    c->volume = (const uint8_t *)(uintptr_t)volume;
    c->b = (const uint8_t *)(uintptr_t)b;
    c->mask1 = (uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(rsp + 0x10);
    c->mask2 = (uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(rsp + 0x18);
    c->a = (const uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(rsp + 0x20);
}
static inline uint32_t mask1_size(const Spheres *c) { return (c->n + 7) >> 3; }
static inline uint32_t mask2_size(const Spheres *c) { return (c->m16 * c->n16 + 7) >> 3; }

/* outside the plane (origin o, normal nrm) of the model's volume: r < ((s - o) * nrm) summed, for four spheres (x, y,
   z, r in the lanes) */
static inline uint32x4_t plane_out4(const float32x4x4_t *s, const uint8_t *o, const uint8_t *nrm) {
    const float32x4_t ov = ld4(o), nv = ld4(nrm);
    const float32x4_t px = vmulq_f32(vsubq_f32(s->val[0], vdupq_n_f32(vgetq_lane_f32(ov, 0))), vdupq_n_f32(vgetq_lane_f32(nv, 0)));
    const float32x4_t py = vmulq_f32(vsubq_f32(s->val[1], vdupq_n_f32(vgetq_lane_f32(ov, 1))), vdupq_n_f32(vgetq_lane_f32(nv, 1)));
    const float32x4_t pz = vmulq_f32(vsubq_f32(s->val[2], vdupq_n_f32(vgetq_lane_f32(ov, 2))), vdupq_n_f32(vgetq_lane_f32(nv, 2)));
    return vcltq_f32(s->val[3], vaddq_f32(py, vaddq_f32(pz, px)));
}

/* the first mask for four spheres: lanes set where the bit goes in (inside the model's six planes and, f_0x205ac0, in
   none of the global frustums: a frustum holds the sphere when none of its five planes has w + (plane * s) summed < r) */
static uint32x4_t part1_x4(const Spheres *c, const float32x4x4_t *s) {
    const uint8_t *v = c->volume;
    uint32x4_t out = vorrq_u32(plane_out4(s, v, v + 0xb0), plane_out4(s, v + 0x10, v + 0xc0));
    out = vorrq_u32(out, vorrq_u32(plane_out4(s, v + 0x20, v + 0x70), plane_out4(s, v + 0x20, v + 0x80)));
    out = vorrq_u32(out, vorrq_u32(plane_out4(s, v + 0x20, v + 0x90), plane_out4(s, v + 0x20, v + 0xa0)));
    uint32x4_t found = out; /* lanes settled: outside the volume, or in some frustum */
    const int32_t nf = *(const int32_t *)(uintptr_t)(c->img + 0x1a7f980);
    const uint8_t *e = (const uint8_t *)(uintptr_t)(c->img + 0x1a7fa00);
    static const uint8_t planes[5] = {0x00, 0x10, 0x20, 0x30, 0x50};
    uint32x4_t in_fr = vdupq_n_u32(0);
    for (int32_t k = 0; k < nf && vminvq_u32(found) == 0; k++, e += 0x60) {
        uint32x4_t pout = vdupq_n_u32(0);
        for (int p = 0; p < 5; p++) {
            const float32x4_t pl = ld4(e + planes[p]);
            const float32x4_t px = vmulq_f32(vdupq_n_f32(vgetq_lane_f32(pl, 0)), s->val[0]);
            const float32x4_t py = vmulq_f32(vdupq_n_f32(vgetq_lane_f32(pl, 1)), s->val[1]);
            const float32x4_t pz = vmulq_f32(vdupq_n_f32(vgetq_lane_f32(pl, 2)), s->val[2]);
            const float32x4_t d = vaddq_f32(vdupq_n_f32(vgetq_lane_f32(pl, 3)), vaddq_f32(py, vaddq_f32(pz, px)));
            pout = vorrq_u32(pout, vcltq_f32(d, s->val[3]));
        }
        in_fr = vorrq_u32(in_fr, vmvnq_u32(pout));
        found = vorrq_u32(found, in_fr);
    }
    return vbicq_u32(vmvnq_u32(out), in_fr);
}

/* into mask1/mask2 (the guest's or scratch ones); returns the rax the x86 code leaves */
static uint64_t spheres_run(const Spheres *c, uint8_t *mask1, uint8_t *mask2) {
    static const uint32_t lane_bit[4] = {1, 2, 4, 8};
    memset(mask1, 0, mask1_size(c));
    for (uint32_t i = 0; i < c->n; i += 4) {
        float32x4x4_t s;
        if (i + 4 <= c->n) {
            s = vld4q_f32((const float *)(c->a + (uint64_t)i * 16));
        } else { /* the last sphere repeated in the unused lanes */
            float t[16];
            for (uint32_t j = 0; j < 4; j++) memcpy(t + 4 * j, c->a + (uint64_t)(i + j < c->n ? i + j : c->n - 1) * 16, 16);
            s = vld4q_f32(t);
        }
        for (uint32_t bits = vaddvq_u32(vandq_u32(part1_x4(c, &s), vld1q_u32(lane_bit))); bits; bits &= bits - 1) {
            const uint32_t j = i + (uint32_t)__builtin_ctz(bits);
            if (j < c->n) set_bit(mask1, j);
        }
    }
    memset(mask2, 0, mask2_size(c));
    if (!c->n16 || !c->m16) return (uint64_t)(uintptr_t)c->mask2; /* memset's return value */
    const uint32_t m = c->m16;
    for (uint32_t i = 0; i < c->n16; i++) {
        const float32x4_t a = ld4(c->a + (uint64_t)i * 16);
        const float32x4_t ax = vdupq_n_f32(vgetq_lane_f32(a, 0)), ay = vdupq_n_f32(vgetq_lane_f32(a, 1)),
                          az = vdupq_n_f32(vgetq_lane_f32(a, 2)), aw = vdupq_n_f32(vgetq_lane_f32(a, 3));
        const uint32_t row = i * m;
        uint32_t j = 0;
        for (; j + 4 <= m; j += 4) {
            const float32x4x4_t b = vld4q_f32((const float *)(c->b + (uint64_t)j * 16));
            const float32x4_t dx = vsubq_f32(ax, b.val[0]), dy = vsubq_f32(ay, b.val[1]), dz = vsubq_f32(az, b.val[2]);
            const float32x4_t dist = vaddq_f32(vmulq_f32(dy, dy), vaddq_f32(vmulq_f32(dz, dz), vmulq_f32(dx, dx)));
            const float32x4_t w = vaddq_f32(aw, b.val[3]);
            const uint32x4_t hit = vcltq_f32(dist, vmulq_f32(w, w));
            uint32_t bits = vaddvq_u32(vandq_u32(hit, vld1q_u32(lane_bit)));
            while (bits) {
                set_bit(mask2, row + j + (uint32_t)__builtin_ctz(bits));
                bits &= bits - 1;
            }
        }
        for (; j < m; j++) {
            const float32x4_t b = ld4(c->b + (uint64_t)j * 16);
            const float32x4_t d = vsubq_f32(a, b), w = vaddq_f32(a, b);
            const float ws = vgetq_lane_f32(w, 3) * vgetq_lane_f32(w, 3);
            if (hsum3(vmulq_f32(d, d)) < ws) set_bit(mask2, row + j);
        }
    }
    return (uint64_t)(uintptr_t)c->b + (uint64_t)m * 16;
}

/* ---- ncull 2: this one's results kept until the translated body returns (keyed by the guest rsp at the entry) ---- */
#define CHECK_SLOTS 16
#define CHECK_MAX_BYTES (256u << 10)
typedef struct {
    uint64_t rsp, t1, rax;
    int f;
    uint8_t *dst1, *dst2; /* the guest's outputs */
    uint32_t size1, size2;
    uint8_t *mine; /* size1 + size2 bytes */
} Check;
static Check s_check[CHECK_SLOTS];

static void check_add(int f, uint64_t rsp, uint64_t t0, uint64_t rax, uint8_t *dst1, uint32_t size1, uint8_t *dst2, uint32_t size2,
                      uint8_t *mine, uint64_t items, uint64_t items2) {
    const uint64_t t1 = armGetSystemTick();
    mutexLock(&s_stat_lock);
    Check *c = NULL;
    for (int i = 0; i < CHECK_SLOTS && !c; i++)
        if (!s_check[i].mine) c = &s_check[i];
    if (c) {
        c->rsp = rsp, c->t1 = t1, c->rax = rax, c->f = f;
        c->dst1 = dst1, c->size1 = size1, c->dst2 = dst2, c->size2 = size2, c->mine = mine;
        s_calls[f]++;
        s_items[f] += items;
        s_items2[f] += items2;
        s_native_ticks[f] += t1 - t0;
    } else {
        s_skipped[f]++;
    }
    mutexUnlock(&s_stat_lock);
    if (!c) free(mine);
}

static void check_ret(int f, uint64_t rsp, uint64_t rax) {
    const uint64_t t2 = armGetSystemTick();
    mutexLock(&s_stat_lock);
    Check c = {0};
    for (int i = 0; i < CHECK_SLOTS; i++)
        if (s_check[i].mine && s_check[i].rsp == rsp && s_check[i].f == f) {
            c = s_check[i];
            memset(&s_check[i], 0, sizeof(s_check[i]));
            break;
        }
    if (c.mine) s_orig_ticks[f] += t2 - c.t1, s_orig_calls[f]++, s_checked[f]++;
    mutexUnlock(&s_stat_lock);
    if (!c.mine) return;
    /* bytes (the masks), or floats (the spheres) where two NaNs count as the same: which NaN a sum or product of two
       NaNs gives depends on the operands' order, which the compiler may swap here as in the translated code */
    int bad = -1, nan_only = 0;
    const uint32_t unit = f == F_BONES ? 4 : 1;
    for (uint32_t k = 0; k + unit <= c.size1 + c.size2 && bad < 0; k += unit) {
        const uint8_t *t = k < c.size1 ? c.dst1 + k : c.dst2 + (k - c.size1);
        if (!memcmp(c.mine + k, t, unit)) continue;
        if (unit == 4) {
            uint32_t a, b;
            memcpy(&a, c.mine + k, 4), memcpy(&b, t, 4);
            if ((a & 0x7fffffffu) > 0x7f800000u && (b & 0x7fffffffu) > 0x7f800000u) {
                nan_only = 1;
                continue;
            }
        }
        bad = (int)k;
    }
    if (nan_only) mutexLock(&s_stat_lock), s_nan_only[f]++, mutexUnlock(&s_stat_lock);
    if (bad >= 0 || c.rax != rax) {
        mutexLock(&s_stat_lock);
        s_diff[f]++;
        const int log = s_logged_diffs++ < 12;
        mutexUnlock(&s_stat_lock);
        if (log) {
            char line[512];
            const uint8_t *t = bad < 0 ? NULL : (uint32_t)bad < c.size1 ? c.dst1 + bad : c.dst2 + (bad - (int)c.size1);
            const int len = snprintf(line, sizeof(line),
                                     "[NATIVO] %s divergente: rax 0x%llx traduzido, 0x%llx nativo; byte %d de %u+%u: traduzido 0x%02x, nativo 0x%02x\n",
                                     s_name[f], (unsigned long long)rax, (unsigned long long)c.rax, bad, c.size1, c.size2,
                                     t ? *t : 0, bad >= 0 ? c.mine[bad] : 0);
            log_line(line, len);
        }
    }
    free(c.mine);
}

/* ---- entries, from the hooks with the promoted registers: done = 0 runs the translated body ---- */

gow3_ret2 gow3_cull_ossos(uint64_t groups, uint64_t out_groups, uint64_t counts, uint64_t out_bones, uint64_t in, uint64_t mats,
                          uint64_t rax, uint64_t rsp) {
    gow3_ret2 r = {0, rax};
    const int mode = g_gow3_ncull;
    if (!mode) return r;
    const uint32_t g = (uint32_t)groups;
    uint64_t t0;
    if (!sampled(&t0)) {
        r.rax = bones_run(g, (float *)(uintptr_t)out_groups, (const uint8_t *)(uintptr_t)counts, (float *)(uintptr_t)out_bones,
                          (const uint8_t *)(uintptr_t)in, (const uint8_t *)(uintptr_t)mats, rax);
        r.done = 1;
        return r;
    }
    uint32_t bones = 0, most = 0;
    for (uint32_t k = 0; k < g; k++) {
        const uint32_t n = ((const uint8_t *)(uintptr_t)counts)[k];
        bones += n;
        if (n > most) most = n;
    }
    if (mode == 2) {
        const uint32_t size1 = g * 16, size2 = most * 16;
        uint8_t *mine = size1 + size2 <= CHECK_MAX_BYTES ? (uint8_t *)malloc(size1 + size2 + 1) : NULL;
        if (!mine) {
            mutexLock(&s_stat_lock), s_skipped[F_BONES]++, mutexUnlock(&s_stat_lock);
            return r;
        }
        const uint64_t res = bones_run(g, (float *)mine, (const uint8_t *)(uintptr_t)counts, (float *)(mine + size1),
                                       (const uint8_t *)(uintptr_t)in, (const uint8_t *)(uintptr_t)mats, rax);
        check_add(F_BONES, rsp, t0, res, (uint8_t *)(uintptr_t)out_groups, size1, (uint8_t *)(uintptr_t)out_bones, size2, mine, g, bones);
        return r;
    }
    r.rax = bones_run(g, (float *)(uintptr_t)out_groups, (const uint8_t *)(uintptr_t)counts, (float *)(uintptr_t)out_bones,
                      (const uint8_t *)(uintptr_t)in, (const uint8_t *)(uintptr_t)mats, rax);
    r.done = 1;
    count(F_BONES, t0, g, bones);
    return r;
}
void gow3_cull_ossos_ret(uint64_t rsp, uint64_t rax) { check_ret(F_BONES, rsp, rax); }

gow3_ret2 gow3_cull_esferas(uint64_t img, uint64_t n, uint64_t m, uint64_t volume, uint64_t b, uint64_t rax, uint64_t rsp) {
    gow3_ret2 r = {0, rax};
    const int mode = g_gow3_ncull;
    if (!mode) return r;
    Spheres c;
    spheres_setup(&c, img, n, m, volume, b, rsp);
    uint64_t t0;
    if (!sampled(&t0)) {
        r.rax = spheres_run(&c, c.mask1, c.mask2);
        r.done = 1;
        return r;
    }
    if (mode == 2) {
        const uint32_t size1 = mask1_size(&c), size2 = mask2_size(&c);
        uint8_t *mine = size1 + size2 <= CHECK_MAX_BYTES ? (uint8_t *)malloc(size1 + size2 + 1) : NULL;
        if (!mine) {
            mutexLock(&s_stat_lock), s_skipped[F_SPHERES]++, mutexUnlock(&s_stat_lock);
            return r;
        }
        const uint64_t res = spheres_run(&c, mine, mine + size1);
        check_add(F_SPHERES, rsp, t0, res, c.mask1, size1, c.mask2, size2, mine, c.n, c.m16);
        return r;
    }
    r.rax = spheres_run(&c, c.mask1, c.mask2);
    r.done = 1;
    count(F_SPHERES, t0, c.n, c.m16);
    return r;
}
void gow3_cull_esferas_ret(uint64_t rsp, uint64_t rax) { check_ret(F_SPHERES, rsp, rax); }
