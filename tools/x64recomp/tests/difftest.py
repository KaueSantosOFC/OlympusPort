#!/usr/bin/env python3
"""Differential test of the recompiler: real CPU vs generated C.

Picks one instance of every instruction form (iced Code) used by the game (integer, BMI and
SIMD; control flow, stack, string, x87 and system instructions are skipped), executes the
original bytes natively from an executable page (registers loaded from a random state), runs
the translated C on the same state, and compares GPRs, all 16 YMM registers, flags (for
compares) and the scratch memory buffer.

Usage:
  difftest.py OUT_DIR [--simd-only]       # writes difftest.c; build & run it on an AVX2 x86-64 host:
  podman run --rm -v OUT_DIR:/t -w /t docker.io/library/gcc:14 \
      sh -c 'gcc -O1 -o t difftest.c -lm && ./t'
"""
import random, struct, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))

from iced_x86 import Decoder, DecoderOptions, OpKind, Register  # noqa: E402
from recompiler import X64Recompiler, c_name  # noqa: E402
from simd import HANDLERS, translate_simd, MNEMONIC_NAME  # noqa: E402
from scripts.add_cluster_auto import table_entries, TEXT_END  # noqa: E402
from scripts.add_missing_functions import get_function_instructions  # noqa: E402

RUNTIME = r'''
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <sys/mman.h>

#include "x64ctx.h"
FILE *g_gow3_log_file;
void x64_dispatch(X64Ctx *c, uint64_t t) { (void)c; printf("DISPATCH 0x%llx\n", (unsigned long long)t); }
void x64_unimpl(X64Ctx *c, uint64_t rva, const char *n) { (void)c; printf("UNIMPL %s 0x%llx\n", n, (unsigned long long)rva); }

/* native state: gpr[16] (rsp slot unused), ymm[16], rflags */
typedef struct { uint64_t gpr[16]; X64Vec ymm[16]; uint64_t flags; } Native;
Native g_nat; void *g_code; uint64_t g_saved_rsp;

void run_native(void);
__asm__(
".globl run_native\n"
"run_native:\n"
"  push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15\n"
"  mov %rsp, g_saved_rsp(%rip)\n"
"  lea g_nat(%rip), %rax\n"
"  vmovdqu 128(%rax), %ymm0\n  vmovdqu 160(%rax), %ymm1\n  vmovdqu 192(%rax), %ymm2\n  vmovdqu 224(%rax), %ymm3\n"
"  vmovdqu 256(%rax), %ymm4\n  vmovdqu 288(%rax), %ymm5\n  vmovdqu 320(%rax), %ymm6\n  vmovdqu 352(%rax), %ymm7\n"
"  vmovdqu 384(%rax), %ymm8\n  vmovdqu 416(%rax), %ymm9\n  vmovdqu 448(%rax), %ymm10\n  vmovdqu 480(%rax), %ymm11\n"
"  vmovdqu 512(%rax), %ymm12\n  vmovdqu 544(%rax), %ymm13\n  vmovdqu 576(%rax), %ymm14\n  vmovdqu 608(%rax), %ymm15\n"
"  push 640(%rax)\n  popfq\n"
"  mov 8(%rax), %rcx\n  mov 16(%rax), %rdx\n  mov 24(%rax), %rbx\n  mov 40(%rax), %rbp\n  mov 48(%rax), %rsi\n"
"  mov 56(%rax), %rdi\n  mov 64(%rax), %r8\n  mov 72(%rax), %r9\n  mov 80(%rax), %r10\n  mov 88(%rax), %r11\n"
"  mov 96(%rax), %r12\n  mov 104(%rax), %r13\n  mov 112(%rax), %r14\n  mov 120(%rax), %r15\n  mov 0(%rax), %rax\n"
"  call *g_code(%rip)\n"
"  push %rax\n  pushfq\n  lea g_nat(%rip), %rax\n  pop 640(%rax)\n  pop 0(%rax)\n"
"  mov %rcx, 8(%rax)\n  mov %rdx, 16(%rax)\n  mov %rbx, 24(%rax)\n  mov %rbp, 40(%rax)\n  mov %rsi, 48(%rax)\n"
"  mov %rdi, 56(%rax)\n  mov %r8, 64(%rax)\n  mov %r9, 72(%rax)\n  mov %r10, 80(%rax)\n  mov %r11, 88(%rax)\n"
"  mov %r12, 96(%rax)\n  mov %r13, 104(%rax)\n  mov %r14, 112(%rax)\n  mov %r15, 120(%rax)\n"
"  vmovdqu %ymm0, 128(%rax)\n  vmovdqu %ymm1, 160(%rax)\n  vmovdqu %ymm2, 192(%rax)\n  vmovdqu %ymm3, 224(%rax)\n"
"  vmovdqu %ymm4, 256(%rax)\n  vmovdqu %ymm5, 288(%rax)\n  vmovdqu %ymm6, 320(%rax)\n  vmovdqu %ymm7, 352(%rax)\n"
"  vmovdqu %ymm8, 384(%rax)\n  vmovdqu %ymm9, 416(%rax)\n  vmovdqu %ymm10, 448(%rax)\n  vmovdqu %ymm11, 480(%rax)\n"
"  vmovdqu %ymm12, 512(%rax)\n  vmovdqu %ymm13, 544(%rax)\n  vmovdqu %ymm14, 576(%rax)\n  vmovdqu %ymm15, 608(%rax)\n"
"  vzeroupper\n  mov g_saved_rsp(%rip), %rsp\n"
"  pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx\n  ret\n");

static uint8_t g_mem_native[65536] __attribute__((aligned(64))), g_mem_c[65536] __attribute__((aligned(64)));
static uint64_t rnd_state = 88172645463325252ULL;
static uint64_t rnd(void) { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 7; rnd_state ^= rnd_state << 17; return rnd_state; }
static float rndf(void) { static const float sp[] = {0.0f, -0.0f, 1.0f, -1.5f, 0.5f, 3e9f, -3e9f, 1e-3f, 123.456f, NAN, INFINITY};
  uint64_t k = rnd() % 16; return k < 11 ? sp[k] : (float)((int64_t)(rnd() % 2000000) - 1000000) / 977.0f; }

static int failures, total;
typedef void (*TFn)(X64Ctx *);
/* flag bits: CF=0 PF=2 ZF=6 SF=7 OF=11; cmp_flags is the mask of flags that must match */
static void check(const char *name, const uint8_t *bytes, int len, TFn fn, int mem_reg_mask, int cmp_flags) {
  if (getenv("VERBOSE")) { printf("%s\n", name); fflush(stdout); }
  for (int iter = 0; iter < 64; iter++) {
    X64Ctx c; memset(&c, 0, sizeof c); c.stack_bottom = 0; c.stack_top = ~0ULL; memset(&g_nat, 0, sizeof g_nat);
    uint64_t *cg = c.gpr;
    for (int r = 0; r < 16; r++) {
      uint64_t v = rnd();
      if (iter & 1) v &= 0xffffffffULL;
      if (mem_reg_mask & (1 << r)) v = (uint64_t)(uintptr_t)g_mem_native + 32768 + (rnd() % 8) * 64;
      cg[r] = v; g_nat.gpr[r] = v;
    }
    for (int i = 0; i < 16; i++) for (int k = 0; k < 8; k++) {
      uint32_t v; float f = rndf(); memcpy(&v, &f, 4);
      if (iter % 3 == 2) v = (uint32_t)rnd();
      if (iter % 5 == 4) { double d = (double)rndf(); if (k & 1) { uint64_t q; memcpy(&q, &d, 8); c.vec[i].u64[k/2] = q; continue; } }
      c.vec[i].u32[k] = v;
    }
    memcpy(g_nat.ymm, c.vec, sizeof c.vec);
    { uint64_t f = rnd(); c.cf = f & 1; c.pf = (f >> 2) & 1; c.zf = (f >> 6) & 1; c.sf = (f >> 7) & 1; c.of = (f >> 11) & 1;
      g_nat.flags = 0x202 | (c.cf) | (c.pf << 2) | (c.zf << 6) | (c.sf << 7) | ((uint64_t)c.of << 11); }
    for (int i = 0; i < 65536; i++) g_mem_native[i] = (uint8_t)rnd();
    for (int i = 0; i < 65536; i += 4) { float f = rndf(); if (rnd() & 1) memcpy(&g_mem_native[i], &f, 4); }
    memcpy(g_mem_c, g_mem_native, 65536);
    /* the C side uses the same addresses: run it against a copy by swapping buffers */
    memcpy(g_code, bytes, len); ((uint8_t *)g_code)[len] = 0xc3;
    if (getenv("VERBOSE")) printf(" native\n");
    run_native();
    if (getenv("VERBOSE")) printf(" c\n");
    static uint8_t mem_after_native[65536]; memcpy(mem_after_native, g_mem_native, 65536);
    memcpy(g_mem_native, g_mem_c, 65536);
    fn(&c);
    int bad = 0;
    for (int r = 0; r < 16; r++) if (r != 4 && cg[r] != g_nat.gpr[r]) { bad = 1; printf("  gpr%d c=%llx n=%llx\n", r, (unsigned long long)cg[r], (unsigned long long)g_nat.gpr[r]); }
    for (int i = 0; i < 16; i++) if (memcmp(&c.vec[i], &g_nat.ymm[i], 32)) {
      /* NaN payloads may legitimately differ: compare float lanes as "both NaN" */
      int real = 0;
      for (int k = 0; k < 8; k++) { uint32_t a = c.vec[i].u32[k], b = g_nat.ymm[i].u32[k];
        if (a != b && !(((a & 0x7f800000) == 0x7f800000 && (a & 0x7fffff)) && ((b & 0x7f800000) == 0x7f800000 && (b & 0x7fffff)))) real = 1; }
      if (real) { bad = 1; printf("  ymm%d c=", i); for (int k = 7; k >= 0; k--) printf("%08x", c.vec[i].u32[k]); printf(" n="); for (int k = 7; k >= 0; k--) printf("%08x", g_nat.ymm[i].u32[k]); printf("\n"); }
    }
    {
      uint64_t f = g_nat.flags;
      uint64_t cf = (uint64_t)c.cf | ((uint64_t)c.pf << 2) | ((uint64_t)c.zf << 6) | ((uint64_t)c.sf << 7) | ((uint64_t)c.of << 11);
      if ((cf ^ f) & cmp_flags) { bad = 1; printf("  flags c=%03llx n=%03llx mask=%03x\n", (unsigned long long)cf, (unsigned long long)(f & 0x8c5), cmp_flags); }
    }
    if (memcmp(g_mem_native, mem_after_native, 65536)) { bad = 1; printf("  memory differs\n"); }
    if (bad) { printf("FAIL %s (iter %d)\n", name, iter); failures++; return; }
  }
  total++;
}
'''


