/* Crash reporting on real hardware.
 *
 * libnx calls __libnx_exception_handler for CPU exceptions (data/prefetch aborts, alignment
 * faults...) when an exception stack is provided. The report goes to the game log and the SD
 * card is committed immediately, so the last lines are not lost with the process.
 * Map "pc_elf" to a function with:  aarch64-none-elf-addr2line -f -e switch/gow3_switch.elf <pc_elf>
 */
#include <switch.h>
#include "../include/lazy_mem.h"
#include <stdio.h>
#include "../include/x64ctx.h"

alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

/* x64_rva_hist (x64ctx.h): the crashing guest thread's last dispatched targets */

static const char *exception_name(u32 desc) {
    switch (desc) {
    case ThreadExceptionDesc_InstructionAbort: return "InstructionAbort";
    case ThreadExceptionDesc_MisalignedPC: return "MisalignedPC";
    case ThreadExceptionDesc_MisalignedSP: return "MisalignedSP";
    case ThreadExceptionDesc_SError: return "SError";
    case ThreadExceptionDesc_BadSVC: return "BadSVC";
    case ThreadExceptionDesc_Trap: return "Trap (data abort / alignment)";
    default: return "Other";
    }
}

/* Guest state is read only where it is mapped: a second fault inside this handler kills the
 * process before anything reaches the SD card */
static bool readable(uint64_t addr, uint64_t size) {
    MemoryInfo mi = {0};
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) return false;
    return mi.type != MemType_Unmapped && (mi.perm & Perm_R) && addr + size <= mi.addr + mi.size;
}

/* Raw SD writes (the fs service directly, no newlib FILE or malloc): a status file rewritten every
 * second and the crash report reach the card even when the log's FILE lock is held by a stopped
 * thread, or when the process is ended from outside without an exception (logs 49/50: the game
 * closed with an error and nothing in the log nor in atmosphere/). */
static FsFile s_status_file;
static int s_status_state; /* 0 not opened, 1 open, -1 failed */

static bool open_raw(FsFile *file, const char *path, bool truncate) {
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (!fs) return false;
    if (truncate) fsFsDeleteFile(fs, path);
    fsFsCreateFile(fs, path, 0, 0);
    return R_SUCCEEDED(fsFsOpenFile(fs, path, FsOpenMode_Write | FsOpenMode_Append, file));
}

void gow3_status_write(const char *text, size_t len) {
    if (!s_status_state) s_status_state = open_raw(&s_status_file, "/switch/gow3/status.txt", true) ? 1 : -1;
    if (s_status_state != 1) return;
    fsFileSetSize(&s_status_file, len);
    fsFileWrite(&s_status_file, 0, text, len, FsWriteOption_Flush);
}

/* Appends to sdmc:/switch/gow3/crash.txt (opened per call: crashes are rare) */
static void crash_write(const char *text, size_t len) {
    FsFile file;
    if (!open_raw(&file, "/switch/gow3/crash.txt", false)) return;
    s64 size = 0;
    fsFileGetSize(&file, &size);
    fsFileWrite(&file, size, text, len, FsWriteOption_Flush);
    fsFileClose(&file);
}

void gow3_log_drain(void); /* log_ring.c */
static void commit_log(FILE *f) {
    fflush(f);
    gow3_log_drain();
    fsdevCommitDevice("sdmc");
}

