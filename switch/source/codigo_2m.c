/* A367: the NRO's code in 2 MB blocks.
 *
 * hbloader reads the NRO to the start of its heap and aliases it (svcMapProcessCodeMemory) at a random address aligned
 * to 4 KB only. The heap is backed by 2 MB physical blocks, but an alias can use one only where the virtual and the
 * physical address agree modulo 2 MB: the ~36 MB of .text (the translated game, flat: 61 functions make half of the main
 * thread) runs in 4 KB pages, ~9000 of them, the same problem A325 fixed for the game's data (+3.8%).
 *
 * At the start of main, before any thread: the whole 2 MB blocks inside .text are copied to a 2 MB aligned buffer of the
 * heap, and each block is aliased again at the same address from that copy (unmap the loader's pages, map the copy,
 * R-X), by remap_block below, which runs from .text.unlikely (the start of .text) and is never inside the block it
 * swaps. The code stays at the same addresses, with the same bytes. A block that fails keeps the loader's pages (the
 * routine maps them back). The loader's copy is found from the heap it gave us: the locked heap block that ends where
 * our heap starts (hbloader: heap override = its heap + the NRO's size).
 *
 * Costs the copy in heap; the loader's pages of those blocks become free heap that malloc does not own: lent to the game's
 * memory on demand (lazy_mem_donate), which takes them only when the heap has no 2 MB aligned block left.
 * sdmc:/switch/gow3/codigo_4k: not done (a file starting with '0' counts as absent). Eden gives no process handle: not done. */
#include <switch.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include "lazy_mem.h"

extern char __code_start[], __rodata_start[], __end__[];

/* w0 = handle, x1 = destination (a code block), x2 = the loader's pages, x3 = the copy, x4 = size. Returns 0, or the
 * failing result with the step in bits 28-29: 1 unmap (nothing changed), 2 map of the copy, 3 its permission (in both
 * the loader's pages are mapped back R-X). No calls and no memory but the stack: it must not touch .text */
uint32_t gow3_remap_block(Handle h, uint64_t dst, uint64_t old_src, uint64_t new_src, uint64_t size);
extern char gow3_remap_block_end[];
__asm__(
    ".pushsection .text.unlikely.gow3_codigo_2m,\"ax\",%progbits\n"
    ".balign 16\n"
    ".global gow3_remap_block\n"
    ".type gow3_remap_block, %function\n"
    "gow3_remap_block:\n"
    "    stp x19, x20, [sp, #-64]!\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    mov w19, w0\n"
    "    mov x20, x1\n"
    "    mov x21, x2\n"
    "    mov x22, x3\n"
    "    mov x23, x4\n"
    /* svcUnmapProcessCodeMemory(h, dst, old_src, size) */
    "    mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x21\n"
    "    mov x3, x23\n"
    "    svc #0x78\n"
    "    cbz w0, 1f\n"
    "    orr w0, w0, #0x10000000\n"
    "    b 9f\n"
    /* svcMapProcessCodeMemory(h, dst, new_src, size) */
    "1:  mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x22\n"
    "    mov x3, x23\n"
    "    svc #0x77\n"
    "    cbnz w0, 5f\n"
    /* svcSetProcessMemoryPermission(h, dst, size, Perm_Rx) */
    "    mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x23\n"
    "    mov w3, #5\n"
    "    svc #0x73\n"
    "    cbz w0, 9f\n"
    "    orr w24, w0, #0x30000000\n"
    "    mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x22\n"
    "    mov x3, x23\n"
    "    svc #0x78\n"
    "    b 6f\n"
    "5:  orr w24, w0, #0x20000000\n"
    /* the loader's pages back */
    "6:  mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x21\n"
    "    mov x3, x23\n"
    "    svc #0x77\n"
    "    cbnz w0, 7f\n"
    "    mov w0, w19\n"
    "    mov x1, x20\n"
    "    mov x2, x23\n"
    "    mov w3, #5\n"
    "    svc #0x73\n"
    "7:  mov w0, w24\n"
    "9:  ldp x23, x24, [sp, #32]\n"
    "    ldp x21, x22, [sp, #16]\n"
    "    ldp x19, x20, [sp], #64\n"
    "    ret\n"
    ".size gow3_remap_block, . - gow3_remap_block\n"
    ".global gow3_remap_block_end\n"
    "gow3_remap_block_end:\n"
    ".popsection\n");

#define BLOCK 0x200000ULL

static struct {
    int state; /* 1 done; 0 not tried; < 0 why not (see codigo_2m_report) */
    uint64_t code, text_end, end, a, b, old_src, heap, routine;
    void *copy;
    MemoryInfo old_mi, dst_mi;
    int blocks, done, skipped, failed;
    uint32_t first_rc;
    uint64_t ns;
} s;

