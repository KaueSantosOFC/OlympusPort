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
   +2.2% in the fight (two sessions, alternating "ncull 0" and "ncull 1").

   A327, live_cmd "nlista 0|1|2": f_0x20e910 (per model, the lights or effects whose sphere touches the model's) walks
   an array of 0x50-byte entries twice: f_0x2e2690 counts the matches (at most r8d), then the loop at 0x20f4a0 lists
   them (at most 50, the rest at 0x20fc12). A match: the entry's sphere (at +0) and the model's touch (not
   (s.w + e.w)^2 < |e - s|^2, the sum y + (z + x)), bit 24 of the dword at +0x30 equal to (flags & 4) != 0, the dword
   at +0x34 sharing a bit with the mask, and f_0x2e2690's other flag tests. Both stalled on the entries' memory (the
   samples on the loads of +0x30 / +0x34): here a tight loop with the entries prefetched ahead. The loop's last
   iteration is left to the translated code, which then leaves the registers and xmm0-2 as the x86 code does.
   Console (Olympia fight, 242 entries per call): 2.8 us per call native against ~4.5 translated, each; "nlista 2"
   with 0 divergences in ~300000 calls; +0.4 to +0.9% fps in the cave with the main thread the limit.

   A329, live_cmd "nmarca 0|1|2": f_0x1c4690, which f_0x1c4860 calls once per sphere (main thread), walks the same kind
   of entries: those not marked yet in a byte array (rsi) that pass the flag tests (bit 24 of +0x30, the mask at +0x34,
   none of them when the dword at +0x30 is 0xffff) and touch the sphere (|e - s|^2 <= (e.w + s.w)^2 here: a NaN does
   not touch) are marked and appended to a list (rcx, count r9d, at most r8d). Checked offline against a literal
   transcription (400000 cases: NaN radii, full lists, entries already marked) and with "nmarca 2" on the console
   (0 divergences in ~123000 calls). Console (Olympia, 242 entries per call): 2.96 us per call against 4.04
   translated; +1.0% fps in the cave (52.35 against 51.83, four rounds of five). */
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
enum { F_BONES, F_SPHERES, F_TALLY, F_LIST, F_MARK, F_LIGHT, F_COUNT };
static const char *const s_name[F_COUNT] = {"f_0x204e00 (esferas dos ossos)", "f_0x2050d0 (culling das esferas)",
                                            "f_0x2e2690 (conta as entradas que tocam o modelo)",
                                            "f_0x20e910, laco 0x20f4a0 (lista as entradas)",
                                            "f_0x1c4690 (marca as entradas que tocam cada esfera)",
                                            "f_0x1fcf30, laco 0x1fdc60 (luzes contra a grade)"};
static const char *const s_items_name[F_COUNT] = {"grupos / ossos", "esferas A / B", "entradas / contadas", "entradas / na lista",
                                                  "entradas / marcadas", "luzes puladas / testadas"};
/* A327: f_0x2e2690 and f_0x20e910's loop; 0 translated, 1 native, 2 both compared */
volatile int g_gow3_nlista = 1;
void gow3_set_nlista(int mode) { g_gow3_nlista = mode < 0 ? 0 : mode > 2 ? 2 : mode; }
/* A329: f_0x1c4690; 0 translated, 1 native, 2 both compared */
volatile int g_gow3_nmarca = 1;
void gow3_set_nmarca(int mode) { g_gow3_nmarca = mode < 0 ? 0 : mode > 2 ? 2 : mode; }
/* A335: f_0x1fcf30's loop over the lights at 0x1fdc60; 0 translated, 1 native, 2 both compared */
volatile int g_gow3_nluz = 1;
void gow3_set_nluz(int mode) { g_gow3_nluz = mode < 0 ? 0 : mode > 2 ? 2 : mode; }
static const char *const s_cmd[F_COUNT] = {"ncull", "ncull", "nlista", "nlista", "nmarca", "nluz"};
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
                                 "[NATIVO] %s, %s %d: %llu chamadas medidas (modo 1: 1 em 64), %.1f / %.1f por chamada (%s), nativo %.2f "
                                 "us/chamada, traduzido %.2f us/chamada (%llu medidas); comparadas %llu, divergentes %llu, so no NaN %llu, puladas %llu\n",
                                 s_name[f], s_cmd[f], f < F_TALLY ? g_gow3_ncull : f < F_MARK ? g_gow3_nlista : f == F_MARK ? g_gow3_nmarca : g_gow3_nluz,
                                 (unsigned long long)c, c ? (double)s_items[f] / (double)c : 0.0,
                                 c ? (double)s_items2[f] / (double)c : 0.0, s_items_name[f],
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
static int sampled_mode(uint64_t *t0, int mode) {
    *t0 = armGetSystemTick();
    if (mode == 1 && (*t0 & 63) != 0) return 0;
    mutexLock(&s_stat_lock);
    if (*t0 - s_since > 19200000ULL * 20) {
        if (s_since) report();
        s_since = *t0;
    }
    mutexUnlock(&s_stat_lock);
    return 1;
}
static int sampled(uint64_t *t0) { return sampled_mode(t0, g_gow3_ncull); }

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

/* ---- A327: f_0x2e2690 and f_0x20e910's loop at 0x20f4a0 ---- */

typedef struct {
    uint64_t done, r12, rax;
} gow3_ret3;

static inline uint32_t u32_at(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* the entry's sphere touches s: vsubps/vmulps, the sum y + (z + x), against (s.w + e.w)^2 (a NaN touches) */
static inline int touches(const uint8_t *e, float sx, float sy, float sz, float sw) {
    float v[4];
    memcpy(v, e, 16);
    const float dx = v[0] - sx, dy = v[1] - sy, dz = v[2] - sz;
    const float dist = dy * dy + (dz * dz + dx * dx);
    const float rr = sw + v[3];
    return !(rr * rr < dist);
}

#define ENTRY 0x50
#define AHEAD 6 /* entries prefetched ahead (both lines of each) */

/* f_0x2e2690: the matches, at most max (edi flags, esi mask, rdx entries, ecx count, r8d max, xmm0 the sphere) */
static uint32_t tally_run(uint32_t flags, uint32_t mask, const uint8_t *e, uint32_t n, uint32_t max, float sx, float sy, float sz,
                          float sw) {
    const uint32_t want = (flags & 4) != 0;
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++, e += ENTRY) {
        __builtin_prefetch(e + AHEAD * ENTRY), __builtin_prefetch(e + AHEAD * ENTRY + 0x40);
        if (!touches(e, sx, sy, sz, sw)) continue;
        const uint32_t f30 = u32_at(e + 0x30);
        if ((f30 >> 24 & 1) != want || !(u32_at(e + 0x34) & mask)) continue;
        if ((flags & 0x20) && (f30 & 0xc)) continue;
        if (flags & 8) {
            if (!(flags & 0x10) && (f30 & 0x10)) continue;
        } else if (!(f30 & 0x10) || !(flags & 0x10)) {
            continue;
        }
        if (count == max) return max;
        count++;
    }
    return count;
}

/* the loop at 0x20f4a0 over entries [0, n): into list (at most 50: returns 51 when a 51st matches, the x86 code then
   going to 0x20fc12); *rax as the loop leaves it (al the last flag test, eax the last slot stored) */
static uint32_t list_run(const uint8_t *base, uint32_t n, uint32_t mask, uint32_t want, uint64_t *list, uint64_t *rax, float sx,
                         float sy, float sz, float sw) {
    uint32_t count = 0;
    const uint8_t *e = base;
    for (uint32_t i = 0; i < n; i++, e += ENTRY) {
        __builtin_prefetch(e + AHEAD * ENTRY), __builtin_prefetch(e + AHEAD * ENTRY + 0x40);
        if (!touches(e, sx, sy, sz, sw)) continue;
        const uint32_t al = (e[0x33] & 1) ^ want;
        *rax = (*rax & ~0xffull) | al;
        if (al || !(u32_at(e + 0x34) & mask)) continue;
        if (count == 50) return 51;
        *rax = count;
        list[count++] = (uint64_t)(uintptr_t)e;
    }
    return count;
}

gow3_ret3 gow3_conta_esferas(uint64_t rdi, uint64_t rsi, uint64_t rdx, uint64_t rcx, uint64_t r8, float sx, float sy, float sz, float sw,
                             uint64_t rax, uint64_t rsp) {
    gow3_ret3 r = {0, 0, rax};
    const int mode = g_gow3_nlista;
    if (!mode) return r;
    const uint8_t *e = (const uint8_t *)(uintptr_t)rdx;
    const uint32_t n = (uint32_t)rcx;
    uint64_t t0;
    const int timed = sampled_mode(&t0, mode);
    const uint32_t res = tally_run((uint32_t)rdi, (uint32_t)rsi, e, n, (uint32_t)r8, sx, sy, sz, sw);
    if (mode == 2) {
        uint8_t *mine = (uint8_t *)malloc(1);
        if (!mine) return r;
        check_add(F_TALLY, rsp, t0, res, NULL, 0, NULL, 0, mine, n, res);
        return r;
    }
    r.done = 1, r.rax = res;
    if (timed) count(F_TALLY, t0, n, res);
    return r;
}
void gow3_conta_esferas_ret(uint64_t rsp, uint64_t rax) { check_ret(F_TALLY, rsp, rax); }

/* at 0x20f48a (ecx != 0, eax 0, r12d 0): entries [0, n - 1) here, then the translated loop from its last iteration
   (rsi, edi, r12d, eax, edx as the loop has them there); keyed by rbp in mode 2 */
gow3_ret3 gow3_lista_esferas(uint64_t rbp, uint64_t rcx, uint64_t r10, uint64_t r13, uint64_t rax, float sx, float sy, float sz,
                             float sw) {
    gow3_ret3 r = {0, 0, rax};
    const int mode = g_gow3_nlista;
    const uint32_t n = (uint32_t)rcx;
    if (!mode || !n) return r;
    const uint8_t *base = (const uint8_t *)(uintptr_t)*(const uint64_t *)(uintptr_t)(rbp - 0x3050);
    const uint32_t mask = *(const uint32_t *)(uintptr_t)(r10 + 0x1ac), want = (uint32_t)r13 != 0;
    uint64_t *list = (uint64_t *)(uintptr_t)(rbp - 0x5180);
    uint64_t t0;
    const int timed = sampled_mode(&t0, mode);
    if (mode == 2) { /* all n entries into a scratch list, compared with the translated one at 0x20f51c */
        uint8_t *mine = (uint8_t *)malloc(51 * 8);
        if (!mine) return r;
        uint64_t a = rax;
        uint32_t c = list_run(base, n, mask, want, (uint64_t *)mine, &a, sx, sy, sz, sw);
        if (c > 50) c = 50; /* 0x20fc12: r12d 50 */
        check_add(F_LIST, rbp, t0, c, (uint8_t *)list, c * 8, NULL, 0, mine, n, c);
        return r;
    }
    uint64_t a = rax;
    const uint32_t c = list_run(base, n - 1, mask, want, list, &a, sx, sy, sz, sw);
    if (c > 50) return r; /* more than 50: the translated loop from the start (the same slots written again) */
    r.done = 1, r.r12 = c, r.rax = a;
    if (timed) count(F_LIST, t0, n, c);
    return r;
}
void gow3_lista_esferas_ret(uint64_t rbp, uint64_t r12) { check_ret(F_LIST, rbp, (uint32_t)r12); }

/* ---- A329: f_0x1c4690 ---- */

/* the entry's sphere touches s as f_0x1c4690 tests it: the sum y + (z + x) <= (e.w + s.w)^2 (vcmpleps: a NaN does not) */
static inline int touches_le(const uint8_t *e, float sx, float sy, float sz, float sw) {
    float v[4];
    memcpy(v, e, 16);
    const float dx = v[0] - sx, dy = v[1] - sy, dz = v[2] - sz;
    const float dist = dy * dy + (dz * dz + dx * dx);
    const float rr = v[3] + sw;
    return dist <= rr * rr;
}

/* the entries not seen yet that pass the flag tests (none for f30 0xffff) and touch the sphere: marked seen and appended
   to out while fewer than room were; returns how many were */
static uint32_t mark_run(const uint8_t *e, uint8_t *seen, uint32_t n, uint64_t *out, uint32_t room, uint32_t flags, uint32_t mask,
                         float sx, float sy, float sz, float sw) {
    const uint32_t want = (flags & 4) != 0;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++, e += ENTRY) {
        __builtin_prefetch(e + AHEAD * ENTRY), __builtin_prefetch(e + AHEAD * ENTRY + 0x40);
        if (seen[i]) continue;
        const uint32_t f30 = u32_at(e + 0x30);
        if (f30 != 0xffff) {
            if ((f30 >> 24 & 1) != want) continue;
            if (flags & 8) {
                if ((f30 & 0x10) && !(flags & 0x10)) continue;
            } else if (!(f30 & 0x10) || !(flags & 0x10)) {
                continue;
            }
            if (!(u32_at(e + 0x34) & mask)) continue;
            if ((flags & 0x20) && (f30 & 0xc)) continue;
        }
        if (!touches_le(e, sx, sy, sz, sw)) continue;
        if (m >= room) break;
        seen[i] = 1;
        out[m++] = (uint64_t)(uintptr_t)e;
    }
    return m;
}

