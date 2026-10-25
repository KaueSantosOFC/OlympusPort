// Exception entry in front of libnx's (linked with -Wl,--wrap=__libnx_exception_entry).
//
// The kernel enters with x0 = exception description, x1 = exception info (x0..x8, lr, sp, pc,
// pstate, afsr0, afsr1, esr, far), x9..x29 and the FP/SIMD registers still live. A data abort
// on direct memory reserved on demand (lazy_mem.c) is fixed by mapping the chunk, and
// svcReturnFromException(0) resumes the access with the context the kernel saved; anything
// else continues in libnx's entry (the crash report) with every register as it came.

    .section .text.__wrap___libnx_exception_entry, "ax", %progbits
    .global __wrap___libnx_exception_entry
    .type __wrap___libnx_exception_entry, %function
    .align 2
__wrap___libnx_exception_entry:
    // The kernel enters on a small scratch stack: switch to our own right away (it handles one
    // user exception at a time per process, so one stack serves every thread). x2..x8 are free:
    // the kernel restores x0..x8 from the exception info.
    adrp    x2, lazy_fault_stack_top
    add     x2, x2, :lo12:lazy_fault_stack_top
    mov     x3, sp
    mov     sp, x2
    str     x3, [sp, #-16]!
    sub     sp, sp, #(16 * 7 + 32 * 16)
    stp     x0, x1, [sp, #0]
    stp     x9, x10, [sp, #16]
    stp     x11, x12, [sp, #32]
    stp     x13, x14, [sp, #48]
    stp     x15, x16, [sp, #64]
    stp     x17, x18, [sp, #80]
    stp     x29, x30, [sp, #96]
    add     x9, sp, #112
    stp     q0, q1, [x9, #0]
    stp     q2, q3, [x9, #32]
    stp     q4, q5, [x9, #64]
    stp     q6, q7, [x9, #96]
    stp     q16, q17, [x9, #128]
    stp     q18, q19, [x9, #160]
    stp     q20, q21, [x9, #192]
    stp     q22, q23, [x9, #224]
    stp     q24, q25, [x9, #256]
    stp     q26, q27, [x9, #288]
    stp     q28, q29, [x9, #320]
    stp     q30, q31, [x9, #352]
    mrs     x10, fpcr
    mrs     x11, fpsr
    stp     x10, x11, [x9, #384]

    bl      lazy_mem_handle_fault       // (desc, info) -> 1 when the access can resume
    mov     x2, x0

    add     x9, sp, #112
    ldp     x10, x11, [x9, #384]
    msr     fpcr, x10
    msr     fpsr, x11
    ldp     q0, q1, [x9, #0]
    ldp     q2, q3, [x9, #32]
    ldp     q4, q5, [x9, #64]
    ldp     q6, q7, [x9, #96]
    ldp     q16, q17, [x9, #128]
    ldp     q18, q19, [x9, #160]
    ldp     q20, q21, [x9, #192]
    ldp     q22, q23, [x9, #224]
    ldp     q24, q25, [x9, #256]
    ldp     q26, q27, [x9, #288]
    ldp     q28, q29, [x9, #320]
    ldp     q30, q31, [x9, #352]
    ldp     x0, x1, [sp, #0]
    ldp     x9, x10, [sp, #16]
    ldp     x11, x12, [sp, #32]
    ldp     x13, x14, [sp, #48]
    ldp     x15, x16, [sp, #64]
    ldp     x17, x18, [sp, #80]
    ldp     x29, x30, [sp, #96]
    add     sp, sp, #(16 * 7 + 32 * 16)
    ldr     x3, [sp]
    mov     sp, x3                      // back on the kernel's stack (it holds the exception info)

    cbz     x2, 1f
    mov     w0, wzr
    svc     0x28                        // svcReturnFromException(0): resumes the access
1:
    b       __real___libnx_exception_entry
    .size __wrap___libnx_exception_entry, . - __wrap___libnx_exception_entry

    .section .bss.lazy_fault_stack, "aw", %nobits
    .align 4
lazy_fault_stack:
    .space 0x10000
lazy_fault_stack_top:
