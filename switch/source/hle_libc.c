/* libc imports of the game (PS4 libc is Dinkumware): formatted output and input, string
 * conversion and the math entry points whose contract differs from the C names.
 *
 * Registered by NID, so these take precedence over the legacy index chain in x64ctx.c.
 * Variable arguments are read the way System V x86-64 passes them: integer registers, then
 * xmm0-7 for floating point, then the stack; a va_list is the x86-64 four-field structure.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "../include/x64ctx.h"
#include "../include/hle.h"

/* ------------------------------------------------------------------------------------------
 * Guest variable arguments
 * ------------------------------------------------------------------------------------------ */

/* x86-64 va_list: gp_offset/fp_offset index a register save area (6 GPRs, then 8 XMMs of 16
 * bytes); the rest comes from the overflow area in order */
typedef struct {
    uint32_t gp_offset, fp_offset;
    uint64_t overflow;
    uint64_t reg_save;
} GuestVaList;

typedef struct {
    GuestVaList va;
    uint8_t save[48 + 128]; /* used when the arguments come from a call's registers */
} GuestArgs;

/* Arguments of the current call starting at integer argument first_gp (0 = rdi) */
static void args_from_call(GuestArgs *a, X64Ctx *ctx, int first_gp) {
    uint64_t gp[6] = {ctx->rdi, ctx->rsi, ctx->rdx, ctx->rcx, ctx->r8, ctx->r9};
    memcpy(a->save, gp, sizeof(gp));
    for (int i = 0; i < 8; i++) memcpy(a->save + 48 + 16 * i, &ctx->vec[i], 16);
    a->va.gp_offset = (uint32_t)(8 * first_gp);
    a->va.fp_offset = 48;
    a->va.overflow = ctx->rsp + 8; /* [rsp] is the return address */
    a->va.reg_save = (uint64_t)(uintptr_t)a->save;
}

static void args_from_va_list(GuestArgs *a, uint64_t guest_va) {
    memcpy(&a->va, (const void*)(uintptr_t)guest_va, sizeof(a->va));
}

static uint64_t next_gp(GuestArgs *a) {
    uint64_t v;
    if (a->va.gp_offset < 48) {
        memcpy(&v, (const void*)(uintptr_t)(a->va.reg_save + a->va.gp_offset), 8);
        a->va.gp_offset += 8;
    } else {
        memcpy(&v, (const void*)(uintptr_t)a->va.overflow, 8);
        a->va.overflow += 8;
    }
    return v;
}

static double next_fp(GuestArgs *a) {
    double v;
    if (a->va.fp_offset < 176) {
        memcpy(&v, (const void*)(uintptr_t)(a->va.reg_save + a->va.fp_offset), 8);
        a->va.fp_offset += 16;
    } else {
        memcpy(&v, (const void*)(uintptr_t)a->va.overflow, 8);
        a->va.overflow += 8;
    }
    return v;
}

static int guest_string(uint64_t p) { return p >= 0x10000; }