SKIP_MNEMONICS = {'DIV', 'IDIV', 'CPUID', 'RDTSC', 'RDTSCP', 'HLT', 'INT', 'INT3', 'UD2', 'SYSCALL', 'IN', 'OUT',
                  'CLI', 'STI', 'XGETBV', 'PAUSE', 'NOP', 'LFENCE', 'MFENCE', 'SFENCE', 'VZEROUPPER',
                  'WAIT', 'LDMXCSR', 'VLDMXCSR', 'STMXCSR', 'VSTMXCSR', 'RCPPS', 'RSQRTPS', 'VRCPPS', 'VRSQRTPS', 'CLD', 'STD', 'LEAVE', 'ENTER'}

ALL_FLAGS = 0x8c5
UNDEFINED = {  # flags the architecture leaves undefined (bit mask to ignore)
    'IMUL': 0xc4, 'MUL': 0xc4, 'BSF': 0x885, 'BSR': 0x885, 'BT': 0x884, 'BTS': 0x884, 'BTR': 0x884, 'BTC': 0x884,
    'ANDN': 0x4, 'LZCNT': 0x884, 'TZCNT': 0x884, 'BEXTR': 0x884, 'BLSI': 0x84, 'BLSR': 0x84, 'BLSMSK': 0x84,
    'SHL': 0x800, 'SAL': 0x800, 'SHR': 0x800, 'SAR': 0x800, 'ROL': 0x800, 'ROR': 0x800, 'RCL': 0x800, 'RCR': 0x800,
    'SHLD': 0x800, 'SHRD': 0x800, 'AND': 0, 'OR': 0, 'XOR': 0, 'TEST': 0,
}