/* f_0x1c4690(rdi entries, rsi seen bytes, edx n, rcx list, r8d max, r9d count; the flags and mask on the stack, xmm0 the
   sphere), called once per sphere by f_0x1c4860: the list's new count. Keyed by rsp in mode 2 */
gow3_ret2 gow3_marca_esferas(uint64_t rdi, uint64_t rsi, uint64_t rdx, uint64_t rcx, uint64_t r8, uint64_t r9, float sx, float sy,
                             float sz, float sw, uint64_t rax, uint64_t rsp) {
    gow3_ret2 r = {0, rax};
    const int mode = g_gow3_nmarca;
    if (!mode) return r;
    const uint8_t *e = (const uint8_t *)(uintptr_t)rdi;
    uint8_t *seen = (uint8_t *)(uintptr_t)rsi;
    uint64_t *list = (uint64_t *)(uintptr_t)rcx;
    const uint32_t n = (uint32_t)rdx, max = (uint32_t)r8, start = (uint32_t)r9;
    const uint32_t room = max > start ? max - start : 0;
    const uint32_t flags = *(const uint32_t *)(uintptr_t)(rsp + 8), mask = *(const uint32_t *)(uintptr_t)(rsp + 0x10);
    uint64_t t0;
    const int timed = sampled_mode(&t0, mode);
    if (mode == 2) { /* into a copy of the seen bytes and a scratch list, compared with the translated run's at the ret */
        uint8_t *mine = (uint8_t *)malloc((size_t)n + (size_t)room * 8 + 1);
        if (!mine) return r;
        memcpy(mine, seen, n);
        uint64_t *out = (uint64_t *)malloc((size_t)room * 8 + 8);
        if (!out) { free(mine); return r; }
        const uint32_t m = mark_run(e, mine, n, out, room, flags, mask, sx, sy, sz, sw);
        memcpy(mine + n, out, (size_t)m * 8);
        free(out);
        check_add(F_MARK, rsp, t0, (uint32_t)(start + m), seen, n, (uint8_t *)(list + start), m * 8, mine, n, m);
        return r;
    }
    const uint32_t m = mark_run(e, seen, n, list + start, room, flags, mask, sx, sy, sz, sw);
    r.done = 1, r.rax = (uint32_t)(start + m);
    if (timed) count(F_MARK, t0, n, m);
    return r;
}
void gow3_marca_esferas_ret(uint64_t rsp, uint64_t rax) { check_ret(F_MARK, rsp, (uint32_t)rax); }