/* vsnprintf over guest arguments; returns the full length like C99 */
static size_t guest_vformat(char *dst, size_t max, const char *fmt, GuestArgs *a) {
    size_t out = 0;
#define EMIT(str, len) do { size_t l_ = (len); for (size_t k_ = 0; k_ < l_; k_++) { if (out + 1 < max) dst[out] = (str)[k_]; out++; } } while (0)
    for (const char *p = fmt; *p;) {
        if (*p != '%') { EMIT(p, 1); p++; continue; }
        if (p[1] == '%') { EMIT("%", 1); p += 2; continue; }
        /* Rebuild the specification with '*' resolved and a host length modifier */
        char spec[48];
        size_t n = 0;
        spec[n++] = *p++;
        while (*p && strchr("-+ #0'", *p) && n < 16) spec[n++] = *p++;
        if (*p == '*') { n += snprintf(spec + n, sizeof(spec) - n, "%d", (int)next_gp(a)); p++; }
        else while (*p >= '0' && *p <= '9' && n < 24) spec[n++] = *p++;
        if (*p == '.') {
            spec[n++] = *p++;
            if (*p == '*') { n += snprintf(spec + n, sizeof(spec) - n, "%d", (int)next_gp(a)); p++; }
            else while (*p >= '0' && *p <= '9' && n < 36) spec[n++] = *p++;
        }
        int size = 0; /* 0 int, 1 char, 2 short, 3 64-bit, 4 long double */
        for (;;) {
            if (*p == 'h') { size = size == 2 ? 1 : 2; p++; }
            else if (*p == 'l' || *p == 'j' || *p == 'z' || *p == 't' || *p == 'q') { size = 3; p++; }
            else if (*p == 'L') { size = 4; p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        p++;
        char chunk[512];
        int len = 0;
        switch (conv) {
        case 'd': case 'i': {
            int64_t v = (int64_t)next_gp(a);
            if (size == 0) v = (int32_t)v; else if (size == 1) v = (int8_t)v; else if (size == 2) v = (int16_t)v;
            memcpy(spec + n, "lld", 4);
            len = snprintf(chunk, sizeof(chunk), spec, (long long)v);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t v = next_gp(a);
            if (size == 0) v = (uint32_t)v; else if (size == 1) v = (uint8_t)v; else if (size == 2) v = (uint16_t)v;
            spec[n] = 'l'; spec[n + 1] = 'l'; spec[n + 2] = conv; spec[n + 3] = 0;
            len = snprintf(chunk, sizeof(chunk), spec, (unsigned long long)v);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v;
            if (size == 4) { /* x87 80-bit on the stack: not used by the game, keep the slots aligned */
                a->va.overflow = (a->va.overflow + 15) & ~15ULL;
                a->va.overflow += 16;
                v = 0;
            } else {
                v = next_fp(a);
            }
            spec[n] = conv; spec[n + 1] = 0;
            len = snprintf(chunk, sizeof(chunk), spec, v);
            break;
        }
        case 'c': {
            spec[n] = 'c'; spec[n + 1] = 0;
            len = snprintf(chunk, sizeof(chunk), spec, (int)(uint8_t)next_gp(a));
            break;
        }
        case 's': {
            uint64_t s = next_gp(a);
            spec[n] = 's'; spec[n + 1] = 0;
            const char *str = guest_string(s) ? (const char*)(uintptr_t)s : "(null)";
            /* Long strings: print the unbounded form straight to the output */
            if (n == 1) { size_t l = strlen(str); EMIT(str, l); continue; }
            len = snprintf(chunk, sizeof(chunk), spec, str);
            break;
        }
        case 'p': {
            len = snprintf(chunk, sizeof(chunk), "0x%llx", (unsigned long long)next_gp(a));
            break;
        }
        case 'n': {
            uint64_t ptr = next_gp(a);
            if (guest_string(ptr)) *(int32_t*)(uintptr_t)ptr = (int32_t)out;
            continue;
        }
        default:
            continue;
        }
        if (len > 0) EMIT(chunk, (size_t)len < sizeof(chunk) ? (size_t)len : sizeof(chunk) - 1);
    }
    if (max) dst[out < max ? out : max - 1] = 0;
#undef EMIT
    return out;
}

static void log_output(const char *tag, const char *text) {
    if (!g_gow3_log_file || !text[0]) return;
    size_t l = strlen(text);
    fprintf(g_gow3_log_file, "[%s] %s%s", tag, text, text[l - 1] == '\n' ? "" : "\n");
    gow3_log_flush();
}

static uint64_t l_sprintf(X64Ctx *ctx) {
    GuestArgs a; args_from_call(&a, ctx, 2);
    return guest_vformat((char*)(uintptr_t)ctx->rdi, (size_t)-1 / 2, (const char*)(uintptr_t)ctx->rsi, &a);
}

static uint64_t l_snprintf(X64Ctx *ctx) {
    GuestArgs a; args_from_call(&a, ctx, 3);
    return guest_vformat((char*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi, (const char*)(uintptr_t)ctx->rdx, &a);
}

static uint64_t l_vsnprintf(X64Ctx *ctx) {
    GuestArgs a; args_from_va_list(&a, ctx->rcx);
    return guest_vformat((char*)(uintptr_t)ctx->rdi, (size_t)ctx->rsi, (const char*)(uintptr_t)ctx->rdx, &a);
}

static uint64_t l_printf(X64Ctx *ctx) {
    GuestArgs a; args_from_call(&a, ctx, 1);
    char buf[2048];
    size_t n = guest_vformat(buf, sizeof(buf), (const char*)(uintptr_t)ctx->rdi, &a);
    log_output("GAME printf", buf);
    return n;
}

static uint64_t l_fprintf(X64Ctx *ctx) {
    GuestArgs a; args_from_call(&a, ctx, 2);
    char buf[2048];
    size_t n = guest_vformat(buf, sizeof(buf), (const char*)(uintptr_t)ctx->rsi, &a);
    log_output("GAME fprintf", buf);
    return n;
}

static uint64_t l_puts(X64Ctx *ctx) {
    log_output("GAME puts", (const char*)(uintptr_t)ctx->rdi);
    return 1;
}

static uint64_t l_putchar(X64Ctx *ctx) { return (uint8_t)ctx->rdi; }

/* sscanf only stores through pointers: pass the guest's pointer arguments along */
static uint64_t l_sscanf(X64Ctx *ctx) {
    GuestArgs a; args_from_call(&a, ctx, 2);
    void *p[16];
    for (int i = 0; i < 16; i++) p[i] = (void*)(uintptr_t)next_gp(&a);
    return (uint64_t)(int64_t)sscanf((const char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi,
                                     p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                                     p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
}

/* ------------------------------------------------------------------------------------------
 * Strings and conversions
 * ------------------------------------------------------------------------------------------ */

static uint64_t l_strtok(X64Ctx *ctx) {
    return (uint64_t)(uintptr_t)strtok((char*)(uintptr_t)ctx->rdi, (const char*)(uintptr_t)ctx->rsi);
}

/* FILE* handed to the game by fopen (x64ctx.c) are host streams */
static uint64_t l_fgets(X64Ctx *ctx) {
    if (!ctx->rdx) return 0;
    return (uint64_t)(uintptr_t)fgets((char*)(uintptr_t)ctx->rdi, (int)ctx->rsi, (FILE*)(uintptr_t)ctx->rdx);
}

static uint64_t l_strerror(X64Ctx *ctx) {
    return (uint64_t)(uintptr_t)strerror((int)ctx->rdi);
}

/* Dinkumware _Stoul(s, endptr, base) and _Stod(s, endptr, pten) = strtod * 10^pten */
static uint64_t l_stoul(X64Ctx *ctx) {
    return strtoul((const char*)(uintptr_t)ctx->rdi, (char**)(uintptr_t)ctx->rsi, (int)ctx->rdx);
}

static uint64_t l_stod(X64Ctx *ctx) {
    double v = strtod((const char*)(uintptr_t)ctx->rdi, (char**)(uintptr_t)ctx->rsi);
    long pten = (long)(int32_t)ctx->rdx;
    if (pten) v *= pow(10.0, (double)pten);
    ctx->vec[0].f64[0] = v;
    ctx->vec[0].u64[1] = 0;
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Math (float arguments in xmm0/xmm1, integer ones in rdi; result in xmm0)
 * ------------------------------------------------------------------------------------------ */

static void ret_f32(X64Ctx *ctx, float v) {
    ctx->vec[0].f32[0] = v;
    ctx->vec[0].u32[1] = ctx->vec[0].u32[2] = ctx->vec[0].u32[3] = 0;
}

/* _FSin(x, qoff) = sin(x + qoff * pi/2): sinf is qoff 0, cosf is qoff 1 */
static float fsin_value(float x, uint64_t qoff) {
    switch (qoff & 3) {
    case 0: return sinf(x);
    case 1: return cosf(x);
    case 2: return -sinf(x);
    default: return -cosf(x);
    }
}
static uint64_t l_fsin(X64Ctx *ctx) {
    ret_f32(ctx, fsin_value(ctx->vec[0].f32[0], ctx->rdi));
    return 0;
}
/* A338 (x64ctx.h): the same from the caller's registers; x64ctx.c checks the import is bound to l_fsin */
xv128 x64_imp_fsin(xv128 x, uint64_t qoff) { return (xv128)(xv_f32){fsin_value(((xv_f32)x)[0], qoff), 0.0f, 0.0f, 0.0f}; }
int hle_libc_is_fsin(HleFn fn) { return fn == l_fsin; }

/* _FLog(x, baseflag): 0 natural, positive log10, negative log2 */
static uint64_t l_flog(X64Ctx *ctx) {
    float x = ctx->vec[0].f32[0];
    int base = (int)(int32_t)ctx->rdi;
    ret_f32(ctx, base == 0 ? logf(x) : base > 0 ? log10f(x) : log2f(x));
    return 0;
}

/* _FSinh(x, y) = y * sinh(x) */
static uint64_t l_fsinh(X64Ctx *ctx) {
    ret_f32(ctx, ctx->vec[1].f32[0] * sinhf(ctx->vec[0].f32[0]));
    return 0;
}

static uint64_t l_modff(X64Ctx *ctx) {
    float ip;
    float frac = modff(ctx->vec[0].f32[0], &ip);
    if (ctx->rdi) *(float*)(uintptr_t)ctx->rdi = ip;
    ret_f32(ctx, frac);
    return 0;
}

static uint64_t l_exp2f(X64Ctx *ctx) { ret_f32(ctx, exp2f(ctx->vec[0].f32[0])); return 0; }
static uint64_t l_ldexpf(X64Ctx *ctx) { ret_f32(ctx, ldexpf(ctx->vec[0].f32[0], (int)(int32_t)ctx->rdi)); return 0; }

/* ------------------------------------------------------------------------------------------
 * Process and C++ runtime pieces
 * ------------------------------------------------------------------------------------------ */

static uint64_t l_noop(X64Ctx *ctx) { (void)ctx; return 0; }

static uint64_t l_exit(X64Ctx *ctx) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[LIBC] o jogo chamou exit(%d)\n", (int)ctx->rdi);
        gow3_log_flush();
    }
    ctx->terminated = true;
    return 0;
}

static uint64_t l_cxx_error(X64Ctx *ctx) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[LIBC] erro fatal do C++ (bad_alloc/length_error) arg=%s\n",
                guest_string(ctx->rdi) ? (const char*)(uintptr_t)ctx->rdi : "-");
        gow3_log_flush();
    }
    return 0;
}

static uint64_t l_syserror_map(X64Ctx *ctx) { return (uint64_t)(uintptr_t)strerror((int)ctx->rdi); }

/* ------------------------------------------------------------------------------------------
 * A357: imports that had no implementation (the import stub answered 0)
 * ------------------------------------------------------------------------------------------ */

/* The process's argc and argv: main.c passes the same ones to _start */
const char *g_gow3_guest_argv[2] = {"/app0/eboot.bin", NULL};

/* getargc/getargv (libkernel): the game reads options from argv[1..] only when argc >= 2 */
static uint64_t k_getargc(X64Ctx *ctx) { (void)ctx; return 1; }
static uint64_t k_getargv(X64Ctx *ctx) { (void)ctx; return (uint64_t)(uintptr_t)g_gow3_guest_argv; }

/* strdup: a static initializer copies "NULL", the default name of some engine records, and keeps the copy as a
 * 32-bit offset from the record's field (field + offset = string). The stub's NULL made the offset 0, so the name
 * read as the field's own zero bytes (an empty string) */
static uint64_t l_strdup(X64Ctx *ctx) {
    if (!guest_string(ctx->rdi)) return 0;
    const char *s = (const char *)(uintptr_t)ctx->rdi;
    const size_t n = strlen(s) + 1;
    char *d = (char *)guest_heap_alloc(n, 16);
    if (d) memcpy(d, s, n);
    static int s_logged;
    if (g_gow3_log_file && s_logged < 4) {
        s_logged++;
        const int64_t from_image = (int64_t)((uint64_t)(uintptr_t)d - ctx->image_base);
        fprintf(g_gow3_log_file, "[LIBC] A357: strdup(\"%.40s\") -> 0x%llx (%+lld MB da imagem)\n", s,
                (unsigned long long)(uintptr_t)d, (long long)(from_image / (1 << 20)));
        gow3_log_flush();
    }
    return (uint64_t)(uintptr_t)d;
}

/* munmap (libScePosix): the game unmaps a direct memory block and then calls sceKernelReleaseDirectMemory for it
 * (video decoder teardown, streaming pools). The release returns the block to the heap (x64ctx.c dmap_release), as
 * on the PS4, where unmapping does not free the physical memory */
static uint64_t k_munmap(X64Ctx *ctx) {
    if (!ctx->rsi || (ctx->rdi & 0x3fff)) {
        *hle_thread_errno() = EINVAL;
        return (uint64_t)-1;
    }
    return 0;
}

/* sceLibcMspace*: the game's malloc replacement table (0x3f0970) calls these. The HLE malloc/free serve the game
 * directly, so that path does not run; if it does, every mspace allocates from the same guest heap */
static uint64_t l_mspace_create(X64Ctx *ctx) {
    static uint64_t s_handle = 0x4d535031; /* a non-null handle when the caller gives no memory */
    return ctx->rsi ? ctx->rsi : (uint64_t)(uintptr_t)&s_handle;
}
static uint64_t l_mspace_malloc(X64Ctx *ctx) { return (uint64_t)(uintptr_t)guest_heap_alloc(ctx->rsi ? ctx->rsi : 16, 16); }
static uint64_t l_mspace_free(X64Ctx *ctx) { guest_heap_free((void *)(uintptr_t)ctx->rsi); return 0; }
static uint64_t l_mspace_calloc(X64Ctx *ctx) {
    const uint64_t n = ctx->rsi, size = ctx->rdx;
    if (size && n > UINT64_MAX / size) return 0;
    return (uint64_t)(uintptr_t)guest_heap_alloc(n * size ? n * size : 16, 16); /* the guest heap hands out zeroes */
}
static uint64_t l_mspace_realloc(X64Ctx *ctx) {
    return (uint64_t)(uintptr_t)guest_heap_realloc((void *)(uintptr_t)ctx->rsi, ctx->rdx ? ctx->rdx : 16);
}
static uint64_t l_mspace_memalign(X64Ctx *ctx) {
    return (uint64_t)(uintptr_t)guest_heap_alloc(ctx->rdx ? ctx->rdx : 16, ctx->rsi > 16 ? ctx->rsi : 16);
}
static uint64_t l_mspace_posix_memalign(X64Ctx *ctx) { /* (msp, out, alignment, size) */
    void *p = guest_heap_alloc(ctx->rcx ? ctx->rcx : 16, ctx->rdx > 16 ? ctx->rdx : 16);
    if (ctx->rsi) *(uint64_t *)(uintptr_t)ctx->rsi = (uint64_t)(uintptr_t)p;
    return p ? 0 : ENOMEM;
}
static uint64_t l_mspace_reallocalign(X64Ctx *ctx) { /* (msp, ptr, size, alignment) */
    void *old = (void *)(uintptr_t)ctx->rsi;
    const size_t size = ctx->rdx ? ctx->rdx : 16;
    void *p = guest_heap_alloc(size, ctx->rcx > 16 ? ctx->rcx : 16);
    if (p && old) {
        const size_t had = guest_heap_usable_size(old);
        memcpy(p, old, had && had < size ? had : size);
        guest_heap_free(old);
    }
    return (uint64_t)(uintptr_t)p;
}
uint64_t gow3_guest_heap_bytes(void); /* x64ctx.c */
static uint64_t l_mspace_stats(X64Ctx *ctx) { /* (msp, SceLibcMallocManagedSize *) */
    uint8_t *s = (uint8_t *)(uintptr_t)ctx->rsi;
    if (!s) return (uint64_t)-1;
    const uint64_t used = gow3_guest_heap_bytes();
    memset(s, 0, 40);
    *(uint16_t *)s = 40;        /* size */
    *(uint16_t *)(s + 2) = 1;   /* version */
    memcpy(s + 8, &used, 8);    /* maxSystemSize */
    memcpy(s + 16, &used, 8);   /* currentSystemSize */
    memcpy(s + 24, &used, 8);   /* maxInuseSize */
    memcpy(s + 32, &used, 8);   /* currentInuseSize */
    return 0;
}
static uint64_t l_mspace_usable_size(X64Ctx *ctx) { return guest_heap_usable_size((void *)(uintptr_t)ctx->rdi); }

#define BOTH(nid, fn) {nid "#libc", fn}, {nid "#libSceLibcInternal", fn}
const HleExport g_hle_libc_exports[] = {
    BOTH("tcVi5SivF7Q", l_sprintf),
    BOTH("eLdDw6l0-bU", l_snprintf),
    BOTH("Q2V+iqvjgC0", l_vsnprintf),
    BOTH("hcuQgD53UxM", l_printf),
    BOTH("fffwELXNVFA", l_fprintf),
    BOTH("YQ0navp+YIc", l_puts),
    BOTH("m5wN+SwZOR4", l_putchar),
    BOTH("1Pk0qZQGeWo", l_sscanf),
    BOTH("oVkZ8W8-Q8A", l_strtok),
    BOTH("KdP-nULpuGw", l_fgets),
    BOTH("RIa6GnWp+iU", l_strerror),
    BOTH("zlfEH8FmyUA", l_stoul),
    BOTH("c41UEHVtiEA", l_stod),
    BOTH("ZtjspkJQ+vw", l_fsin),
    BOTH("jjjRS7l1MPM", l_flog),
    BOTH("O4L+0oCN9zA", l_fsinh),
    BOTH("3+UPM-9E6xY", l_modff),
    BOTH("wuAQt-j+p4o", l_exp2f),
    BOTH("kn0yiYeExgA", l_ldexpf),
    BOTH("uMei1W9uyNo", l_exit),
    BOTH("XKRegsFpEpk", l_exit),            /* catchReturnFromMain(status) */
    BOTH("eT2UsmTewbU", l_cxx_error),       /* std::_Xbad_alloc */
    BOTH("tQIo+GIPklo", l_cxx_error),       /* std::_Xlength_error */
    BOTH("PDX01ziUz+4", l_syserror_map),    /* std::_Syserror_map */
    BOTH("sqWytnhYdEg", l_noop),            /* std::ios_base::Init::Init */
    BOTH("-Bl9-SZ2noc", l_noop),            /* std::_Winit::_Winit */
    BOTH("kxXCvcat1cM", l_noop),            /* std::ios_base::Init::~Init */
    BOTH("Uw3OTZFPNt4", l_noop),            /* std::_Winit::~_Winit */
    /* A357 */
    {"iKJMWrAumPE#libkernel", k_getargc},
    {"FJmglmTMdr4#libkernel", k_getargv},
    {"UqDGjXA5yUM#libScePosix", k_munmap},
    BOTH("g7zzzLDYGw0", l_strdup),
    BOTH("-hn1tcVHq5Q", l_mspace_create),
    BOTH("W6SiVSiCDtI", l_noop),            /* sceLibcMspaceDestroy */
    BOTH("OJjm-QOIHlI", l_mspace_malloc),
    BOTH("Vla-Z+eXlxo", l_mspace_free),
    BOTH("LYo3GhIlB38", l_mspace_calloc),
    BOTH("gigoVHZvVPE", l_mspace_realloc),
    BOTH("iF1iQHzxBJU", l_mspace_memalign),
    BOTH("qWESlyXMI3E", l_mspace_posix_memalign),
    BOTH("p6lrRW8-MLY", l_mspace_reallocalign),
    BOTH("mfHdJTIvhuo", l_mspace_stats),     /* sceLibcMspaceMallocStats */
    BOTH("k04jLXu3+Ic", l_mspace_stats),     /* sceLibcMspaceMallocStatsFast */
    BOTH("fEoW6BJsPt4", l_mspace_usable_size),
};
const uint64_t g_hle_libc_export_count = sizeof(g_hle_libc_exports) / sizeof(g_hle_libc_exports[0]);
