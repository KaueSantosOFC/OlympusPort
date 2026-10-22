/* Bridge between the PC runtime sources (src/runtime_*.c, built in this folder) and the
 * recompiled game.
 *
 * The PC runtime exports plain C functions by symbol name. Guest pointers are host pointers here,
 * so an import is served by calling that function with the guest's integer argument registers
 * (System V: rdi, rsi, rdx, rcx, r8, r9, then the stack). None of the bridged functions take or
 * return floating point values.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <malloc.h>
#include "../../include/x64ctx.h"
#include "../../include/hle.h"
#include <setjmp.h>
typedef jmp_buf sigjmp_buf; /* runtime.h names the POSIX type */
#include "../../../src/runtime.h"

extern FILE *g_gow3_log_file;

/* ---- console output and STOP of the PC sources ---- */
int pcrt_printf(const char *fmt, ...) {
    if (!g_gow3_log_file) return 0;
    va_list ap;
    va_start(ap, fmt);
    fputs("[PCRT] ", g_gow3_log_file);
    int n = vfprintf(g_gow3_log_file, fmt, ap);
    va_end(ap);
    gow3_log_flush();
    return n;
}

int pcrt_puts(const char *s) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[PCRT] %s\n", s);
        gow3_log_flush();
    }
    return 0;
}

/* The PC runtime stops on contracts it does not implement; here the call returns instead */
void pcrt_exit(int code) {
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[PCRT] STOP (codigo %d) ignorado; a chamada continua\n", code);
        gow3_log_flush();
    }
}

/* ---- symbol lookup (same as src/runtime.c) ---- */
static const struct { const char *nid, *symbol; } s_import_names[] = {
#include "../../../src/import_names.inc"
};

const char *runtime_symbol(const char *nid) {
    for (size_t i = 0; i < sizeof(s_import_names) / sizeof(*s_import_names); ++i)
        if (!strcmp(nid, s_import_names[i].nid)) return s_import_names[i].symbol;
    return NULL;
}

uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) {
    const char *symbol = runtime_symbol(nid);
    if (!symbol) return 0;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(symbol, table[i].name)) return (uintptr_t)table[i].function;
    return 0;
}

/* ---- on-screen UI of the PC port: none yet, so a list is cancelled and text accepted ---- */
/* the save list (gow3gpu_choice_*) is source/ui_choice.c */
int gow3gpu_text_input_begin(const char *initial_utf8, const char *prompt_utf8) {
    (void)initial_utf8; (void)prompt_utf8;
    return 0;
}
int gow3gpu_text_input_poll(char *out_utf8, uint64_t size) {
    if (size) out_utf8[0] = 0;
    return 1;
}

/* ---- host file access used by PlayGo (reads /app0/sce_sys/playgo-chunk.dat) ---- */
#define PCRT_FILES 8
static FILE *s_pc_files[PCRT_FILES];

int64_t runtime_file_open(const char *path, int flags, int mode) {
    (void)flags; (void)mode;
    char host[512];
    if (runtime_file_translate(path, host, sizeof(host))) return -1;
    for (int i = 0; i < PCRT_FILES; i++) {
        if (!s_pc_files[i]) {
            s_pc_files[i] = fopen(host, "rb");
            return s_pc_files[i] ? i : -1;
        }
    }
    return -1;
}

int64_t runtime_file_read(int fd, void *buffer, uint64_t size) {
    if (fd < 0 || fd >= PCRT_FILES || !s_pc_files[fd]) return -1;
    return (int64_t)fread(buffer, 1, size, s_pc_files[fd]);
}

int64_t runtime_file_close(int fd) {
    if (fd < 0 || fd >= PCRT_FILES || !s_pc_files[fd]) return -1;
    fclose(s_pc_files[fd]);
    s_pc_files[fd] = NULL;
    return 0;
}

/* ---- param.sfo: title id and AppContent user parameters ---- */
static uint32_t s_sfo_params[5] = {3, 0, 0, 0, 0}; /* SKU full */
static char s_title_id[16] = "CUSA01623";

static void read_param_sfo(void) {
    char host[512];
    if (runtime_file_translate("/app0/sce_sys/param.sfo", host, sizeof(host))) return;
    FILE *f = fopen(host, "rb");
    if (!f) return;
    static uint8_t d[0x10000];
    size_t n = fread(d, 1, sizeof(d), f);
    fclose(f);
    if (n < 0x14 || memcmp(d, "\0PSF", 4)) return;
    uint32_t keys, data, count;
    memcpy(&keys, d + 8, 4); memcpy(&data, d + 12, 4); memcpy(&count, d + 16, 4);
    for (uint32_t i = 0; i < count && 0x14 + i * 16 + 16 <= n; i++) {
        const uint8_t *e = d + 0x14 + i * 16;
        uint16_t key_off, fmt; uint32_t len, off;
        memcpy(&key_off, e, 2); memcpy(&fmt, e + 2, 2); memcpy(&len, e + 4, 4); memcpy(&off, e + 12, 4);
        if (keys + key_off >= n || data + off + 4 > n) continue;
        const char *key = (const char *)d + keys + key_off;
        if (!strcmp(key, "TITLE_ID") && fmt == 0x0204)
            snprintf(s_title_id, sizeof(s_title_id), "%.9s", (const char *)d + data + off);
        for (int p = 1; p <= 4; p++) {
            char want[32];
            snprintf(want, sizeof(want), "USER_DEFINED_PARAM_%d", p);
            if (!strcmp(key, want) && fmt == 0x0404) memcpy(&s_sfo_params[p], d + data + off, 4);
        }
    }
}

