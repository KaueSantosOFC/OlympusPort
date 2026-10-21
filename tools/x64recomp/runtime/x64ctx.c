#include "x64ctx.h"
#include <stdio.h>
#include <stdlib.h>

void x64_ctx_init(X64Ctx *ctx, uintptr_t image_base, void *stack_mem, size_t stack_size) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->image_base = image_base;
    if (stack_mem && stack_size > 0) {
        ctx->stack_bottom = (uintptr_t)stack_mem;
        ctx->stack_top = (uintptr_t)stack_mem + stack_size;
        /* System V AMD64 ABI: 16-byte aligned before call, rsp % 16 == 8 inside func */
        ctx->rsp = (ctx->stack_top - 64) & ~((uintptr_t)15);
    }
}

uint64_t x64_get_rflags(const X64Ctx *ctx) {
    uint64_t flags = 0x2; /* Bit 1 is always 1 in x86 EFLAGS */
    if (ctx->cf) flags |= (1ULL << 0);
    if (ctx->pf) flags |= (1ULL << 2);
    if (ctx->af) flags |= (1ULL << 4);
    if (ctx->zf) flags |= (1ULL << 6);
    if (ctx->sf) flags |= (1ULL << 7);
    if (ctx->df) flags |= (1ULL << 10);
    if (ctx->of) flags |= (1ULL << 11);
    return flags;
}

void x64_set_rflags(X64Ctx *ctx, uint64_t rflags) {
    ctx->cf = (rflags & (1ULL << 0)) ? 1 : 0;
    ctx->pf = (rflags & (1ULL << 2)) ? 1 : 0;
    ctx->af = (rflags & (1ULL << 4)) ? 1 : 0;
    ctx->zf = (rflags & (1ULL << 6)) ? 1 : 0;
    ctx->sf = (rflags & (1ULL << 7)) ? 1 : 0;
    ctx->df = (rflags & (1ULL << 10)) ? 1 : 0;
    ctx->of = (rflags & (1ULL << 11)) ? 1 : 0;
}

void x64_dispatch(X64Ctx *ctx, uint64_t target_addr) {
    /* Check for synthetic HLE stubs (0x70000000ULL + import_index) */
    if (target_addr >= 0x70000000ULL && target_addr < 0x80000000ULL) {
        if (ctx->rsp >= ctx->stack_bottom && ctx->rsp + 8 <= ctx->stack_top) {
            ctx->rip = *(uint64_t*)ctx->rsp;
            ctx->rsp += 8;
            ctx->rax = 0; /* SCE_OK */
        }
        return;
    }

    if (!ctx->dispatch_table || ctx->dispatch_count == 0) {
        fprintf(stderr, "X64 Dispatch Error: no dispatch table configured for target 0x%llx\n",
                (unsigned long long)target_addr);
        ctx->terminated = true;
        return;
    }

    uint64_t target_rva = target_addr;
    if (ctx->image_base && target_addr >= ctx->image_base) {
        target_rva = target_addr - ctx->image_base;
    }

    /* Binary search in sorted dispatch table */
    size_t lo = 0;
    size_t hi = ctx->dispatch_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ctx->dispatch_table[mid].rva == target_rva) {
            ctx->rip = target_addr;
            ctx->dispatch_table[mid].func(ctx);
            return;
        } else if (ctx->dispatch_table[mid].rva < target_rva) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }

    fprintf(stderr, "X64 Dispatch Warning: target address 0x%llx (RVA 0x%llx) not found in dispatch table!\n",
            (unsigned long long)target_addr, (unsigned long long)target_rva);
    ctx->terminated = true;
}

void x64_unimpl(X64Ctx *ctx, uint64_t rva, const char *mnemonic) {
    fprintf(stderr, "X64 Recomp FATAL: Unimplemented instruction '%s' at RVA 0x%llx (RIP=0x%llx)\n",
            mnemonic ? mnemonic : "unknown",
            (unsigned long long)rva,
            (unsigned long long)ctx->rip);
    ctx->terminated = true;
}