def testable(ins, rc, simd_only):
    from iced_x86 import FlowControl
    name = MNEMONIC_NAME.get(ins.mnemonic, '?')
    if name in SKIP_MNEMONICS or name.startswith('F') and name not in ('FS',):
        return False
    if simd_only and translate_simd(rc, ins) is None:
        return False
    if ins.flow_control != FlowControl.NEXT or ins.stack_pointer_increment != 0:
        return False
    if ins.has_rep_prefix or ins.has_repne_prefix or ins.is_string_instruction:
        return False
    if ins.segment_prefix != Register.NONE:
        return False
    if ins.is_ip_rel_memory_operand or ins.memory_index != Register.NONE:
        return False
    if ins.memory_base in (Register.RSP, Register.ESP):
        return False
    has_mem = any(ins.op_kind(i) in (OpKind.MEMORY, OpKind.MEMORY_SEG_RSI, OpKind.MEMORY_SEG_RDI, OpKind.MEMORY_ESRDI)
                  for i in range(ins.op_count))
    if has_mem and (ins.memory_base == Register.NONE or abs(ins.memory_displacement if ins.memory_displacement < 2**63 else ins.memory_displacement - 2**64) > 30000):
        return False
    for i in range(ins.op_count):
        if ins.op_kind(i) == OpKind.REGISTER and ins.op_register(i) in (Register.RSP, Register.ESP, Register.SP, Register.SPL):
            return False
    return True