/* ---- A335: f_0x1fcf30's loop over the lights at 0x1fdc60 ---- */

/* Light i (bit i of the byte array at r8 + rdi, its sphere x, y, z, radius at rdx) is tested against the grid's box: the
   centre through the matrix at r14 (rows m0..m3: x*m0 + y*m1 summed, then z*m2 + that, then + m3, as the x86 code adds
   them), the box centre -+ radius less the grid origin (xmm14), the low corner raised to 0 (maxps with zero), the high
   one lowered to the grid's extent (minps with [rsp + 0x1c0]); it passes when the extent left is above 0 in x, y and z
   (the fourth lane is the constant at 0x35e448, above 0 too). A light that fails leaves nothing in memory, only
   registers the next tested light sets again; a light that passes goes into the cells (the grid call or the inline
   loop), which stays translated. The test is the same float operations as the x86 code's (no fused multiply-add);
   maxps/minps pick the operands as x86 does, which decides whether a NaN gets through. Console (Olympia): "nluz 2"
   compared 69235855 lights with 0 divergences; 0.24-0.31 us per call native; +0.5% fps in the cave (52.93 against
   52.67, same session), the fight the same (29.28 against 29.30). */
static inline int light_passes(const float *sphere, const float32x4_t m[4], float32x4_t origin, float32x4_t extent, int fourth) {
    const float32x4_t s = vld1q_f32(sphere);
    float32x4_t c = vmulq_f32(vdupq_laneq_f32(s, 0), m[0]);
    c = vaddq_f32(c, vmulq_f32(vdupq_laneq_f32(s, 1), m[1]));
    c = vaddq_f32(vmulq_f32(vdupq_laneq_f32(s, 2), m[2]), c);
    c = vaddq_f32(c, m[3]);
    const float32x4_t r = vdupq_laneq_f32(s, 3);
    const float32x4_t lo = x86_max(vsubq_f32(vsubq_f32(c, r), origin), vdupq_n_f32(0.0f));
    const float32x4_t hi = x86_min(vsubq_f32(vaddq_f32(r, c), origin), extent);
    const uint32x4_t open = vcltq_f32(vdupq_n_f32(0.0f), vsubq_f32(hi, lo));
    return fourth && vgetq_lane_u32(open, 0) && vgetq_lane_u32(open, 1) && vgetq_lane_u32(open, 2);
}