/* libnx and newlib (abort, failed service init) end here: report before the process stops */
void NX_NORETURN diagAbortWithResult(Result res) {
    {
        static char raw[128];
        int n = snprintf(raw, sizeof(raw), "[FATAL] diagAbortWithResult(0x%x)\n", res);
        if (n > 0 && n < (int)sizeof(raw)) crash_write(raw, (size_t)n);
    }
    FILE *f = g_gow3_log_file;
    if (f) {
        MemoryInfo mi = {0};
        u32 pi;
        uint64_t base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&diagAbortWithResult)) ? mi.addr : 0;
        fprintf(f, "\n[FATAL] diagAbortWithResult(0x%x: modulo %u, descricao %u) chamado de lr_elf=0x%llx\n",
                res, R_MODULE(res), R_DESCRIPTION(res),
                (unsigned long long)((uintptr_t)__builtin_return_address(0) - base));
        fprintf(f, "[FATAL] ultimos RVAs despachados (antigo -> recente):");
        for (int i = 0; i < 32; i++)
            fprintf(f, " 0x%llx", (unsigned long long)x64_rva_hist(i));
        fprintf(f, "\n");
        commit_log(f);
    }
    svcBreak(BreakReason_Panic, (uintptr_t)&res, sizeof(res));
    for (;;) svcSleepThread(1000000000ULL);
}

/* newlib's abort() and assert() (Mesa uses both) end the process quietly: they go to the log */
static void NX_NORETURN fatal_report(const char *what, void *caller) {
    {
        static char raw[512];
        int n = snprintf(raw, sizeof(raw), "[FATAL] %s\n", what);
        if (n > 0 && n < (int)sizeof(raw)) crash_write(raw, (size_t)n);
    }
    FILE *f = g_gow3_log_file;
    if (f) {
        MemoryInfo mi = {0};
        u32 pi;
        uint64_t base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&fatal_report)) ? mi.addr : 0;
        fprintf(f, "\n[FATAL] %s, chamado de lr_elf=0x%llx\n", what, (unsigned long long)((uintptr_t)caller - base));
        fprintf(f, "[FATAL] ultimos RVAs despachados (antigo -> recente):");
        for (int i = 0; i < 32; i++)
            fprintf(f, " 0x%llx", (unsigned long long)x64_rva_hist(i));
        fprintf(f, "\n");
        commit_log(f);
    }
    svcBreak(BreakReason_Panic, 0, 0);
    for (;;) svcSleepThread(1000000000ULL);
}

void NX_NORETURN abort(void) {
    fatal_report("abort()", __builtin_return_address(0));
}

void NX_NORETURN __assert_func(const char *file, int line, const char *func, const char *expr) {
    char what[384];
    snprintf(what, sizeof(what), "assert(%s) falhou em %s:%d (%s)", expr ? expr : "?", file ? file : "?", line,
             func ? func : "?");
    fatal_report(what, __builtin_return_address(0));
}