/* ---- import table ---- */
static void *s_pc_fn[X64_MAX_IMPORTS];
static const char *s_pc_names[X64_MAX_IMPORTS];

/* Libraries served by the PC runtime: they have no Switch-specific implementation */
static const char *const s_pc_libraries[] = {
    "#libSceUserService", "#libSceSystemService", "#libSceNpManager", "#libSceNpTrophy",
    "#libSceNpWebApi", "#libSceNet", "#libSceSsl", "#libSceHttp", "#libSceCommonDialog",
    "#libSceMsgDialog", "#libSceSaveDataDialog", "#libSceSaveData", "#libScePlayGo",
    "#libSceAppContent", "#libSceSysmodule", "#libSceDiscMap", "#libSceAjm", "#libSceVideodec",
};

static int pc_library(const char *name) {
    const char *lib = strchr(name, '#');
    if (!lib) return 0;
    for (size_t i = 0; i < sizeof(s_pc_libraries) / sizeof(*s_pc_libraries); i++)
        if (!strcmp(lib, s_pc_libraries[i])) return 1;
    return 0;
}

uint64_t hle_pc_init(const char (*names)[128], uint64_t count) {
    read_param_sfo();
    runtime_content_configure(s_sfo_params);
    runtime_savedata_configure(s_title_id);
    uint64_t bound = 0;
    for (uint64_t i = 0; i < count && i < X64_MAX_IMPORTS; i++) {
        if (!pc_library(names[i])) continue;
        uintptr_t fn = runtime_services_resolve(names[i]);
        if (!fn) fn = runtime_content_resolve(names[i]);
        if (!fn) fn = runtime_savedata_resolve(names[i]);
        if (!fn) fn = runtime_ajm_resolve(names[i]);
        if (!fn) fn = runtime_videodec_resolve(names[i]);
        if (fn) {
            s_pc_fn[i] = (void *)fn;
            s_pc_names[i] = names[i];
            bound++;
        } else if (g_gow3_log_file) {
            fprintf(g_gow3_log_file, "[PCRT] import %llu sem implementacao no runtime de PC: %s\n",
                    (unsigned long long)i, names[i]);
        }
    }
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[PCRT] %llu imports servidos pelo runtime de PC (titulo %s, SKU %u)\n",
                (unsigned long long)bound, s_title_id, s_sfo_params[0]);
        gow3_log_flush();
    }
    return bound;
}

typedef uint64_t (*PcFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t);

bool hle_pc_call(uint64_t import_index, X64Ctx *ctx, uint64_t *ret) {
    if (import_index >= X64_MAX_IMPORTS || !s_pc_fn[import_index]) return false;
    /* [rsp] is the return address; stack arguments follow it */
    const uint64_t *stack = (const uint64_t *)(uintptr_t)ctx->rsp;
    /* up to four stack arguments (sceAjmBatchJobRunBufferRa takes ten) */
    uint64_t a[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; i++)
        if (ctx->rsp + 8 * (i + 2) <= ctx->stack_top) a[i] = stack[i + 1];
    *ret = ((PcFn)s_pc_fn[import_index])(ctx->rdi, ctx->rsi, ctx->rdx, ctx->rcx, ctx->r8, ctx->r9, a[0], a[1], a[2], a[3]);
    return true;
}

/* ---- nftw (newlib declares it, libnx has none): depth-first walk, as save deletion uses it ---- */
#include <dirent.h>
#include <ftw.h>

static int walk(const char *path, int (*fn)(const char *, const struct stat *, int, struct FTW *), int level) {
    struct stat st;
    if (stat(path, &st)) return 0;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char child[768];
                snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
                int r = walk(child, fn, level + 1);
                if (r) { closedir(d); return r; }
            }
            closedir(d);
        }
    }
    struct FTW info = {(int)(strrchr(path, '/') ? strrchr(path, '/') - path + 1 : 0), level};
    return fn(path, &st, S_ISDIR(st.st_mode) ? FTW_DP : FTW_F, &info);
}

int nftw(const char *path, int (*fn)(const char *, const struct stat *, int, struct FTW *), int fds, int flags) {
    (void)fds; (void)flags; /* always FTW_DEPTH | FTW_PHYS here */
    return walk(path, fn, 0);
}