static inline int light_bit(const uint8_t *bits, uint64_t rdi, uint32_t i) {
    return bits[(uint64_t)(i >> 3) + rdi] >> (i & 7) & 1;
}

typedef struct {
    float32x4_t m[4], origin, extent;
    int fourth;
} LightTest;

static void light_setup(LightTest *t, uint64_t r14, uint64_t rsp, uint64_t img, float o0, float o1, float o2, float o3) {
    for (int k = 0; k < 4; k++) t->m[k] = vld1q_f32((const float *)(uintptr_t)(r14 + 16 * k));
    const float o[4] = {o0, o1, o2, o3};
    t->origin = vld1q_f32(o);
    t->extent = vld1q_f32((const float *)(uintptr_t)(rsp + 0x1c0));
    float c;
    memcpy(&c, (const void *)(uintptr_t)(img + 0x35e448), 4);
    t->fourth = 0.0f < c;
}

/* "nluz 2": per guest rsp, the light this side decided on and whether the translated code reached its passing path */
#define LIGHT_SLOTS 16
typedef struct {
    uint64_t rsp;
    uint32_t index, passed;
    int expect;
} LightCheck;
static LightCheck s_light[LIGHT_SLOTS];
static unsigned s_light_next;

static void light_verdict(LightCheck *c) {
    const int translated = c->passed == c->index;
    s_checked[F_LIGHT]++;
    if (translated == c->expect) return;
    s_diff[F_LIGHT]++;
    if (s_logged_diffs++ < 12) {
        char line[256];
        const int len = snprintf(line, sizeof(line), "[NATIVO] %s divergente: luz %u, traduzido %s, nativo %s\n", s_name[F_LIGHT],
                                 c->index, translated ? "passa" : "nao passa", c->expect ? "passa" : "nao passa");
        log_line(line, len);
    }
}