void __libnx_exception_handler(ThreadExceptionDump *ctx) {
    {
        /* first through the raw path: the fprintf below may block on the log's lock */
        MemoryInfo mi = {0};
        u32 pi;
        uint64_t base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&__libnx_exception_handler)) ? mi.addr : 0;
        static char raw[1024];
        int n = snprintf(raw, sizeof(raw), "[CRASH] %s (desc=0x%x) pc_elf=0x%llx lr_elf=0x%llx far=0x%llx sp=0x%llx\n[CRASH] RVAs:",
                         exception_name(ctx->error_desc), ctx->error_desc, (unsigned long long)(ctx->pc.x - base),
                         (unsigned long long)(ctx->lr.x - base), (unsigned long long)ctx->far.x,
                         (unsigned long long)ctx->sp.x);
        for (int i = 24; i < 32 && n > 0 && n < (int)sizeof(raw) - 24; i++)
            n += snprintf(raw + n, sizeof(raw) - n, " 0x%llx",
                          (unsigned long long)x64_rva_hist(i));
        if (n > 0 && n < (int)sizeof(raw) - 2) {
            raw[n++] = '\n';
            crash_write(raw, (size_t)n);
        }
        /* The host call chain: return addresses into our code found on the crashing thread's
         * stack (a word just after a BL/BLR). A crash inside free/malloc (log 202: heap
         * corrupted, _free_r) then names who freed, and from there which code was running */
        const uint64_t text_end = base + mi.size;
        n = snprintf(raw, sizeof(raw), "[CRASH] pilha do host (pc_elf):");
        int found = 0;
        for (uint64_t at = ctx->sp.x & ~7ull, stop = at + 0x8000; at < stop && found < 40 && n > 0 && n < (int)sizeof(raw) - 24; at += 8) {
            if (((at & 0xfff) == 0 || at == (ctx->sp.x & ~7ull)) && !readable(at, 8)) break;
            const uint64_t v = *(const uint64_t*)(uintptr_t)at;
            if (v < base + 4 || v >= text_end || (v & 3)) continue;
            const u32 insn = *(const u32*)(uintptr_t)(v - 4);
            if ((insn & 0xFC000000u) != 0x94000000u && (insn & 0xFFFFFC1Fu) != 0xD63F0000u) continue;
            n += snprintf(raw + n, sizeof(raw) - n, " 0x%llx", (unsigned long long)(v - base));
            found++;
        }
        if (n > 0 && n < (int)sizeof(raw) - 2) {
            raw[n++] = '\n';
            crash_write(raw, (size_t)n);
        }
        n = lazy_mem_crash_note(raw, sizeof(raw)); /* A276d */
        if (n > 0 && n < (int)sizeof(raw)) crash_write(raw, (size_t)n);
    }
    FILE *f = g_gow3_log_file;
    if (f) {
        /* The NRO text segment starts at the ELF address 0: its mapping base turns PCs into ELF addresses */
        MemoryInfo mi = {0};
        u32 pi;
        uint64_t base = R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&__libnx_exception_handler)) ? mi.addr : 0;
        fprintf(f, "\n[CRASH] %s (desc=0x%x) pc=0x%llx pc_elf=0x%llx lr_elf=0x%llx far=0x%llx sp=0x%llx\n",
                exception_name(ctx->error_desc), ctx->error_desc,
                (unsigned long long)ctx->pc.x, (unsigned long long)(ctx->pc.x - base),
                (unsigned long long)(ctx->lr.x - base), (unsigned long long)ctx->far.x,
                (unsigned long long)ctx->sp.x);
        for (int i = 0; i < 29; i++)
            fprintf(f, "%sx%02d=%016llx", (i % 4) ? " " : "[CRASH] ", i, (unsigned long long)ctx->cpu_gprs[i].x),
            fprintf(f, (i % 4 == 3 || i == 28) ? "\n" : "");
        commit_log(f);
        fprintf(f, "[CRASH] ultimos RVAs despachados (antigo -> recente):");
        for (int i = 0; i < 32; i++)
            fprintf(f, " 0x%llx", (unsigned long long)x64_rva_hist(i));
        fprintf(f, "\n");
        commit_log(f);
        X64Ctx *x = x64_current_ctx();
        if (x && readable((uintptr_t)x, sizeof(*x))) {
            fprintf(f, "[CRASH] guest: rip_rva=0x%llx rsp=0x%llx rax=0x%llx rcx=0x%llx rdx=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx\n",
                    (unsigned long long)(x->rip - x->image_base), (unsigned long long)x->rsp,
                    (unsigned long long)x->rax, (unsigned long long)x->rcx, (unsigned long long)x->rdx,
                    (unsigned long long)x->rbx, (unsigned long long)x->rsi, (unsigned long long)x->rdi);
            fprintf(f, "[CRASH] guest: pilha de retorno:");
            for (int i = 0; i < 24 && x->rsp + i * 8 + 8 <= x->stack_top && readable(x->rsp + i * 8, 8); i++) {
                uint64_t v = *(uint64_t*)(x->rsp + i * 8);
                if (v >= x->image_base && v < x->image_base + 0x3bd43cULL)
                    fprintf(f, " 0x%llx", (unsigned long long)(v - x->image_base));
            }
            fprintf(f, "\n");
        }
        commit_log(f);
    }
    svcExitProcess();
}
