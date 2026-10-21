/* NID-based HLE registry (see include/hle.h). */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "../include/hle.h"

#define MAX_IMPORTS 1024

static HleFn s_by_index[MAX_IMPORTS];
static bool s_pure[MAX_IMPORTS];
static const char (*s_names)[128];
static uint64_t s_name_count;

const char *hle_import_name(uint64_t i) { return s_names && i < s_name_count ? s_names[i] : "?"; }

const char *runtime_symbol(const char *nid); /* pcrt_bridge.c */

/* HLE functions that only touch the calling thread's data, are atomic by themselves (guest
 * mutexes: they take the lock only to wait) or only write the caller's buffers */
static const char *const s_lockfree_nids[] = {
    "vNe1w4diLCs#libkernel",        /* __tls_get_addr */
    "aI+OeCz8xrQ#libkernel", "EotR8a3ASf4#libkernel", /* scePthreadSelf, pthread_self */
    "eoht7mQOCmo#libkernel", "+BzXYkqYeLE#libkernel", /* scePthreadGetspecific/Setspecific */
    "9BcDykPmo1I#libkernel",        /* __error */
    "9UK1vLZQft4#libkernel", "upoVrzMHFeE#libkernel", "tn3VlD0hG60#libkernel", /* mutex lock/trylock/unlock */
    "-2IRUCO--PM#libkernel", "1j3S3n-tTW4#libkernel", /* sceKernelReadTsc, GetTscFrequency */
    "4J2sUJmuHZQ#libkernel",        /* sceKernelGetProcessTime (~9 thousand a second, log 205) */
    "QBi7HCK03hw#libkernel", "ejekcaNQNq0#libkernel", /* clock_gettime, gettimeofday */
    "bQVd5YzCal0#libSceGnmDriver", "gAhCn6UiU4Y#libSceGnmDriver", /* sceGnmSetPsShader/SetVsShader */
    "jg33rEKLfVs#libSceGnmDriver",  /* sceGnmIsUserPaEnabled */
    /* log 212 (fights): scePthreadSetprio ~3800 a second, 12-19 ms/s standing on the lock to write
     * one field the scheduler never reads; bsearch/qsort ran the game's comparator under the lock */
    "W0Hpm2X0uPE#libkernel", "1tKyG7RlMJo#libkernel", /* scePthreadSetprio, scePthreadGetprio */
    "NesIgTmfF0Q#libc", "AEJdIVZTEmo#libc", /* bsearch, qsort (arguments and the caller's ctx only) */
    /* A253 (fights): sceKernelWaitSema/SignalSema take the lock only to sleep or wake (hle_thread.c); scePthreadEqual
     * is a compare (~6500 a second, 7.5 ms/s waiting for the lock) */
    "Zxa0VhQVTsk#libkernel", "4czppHBiriw#libkernel", "3PtV6p3QNX4#libkernel",
    /* A253b: sceAudioOutOutputs takes the lock only for its pacing sleep (hle_audio.c) */
    "w3PdaSTSwGE#libSceAudioOut",
};

/* libc functions that only touch their arguments (or are thread-safe on the host: malloc) */
static const char *const s_pure_names[] = {
    "malloc", "free", "memalign", "calloc", "realloc", "strlen", "memcpy", "memmove", "memset",
    "memcmp", "strncpy", "strcpy", "strcat", "strcmp", "strncmp", "strcasecmp", "strncasecmp",
    "strchr", "strstr", "strtol", "_Stoul", "_Stod", "_FSin", "_FLog", "_FSinh", "acosf", "asinf",
    "atanf", "atan2f", "tanf", "expf", "exp", "exp2f", "powf", "fmodf", "ldexpf", "modff",
};

static const struct { const HleExport *exports; const uint64_t *count; } s_modules[] = {
    {g_hle_thread_exports, &g_hle_thread_export_count},
    {g_hle_file_exports, &g_hle_file_export_count},
    {g_hle_equeue_exports, &g_hle_equeue_export_count},
    {g_hle_libc_exports, &g_hle_libc_export_count},
    {g_hle_pad_exports, &g_hle_pad_export_count},
};

void hle_registry_init(const char (*names)[128], uint64_t count) {
    uint64_t bound = 0;
    /* a copy: the caller's table does not outlive the loader */
    /* a copy in .bss: the caller's table does not outlive the loader, and a heap block taken
     * this early froze the boot under Eden (the copy went through malloc before) */
    static char store[MAX_IMPORTS][128];
    s_name_count = count < MAX_IMPORTS ? count : MAX_IMPORTS;
    memcpy(store, names, s_name_count * 128);
    s_names = (const char (*)[128])store;
    for (uint64_t i = 0; i < count && i < MAX_IMPORTS; i++) {
        for (size_t m = 0; m < sizeof(s_modules) / sizeof(s_modules[0]); m++) {
            for (uint64_t e = 0; e < *s_modules[m].count; e++) {
                if (!strcmp(names[i], s_modules[m].exports[e].nid)) {
                    s_by_index[i] = s_modules[m].exports[e].fn;
                    bound++;
                }
            }
        }
    }
    uint64_t pure = 0;
    for (uint64_t i = 0; i < count && i < MAX_IMPORTS; i++) {
        for (size_t k = 0; k < sizeof(s_lockfree_nids) / sizeof(s_lockfree_nids[0]); k++)
            if (!strcmp(names[i], s_lockfree_nids[k])) { s_pure[i] = true; pure++; }
        if (s_pure[i]) continue;
        /* libSceAjm (runtime_ajm.c) has its own mutex: decoding a batch held the global lock
         * 15-22 ms (log 214) */
        if (strstr(names[i], "#libSceAjm")) { s_pure[i] = true; pure++; continue; }
        /* libSceVideodec (runtime_videodec.c): one decoder per handle, called by the game's one video thread; an H.264
         * picture held the global lock ~11 ms, 92 ms a second in a cutscene (A221) */
        if (strstr(names[i], "#libSceVideodec")) { s_pure[i] = true; pure++; continue; }
        if (!strstr(names[i], "#libc") && !strstr(names[i], "#libSceLibcInternal")) continue;
        const char *sym = runtime_symbol(names[i]);
        /* LibcInternal aliases of memcpy/memset/malloc/free have no symbol of their own */
        static const char *const aliases[][2] = {
            {"Q3VBxCXhUHs", "memcpy"}, {"8zTFvBIAIN8", "memset"}, {"gQX+4GDQjpM", "malloc"}, {"tIhsqj0qsFE", "free"},
        };
        for (size_t k = 0; !sym && k < sizeof(aliases) / sizeof(aliases[0]); k++)
            if (!strncmp(names[i], aliases[k][0], 11)) sym = aliases[k][1];
        for (size_t k = 0; sym && k < sizeof(s_pure_names) / sizeof(s_pure_names[0]); k++)
            if (!strcmp(sym, s_pure_names[k])) { s_pure[i] = true; pure++; break; }
    }
    hle_pc_init(names, count);
    if (g_gow3_log_file) {
        fprintf(g_gow3_log_file, "[HLE] %llu imports resolvidos por NID, %llu sem a trava HLE\n",
                (unsigned long long)bound, (unsigned long long)pure);
        gow3_log_flush();
    }
}

HleFn hle_lookup(uint64_t import_index) {
    return import_index < MAX_IMPORTS ? s_by_index[import_index] : NULL;
}

bool hle_import_is_pure(uint64_t import_index) {
    return import_index < MAX_IMPORTS && s_pure[import_index];
}
