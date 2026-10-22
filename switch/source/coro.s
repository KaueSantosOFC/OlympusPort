// Cooperative context switch for guest threads (AArch64, AAPCS64 callee-saved state only).
//
// typedef struct { uint64_t x19_x30[12]; uint64_t sp; double d8_d15[8]; } CoroRegs;  // 168 bytes
// void coro_switch(CoroRegs *save, const CoroRegs *load);
// A new coroutine starts in coro_start with x19 = argument and x20 = entry function.

    .text
    .global coro_switch
    .type coro_switch, %function
    .align 4
coro_switch:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x9, sp
    str x9, [x0, #96]
    stp d8, d9, [x0, #104]
    stp d10, d11, [x0, #120]
    stp d12, d13, [x0, #136]
    stp d14, d15, [x0, #152]

    ldp x19, x20, [x1, #0]
    ldp x21, x22, [x1, #16]
    ldp x23, x24, [x1, #32]
    ldp x25, x26, [x1, #48]
    ldp x27, x28, [x1, #64]
    ldp x29, x30, [x1, #80]
    ldr x9, [x1, #96]
    mov sp, x9
    ldp d8, d9, [x1, #104]
    ldp d10, d11, [x1, #120]
    ldp d12, d13, [x1, #136]
    ldp d14, d15, [x1, #152]
    ret
    .size coro_switch, .-coro_switch

    .global coro_start
    .type coro_start, %function
    .align 4
coro_start:
    mov x0, x19
    blr x20
    brk #0          // entry functions never return (they switch away for good)
    .size coro_start, .-coro_start