/* at 0x1fdc60 (ebx the light, rdx its sphere, r10d the end): the light the translated code goes on with. Mode 1: the
   next one at or after ebx that passes, or, when none does, the last one with its bit set (so the translated code tests
   it again and leaves the xmm registers as the x86 code does) or the last one. Mode 2: ebx, the decision kept for the
   check at the passing path (gow3_luzes_passou) */
uint64_t gow3_luzes(uint64_t rbx, uint64_t rdx, uint64_t r10, uint64_t r8, uint64_t rdi, uint64_t r14, uint64_t rsp, uint64_t img,
                    float o0, float o1, float o2, float o3) {
    const int mode = g_gow3_nluz;
    const uint32_t first = (uint32_t)rbx, end = (uint32_t)r10;
    if (!mode || first >= end) return rbx;
    const uint8_t *bits = (const uint8_t *)(uintptr_t)r8;
    const float *spheres = (const float *)(uintptr_t)rdx;
    LightTest t;
    light_setup(&t, r14, rsp, img, o0, o1, o2, o3);
    uint64_t t0;
    const int timed = sampled_mode(&t0, mode);
    if (mode == 2) {
        const int expect = light_bit(bits, rdi, first) && light_passes(spheres, t.m, t.origin, t.extent, t.fourth);
        mutexLock(&s_stat_lock);
        LightCheck *c = NULL;
        for (int k = 0; k < LIGHT_SLOTS && !c; k++)
            if (s_light[k].rsp == rsp) c = &s_light[k];
        if (c && c->index + 1 == first) light_verdict(c); /* the previous light of this loop */
        if (!c) c = &s_light[s_light_next++ % LIGHT_SLOTS];
        c->rsp = rsp, c->index = first, c->passed = UINT32_MAX, c->expect = expect;
        if (timed) s_calls[F_LIGHT]++, s_items2[F_LIGHT]++, s_native_ticks[F_LIGHT] += armGetSystemTick() - t0;
        mutexUnlock(&s_stat_lock);
        return rbx;
    }
    uint32_t i = first, last_tested = UINT32_MAX, tested = 0;
    for (; i + 1 < end; i++) {
        if (!light_bit(bits, rdi, i)) continue;
        tested++;
        if (light_passes(spheres + 4 * (i - first), t.m, t.origin, t.extent, t.fourth)) break;
        last_tested = i;
    }
    if (i + 1 >= end && last_tested != UINT32_MAX && !light_bit(bits, rdi, end - 1)) i = last_tested;
    if (timed) count(F_LIGHT, t0, i - first, tested);
    return i;
}

/* at 0x1fdd0e, the passing path (ebx the light), in mode 2 */
void gow3_luzes_passou(uint64_t rsp, uint64_t rbx) {
    mutexLock(&s_stat_lock);
    for (int k = 0; k < LIGHT_SLOTS; k++)
        if (s_light[k].rsp == rsp) {
            s_light[k].passed = (uint32_t)rbx;
            break;
        }
    mutexUnlock(&s_stat_lock);
}
