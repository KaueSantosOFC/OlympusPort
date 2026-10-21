#ifndef X64CTX_H
#define X64CTX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 256-bit Vector / XMM / YMM Register Representation */
typedef union {
    uint8_t  u8[32];
    uint16_t u16[16];
    uint32_t u32[8];
    uint64_t u64[4];
    int8_t   s8[32];
    int16_t  s16[16];
    int32_t  s32[8];
    int64_t  s64[4];
    float    f32[8];
    double   f64[4];
} X64Vec;

struct X64Ctx;
typedef void (*X64Func)(struct X64Ctx *ctx);

typedef struct {
    uint64_t rva;
    X64Func  func;
} X64DispatchEntry;

typedef struct X64Ctx {
    /* 16 General Purpose 64-bit Registers */
    union {
        struct {
            uint64_t rax, rcx, rdx, rbx;
            uint64_t rsp, rbp, rsi, rdi;
            uint64_t r8,  r9,  r10, r11;
            uint64_t r12, r13, r14, r15;
        };
        uint64_t gpr[16];
    };

    /* Instruction Pointer */
    uint64_t rip;

    /* Architectural Arithmetic Flags (Explicitly computed) */
    uint8_t cf; /* Carry */
    uint8_t pf; /* Parity (least significant byte) */
    uint8_t af; /* Auxiliary carry (BCD) */
    uint8_t zf; /* Zero */
    uint8_t sf; /* Sign */
    uint8_t of; /* Overflow */
    uint8_t df; /* Direction flag (0 = increment, 1 = decrement) */

    /* SSE / AVX Registers */
    X64Vec vec[16];

    /* Segment Bases */
    uint64_t fs_base;
    uint64_t gs_base;

    /* Relocation and Environment Base */
    uintptr_t image_base;
    uintptr_t stack_bottom;
    uintptr_t stack_top;

    /* Execution State */
    bool terminated;
    int32_t exit_code;

    /* Dispatcher for indirect calls/jumps */
    const X64DispatchEntry *dispatch_table;
    size_t dispatch_count;

    /* User data / Runtime hook pointer */
    void *user_data;
} X64Ctx;

/* Initialize context with stack and base */
void x64_ctx_init(X64Ctx *ctx, uintptr_t image_base, void *stack_mem, size_t stack_size);

/* Flag calculation helpers */
static inline uint8_t x64_compute_pf(uint8_t val) {
    /* Parity flag is 1 if low byte has even number of 1 bits */
    val ^= val >> 4;
    val ^= val >> 2;
    val ^= val >> 1;
    return (~val) & 1;
}

/* Pack/Unpack RFLAGS */
uint64_t x64_get_rflags(const X64Ctx *ctx);
void x64_set_rflags(X64Ctx *ctx, uint64_t rflags);

/* Indirect dispatch */
void x64_dispatch(X64Ctx *ctx, uint64_t target_addr);

/* Fallback for unhandled instructions */
void x64_unimpl(X64Ctx *ctx, uint64_t rva, const char *mnemonic);

#ifdef __cplusplus
}
#endif

#endif /* X64CTX_H */