def flag_mask(ins):
    name = MNEMONIC_NAME.get(ins.mnemonic, '?')
    if translate_simd_names(name):
        return ALL_FLAGS if 'COMIS' in name else 0
    return ALL_FLAGS & ~UNDEFINED.get(name, 0)


def translate_simd_names(name):
    return name.startswith('V') or name.startswith(('P', 'MOVD', 'MOVQ', 'CVT')) and name not in ('POPCNT', 'PUSH', 'POP')


def main():
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    code = (ROOT / 'out/eboot.elf').read_bytes()[0x4000:0x4000 + TEXT_END]
    ents, _, _ = table_entries((ROOT / 'switch/source/game/dispatch_table.c').read_text())
    rc = X64Recompiler(b'', 0)
    rc.functions = {}
    simd_only = '--simd-only' in sys.argv
    picked = {}
    for fn in sorted(ents):
        if fn >= 0x2e9c80:
            continue
        for ins in get_function_instructions(code, fn):
            if ins.code in picked or not testable(ins, rc, simd_only):
                continue
            picked[ins.code] = ins
    tests, calls = [], []
    gpr_order = [Register.RAX, Register.RCX, Register.RDX, Register.RBX, Register.RSP, Register.RBP, Register.RSI,
                 Register.RDI, Register.R8, Register.R9, Register.R10, Register.R11, Register.R12, Register.R13,
                 Register.R14, Register.R15]
    for n, (cd, ins) in enumerate(sorted(picked.items())):
        body = rc.translate_instruction(ins)
        name = f"{c_name(cd)}"
        raw = code[ins.ip:ins.ip + ins.len]
        mem_mask = 0
        if ins.memory_base != Register.NONE:
            mem_mask |= 1 << gpr_order.index(ins.memory_base)
        flags = flag_mask(ins)
        tests.append(f"static void t{n}(X64Ctx *ctx) {{\n" + "\n".join("    " + l for l in body) + "\n}")
        calls.append(f'    check("{name}", (const uint8_t[]){{{",".join(str(b) for b in raw)}}}, {len(raw)}, t{n}, {mem_mask}, {flags});')
    src = RUNTIME + "\n".join(tests) + "\nint main(void) {\n" \
        "    setvbuf(stdout, NULL, _IONBF, 0);\n" \
        "    g_code = mmap(0, 4096, PROT_READ|PROT_WRITE|PROT_EXEC, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);\n" \
        + "\n".join(calls) + '\n    printf("%d/%d formas OK, %d falhas\\n", total, total + failures, failures);\n    return failures != 0;\n}\n'
    # the C side must address the same buffer as native code, so ctx-relative addresses use g_mem_native
    (out / 'difftest.c').write_text(src)
    (out / 'x64ctx.h').write_text((ROOT / 'switch/include/x64ctx.h').read_text())
    (out / 'x64simd.h').write_text((ROOT / 'switch/include/x64simd.h').read_text())
    print(f"{len(picked)} formas de instrucao em {out / 'difftest.c'}")


if __name__ == '__main__':
    main()
