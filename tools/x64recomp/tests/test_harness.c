#include "../runtime/x64ctx.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

extern void f_0x0(X64Ctx *ctx);
extern const X64DispatchEntry g_x64_dispatch_table[];
extern const size_t g_x64_dispatch_count;

static uint8_t g_guest_stack[64 * 1024];

int main(void) {
    printf("=== Running Differential Test Harness for Recompiled C Code ===\n");

    X64Ctx ctx;
    x64_ctx_init(&ctx, 0x400000, g_guest_stack, sizeof(g_guest_stack));
    ctx.dispatch_table = g_x64_dispatch_table;
    ctx.dispatch_count = g_x64_dispatch_count;

    /* Execute recompiled main entry function f_0x0 */
    f_0x0(&ctx);

    int errors = 0;

    /* Verify Results */
    printf("[Check] fib(6) in RAX: expected 8, got %llu\n", (unsigned long long)ctx.rax);
    if (ctx.rax != 8) { printf("  FAIL: RAX mismatch!\n"); errors++; }

    printf("[Check] 32-bit zero-extended EBX: expected 0x1234567a, got 0x%llx\n", (unsigned long long)ctx.rbx);
    if (ctx.rbx != 0x1234567aULL) { printf("  FAIL: RBX zero-extension mismatch!\n"); errors++; }

    printf("[Check] Logic R8: expected 0x0fa0, got 0x%llx\n", (unsigned long long)ctx.r8);
    if (ctx.r8 != 0x0fa0ULL) { printf("  FAIL: R8 mismatch!\n"); errors++; }

    printf("[Check] Shift R9: expected 0x20, got 0x%llx\n", (unsigned long long)ctx.r9);
    if (ctx.r9 != 0x20ULL) { printf("  FAIL: R9 mismatch!\n"); errors++; }

    printf("[Check] POPCNT R11: expected 4, got %llu\n", (unsigned long long)ctx.r11);
    if (ctx.r11 != 4) { printf("  FAIL: R11 mismatch!\n"); errors++; }

    printf("[Check] LZCNT R12: expected 56, got %llu\n", (unsigned long long)ctx.r12);
    if (ctx.r12 != 56) { printf("  FAIL: R12 mismatch!\n"); errors++; }

    printf("[Check] TZCNT R13: expected 1, got %llu\n", (unsigned long long)ctx.r13);
    if (ctx.r13 != 1) { printf("  FAIL: R13 mismatch!\n"); errors++; }

    printf("[Check] Loop Sum R14: expected 15, got %llu\n", (unsigned long long)ctx.r14);
    if (ctx.r14 != 15) { printf("  FAIL: R14 loop sum mismatch!\n"); errors++; }

    float f_res = ctx.vec[0].f32[0];
    printf("[Check] SSE float addition in XMM0: expected 15.000000, got %f\n", f_res);
    if (fabsf(f_res - 15.0f) > 0.0001f) { printf("  FAIL: XMM0 float mismatch!\n"); errors++; }

    if (errors == 0) {
        printf(">>> ALL DIFFERENTIAL VERIFICATION CHECKS PASSED SUCCESSFULLY! <<<\n");
        return 0;
    } else {
        printf(">>> TEST FAILED WITH %d ERRORS! <<<\n", errors);
        return 1;
    }
}