void codigo_2m_init(void) {
    FILE *off = fopen("sdmc:/switch/gow3/codigo_4k", "rb");
    if (off) {
        const int c = fgetc(off);
        fclose(off);
        if (c != '0') { s.state = -1; return; }
    }
    const Handle h = envGetOwnProcessHandle();
    if (h == INVALID_HANDLE || !envHasHeapOverride()) { s.state = -2; return; }
    const uint64_t t0 = armTicksToNs(armGetSystemTick());
    s.code = (uint64_t)(uintptr_t)__code_start;
    s.text_end = (uint64_t)(uintptr_t)__rodata_start;
    s.end = ((uint64_t)(uintptr_t)__end__ + 0xfff) & ~0xfffULL;
    s.heap = (uint64_t)(uintptr_t)envGetHeapOverrideAddr();
    s.routine = (uint64_t)(uintptr_t)gow3_remap_block;
    /* the loader's pages: locked (aliased) heap, ending where our heap starts, as long as the whole NRO */
    u32 pi;
    if (R_FAILED(svcQueryMemory(&s.old_mi, &pi, s.heap - 1))) { s.state = -3; return; }
    s.old_src = s.heap - (s.end - s.code);
    if (s.old_mi.type != MemType_Heap || !(s.old_mi.attr & MemAttr_IsBorrowed) ||
        s.old_mi.addr + s.old_mi.size != s.heap || s.old_mi.addr > s.old_src) { s.state = -4; return; }
    s.a = (s.code + BLOCK - 1) & ~(BLOCK - 1);
    s.b = s.text_end & ~(BLOCK - 1);
    if (s.b <= s.a) { s.state = -5; return; }
    if (R_FAILED(svcQueryMemory(&s.dst_mi, &pi, s.a)) || s.dst_mi.perm != Perm_Rx || s.dst_mi.addr > s.a ||
        s.dst_mi.addr + s.dst_mi.size < s.b) { s.state = -6; return; }
    s.blocks = (int)((s.b - s.a) / BLOCK);
    s.copy = memalign(BLOCK, s.b - s.a);
    if (!s.copy) { s.state = -7; return; }
    memcpy(s.copy, (const void *)(uintptr_t)s.a, s.b - s.a);
    armDCacheFlush(s.copy, s.b - s.a);
    const uint64_t r0 = s.routine, r1 = (uint64_t)(uintptr_t)gow3_remap_block_end;
    for (int i = 0; i < s.blocks; i++) {
        const uint64_t dst = s.a + (uint64_t)i * BLOCK;
        if (r0 < dst + BLOCK && r1 > dst) { s.skipped++; continue; }
        const uint32_t rc = gow3_remap_block(h, dst, s.old_src + (dst - s.code),
                                             (uint64_t)(uintptr_t)s.copy + (uint64_t)i * BLOCK, BLOCK);
        if (rc) {
            if (!s.failed++) s.first_rc = rc;
            continue;
        }
        s.done++;
        /* the loader's pages of this block are free heap now, out of malloc's reach: the game's memory on demand takes
         * them when the heap has no aligned block left */
        lazy_mem_donate((void *)(uintptr_t)(s.old_src + (dst - s.code)));
    }
    s.state = 1;
    s.ns = armTicksToNs(armGetSystemTick()) - t0;
}

void codigo_2m_report(FILE *f) {
    if (!f) return;
    static const char *why[] = {"", "desligado (codigo_4k)", "sem o handle do processo ou o heap do carregador",
                                "consulta da memoria falhou", "copia do carregador nao achada antes do heap",
                                ".text menor que um bloco", "estado do .text inesperado", "sem heap para a copia"};
    if (s.state <= 0) {
        fprintf(f, "[MEM] A367 codigo em blocos de 2 MB: nao feito: %s (.text 0x%llx-0x%llx, heap 0x%llx, bloco antes dele "
                   "0x%llx+0x%llx tipo %u attr %u perm %u)\n",
                s.state < 0 && s.state >= -7 ? why[-s.state] : "nao tentado", (unsigned long long)s.code,
                (unsigned long long)s.text_end, (unsigned long long)s.heap, (unsigned long long)s.old_mi.addr,
                (unsigned long long)s.old_mi.size, s.old_mi.type, s.old_mi.attr, s.old_mi.perm);
        return;
    }
    fprintf(f, "[MEM] A367 codigo em blocos de 2 MB: %d de %d blocos (%d MB de 0x%llx a 0x%llx; .text 0x%llx-0x%llx), "
               "%d pulado (a rotina, 0x%llx), %d falha(s) (primeira 0x%x), copia em %p, paginas do carregador em 0x%llx "
               "(emprestadas a memoria sob demanda), %llu us\n",
            s.done, s.blocks, s.done * 2, (unsigned long long)s.a, (unsigned long long)s.b, (unsigned long long)s.code,
            (unsigned long long)s.text_end, s.skipped, (unsigned long long)s.routine, s.failed, s.first_rc, s.copy,
            (unsigned long long)s.old_src, (unsigned long long)(s.ns / 1000));
}
