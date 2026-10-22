#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""x86-64 to C Static Recompiler Prototype for Nintendo Switch Lite (AArch64).

Translates PS4/x86-64 machine code into portable C11 code targeting ARM64 / devkitA64.
Uses iced-x86 for decoding and control-flow recovery.
"""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import struct
import sys

from simd import translate_simd

try:
    import iced_x86
    from iced_x86 import (
        Code, Decoder, DecoderOptions, FlowControl,
        MemorySizeExt, Mnemonic, OpKind, Register
    )
    MNEMONIC_NAME = {getattr(Mnemonic, k): k for k in dir(Mnemonic) if not k.startswith('_')}
    CODE_NAME = {getattr(Code, k): k for k in dir(Code) if not k.startswith('_')}
    IMMEDIATE_KINDS = {getattr(OpKind, k) for k in dir(OpKind) if k.startswith('IMMEDIATE')}
except ImportError:
    iced_x86 = None
    MNEMONIC_NAME = {}
    CODE_NAME = {}
    IMMEDIATE_KINDS = set()


def m_name(m: int) -> str:
    return MNEMONIC_NAME.get(m, f"M_{m}")


def c_name(c: int) -> str:
    return CODE_NAME.get(c, f"C_{c}")

GPR_64 = {
    Register.RAX: 'rax', Register.RCX: 'rcx', Register.RDX: 'rdx', Register.RBX: 'rbx',
    Register.RSP: 'rsp', Register.RBP: 'rbp', Register.RSI: 'rsi', Register.RDI: 'rdi',
    Register.R8:  'r8',  Register.R9:  'r9',  Register.R10: 'r10', Register.R11: 'r11',
    Register.R12: 'r12', Register.R13: 'r13', Register.R14: 'r14', Register.R15: 'r15',
}

GPR_32 = {
    Register.EAX: 'rax', Register.ECX: 'rcx', Register.EDX: 'rdx', Register.EBX: 'rbx',
    Register.ESP: 'rsp', Register.EBP: 'rbp', Register.ESI: 'rsi', Register.EDI: 'rdi',
    Register.R8D: 'r8',  Register.R9D: 'r9',  Register.R10D: 'r10', Register.R11D: 'r11',
    Register.R12D: 'r12', Register.R13D: 'r13', Register.R14D: 'r14', Register.R15D: 'r15',
}

GPR_16 = {
    Register.AX: 'rax', Register.CX: 'rcx', Register.DX: 'rdx', Register.BX: 'rbx',
    Register.SP: 'rsp', Register.BP: 'rbp', Register.SI: 'rsi', Register.DI: 'rdi',
    Register.R8W: 'r8',  Register.R9W: 'r9',  Register.R10W: 'r10', Register.R11W: 'r11',
    Register.R12W: 'r12', Register.R13W: 'r13', Register.R14W: 'r14', Register.R15W: 'r15',
}

GPR_8L = {
    Register.AL: 'rax', Register.CL: 'rcx', Register.DL: 'rdx', Register.BL: 'rbx',
    Register.SPL: 'rsp', Register.BPL: 'rbp', Register.SIL: 'rsi', Register.DIL: 'rdi',
    Register.R8L: 'r8',  Register.R9L: 'r9',  Register.R10L: 'r10', Register.R11L: 'r11',
    Register.R12L: 'r12', Register.R13L: 'r13', Register.R14L: 'r14', Register.R15L: 'r15',
}

GPR_8H = {
    Register.AH: 'rax', Register.CH: 'rcx', Register.DH: 'rdx', Register.BH: 'rbx',
}

XMM_REGS = {
    getattr(Register, f'XMM{i}'): i for i in range(16)
}
YMM_REGS = {
    getattr(Register, f'YMM{i}'): i for i in range(16)
}


class X64Recompiler:
    def __init__(self, code_bytes: bytes, base_address: int, entry_points=None):
        if iced_x86 is None:
            raise RuntimeError("iced-x86 is required. Run via .venv-nx/bin/python")
        self.code_bytes = code_bytes
        self.base_address = base_address
        self.entry_points = sorted(set(entry_points or [base_address]))
        self.instructions = {}
        self.functions = defaultdict(list)  # func_rva -> [instruction list]
        self.cfg_targets = set()
        self.discovered_funcs = set()
        self.mnemonic_hist = Counter()
        self.supported_hist = Counter()
        self.unsupported_hist = Counter()

    def decode_all(self):
        decoder = Decoder(64, self.code_bytes, ip=self.base_address, options=DecoderOptions.NONE)
        for ins in decoder:
            self.instructions[ins.ip] = ins
            self.mnemonic_hist[ins.mnemonic] += 1

    def discover_functions(self):
        worklist = list(self.entry_points)
        visited_funcs = set()
        all_ips = sorted(self.instructions.keys())
        ip_set = set(all_ips)

        # Recursive descent and linear exploration
        for entry in worklist:
            if entry not in visited_funcs and entry in ip_set:
                visited_funcs.add(entry)
                self.discovered_funcs.add(entry)

        # Scan for direct call targets
        for ip, ins in self.instructions.items():
            if ins.flow_control == FlowControl.CALL and ins.near_branch_target in ip_set:
                target = ins.near_branch_target
                if target not in visited_funcs:
                    visited_funcs.add(target)
                    self.discovered_funcs.add(target)

        # Partition instructions into functions based on discovered entry points
        sorted_func_entries = sorted(self.discovered_funcs)
        if not sorted_func_entries:
            sorted_func_entries = [all_ips[0]] if all_ips else []

        current_func = sorted_func_entries[0] if sorted_func_entries else None
        func_idx = 0
        next_entry = sorted_func_entries[1] if len(sorted_func_entries) > 1 else None

        for ip in all_ips:
            if next_entry and ip >= next_entry:
                func_idx += 1
                current_func = sorted_func_entries[func_idx]
                next_entry = sorted_func_entries[func_idx + 1] if func_idx + 1 < len(sorted_func_entries) else None
            self.functions[current_func].append(self.instructions[ip])

    def get_reg_expr(self, reg, width=64):
        if reg in GPR_64:
            return f"ctx->{GPR_64[reg]}"
        elif reg in GPR_32:
            return f"((uint32_t)ctx->{GPR_32[reg]})"
        elif reg in GPR_16:
            return f"((uint16_t)ctx->{GPR_16[reg]})"
        elif reg in GPR_8L:
            return f"((uint8_t)ctx->{GPR_8L[reg]})"
        elif reg in GPR_8H:
            return f"((uint8_t)(ctx->{GPR_8H[reg]} >> 8))"
        elif reg in XMM_REGS:
            idx = XMM_REGS[reg]
            if width == 32:
                return f"ctx->vec[{idx}].f32[0]"
            elif width == 64:
                return f"ctx->vec[{idx}].f64[0]"
            return f"ctx->vec[{idx}]"
        return "0ULL"

    def set_reg_expr(self, reg, val_expr, width=64):
        if reg in GPR_64:
            return f"ctx->{GPR_64[reg]} = (uint64_t)({val_expr});"
        elif reg in GPR_32:
            # x86-64 zero-extends 32-bit operations to 64-bit
            return f"ctx->{GPR_32[reg]} = (uint64_t)(uint32_t)({val_expr});"
        elif reg in GPR_16:
            base = GPR_16[reg]
            return f"ctx->{base} = (ctx->{base} & ~0xFFFFULL) | ((uint64_t)(uint16_t)({val_expr}));"
        elif reg in GPR_8L:
            base = GPR_8L[reg]
            return f"ctx->{base} = (ctx->{base} & ~0xFFULL) | ((uint64_t)(uint8_t)({val_expr}));"
        elif reg in GPR_8H:
            base = GPR_8H[reg]
            return f"ctx->{base} = (ctx->{base} & ~0xFF00ULL) | (((uint64_t)(uint8_t)({val_expr})) << 8);"
        elif reg in XMM_REGS:
            idx = XMM_REGS[reg]
            if width == 32:
                return f"ctx->vec[{idx}].f32[0] = ({val_expr});"
            elif width == 64:
                return f"ctx->vec[{idx}].f64[0] = ({val_expr});"
            return f"ctx->vec[{idx}] = ({val_expr});"
        return f"/* write to unhandled reg {reg} */"

    def is_spin_backedge(self, ins):
        """Backward branch closing a loop with no call inside: such loops (spin-waits on another
        guest thread) never reach x64_dispatch, so they need their own thread switch point."""
        target = ins.near_branch_target
        if target > ins.ip:
            return False
        calls = getattr(self, 'current_func_calls', ())
        return not any(target <= c <= ins.ip for c in calls)

    def operand_width(self, ins, i):
        """Bit width of operand i (register class, memory size or, for immediates, operand 0)."""
        kind = ins.op_kind(i)
        if kind == OpKind.REGISTER:
            r = ins.op_register(i)
            return 64 if r in GPR_64 else 32 if r in GPR_32 else 16 if r in GPR_16 else 8
        if kind == OpKind.MEMORY:
            return MemorySizeExt.size(ins.memory_size) * 8
        return self.operand_width(ins, 0)

    def operand_expr(self, ins, i, width):
        """Value of operand i as an expression (immediates are already sign-extended by iced)."""
        kind = ins.op_kind(i)
        if kind == OpKind.REGISTER:
            return self.get_reg_expr(ins.op_register(i))
        if kind == OpKind.MEMORY:
            return f"*(uint{width}_t*)({self.mem_addr_expr(ins, i)})"
        return f"(uint{width}_t)0x{ins.immediate(i) & ((1 << width) - 1):x}ULL"

    def store_operand(self, ins, i, width, value):
        if ins.op_kind(i) == OpKind.REGISTER:
            return self.set_reg_expr(ins.op_register(i), value, width)
        return f"*(uint{width}_t*)({self.mem_addr_expr(ins, i)}) = (uint{width}_t)({value});"

    def mem_addr_expr(self, ins, op_idx=1):
        """Address of a memory operand. Accesses go through X64_ADDR, which checks for null-page
        addresses in strict builds (X64_STRICT_MEM) and is the plain address otherwise."""
        raw = self.raw_addr_expr(ins, op_idx)
        if ins.mnemonic in (Mnemonic.LEA, Mnemonic.NOP) or ins.is_ip_rel_memory_operand:
            return raw
        return f"X64_ADDR({raw}, 0x{ins.ip - self.base_address:x})"

    def raw_addr_expr(self, ins, op_idx=1):
        if ins.is_ip_rel_memory_operand:
            target = ins.ip_rel_memory_address
            rva = target - self.base_address
            return f"(ctx->image_base + 0x{rva:x}ULL)"

        parts = []
        # fs:/gs: overrides add the thread's segment base (PS4 TLS: fs:0 is the TCB pointer)
        if ins.memory_segment == Register.FS:
            parts.append("ctx->fs_base")
        elif ins.memory_segment == Register.GS:
            parts.append("ctx->gs_base")
        if ins.memory_base != Register.NONE:
            if ins.memory_base == Register.FS:
                parts.append("ctx->fs_base")
            elif ins.memory_base == Register.GS:
                parts.append("ctx->gs_base")
            else:
                parts.append(self.get_reg_expr(ins.memory_base))

        if ins.memory_index != Register.NONE:
            idx = self.get_reg_expr(ins.memory_index)
            scale = ins.memory_index_scale
            parts.append(f"({idx} * {scale})")

        disp = ins.memory_displacement
        if disp != 0:
            if disp < 0:
                parts.append(f"((uint64_t)(int64_t){disp}LL)")
            else:
                parts.append(f"0x{disp:x}ULL")

        if not parts:
            return "0ULL"
        return " + ".join(parts)

    def get_vec_idx(self, reg):
        return XMM_REGS.get(reg, YMM_REGS.get(reg, 0))

    def get_vec_src(self, ins, op_idx):
        kind = ins.op_kind(op_idx)
        if kind == OpKind.REGISTER:
            idx = self.get_vec_idx(ins.op_register(op_idx))
            return f"ctx->vec[{idx}]"
        elif kind == OpKind.MEMORY:
            addr = self.mem_addr_expr(ins, op_idx)
            return f"(*(const X64Vec*)({addr}))"
        return "ctx->vec[0]"

    def translate_instruction(self, ins) -> list[str]:
        lines = []
        m = ins.mnemonic
        simd_lines = translate_simd(self, ins)
        if simd_lines is not None:
            self.supported_hist[m] += 1
            return simd_lines
        op_count = ins.op_count

        # Flags calculation templates
        def set_flags_add(res, op1, op2, width=64):
            sign_shift = width - 1
            mask = f"0x{(1 << width) - 1:x}ULL"
            return [
                f"ctx->cf = (({res} & {mask}) < ({op1} & {mask}));",
                f"ctx->zf = (({res} & {mask}) == 0);",
                f"ctx->sf = (({res} >> {sign_shift}) & 1);",
                f"ctx->of = (uint8_t)((~({op1} ^ {op2}) & ({op1} ^ {res})) >> {sign_shift}) & 1;",
                f"ctx->pf = x64_compute_pf((uint8_t){res});",
            ]

        def set_flags_sub(res, op1, op2, width=64):
            sign_shift = width - 1
            mask = f"0x{(1 << width) - 1:x}ULL"
            return [
                f"ctx->cf = (({op1} & {mask}) < ({op2} & {mask}));",
                f"ctx->zf = (({res} & {mask}) == 0);",
                f"ctx->sf = (({res} >> {sign_shift}) & 1);",
                f"ctx->of = (uint8_t)((({op1} ^ {op2}) & ({op1} ^ {res})) >> {sign_shift}) & 1;",
                f"ctx->pf = x64_compute_pf((uint8_t){res});",
            ]

        def set_flags_logic(res, width=64):
            sign_shift = width - 1
            mask = f"0x{(1 << width) - 1:x}ULL"
            return [
                "ctx->cf = 0;",
                "ctx->of = 0;",
                f"ctx->zf = (({res} & {mask}) == 0);",
                f"ctx->sf = (({res} >> {sign_shift}) & 1);",
                f"ctx->pf = x64_compute_pf((uint8_t){res});",
            ]

        # LOCK-prefixed read-modify-write on memory: real atomics, since guest threads run on
        # several cores. Flags come from the old value as for the plain instruction.
        lock_ops = {Mnemonic.ADD: ('add', '+'), Mnemonic.SUB: ('sub', '-'), Mnemonic.INC: ('add', '+'),
                    Mnemonic.DEC: ('sub', '-'), Mnemonic.AND: ('and', '&'), Mnemonic.OR: ('or', '|'),
                    Mnemonic.XOR: ('xor', '^')}
        if ins.has_lock_prefix and m in lock_ops and ins.op0_kind == OpKind.MEMORY:
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            fn, op = lock_ops[m]
            if m in (Mnemonic.INC, Mnemonic.DEC):
                b = '1'
            elif ins.op1_kind == OpKind.REGISTER:
                b = self.get_reg_expr(ins.op1_register, w)
            else:
                b = f"0x{ins.immediate(1) & ((1 << w) - 1):x}ULL"
            lines.append("{")
            lines.append(f"    uint{w}_t *p = (uint{w}_t*)({self.mem_addr_expr(ins, 0)}); uint{w}_t b = (uint{w}_t)({b}); uint{w}_t a;")
            lines.append(f"    if (((uintptr_t)p & {w // 8 - 1}) == 0) a = __atomic_fetch_{fn}(p, b, __ATOMIC_SEQ_CST);")
            lines.append(f"    else {{ a = *p; *p = (uint{w}_t)(a {op} b); }}")
            lines.append("    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */")
            lines.append(f"    uint{w}_t res = (uint{w}_t)(a {op} b);")
            if fn == 'add':
                flags = set_flags_add("res", "a", "b", w)
            elif fn == 'sub':
                flags = set_flags_sub("res", "a", "b", w)
            else:
                flags = set_flags_logic("res", w)
            if m in (Mnemonic.INC, Mnemonic.DEC):
                flags = [f for f in flags if not f.startswith('ctx->cf')]  # INC/DEC keep CF
            lines.extend("    " + f for f in flags)
            lines.append("}")
            return lines

        # NOP / ENDBR64
        if m in (Mnemonic.NOP, Mnemonic.ENDBR64):
            self.supported_hist[m] += 1
            return ["/* nop */"]

        # RET
        if m == Mnemonic.RET:
            self.supported_hist[m] += 1
            lines.append("ctx->rip = *(uint64_t*)ctx->rsp; ctx->rsp += 8; return;")
            return lines

        # PUSH
        if m == Mnemonic.PUSH:
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER:
                val = self.get_reg_expr(ins.op0_register)
            elif ins.op0_kind in IMMEDIATE_KINDS:
                val = f"0x{ins.immediate(0):x}ULL"
            elif ins.op0_kind == OpKind.MEMORY:
                val = f"*(uint64_t*)({self.mem_addr_expr(ins, 0)})"
            else:
                val = "0ULL"
            # The operand (push rsp, push [rsp+X]) is read before rsp is decremented.
            lines.append(f"{{ uint64_t v = {val}; ctx->rsp -= 8; *(uint64_t*)ctx->rsp = v; }}")
            return lines

        # POP
        if m == Mnemonic.POP:
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER:
                lines.append(self.set_reg_expr(ins.op0_register, "*(uint64_t*)ctx->rsp", 64))
            elif ins.op0_kind == OpKind.MEMORY:
                # pop [rsp+X] computes its address after rsp is incremented.
                addr = self.mem_addr_expr(ins, 0)
                lines.append(f"{{ uint64_t v = *(uint64_t*)ctx->rsp; ctx->rsp += 8; *(uint64_t*)({addr}) = v; }}")
                return lines
            lines.append("ctx->rsp += 8;")
            return lines

        # LEA
        if m == Mnemonic.LEA:
            self.supported_hist[m] += 1
            addr = self.mem_addr_expr(ins, 1)
            reg = ins.op0_register
            w = 32 if reg in GPR_32 else 64
            lines.append(self.set_reg_expr(reg, addr, w))
            return lines

        # MOV
        if m == Mnemonic.MOV:
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                lines.append(self.set_reg_expr(ins.op0_register, self.get_reg_expr(ins.op1_register)))
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind in IMMEDIATE_KINDS:
                lines.append(self.set_reg_expr(ins.op0_register, f"0x{ins.immediate(1):x}ULL"))
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                addr = self.mem_addr_expr(ins, 1)
                r = ins.op0_register
                if r in GPR_64:
                    lines.append(self.set_reg_expr(r, f"*(uint64_t*)({addr})", 64))
                elif r in GPR_32:
                    lines.append(self.set_reg_expr(r, f"*(uint32_t*)({addr})", 32))
                elif r in GPR_16:
                    lines.append(self.set_reg_expr(r, f"*(uint16_t*)({addr})", 16))
                elif r in GPR_8L or r in GPR_8H:
                    lines.append(self.set_reg_expr(r, f"*(uint8_t*)({addr})", 8))
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                addr = self.mem_addr_expr(ins, 0)
                r = ins.op1_register
                if r in GPR_64:
                    lines.append(f"*(uint64_t*)({addr}) = {self.get_reg_expr(r)};")
                elif r in GPR_32:
                    lines.append(f"*(uint32_t*)({addr}) = {self.get_reg_expr(r)};")
                elif r in GPR_16:
                    lines.append(f"*(uint16_t*)({addr}) = {self.get_reg_expr(r)};")
                elif r in GPR_8L or r in GPR_8H:
                    lines.append(f"*(uint8_t*)({addr}) = {self.get_reg_expr(r)};")
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind in IMMEDIATE_KINDS:
                addr = self.mem_addr_expr(ins, 0)
                imm = f"0x{ins.immediate(1):x}ULL"
                msz = MemorySizeExt.size(ins.memory_size) if iced_x86 else 4
                if msz == 1:
                    lines.append(f"*(uint8_t*)({addr}) = (uint8_t)({imm});")
                elif msz == 2:
                    lines.append(f"*(uint16_t*)({addr}) = (uint16_t)({imm});")
                elif msz == 4:
                    lines.append(f"*(uint32_t*)({addr}) = (uint32_t)({imm});")
                else:
                    lines.append(f"*(uint64_t*)({addr}) = ({imm});")
            return lines

        # MOVZX / MOVSX / MOVSXD
        if m in (Mnemonic.MOVZX, Mnemonic.MOVSX, Mnemonic.MOVSXD):
            self.supported_hist[m] += 1
            dst_reg = ins.op0_register
            src_val = "0ULL"
            cname = c_name(ins.code)
            if ins.op1_kind == OpKind.REGISTER:
                src_val = self.get_reg_expr(ins.op1_register)
            elif ins.op1_kind == OpKind.MEMORY:
                addr = self.mem_addr_expr(ins, 1)
                msz = MemorySizeExt.size(ins.memory_size) if iced_x86 else 1
                if m == Mnemonic.MOVSXD or msz == 4:
                    src_val = f"*(uint32_t*)({addr})"
                elif msz == 2:
                    src_val = f"*(uint16_t*)({addr})"
                else:
                    src_val = f"*(uint8_t*)({addr})"

            if m == Mnemonic.MOVZX:
                lines.append(self.set_reg_expr(dst_reg, src_val))
            elif m == Mnemonic.MOVSX:
                msz = MemorySizeExt.size(ins.memory_size) if (iced_x86 and ins.op1_kind == OpKind.MEMORY) else (2 if "16" in cname else 1)
                if msz == 2:
                    lines.append(self.set_reg_expr(dst_reg, f"(int64_t)(int16_t)({src_val})"))
                else:
                    lines.append(self.set_reg_expr(dst_reg, f"(int64_t)(int8_t)({src_val})"))
            elif m == Mnemonic.MOVSXD:
                lines.append(self.set_reg_expr(dst_reg, f"(int64_t)(int32_t)({src_val})"))
            return lines

        # MOVBE (Swap bytes)
        if m == Mnemonic.MOVBE:
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                addr = self.mem_addr_expr(ins, 1)
                r = ins.op0_register
                if r in GPR_64:
                    lines.append(self.set_reg_expr(r, f"__builtin_bswap64(*(uint64_t*)({addr}))", 64))
                elif r in GPR_32:
                    lines.append(self.set_reg_expr(r, f"__builtin_bswap32(*(uint32_t*)({addr}))", 32))
                elif r in GPR_16:
                    lines.append(self.set_reg_expr(r, f"__builtin_bswap16(*(uint16_t*)({addr}))", 16))
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                addr = self.mem_addr_expr(ins, 0)
                r = ins.op1_register
                val = self.get_reg_expr(r)
                if r in GPR_64:
                    lines.append(f"*(uint64_t*)({addr}) = __builtin_bswap64({val});")
                elif r in GPR_32:
                    lines.append(f"*(uint32_t*)({addr}) = __builtin_bswap32({val});")
                elif r in GPR_16:
                    lines.append(f"*(uint16_t*)({addr}) = __builtin_bswap16({val});")
            return lines

        # ADD / ADC / SUB / CMP / TEST / AND / OR / XOR
        if m in (Mnemonic.ADC, Mnemonic.SBB):
            self.supported_hist[m] += 1
            width = self.operand_width(ins, 0)
            dst = self.operand_expr(ins, 0, width)
            src = self.operand_expr(ins, 1, width)
            mask = (1 << width) - 1
            lines.append("{")
            lines.append(f"    uint64_t a = (uint{width}_t)({dst}); uint64_t b = (uint{width}_t)({src}); uint64_t c = ctx->cf;")
            if m == Mnemonic.ADC:
                lines.append("    unsigned __int128 full = (unsigned __int128)a + b + c;")
                lines.append(f"    uint64_t res = (uint64_t)full & 0x{mask:x}ULL;")
                lines.append(f"    ctx->cf = (uint8_t)(full >> {width});")
                lines.append(f"    ctx->of = (uint8_t)((((a ^ res) & (b ^ res)) >> {width - 1}) & 1);")
            else:
                lines.append(f"    uint64_t res = (a - b - c) & 0x{mask:x}ULL;")
                lines.append("    ctx->cf = (unsigned __int128)a < (unsigned __int128)b + c;")
                lines.append(f"    ctx->of = (uint8_t)((((a ^ b) & (a ^ res)) >> {width - 1}) & 1);")
            lines.append(f"    ctx->zf = res == 0; ctx->sf = (res >> {width - 1}) & 1; ctx->pf = x64_compute_pf((uint8_t)res);")
            lines.append("    " + self.store_operand(ins, 0, width, "res"))
            lines.append("}")
            return lines

        if m in (Mnemonic.ADD, Mnemonic.SUB, Mnemonic.CMP, Mnemonic.TEST, Mnemonic.AND, Mnemonic.OR, Mnemonic.XOR):
            self.supported_hist[m] += 1
            width = 64
            dst_reg = ins.op0_register if ins.op0_kind == OpKind.REGISTER else None
            if dst_reg:
                if dst_reg in GPR_32: width = 32
                elif dst_reg in GPR_16: width = 16
                elif dst_reg in GPR_8L or dst_reg in GPR_8H: width = 8
            elif ins.op0_kind == OpKind.MEMORY:
                sz = MemorySizeExt.size(ins.memory_size)
                if sz in (1, 2, 4, 8): width = sz * 8
            elif ins.op0_kind == OpKind.MEMORY:
                sz = MemorySizeExt.size(ins.memory_size)
                if sz in (1, 2, 4, 8): width = sz * 8

            op1_expr = self.get_reg_expr(ins.op0_register) if ins.op0_kind == OpKind.REGISTER else f"*(uint{width}_t*)({self.mem_addr_expr(ins, 0)})"
            if ins.op1_kind == OpKind.REGISTER:
                op2_expr = self.get_reg_expr(ins.op1_register)
            elif ins.op1_kind == OpKind.MEMORY:
                op2_expr = f"*(uint{width}_t*)({self.mem_addr_expr(ins, 1)})"
            else:
                op2_expr = f"0x{ins.immediate(1):x}ULL"

            lines.append("{\n")
            lines.append(f"    uint{width}_t op1 = (uint{width}_t)({op1_expr});\n")
            lines.append(f"    uint{width}_t op2 = (uint{width}_t)({op2_expr});\n")

            if m in (Mnemonic.ADD, Mnemonic.ADC):
                c_in = " + ctx->cf" if m == Mnemonic.ADC else ""
                lines.append(f"    uint{width}_t res = op1 + op2{c_in};\n")
                if ins.op0_kind == OpKind.REGISTER:
                    lines.append(f"    {self.set_reg_expr(dst_reg, 'res', width)}\n")
                else:
                    lines.append(f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = res;\n")
                if m == Mnemonic.ADC:
                    mask = f"0x{(1 << width) - 1:x}ULL"
                    sign_shift = width - 1
                    lines.append(f"    ctx->cf = ((res & {mask}) < (op1 & {mask})) || (ctx->cf && ((res & {mask}) == (op1 & {mask})));\n")
                    lines.append(f"    ctx->zf = ((res & {mask}) == 0);\n")
                    lines.append(f"    ctx->sf = ((res >> {sign_shift}) & 1);\n")
                    lines.append(f"    ctx->of = (uint8_t)((~({op1_expr} ^ {op2_expr}) & ({op1_expr} ^ res)) >> {sign_shift}) & 1;\n")
                    lines.append(f"    ctx->pf = x64_compute_pf((uint8_t)res);\n")
                else:
                    for f_line in set_flags_add("res", "op1", "op2", width):
                        lines.append(f"    {f_line}\n")
            elif m in (Mnemonic.SUB, Mnemonic.CMP):
                lines.append(f"    uint{width}_t res = op1 - op2;\n")
                if m == Mnemonic.SUB:
                    if ins.op0_kind == OpKind.REGISTER:
                        lines.append(f"    {self.set_reg_expr(dst_reg, 'res', width)}\n")
                    else:
                        lines.append(f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = res;\n")
                for f_line in set_flags_sub("res", "op1", "op2", width):
                    lines.append(f"    {f_line}\n")
            elif m == Mnemonic.TEST:
                lines.append(f"    uint{width}_t res = op1 & op2;\n")
                for f_line in set_flags_logic("res", width):
                    lines.append(f"    {f_line}\n")
            elif m in (Mnemonic.AND, Mnemonic.OR, Mnemonic.XOR):
                op_sym = '&' if m == Mnemonic.AND else ('|' if m == Mnemonic.OR else '^')
                lines.append(f"    uint{width}_t res = op1 {op_sym} op2;\n")
                if ins.op0_kind == OpKind.REGISTER:
                    lines.append(f"    {self.set_reg_expr(dst_reg, 'res', width)}\n")
                else:
                    lines.append(f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = res;\n")
                for f_line in set_flags_logic("res", width):
                    lines.append(f"    {f_line}\n")
            lines.append("}\n")
            return lines

        # INC / DEC / NEG / NOT
        if m in (Mnemonic.INC, Mnemonic.DEC, Mnemonic.NEG, Mnemonic.NOT):
            self.supported_hist[m] += 1
            width = 64
            dst_reg = ins.op0_register if ins.op0_kind == OpKind.REGISTER else None
            if dst_reg:
                if dst_reg in GPR_32: width = 32
                elif dst_reg in GPR_16: width = 16
                elif dst_reg in GPR_8L or dst_reg in GPR_8H: width = 8
            elif ins.op0_kind == OpKind.MEMORY:
                sz = MemorySizeExt.size(ins.memory_size)
                if sz in (1, 2, 4, 8): width = sz * 8

            op1_expr = self.get_reg_expr(dst_reg) if dst_reg else f"*(uint{width}_t*)({self.mem_addr_expr(ins, 0)})"
            lines.append("{\n")
            lines.append(f"    uint{width}_t op1 = (uint{width}_t)({op1_expr});\n")
            if m == Mnemonic.INC:
                lines.append(f"    uint{width}_t res = op1 + 1;\n")
                # INC does not alter CF
                lines.append(f"    ctx->zf = (res == 0); ctx->sf = ((res >> {width-1}) & 1);\n")
                lines.append(f"    ctx->of = (res == (1ULL << ({width}-1)));\n")
                lines.append(f"    ctx->pf = x64_compute_pf((uint8_t)res);\n")
            elif m == Mnemonic.DEC:
                lines.append(f"    uint{width}_t res = op1 - 1;\n")
                # DEC does not alter CF
                lines.append(f"    ctx->zf = (res == 0); ctx->sf = ((res >> {width-1}) & 1);\n")
                lines.append(f"    ctx->of = (op1 == (1ULL << ({width}-1)));\n")
                lines.append(f"    ctx->pf = x64_compute_pf((uint8_t)res);\n")
            elif m == Mnemonic.NEG:
                lines.append(f"    uint{width}_t res = -op1;\n")
                lines.append(f"    ctx->cf = (op1 != 0); ctx->zf = (res == 0); ctx->sf = ((res >> {width-1}) & 1);\n")
                lines.append(f"    ctx->of = (op1 == (1ULL << ({width}-1)));\n")
                lines.append(f"    ctx->pf = x64_compute_pf((uint8_t)res);\n")
            elif m == Mnemonic.NOT:
                lines.append(f"    uint{width}_t res = ~op1;\n")

            if dst_reg:
                lines.append(f"    {self.set_reg_expr(dst_reg, 'res', width)}\n")
            else:
                lines.append(f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = res;\n")
            lines.append("}\n")
            return lines

        # Misc integer ops
        if m in (Mnemonic.ROL, Mnemonic.ROR):
            self.supported_hist[m] += 1
            dst_reg = ins.op0_register if ins.op0_kind == OpKind.REGISTER else None
            width = 64
            if dst_reg:
                width = 32 if dst_reg in GPR_32 else 16 if dst_reg in GPR_16 else 8 if (dst_reg in GPR_8L or dst_reg in GPR_8H) else 64
            else:
                width = MemorySizeExt.size(ins.memory_size) * 8
            count_expr = f"0x{ins.immediate(1):x}U" if ins.op1_kind in IMMEDIATE_KINDS else "((uint8_t)ctx->rcx)"
            op_expr = self.get_reg_expr(dst_reg) if dst_reg else f"*(uint{width}_t*)({self.mem_addr_expr(ins, 0)})"
            left = m == Mnemonic.ROL
            lines.append("{")
            lines.append(f"    uint{width}_t val = (uint{width}_t)({op_expr});")
            lines.append(f"    uint8_t mcnt = ({count_expr}) & {63 if width == 64 else 31};")
            lines.append(f"    uint8_t cnt = mcnt % {width};")
            lines.append("    if (mcnt) {")
            if left:
                lines.append(f"        if (cnt) val = (uint{width}_t)((val << cnt) | (val >> ({width} - cnt)));")
                lines.append("        ctx->cf = val & 1;")
            else:
                lines.append(f"        if (cnt) val = (uint{width}_t)((val >> cnt) | (val << ({width} - cnt)));")
                lines.append(f"        ctx->cf = (val >> {width - 1}) & 1;")
            lines.append("    }")
            lines.append(f"    {self.set_reg_expr(dst_reg, 'val', width)}" if dst_reg else f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = val;")
            lines.append("}")
            return lines
        if m == Mnemonic.BSWAP:
            self.supported_hist[m] += 1
            r = ins.op0_register
            fn = '__builtin_bswap64' if r in GPR_64 else '__builtin_bswap32'
            return [self.set_reg_expr(r, f"{fn}({self.get_reg_expr(r)})")]
        if m in (Mnemonic.CLC, Mnemonic.STC, Mnemonic.CMC):
            self.supported_hist[m] += 1
            return ["ctx->cf = 0;" if m == Mnemonic.CLC else "ctx->cf = 1;" if m == Mnemonic.STC else "ctx->cf ^= 1;"]
        if m == Mnemonic.LEAVE:
            self.supported_hist[m] += 1
            return ["ctx->rsp = ctx->rbp;", "ctx->rbp = *(uint64_t*)ctx->rsp; ctx->rsp += 8;"]
        if m in (Mnemonic.PREFETCHT0, Mnemonic.PREFETCHT1, Mnemonic.PREFETCHT2, Mnemonic.PREFETCHNTA, Mnemonic.PREFETCHW):
            self.supported_hist[m] += 1
            return ["/* prefetch */"]
        if m in (Mnemonic.LOOP, Mnemonic.LOOPE, Mnemonic.LOOPNE):
            self.supported_hist[m] += 1
            tgt = ins.near_branch_target - self.base_address
            cond = {Mnemonic.LOOP: "1", Mnemonic.LOOPE: "ctx->zf", Mnemonic.LOOPNE: "!ctx->zf"}[m]
            jump = f"goto L_0x{tgt:x};" if ins.near_branch_target in getattr(self, 'current_func_ips', set()) \
                else f"{{ x64_dispatch(ctx, 0x{tgt:x}ULL); return; }}"
            return ["ctx->rcx -= 1;", f"if (ctx->rcx != 0 && {cond}) {jump}"]

        # SHIFT: SHL / SHR / SAR
        if m in (Mnemonic.SHL, Mnemonic.SAL, Mnemonic.SHR, Mnemonic.SAR):
            if m == Mnemonic.SAL:
                m = Mnemonic.SHL
            self.supported_hist[m] += 1
            width = 64
            dst_reg = ins.op0_register if ins.op0_kind == OpKind.REGISTER else None
            if dst_reg:
                if dst_reg in GPR_32: width = 32
                elif dst_reg in GPR_16: width = 16
                elif dst_reg in GPR_8L or dst_reg in GPR_8H: width = 8
            elif ins.op0_kind == OpKind.MEMORY:
                sz = MemorySizeExt.size(ins.memory_size)
                if sz in (1, 2, 4, 8): width = sz * 8

            count_expr = f"0x{ins.immediate(1):x}U" if ins.op1_kind in IMMEDIATE_KINDS else "((uint8_t)ctx->rcx)"
            op1_expr = self.get_reg_expr(dst_reg) if dst_reg else f"*(uint{width}_t*)({self.mem_addr_expr(ins, 0)})"

            lines.append("{\n")
            # x86 masks the count to 5 bits (6 for 64-bit operands); 8/16-bit values may shift out fully
            lines.append(f"    uint{width}_t val = (uint{width}_t)({op1_expr});\n")
            lines.append(f"    uint8_t cnt = ({count_expr}) & {63 if width == 64 else 31};\n")
            lines.append("    if (cnt > 0) {\n")
            if m == Mnemonic.SHL:
                lines.append(f"        ctx->cf = cnt <= {width} ? (uint8_t)(((uint64_t)val >> ({width} - cnt)) & 1) : 0;\n")
                lines.append(f"        val = cnt < {width} ? (uint{width}_t)((uint64_t)val << cnt) : 0;\n")
            elif m == Mnemonic.SHR:
                lines.append(f"        ctx->cf = cnt <= {width} ? (uint8_t)(((uint64_t)val >> (cnt - 1)) & 1) : 0;\n")
                lines.append(f"        val = cnt < {width} ? (uint{width}_t)(val >> cnt) : 0;\n")
            elif m == Mnemonic.SAR:
                lines.append(f"        int64_t sv = (int{width}_t)val; uint8_t c = cnt < {width} ? cnt : {width - 1};\n")
                lines.append(f"        ctx->cf = (uint8_t)((sv >> (cnt < {width} ? cnt - 1 : {width - 1})) & 1);\n")
                lines.append(f"        val = (uint{width}_t)(sv >> c);\n")
            lines.append(f"        ctx->zf = (val == 0); ctx->sf = ((val >> {width-1}) & 1);\n")
            lines.append(f"        ctx->pf = x64_compute_pf((uint8_t)val);\n")
            lines.append("    }\n")
            if dst_reg:
                lines.append(f"    {self.set_reg_expr(dst_reg, 'val', width)}\n")
            else:
                lines.append(f"    *(uint{width}_t*)({self.mem_addr_expr(ins, 0)}) = val;\n")
            lines.append("}\n")
            return lines

        # IMUL (1, 2 or 3 operands): CF = OF = product does not fit the destination
        if m == Mnemonic.IMUL:
            self.supported_hist[m] += 1
            if op_count == 1:
                width = self.operand_width(ins, 0)
                src = self.operand_expr(ins, 0, width)
                lines.append("{")
                if width == 64:
                    lines.append(f"    __int128 p = (__int128)(int64_t)ctx->rax * (int64_t)({src});")
                    lines.append("    ctx->rax = (uint64_t)p; ctx->rdx = (uint64_t)(p >> 64);")
                    lines.append("    ctx->cf = ctx->of = p != (__int128)(int64_t)(uint64_t)p;")
                else:
                    half = {8: 'al', 16: 'ax', 32: 'eax'}[width]
                    lines.append(f"    int64_t p = (int64_t)(int{width}_t)ctx->rax * (int64_t)(int{width}_t)({src});")
                    if width == 8:
                        lines.append("    ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint16_t)p;")
                    elif width == 16:
                        lines.append("    ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint16_t)p; ctx->rdx = (ctx->rdx & ~0xFFFFULL) | (uint16_t)(p >> 16);")
                    else:
                        lines.append("    ctx->rax = (uint32_t)p; ctx->rdx = (uint32_t)(p >> 32);")
                    lines.append(f"    ctx->cf = ctx->of = p != (int64_t)(int{width}_t)p;")
                lines.append("}")
                return lines
            width = self.operand_width(ins, 0)
            a = self.operand_expr(ins, 0 if op_count == 2 else 1, width)
            b = self.operand_expr(ins, 1 if op_count == 2 else 2, width)
            lines.append("{")
            if width == 64:
                lines.append(f"    __int128 p = (__int128)(int64_t)({a}) * (int64_t)({b});")
                lines.append("    ctx->cf = ctx->of = p != (__int128)(int64_t)(uint64_t)p;")
            else:
                lines.append(f"    int64_t p = (int64_t)(int{width}_t)({a}) * (int64_t)(int{width}_t)({b});")
                lines.append(f"    ctx->cf = ctx->of = p != (int64_t)(int{width}_t)p;")
            lines.append(f"    {self.set_reg_expr(ins.op0_register, '(uint64_t)p', width)}")
            lines.append("}")
            return lines

        # CDQ / CQO / CDQE
        if m == Mnemonic.CDQ:
            self.supported_hist[m] += 1
            return ["ctx->rdx = ((int32_t)ctx->rax < 0) ? 0xFFFFFFFFULL : 0ULL;"]
        if m == Mnemonic.CQO:
            self.supported_hist[m] += 1
            return ["ctx->rdx = ((int64_t)ctx->rax < 0) ? ~0ULL : 0ULL;"]
        if m == Mnemonic.CDQE:
            self.supported_hist[m] += 1
            return ["ctx->rax = (uint64_t)(int64_t)(int32_t)ctx->rax;"]
        if m == Mnemonic.CWDE:
            self.supported_hist[m] += 1
            return ["ctx->rax = (uint64_t)(uint32_t)(int32_t)(int16_t)ctx->rax;"]
        if m == Mnemonic.CLD:
            self.supported_hist[m] += 1
            return ["ctx->df = 0;"]
        if m == Mnemonic.STD:
            self.supported_hist[m] += 1
            return ["ctx->df = 1;"]
        if m == Mnemonic.UD2:
            self.supported_hist[m] += 1
            return ["/* ud2 trap */ ctx->terminated = true; return;"]

        # JMP direct / indirect
        if m == Mnemonic.JMP:
            self.supported_hist[m] += 1
            if ins.flow_control == FlowControl.UNCONDITIONAL_BRANCH:
                target_rva = ins.near_branch_target - self.base_address
                if ins.near_branch_target in getattr(self, 'current_func_ips', set()):
                    if self.is_spin_backedge(ins):
                        return ["X64_SPIN_POINT(ctx);", f"goto L_0x{target_rva:x};"]
                    return [f"goto L_0x{target_rva:x};"]
                else:
                    return [f"x64_dispatch(ctx, 0x{target_rva:x}ULL); return;"]
            else:
                jt = getattr(self, 'jump_tables', {}).get(ins.ip)
                if jt and ins.op0_kind == OpKind.REGISTER:
                    reg = self.get_reg_expr(ins.op0_register)
                    func_ips = getattr(self, 'current_func_ips', set())
                    lines = [f"switch ({reg} - ctx->image_base) {{"]
                    for tgt in sorted(set(jt[0])):
                        if tgt in func_ips:
                            lines.append(f"    case 0x{tgt - self.base_address:x}ULL: goto L_0x{tgt - self.base_address:x};")
                    lines.append(f"    default: x64_dispatch(ctx, {reg}); return;")
                    lines.append("}")
                    return lines
                if ins.op0_kind == OpKind.REGISTER:
                    target_expr = self.get_reg_expr(ins.op0_register)
                elif ins.op0_kind == OpKind.MEMORY:
                    target_expr = f"*(uint64_t*)({self.mem_addr_expr(ins, 0)})"
                else:
                    target_expr = "0ULL"
                return [f"x64_dispatch(ctx, {target_expr}); return;"]

        # Jcc (Conditional Jumps)
        if ins.flow_control == FlowControl.CONDITIONAL_BRANCH:
            self.supported_hist[m] += 1
            target_rva = ins.near_branch_target - self.base_address
            cond_map = {
                Mnemonic.JE:   "ctx->zf",
                Mnemonic.JNE:  "!ctx->zf",
                Mnemonic.JB:   "ctx->cf",
                Mnemonic.JAE:  "!ctx->cf",
                Mnemonic.JL:   "(ctx->sf != ctx->of)",
                Mnemonic.JGE:  "(ctx->sf == ctx->of)",
                Mnemonic.JLE:  "(ctx->zf || (ctx->sf != ctx->of))",
                Mnemonic.JG:   "(!ctx->zf && (ctx->sf == ctx->of))",
                Mnemonic.JS:   "ctx->sf",
                Mnemonic.JNS:  "!ctx->sf",
                Mnemonic.JP:   "ctx->pf",
                Mnemonic.JNP:  "!ctx->pf",
                Mnemonic.JO:   "ctx->of",
                Mnemonic.JNO:  "!ctx->of",
                Mnemonic.JA:   "(!ctx->cf && !ctx->zf)",
                Mnemonic.JBE:  "(ctx->cf || ctx->zf)",
                Mnemonic.JRCXZ: "(ctx->rcx == 0)",
                Mnemonic.JECXZ: "((uint32_t)ctx->rcx == 0)",
            }
            if m not in cond_map:
                return [f'x64_unimpl(ctx, 0x{ins.ip - self.base_address:x}ULL, "{m_name(m)}");']
            cond = cond_map[m]
            if ins.near_branch_target in getattr(self, 'current_func_ips', set()):
                if self.is_spin_backedge(ins):
                    return [f"if ({cond}) {{ X64_SPIN_POINT(ctx); goto L_0x{target_rva:x}; }}"]
                return [f"if ({cond}) goto L_0x{target_rva:x};"]
            else:
                return [f"if ({cond}) {{ x64_dispatch(ctx, 0x{target_rva:x}ULL); return; }}"]

        # CALL direct / indirect
        if m == Mnemonic.CALL:
            self.supported_hist[m] += 1
            ret_rva = (ins.ip + ins.len) - self.base_address
            if ins.flow_control != FlowControl.CALL:
                # call [rsp+X] reads its target before the return address is pushed.
                if ins.op0_kind == OpKind.REGISTER:
                    target_expr = self.get_reg_expr(ins.op0_register)
                elif ins.op0_kind == OpKind.MEMORY:
                    target_expr = f"*(uint64_t*)({self.mem_addr_expr(ins, 0)})"
                else:
                    target_expr = "0ULL"
                lines.append(f"{{ uint64_t target = {target_expr};")
                lines.append(f"ctx->rsp -= 8; *(uint64_t*)ctx->rsp = ctx->image_base + 0x{ret_rva:x}ULL;")
                lines.append("x64_dispatch(ctx, target); }")
                return lines
            lines.append(f"ctx->rsp -= 8; *(uint64_t*)ctx->rsp = ctx->image_base + 0x{ret_rva:x}ULL;")
            target_rva = ins.near_branch_target - self.base_address
            if ins.near_branch_target in self.functions:
                lines.append(f"f_0x{target_rva:x}(ctx);")
            else:
                lines.append(f"x64_dispatch(ctx, 0x{target_rva:x}ULL);")
            return lines

        # SETcc
        if m_name(m).startswith("SET"):
            self.supported_hist[m] += 1
            cond_map = {
                Mnemonic.SETE:  "ctx->zf",
                Mnemonic.SETNE: "!ctx->zf",
                Mnemonic.SETB:  "ctx->cf",
                Mnemonic.SETAE: "!ctx->cf",
                Mnemonic.SETL:  "(ctx->sf != ctx->of)",
                Mnemonic.SETGE: "(ctx->sf == ctx->of)",
                Mnemonic.SETLE: "(ctx->zf || (ctx->sf != ctx->of))",
                Mnemonic.SETG:  "(!ctx->zf && (ctx->sf == ctx->of))",
                Mnemonic.SETA:  "(!ctx->cf && !ctx->zf)",
                Mnemonic.SETBE: "(ctx->cf || ctx->zf)",
                Mnemonic.SETS:  "ctx->sf",
                Mnemonic.SETNS: "!ctx->sf",
                Mnemonic.SETP:  "ctx->pf",
                Mnemonic.SETNP: "!ctx->pf",
                Mnemonic.SETO:  "ctx->of",
                Mnemonic.SETNO: "!ctx->of",
            }
            if m not in cond_map:
                return [f'x64_unimpl(ctx, 0x{ins.ip - self.base_address:x}ULL, "{m_name(m)}");']
            cond = cond_map[m]
            if ins.op0_kind == OpKind.REGISTER:
                lines.append(self.set_reg_expr(ins.op0_register, f"({cond}) ? 1 : 0", 8))
            elif ins.op0_kind == OpKind.MEMORY:
                lines.append(f"*(uint8_t*)({self.mem_addr_expr(ins, 0)}) = ({cond}) ? 1 : 0;")
            return lines

        # CMOVcc
        if m_name(m).startswith("CMOV"):
            self.supported_hist[m] += 1
            cond_map = {
                Mnemonic.CMOVE:   "ctx->zf",
                Mnemonic.CMOVNE:  "!ctx->zf",
                Mnemonic.CMOVB:   "ctx->cf",
                Mnemonic.CMOVAE:  "!ctx->cf",
                Mnemonic.CMOVL:   "(ctx->sf != ctx->of)",
                Mnemonic.CMOVGE:  "(ctx->sf == ctx->of)",
                Mnemonic.CMOVLE:  "(ctx->zf || (ctx->sf != ctx->of))",
                Mnemonic.CMOVG:   "(!ctx->zf && (ctx->sf == ctx->of))",
                Mnemonic.CMOVS:   "ctx->sf",
                Mnemonic.CMOVNS:  "!ctx->sf",
                Mnemonic.CMOVA:   "(!ctx->cf && !ctx->zf)",
                Mnemonic.CMOVBE:  "(ctx->cf || ctx->zf)",
                Mnemonic.CMOVP:   "ctx->pf",
                Mnemonic.CMOVNP:  "!ctx->pf",
                Mnemonic.CMOVO:   "ctx->of",
                Mnemonic.CMOVNO:  "!ctx->of",
            }
            cond = cond_map.get(m, "0")
            d_reg = ins.op0_register
            w = 64 if d_reg in GPR_64 else (32 if d_reg in GPR_32 else 16)
            if ins.op1_kind == OpKind.REGISTER:
                src_expr = self.get_reg_expr(ins.op1_register, w)
            elif ins.op1_kind == OpKind.MEMORY:
                type_name = "uint64_t" if w == 64 else ("uint32_t" if w == 32 else "uint16_t")
                src_expr = f"*({type_name}*)({self.mem_addr_expr(ins, 1)})"
            else:
                src_expr = "0"
            lines.append(f"if ({cond}) {{ {self.set_reg_expr(d_reg, src_expr, w)} }}")
            if w == 32:  # a 32-bit destination is always written, so its upper half is cleared
                lines.append(f"else {{ ctx->{GPR_32[d_reg]} = (uint32_t)ctx->{GPR_32[d_reg]}; }}")
            return lines

        # SSE / AVX basic moves
        if m in (Mnemonic.MOVSS, Mnemonic.VMOVSS):
            self.supported_hist[m] += 1
            if ins.op_count == 3:
                d = self.get_vec_idx(ins.op0_register)
                s1 = self.get_vec_idx(ins.op1_register)
                if ins.op2_kind == OpKind.REGISTER:
                    s2 = self.get_vec_idx(ins.op2_register)
                    lines.append(f"ctx->vec[{d}] = ctx->vec[{s1}]; ctx->vec[{d}].f32[0] = ctx->vec[{s2}].f32[0];")
                else:
                    addr = self.mem_addr_expr(ins, 2)
                    lines.append(f"ctx->vec[{d}] = ctx->vec[{s1}]; ctx->vec[{d}].f32[0] = *(const float*)({addr});")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                d = self.get_vec_idx(ins.op0_register)
                s = self.get_vec_idx(ins.op1_register)
                lines.append(f"ctx->vec[{d}].f32[0] = ctx->vec[{s}].f32[0];")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                d = self.get_vec_idx(ins.op0_register)
                addr = self.mem_addr_expr(ins, 1)
                lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].f32[0] = *(const float*)({addr});")
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                s = self.get_vec_idx(ins.op1_register)
                addr = self.mem_addr_expr(ins, 0)
                lines.append(f"*(float*)({addr}) = ctx->vec[{s}].f32[0];")
            return lines

        # MOVSD without vector registers is the string move (handled with MOVSB/MOVSQ below)
        if m in (Mnemonic.MOVSD, Mnemonic.VMOVSD) and any(
                ins.op_kind(i) == OpKind.REGISTER and (ins.op_register(i) in XMM_REGS or ins.op_register(i) in YMM_REGS) for i in range(ins.op_count)):
            self.supported_hist[m] += 1
            if ins.op_count == 3:
                d = self.get_vec_idx(ins.op0_register)
                s1 = self.get_vec_idx(ins.op1_register)
                if ins.op2_kind == OpKind.REGISTER:
                    s2 = self.get_vec_idx(ins.op2_register)
                    lines.append(f"ctx->vec[{d}] = ctx->vec[{s1}]; ctx->vec[{d}].f64[0] = ctx->vec[{s2}].f64[0];")
                else:
                    addr = self.mem_addr_expr(ins, 2)
                    lines.append(f"ctx->vec[{d}] = ctx->vec[{s1}]; ctx->vec[{d}].f64[0] = *(const double*)({addr});")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                d = self.get_vec_idx(ins.op0_register)
                s = self.get_vec_idx(ins.op1_register)
                lines.append(f"ctx->vec[{d}].f64[0] = ctx->vec[{s}].f64[0];")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                d = self.get_vec_idx(ins.op0_register)
                addr = self.mem_addr_expr(ins, 1)
                lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].f64[0] = *(const double*)({addr});")
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                s = self.get_vec_idx(ins.op1_register)
                addr = self.mem_addr_expr(ins, 0)
                lines.append(f"*(double*)({addr}) = ctx->vec[{s}].f64[0];")
            return lines

        if m in (Mnemonic.MOVD, Mnemonic.VMOVD):
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op0_register in XMM_REGS:
                d = self.get_vec_idx(ins.op0_register)
                s = self.get_reg_expr(ins.op1_register, 32) if ins.op1_kind == OpKind.REGISTER else f"*(const uint32_t*)({self.mem_addr_expr(ins, 1)})"
                lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].u32[0] = {s};")
            else:
                s = self.get_vec_idx(ins.op1_register)
                if ins.op0_kind == OpKind.REGISTER:
                    lines.append(self.set_reg_expr(ins.op0_register, f"ctx->vec[{s}].u32[0]", 32))
                else:
                    addr = self.mem_addr_expr(ins, 0)
                    lines.append(f"*(uint32_t*)({addr}) = ctx->vec[{s}].u32[0];")
            return lines

        if m in (Mnemonic.MOVQ, Mnemonic.VMOVQ):
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op0_register in XMM_REGS:
                d = self.get_vec_idx(ins.op0_register)
                if ins.op1_kind == OpKind.REGISTER and ins.op1_register in XMM_REGS:
                    s = self.get_vec_idx(ins.op1_register)
                    lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].u64[0] = ctx->vec[{s}].u64[0];")
                elif ins.op1_kind == OpKind.REGISTER:
                    s = self.get_reg_expr(ins.op1_register, 64)
                    lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].u64[0] = {s};")
                else:
                    addr = self.mem_addr_expr(ins, 1)
                    lines.append(f"memset(&ctx->vec[{d}], 0, sizeof(X64Vec)); ctx->vec[{d}].u64[0] = *(const uint64_t*)({addr});")
            else:
                s = self.get_vec_idx(ins.op1_register)
                if ins.op0_kind == OpKind.REGISTER:
                    lines.append(self.set_reg_expr(ins.op0_register, f"ctx->vec[{s}].u64[0]", 64))
                else:
                    addr = self.mem_addr_expr(ins, 0)
                    lines.append(f"*(uint64_t*)({addr}) = ctx->vec[{s}].u64[0];")
            return lines

        if m in (Mnemonic.MOVAPS, Mnemonic.MOVUPS, Mnemonic.MOVDQA, Mnemonic.MOVDQU,
                 Mnemonic.VMOVAPS, Mnemonic.VMOVUPS, Mnemonic.VMOVDQA, Mnemonic.VMOVDQU):
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                d = self.get_vec_idx(ins.op0_register)
                s = self.get_vec_idx(ins.op1_register)
                lines.append(f"ctx->vec[{d}] = ctx->vec[{s}];")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                d = self.get_vec_idx(ins.op0_register)
                addr = self.mem_addr_expr(ins, 1)
                lines.append(f"memcpy(&ctx->vec[{d}], (const void*)({addr}), 16);")
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                s = self.get_vec_idx(ins.op1_register)
                addr = self.mem_addr_expr(ins, 0)
                lines.append(f"memcpy((void*)({addr}), &ctx->vec[{s}], 16);")
            return lines

        # Vector float arithmetic
        if m in (Mnemonic.ADDPS, Mnemonic.SUBPS, Mnemonic.MULPS, Mnemonic.DIVPS,
                 Mnemonic.VADDPS, Mnemonic.VSUBPS, Mnemonic.VMULPS, Mnemonic.VDIVPS):
            self.supported_hist[m] += 1
            op_sym = '+' if 'ADD' in m_name(m) else ('-' if 'SUB' in m_name(m) else ('*' if 'MUL' in m_name(m) else '/'))
            d = self.get_vec_idx(ins.op0_register)
            if ins.op_count == 3:
                s1_expr = self.get_vec_src(ins, 1)
                s2_expr = self.get_vec_src(ins, 2)
                lines.append("{")
                lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
                lines.append("    for (int _i = 0; _i < 4; _i++) {")
                lines.append(f"        ctx->vec[{d}].f32[_i] = _a.f32[_i] {op_sym} _b.f32[_i];")
                lines.append("    }")
                lines.append("}")
            else:
                s2_expr = self.get_vec_src(ins, 1)
                lines.append("{")
                lines.append(f"    X64Vec _b = {s2_expr};")
                lines.append("    for (int _i = 0; _i < 4; _i++) {")
                lines.append(f"        ctx->vec[{d}].f32[_i] = ctx->vec[{d}].f32[_i] {op_sym} _b.f32[_i];")
                lines.append("    }")
                lines.append("}")
            return lines

        # Scalar float arithmetic
        if m in (Mnemonic.ADDSS, Mnemonic.SUBSS, Mnemonic.MULSS, Mnemonic.DIVSS,
                 Mnemonic.VADDSS, Mnemonic.VSUBSS, Mnemonic.VMULSS, Mnemonic.VDIVSS):
            self.supported_hist[m] += 1
            op_sym = '+' if 'ADD' in m_name(m) else ('-' if 'SUB' in m_name(m) else ('*' if 'MUL' in m_name(m) else '/'))
            d = self.get_vec_idx(ins.op0_register)
            if ins.op_count == 3:
                s1_idx = self.get_vec_idx(ins.op1_register)
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op2_register)}].f32[0]" if ins.op2_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 2)})"
                lines.append(f"ctx->vec[{d}] = ctx->vec[{s1_idx}];")
                lines.append(f"ctx->vec[{d}].f32[0] = ctx->vec[{s1_idx}].f32[0] {op_sym} ({s2_val});")
            else:
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f32[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 1)})"
                lines.append(f"ctx->vec[{d}].f32[0] = ctx->vec[{d}].f32[0] {op_sym} ({s2_val});")
            return lines

        # Vector bitwise ops
        if m in (Mnemonic.XORPS, Mnemonic.ORPS, Mnemonic.ANDPS, Mnemonic.PXOR, Mnemonic.POR, Mnemonic.PAND,
                 Mnemonic.VXORPS, Mnemonic.VORPS, Mnemonic.VANDPS, Mnemonic.VPXOR, Mnemonic.VPOR, Mnemonic.VPAND,
                 Mnemonic.VANDNPS, Mnemonic.ANDNPS):
            self.supported_hist[m] += 1
            is_andn = 'ANDN' in m_name(m)
            op_sym = '^' if ('XOR' in m_name(m)) else ('|' if ('OR' in m_name(m)) else '&')
            d = self.get_vec_idx(ins.op0_register)
            if ins.op_count == 3:
                s1_expr = self.get_vec_src(ins, 1)
                s2_expr = self.get_vec_src(ins, 2)
                lines.append("{")
                lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
                if is_andn:
                    lines.append(f"    ctx->vec[{d}].u64[0] = (~_a.u64[0]) & _b.u64[0];")
                    lines.append(f"    ctx->vec[{d}].u64[1] = (~_a.u64[1]) & _b.u64[1];")
                else:
                    lines.append(f"    ctx->vec[{d}].u64[0] = _a.u64[0] {op_sym} _b.u64[0];")
                    lines.append(f"    ctx->vec[{d}].u64[1] = _a.u64[1] {op_sym} _b.u64[1];")
                lines.append("}")
            else:
                s2_expr = self.get_vec_src(ins, 1)
                lines.append("{")
                lines.append(f"    X64Vec _b = {s2_expr};")
                if is_andn:
                    lines.append(f"    ctx->vec[{d}].u64[0] = (~ctx->vec[{d}].u64[0]) & _b.u64[0];")
                    lines.append(f"    ctx->vec[{d}].u64[1] = (~ctx->vec[{d}].u64[1]) & _b.u64[1];")
                else:
                    lines.append(f"    ctx->vec[{d}].u64[0] ^= _b.u64[0];" if op_sym == '^' else f"    ctx->vec[{d}].u64[0] {op_sym}= _b.u64[0];")
                    lines.append(f"    ctx->vec[{d}].u64[1] ^= _b.u64[1];" if op_sym == '^' else f"    ctx->vec[{d}].u64[1] {op_sym}= _b.u64[1];")
                lines.append("}")
            return lines

        # Scalar float min / max
        if m in (Mnemonic.VMINSS, Mnemonic.MINSS, Mnemonic.VMAXSS, Mnemonic.MAXSS):
            self.supported_hist[m] += 1
            is_min = 'MIN' in m_name(m)
            d = self.get_vec_idx(ins.op0_register)
            cmp_op = '<' if is_min else '>'
            if ins.op_count == 3:
                s1_idx = self.get_vec_idx(ins.op1_register)
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op2_register)}].f32[0]" if ins.op2_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 2)})"
                lines.append(f"ctx->vec[{d}] = ctx->vec[{s1_idx}];")
                lines.append(f"{{ float _a = ctx->vec[{s1_idx}].f32[0]; float _b = ({s2_val}); ctx->vec[{d}].f32[0] = (_a {cmp_op} _b) ? _a : _b; }}")
            else:
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f32[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 1)})"
                lines.append(f"{{ float _a = ctx->vec[{d}].f32[0]; float _b = ({s2_val}); ctx->vec[{d}].f32[0] = (_a {cmp_op} _b) ? _a : _b; }}")
            return lines

        # Scalar double arithmetic
        if m in (Mnemonic.VADDSD, Mnemonic.ADDSD, Mnemonic.VSUBSD, Mnemonic.SUBSD,
                 Mnemonic.VMULSD, Mnemonic.MULSD, Mnemonic.VDIVSD, Mnemonic.DIVSD):
            self.supported_hist[m] += 1
            op_sym = '+' if 'ADD' in m_name(m) else ('-' if 'SUB' in m_name(m) else ('*' if 'MUL' in m_name(m) else '/'))
            d = self.get_vec_idx(ins.op0_register)
            if ins.op_count == 3:
                s1_idx = self.get_vec_idx(ins.op1_register)
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op2_register)}].f64[0]" if ins.op2_kind == OpKind.REGISTER else f"*(const double*)({self.mem_addr_expr(ins, 2)})"
                lines.append(f"ctx->vec[{d}] = ctx->vec[{s1_idx}];")
                lines.append(f"ctx->vec[{d}].f64[0] = ctx->vec[{s1_idx}].f64[0] {op_sym} ({s2_val});")
            else:
                s2_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f64[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const double*)({self.mem_addr_expr(ins, 1)})"
                lines.append(f"ctx->vec[{d}].f64[0] = ctx->vec[{d}].f64[0] {op_sym} ({s2_val});")
            return lines

        # Vector shuffles and permutations
        if m in (Mnemonic.VPSHUFD, Mnemonic.PSHUFD):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            src_expr = self.get_vec_src(ins, 1)
            imm = ins.immediate8
            lines.append("{")
            lines.append(f"    X64Vec _s = {src_expr};")
            lines.append(f"    ctx->vec[{d}].u32[0] = _s.u32[{(imm >> 0) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[1] = _s.u32[{(imm >> 2) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[2] = _s.u32[{(imm >> 4) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[3] = _s.u32[{(imm >> 6) & 3}];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VSHUFPS, Mnemonic.SHUFPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            imm = ins.immediate8
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 4 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 4 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    ctx->vec[{d}].u32[0] = _a.u32[{(imm >> 0) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[1] = _a.u32[{(imm >> 2) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[2] = _b.u32[{(imm >> 4) & 3}];")
            lines.append(f"    ctx->vec[{d}].u32[3] = _b.u32[{(imm >> 6) & 3}];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VRCPPS, Mnemonic.RCPPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s_expr = self.get_vec_src(ins, 1 if ins.op_count >= 2 else 0)
            lines.append("{")
            lines.append(f"    X64Vec _s = {s_expr};")
            lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = 1.0f / _s.f32[_i];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VUNPCKLPS, Mnemonic.UNPCKLPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    ctx->vec[{d}].u32[0] = _a.u32[0]; ctx->vec[{d}].u32[1] = _b.u32[0];")
            lines.append(f"    ctx->vec[{d}].u32[2] = _a.u32[1]; ctx->vec[{d}].u32[3] = _b.u32[1];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VUNPCKHPS, Mnemonic.UNPCKHPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    ctx->vec[{d}].u32[0] = _a.u32[2]; ctx->vec[{d}].u32[1] = _b.u32[2];")
            lines.append(f"    ctx->vec[{d}].u32[2] = _a.u32[3]; ctx->vec[{d}].u32[3] = _b.u32[3];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VMOVLHPS, Mnemonic.MOVLHPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    ctx->vec[{d}].u64[0] = _a.u64[0]; ctx->vec[{d}].u64[1] = _b.u64[0];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VMOVHLPS, Mnemonic.MOVHLPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    ctx->vec[{d}].u64[0] = _b.u64[1]; ctx->vec[{d}].u64[1] = _a.u64[1];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VINSERTPS, Mnemonic.INSERTPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            imm = ins.immediate8
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 4 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 4 else 1)
            src_idx = (imm >> 6) & 3
            dst_idx = (imm >> 4) & 3
            zmask = imm & 0xf
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    _a.u32[{dst_idx}] = _b.u32[{src_idx}];")
            for _zi in range(4):
                if (zmask >> _zi) & 1:
                    lines.append(f"    _a.u32[{_zi}] = 0;")
            lines.append(f"    ctx->vec[{d}] = _a;")
            lines.append("}")
            return lines

        if m in (Mnemonic.VROUNDPS, Mnemonic.ROUNDPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            imm = ins.immediate8
            s_expr = self.get_vec_src(ins, 1)
            lines.append("{")
            lines.append(f"    X64Vec _s = {s_expr};")
            mode = imm & 3
            if mode == 1:
                lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = floorf(_s.f32[_i]);")
            elif mode == 2:
                lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = ceilf(_s.f32[_i]);")
            elif mode == 3:
                lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = truncf(_s.f32[_i]);")
            else:
                lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = roundf(_s.f32[_i]);")
            lines.append("}")
            return lines

        # Conversions and float compare
        if m in (Mnemonic.VCVTSI2SS, Mnemonic.CVTSI2SS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s_idx = 2 if ins.op_count == 3 else 1
            if ins.op_count == 3:
                s1_idx = self.get_vec_idx(ins.op1_register)
                lines.append(f"ctx->vec[{d}] = ctx->vec[{s1_idx}];")
            if ins.op_kind(s_idx) == OpKind.REGISTER:
                reg = ins.op_register(s_idx)
                w = 64 if reg in GPR_64 else 32
                val = f"(float)(int{w}_t){self.get_reg_expr(reg, w)}"
            else:
                addr = self.mem_addr_expr(ins, s_idx)
                val = f"(float)(*(const int32_t*)({addr}))"
            lines.append(f"ctx->vec[{d}].f32[0] = {val};")
            return lines

        if m in (Mnemonic.VCVTTSS2SI, Mnemonic.CVTTSS2SI):
            self.supported_hist[m] += 1
            d_reg = ins.op0_register
            w = 64 if d_reg in GPR_64 else 32
            s_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f32[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 1)})"
            lines.append(self.set_reg_expr(d_reg, f"(int{w}_t)({s_val})", w))
            return lines

        if m in (Mnemonic.VCVTTSD2SI, Mnemonic.CVTTSD2SI):
            self.supported_hist[m] += 1
            d_reg = ins.op0_register
            w = 64 if d_reg in GPR_64 else 32
            s_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f64[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const double*)({self.mem_addr_expr(ins, 1)})"
            lines.append(self.set_reg_expr(d_reg, f"(int{w}_t)({s_val})", w))
            return lines

        if m in (Mnemonic.VCVTSS2SD, Mnemonic.CVTSS2SD):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            last_op = ins.op_count - 1
            s_val = f"ctx->vec[{self.get_vec_idx(ins.op_register(last_op))}].f32[0]" if ins.op_kind(last_op) == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, last_op)})"
            lines.append(f"ctx->vec[{d}].f64[0] = (double)({s_val});")
            return lines

        if m in (Mnemonic.VCVTSD2SS, Mnemonic.CVTSD2SS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            last_op = ins.op_count - 1
            s_val = f"ctx->vec[{self.get_vec_idx(ins.op_register(last_op))}].f64[0]" if ins.op_kind(last_op) == OpKind.REGISTER else f"*(const double*)({self.mem_addr_expr(ins, last_op)})"
            lines.append(f"ctx->vec[{d}].f32[0] = (float)({s_val});")
            return lines

        if m in (Mnemonic.VUCOMISS, Mnemonic.UCOMISS):
            self.supported_hist[m] += 1
            s1_val = f"ctx->vec[{self.get_vec_idx(ins.op0_register)}].f32[0]"
            s2_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f32[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const float*)({self.mem_addr_expr(ins, 1)})"
            lines.append("{")
            lines.append(f"    float _s1 = {s1_val}; float _s2 = {s2_val};")
            lines.append("    ctx->of = 0; ctx->af = 0;")
            lines.append("    if (_s1 > _s2) { ctx->zf = 0; ctx->pf = 0; ctx->cf = 0; }")
            lines.append("    else if (_s1 < _s2) { ctx->zf = 0; ctx->pf = 0; ctx->cf = 1; }")
            lines.append("    else { ctx->zf = 1; ctx->pf = 0; ctx->cf = 0; }")
            lines.append("}")
            return lines

        if m in (Mnemonic.VUCOMISD, Mnemonic.UCOMISD):
            self.supported_hist[m] += 1
            s1_val = f"ctx->vec[{self.get_vec_idx(ins.op0_register)}].f64[0]"
            s2_val = f"ctx->vec[{self.get_vec_idx(ins.op1_register)}].f64[0]" if ins.op1_kind == OpKind.REGISTER else f"*(const double*)({self.mem_addr_expr(ins, 1)})"
            lines.append("{")
            lines.append(f"    double _s1 = {s1_val}; double _s2 = {s2_val};")
            lines.append("    ctx->of = 0; ctx->af = 0;")
            lines.append("    if (_s1 > _s2) { ctx->zf = 0; ctx->pf = 0; ctx->cf = 0; }")
            lines.append("    else if (_s1 < _s2) { ctx->zf = 0; ctx->pf = 0; ctx->cf = 1; }")
            lines.append("    else { ctx->zf = 1; ctx->pf = 0; ctx->cf = 0; }")
            lines.append("}")
            return lines

        if m in (Mnemonic.INT, Mnemonic.INT1, Mnemonic.INT3):
            self.supported_hist[m] += 1
            return ["/* debug break / int */"]

        # Byte/Dword vector operations & bit manipulation
        if m in (Mnemonic.PADDB, Mnemonic.VPADDB, Mnemonic.PADDD, Mnemonic.VPADDD):
            self.supported_hist[m] += 1
            is_dword = 'D' in m_name(m)
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            if is_dword:
                lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].u32[_i] = _a.u32[_i] + _b.u32[_i];")
            else:
                lines.append(f"    for (int _i = 0; _i < 16; _i++) ctx->vec[{d}].u8[_i] = _a.u8[_i] + _b.u8[_i];")
            lines.append("}")
            return lines

        if m in (Mnemonic.VEXTRACTPS, Mnemonic.EXTRACTPS):
            self.supported_hist[m] += 1
            s_idx = self.get_vec_idx(ins.op1_register)
            imm = ins.immediate8
            if ins.op0_kind == OpKind.REGISTER:
                lines.append(self.set_reg_expr(ins.op0_register, f"ctx->vec[{s_idx}].u32[{imm & 3}]", 32))
            elif ins.op0_kind == OpKind.MEMORY:
                addr = self.mem_addr_expr(ins, 0)
                lines.append(f"*(uint32_t*)({addr}) = ctx->vec[{s_idx}].u32[{imm & 3}];")
            return lines

        if m in (Mnemonic.PCMPGTB, Mnemonic.VPCMPGTB):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 3 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 3 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            lines.append(f"    for (int _i = 0; _i < 16; _i++) ctx->vec[{d}].u8[_i] = (_a.s8[_i] > _b.s8[_i]) ? 0xff : 0x00;")
            lines.append("}")
            return lines

        if m in (Mnemonic.PBLENDVB, Mnemonic.VPBLENDVB):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s1_expr = self.get_vec_src(ins, 1)
            s2_expr = self.get_vec_src(ins, 2)
            mask_expr = self.get_vec_src(ins, 3) if ins.op_count == 4 else "ctx->vec[0]"
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr}; X64Vec _m = {mask_expr};")
            lines.append(f"    for (int _i = 0; _i < 16; _i++) ctx->vec[{d}].u8[_i] = (_m.u8[_i] & 0x80) ? _b.u8[_i] : _a.u8[_i];")
            lines.append("}")
            return lines

        if m == Mnemonic.BEXTR:
            self.supported_hist[m] += 1
            d = ins.op0_register
            w = 64 if d in GPR_64 else 32
            s_val = self.get_reg_expr(ins.op1_register, w) if ins.op1_kind == OpKind.REGISTER else f"*(const uint{w}_t*)({self.mem_addr_expr(ins, 1)})"
            p_val = self.get_reg_expr(ins.op2_register, w) if ins.op2_kind == OpKind.REGISTER else f"*(const uint{w}_t*)({self.mem_addr_expr(ins, 2)})"
            lines.append("{")
            lines.append(f"    uint64_t _s = {s_val}; uint64_t _p = {p_val};")
            lines.append("    uint32_t _start = _p & 0xff; uint32_t _len = (_p >> 8) & 0xff;")
            lines.append(f"    uint64_t _mask = (_len >= {w}) ? ~0ULL : ((1ULL << _len) - 1);")
            lines.append(f"    uint64_t _res = (_start >= {w}) ? 0 : ((_s >> _start) & _mask);")
            lines.append(f"    {self.set_reg_expr(d, '_res', w)}")
            lines.append("    ctx->zf = (_res == 0); ctx->cf = 0; ctx->of = 0;")
            lines.append("}")
            return lines

        if m in (Mnemonic.BLSR, Mnemonic.BLSI, Mnemonic.BLSMSK):
            self.supported_hist[m] += 1
            d = ins.op0_register
            w = 64 if d in GPR_64 else 32
            s_val = self.get_reg_expr(ins.op1_register, w) if ins.op1_kind == OpKind.REGISTER else f"*(const uint{w}_t*)({self.mem_addr_expr(ins, 1)})"
            lines.append("{")
            lines.append(f"    uint64_t _s = {s_val};")
            if m == Mnemonic.BLSR:
                lines.append("    uint64_t _res = _s & (_s - 1);")
                lines.append(f"    {self.set_reg_expr(d, '_res', w)}")
                lines.append(f"    ctx->cf = (_s == 0); ctx->zf = ((_res & ((1ULL << {w}) - 1)) == 0); ctx->sf = (_res >> ({w}-1)) & 1; ctx->of = 0;")
            elif m == Mnemonic.BLSI:
                lines.append("    uint64_t _res = (-_s) & _s;")
                lines.append(f"    {self.set_reg_expr(d, '_res', w)}")
                lines.append(f"    ctx->cf = (_s != 0); ctx->zf = ((_res & ((1ULL << {w}) - 1)) == 0); ctx->sf = (_res >> ({w}-1)) & 1; ctx->of = 0;")
            elif m == Mnemonic.BLSMSK:
                lines.append("    uint64_t _res = (_s - 1) ^ _s;")
                lines.append(f"    {self.set_reg_expr(d, '_res', w)}")
                lines.append(f"    ctx->cf = (_s == 0); ctx->zf = 0; ctx->sf = (_res >> ({w}-1)) & 1; ctx->of = 0;")
            lines.append("}")
            return lines

        # Scalar integer unsigned divide and multiply
        # MUL / DIV / IDIV on AL/AX/EAX/RAX (with AH/DX/EDX/RDX), any operand width
        if m in (Mnemonic.MUL, Mnemonic.DIV, Mnemonic.IDIV):
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            src = self.operand_expr(ins, 0, w)
            lines.append("{")
            if m == Mnemonic.MUL:
                if w == 64:
                    lines.append(f"    unsigned __int128 p = (unsigned __int128)ctx->rax * (uint64_t)({src});")
                    lines.append("    ctx->rax = (uint64_t)p; ctx->rdx = (uint64_t)(p >> 64); ctx->cf = ctx->of = ctx->rdx != 0;")
                else:
                    lines.append(f"    uint64_t p = (uint64_t)(uint{w}_t)ctx->rax * (uint{w}_t)({src});")
                    if w == 8:
                        lines.append("    ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint16_t)p;")
                    elif w == 16:
                        lines.append("    ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint16_t)p; ctx->rdx = (ctx->rdx & ~0xFFFFULL) | (uint16_t)(p >> 16);")
                    else:
                        lines.append("    ctx->rax = (uint32_t)p; ctx->rdx = (uint32_t)(p >> 32);")
                    lines.append(f"    ctx->cf = ctx->of = (p >> {w}) != 0;")
            else:
                signed = m == Mnemonic.IDIV
                t = 'int' if signed else 'uint'
                lines.append(f"    {t}{w}_t d = ({t}{w}_t)({src});")
                lines.append("    if (d != 0) {")
                if w == 64:
                    wide = '__int128' if signed else 'unsigned __int128'
                    lines.append(f"        {wide} n = (({wide})(int64_t)ctx->rdx << 64) | ctx->rax;" if signed else
                                 f"        {wide} n = (({wide})ctx->rdx << 64) | ctx->rax;")
                    lines.append("        ctx->rax = (uint64_t)(n / d); ctx->rdx = (uint64_t)(n % d);")
                else:
                    wide = 'int64_t' if signed else 'uint64_t'
                    if w == 8:
                        lines.append(f"        {wide} n = ({t}16_t)ctx->rax;")
                        lines.append("        ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint8_t)(n / d) | ((uint64_t)(uint8_t)(n % d) << 8);")
                    elif w == 16:
                        lines.append(f"        {wide} n = ({t}32_t)(((uint32_t)(uint16_t)ctx->rdx << 16) | (uint16_t)ctx->rax);")
                        lines.append("        ctx->rax = (ctx->rax & ~0xFFFFULL) | (uint16_t)(n / d); ctx->rdx = (ctx->rdx & ~0xFFFFULL) | (uint16_t)(n % d);")
                    else:
                        lines.append(f"        {wide} n = ({t}64_t)(((uint64_t)(uint32_t)ctx->rdx << 32) | (uint32_t)ctx->rax);")
                        lines.append("        ctx->rax = (uint32_t)(n / d); ctx->rdx = (uint32_t)(n % d);")
                lines.append("    }")
            lines.append("}")
            return lines

        # RCL / RCR: rotate through carry, one bit at a time (counts are tiny in practice)
        if m in (Mnemonic.RCL, Mnemonic.RCR):
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            val = self.operand_expr(ins, 0, w)
            count_expr = f"0x{ins.immediate(1):x}U" if ins.op1_kind in IMMEDIATE_KINDS else "((uint8_t)ctx->rcx)"
            lines.append("{")
            lines.append(f"    uint{w}_t v = (uint{w}_t)({val}); uint8_t cf = ctx->cf;")
            lines.append(f"    uint8_t cnt = (({count_expr}) & {63 if w == 64 else 31}) % {w + 1};")
            lines.append("    for (uint8_t i = 0; i < cnt; i++) {")
            if m == Mnemonic.RCL:
                lines.append(f"        uint8_t out = (v >> {w - 1}) & 1; v = (uint{w}_t)((v << 1) | cf); cf = out;")
            else:
                lines.append(f"        uint8_t out = v & 1; v = (uint{w}_t)((v >> 1) | ((uint{w}_t)cf << {w - 1})); cf = out;")
            lines.append("    }")
            lines.append("    ctx->cf = cf;")
            lines.append("    " + self.store_operand(ins, 0, w, "v"))
            lines.append("}")
            return lines

        if m in (Mnemonic.MOVSB, Mnemonic.MOVSW, Mnemonic.MOVSD, Mnemonic.MOVSQ):
            # String move (MOVSD here has no vector operands, see the SSE form above)
            self.supported_hist[m] += 1
            scale = {Mnemonic.MOVSB: 1, Mnemonic.MOVSW: 2, Mnemonic.MOVSD: 4, Mnemonic.MOVSQ: 8}[m]
            if not ins.has_rep_prefix:
                return [
                    f"memcpy((void*)ctx->rdi, (const void*)ctx->rsi, {scale});",
                    f"if (!ctx->df) {{ ctx->rdi += {scale}; ctx->rsi += {scale}; }} else {{ ctx->rdi -= {scale}; ctx->rsi -= {scale}; }}",
                ]
            # Forward copies that do not overlap destructively are one memmove; the rest repeat
            # element by element exactly like the hardware (pattern fills, DF=1)
            return [
                "if (ctx->rcx > 0) {",
                f"    uint64_t n = ctx->rcx * {scale};",
                "    if (!ctx->df && (ctx->rdi <= ctx->rsi || ctx->rdi >= ctx->rsi + n)) {",
                "        memmove((void*)ctx->rdi, (const void*)ctx->rsi, n);",
                "        ctx->rdi += n; ctx->rsi += n;",
                "    } else {",
                f"        int64_t step = ctx->df ? -{scale} : {scale};",
                "        for (uint64_t k = 0; k < ctx->rcx; k++) {",
                f"            memcpy((void*)ctx->rdi, (const void*)ctx->rsi, {scale});",
                "            ctx->rdi += step; ctx->rsi += step;",
                "        }",
                "    }",
                "    ctx->rcx = 0;",
                "}"
            ]
        if m == Mnemonic.STOSB and ins.has_rep_prefix:
            self.supported_hist[m] += 1
            return [
                "if (ctx->rcx > 0) {",
                "    memset((void*)ctx->rdi, (uint8_t)ctx->rax, ctx->rcx);",
                "    if (!ctx->df) { ctx->rdi += ctx->rcx; }",
                "    else { ctx->rdi -= ctx->rcx; }",
                "    ctx->rcx = 0;",
                "}"
            ]
        if m in (Mnemonic.STOSD, Mnemonic.STOSQ) and ins.has_rep_prefix:
            self.supported_hist[m] += 1
            w = 8 if m == Mnemonic.STOSQ else 4
            t = "uint64_t" if m == Mnemonic.STOSQ else "uint32_t"
            return [
                "while (ctx->rcx > 0) {",
                f"    *({t}*)ctx->rdi = ({t})ctx->rax;",
                f"    if (!ctx->df) {{ ctx->rdi += {w}; }} else {{ ctx->rdi -= {w}; }}",
                "    ctx->rcx--;",
                "}"
            ]

        # Bit Manipulation: POPCNT, LZCNT, TZCNT, ANDN
        if m in (Mnemonic.POPCNT, Mnemonic.LZCNT, Mnemonic.TZCNT):
            # Operand width follows the destination register (32-bit forms are the common case)
            self.supported_hist[m] += 1
            dst = ins.op0_register
            bits = 64 if dst in GPR_64 else 32 if dst in GPR_32 else 16
            ctype = {64: 'uint64_t', 32: 'uint32_t', 16: 'uint16_t'}[bits]
            src = self.get_reg_expr(ins.op1_register) if ins.op1_kind == OpKind.REGISTER else f"*({ctype}*)({self.mem_addr_expr(ins, 1)})"
            if m == Mnemonic.POPCNT:
                expr = "(uint64_t)__builtin_popcountll(s)"
                flags = "ctx->zf = (s == 0); ctx->cf = 0; ctx->of = 0; ctx->sf = 0; ctx->pf = 0;"
            elif m == Mnemonic.LZCNT:
                expr = f"(s == 0) ? {bits} : (uint64_t)(__builtin_clzll(s) - {64 - bits})"
                flags = "ctx->cf = (s == 0); ctx->zf = (r == 0);"
            else:
                expr = f"(s == 0) ? {bits} : (uint64_t)__builtin_ctzll(s)"
                flags = "ctx->cf = (s == 0); ctx->zf = (r == 0);"
            lines.append("{\n")
            lines.append(f"    uint64_t s = ({ctype})({src});\n")
            lines.append(f"    uint64_t r = {expr};\n")
            lines.append(f"    {self.set_reg_expr(dst, 'r')}\n")
            lines.append(f"    {flags}\n")
            lines.append("}\n")
            return lines

        if m == Mnemonic.ANDN:
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            s1 = self.get_reg_expr(ins.op1_register)
            s2 = self.operand_expr(ins, 2, w)
            lines.append("{")
            lines.append(f"    uint{w}_t res = (uint{w}_t)(~(uint{w}_t)({s1}) & (uint{w}_t)({s2}));")
            lines.append(f"    {self.set_reg_expr(ins.op0_register, 'res', w)}")
            lines.append(f"    ctx->zf = res == 0; ctx->sf = (res >> {w - 1}) & 1; ctx->cf = 0; ctx->of = 0;")
            lines.append("}")
            return lines
        if m == Mnemonic.MFENCE:
            self.supported_hist[m] += 1
            return ["__sync_synchronize();"]

        if m in (Mnemonic.VRSQRTPS, Mnemonic.RSQRTPS):
            self.supported_hist[m] += 1
            d = self.get_vec_idx(ins.op0_register)
            s_expr = self.get_vec_src(ins, 1 if ins.op_count >= 2 else 0)
            lines.append("{")
            lines.append(f"    X64Vec _s = {s_expr};")
            lines.append(f"    for (int _i = 0; _i < 4; _i++) ctx->vec[{d}].f32[_i] = 1.0f / sqrtf(_s.f32[_i]);")
            lines.append("}")
            return lines

        if m in (Mnemonic.VCMPPS, Mnemonic.CMPPS, Mnemonic.VCMPSS, Mnemonic.CMPSS):
            self.supported_hist[m] += 1
            is_scalar = 'SS' in m_name(m)
            d = self.get_vec_idx(ins.op0_register)
            imm = ins.immediate8
            s1_expr = self.get_vec_src(ins, 1) if ins.op_count == 4 else f"ctx->vec[{d}]"
            s2_expr = self.get_vec_src(ins, 2 if ins.op_count == 4 else 1)
            lines.append("{")
            lines.append(f"    X64Vec _a = {s1_expr}; X64Vec _b = {s2_expr};")
            limit = 1 if is_scalar else 4
            if is_scalar and ins.op_count == 4:
                lines.append(f"    ctx->vec[{d}] = _a;")
            lines.append(f"    for (int _i = 0; _i < {limit}; _i++) {{")
            lines.append(f"        bool _c = false; float _x = _a.f32[_i]; float _y = _b.f32[_i];")
            lines.append("        switch (" + str(imm & 7) + ") {")
            lines.append("            case 0: _c = (_x == _y); break;")
            lines.append("            case 1: _c = (_x < _y); break;")
            lines.append("            case 2: _c = (_x <= _y); break;")
            lines.append("            case 3: _c = isnan(_x) || isnan(_y); break;")
            lines.append("            case 4: _c = (_x != _y); break;")
            lines.append("            case 5: _c = !(_x < _y); break;")
            lines.append("            case 6: _c = !(_x <= _y); break;")
            lines.append("            case 7: _c = !isnan(_x) && !isnan(_y); break;")
            lines.append("        }")
            lines.append(f"        ctx->vec[{d}].u32[_i] = _c ? 0xFFFFFFFFU : 0;")
            lines.append("    }")
            lines.append("}")
            return lines

        if m == Mnemonic.XADD:
            # Flags as ADD. Memory form is a real atomic fetch-add.
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            src_reg = ins.op1_register
            lines.append("{")
            lines.append(f"    uint{w}_t b = (uint{w}_t){self.get_reg_expr(src_reg)};")
            if ins.op0_kind == OpKind.MEMORY:
                lines.append(f"    uint{w}_t *p = (uint{w}_t*)({self.mem_addr_expr(ins, 0)}); uint{w}_t a;")
                lines.append(f"    if (((uintptr_t)p & {w // 8 - 1}) == 0) a = __atomic_fetch_add(p, b, __ATOMIC_SEQ_CST);")
                lines.append(f"    else {{ a = *p; *p = (uint{w}_t)(a + b); }}")
                lines.append("    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */")
                lines.append(f"    uint{w}_t res = (uint{w}_t)(a + b);")
            else:
                d = ins.op0_register
                lines.append(f"    uint{w}_t a = (uint{w}_t){self.get_reg_expr(d)};")
                lines.append(f"    uint{w}_t res = (uint{w}_t)(a + b);")
                lines.append(f"    {self.set_reg_expr(d, 'res', w)}")
            for f_line in set_flags_add("res", "a", "b", w):
                lines.append(f"    {f_line}")
            lines.append(f"    {self.set_reg_expr(src_reg, 'a', w)}")
            lines.append("}")
            return lines
        if m == Mnemonic.STI:
            self.supported_hist[m] += 1
            return ["/* sti */"]

        if m == Mnemonic.BT:
            self.supported_hist[m] += 1
            w = 64 if ins.op0_register in GPR_64 else 32
            base_val = self.get_reg_expr(ins.op0_register, w) if ins.op0_kind == OpKind.REGISTER else f"*(const uint{w}_t*)({self.mem_addr_expr(ins, 0)})"
            bit_val = self.get_reg_expr(ins.op1_register, w) if ins.op1_kind == OpKind.REGISTER else str(ins.immediate8)
            lines.append(f"ctx->cf = (({base_val} >> ({bit_val} & {w - 1})) & 1);")
            return lines

        if m == Mnemonic.SBB:
            self.supported_hist[m] += 1
            d = ins.op0_register
            w = 64 if d in GPR_64 else (32 if d in GPR_32 else 16)
            s_val = self.get_reg_expr(ins.op1_register, w) if ins.op1_kind == OpKind.REGISTER else (str(ins.immediate32) if ins.op1_kind in IMMEDIATE_KINDS else f"*(const uint{w}_t*)({self.mem_addr_expr(ins, 1)})")
            lines.append("{")
            lines.append(f"    uint{w}_t _a = {self.get_reg_expr(d, w)}; uint{w}_t _b = {s_val}; uint8_t _c = ctx->cf;")
            lines.append(f"    uint{w}_t _res = _a - _b - _c;")
            lines.append(f"    {self.set_reg_expr(d, '_res', w)}")
            lines.append(f"    ctx->cf = (_a < (_b + _c)) || (_c && (_b == (uint{w}_t)~0ULL));")
            lines.append(f"    ctx->zf = (_res == 0); ctx->sf = (_res >> {w - 1}) & 1;")
            lines.append("}")
            return lines

        if m == Mnemonic.XCHG:
            self.supported_hist[m] += 1
            if ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                r1 = ins.op0_register
                r2 = ins.op1_register
                w = 64 if r1 in GPR_64 else 32
                lines.append("{")
                lines.append(f"    uint{w}_t _tmp = {self.get_reg_expr(r1, w)};")
                lines.append(f"    {self.set_reg_expr(r1, self.get_reg_expr(r2, w), w)}")
                lines.append(f"    {self.set_reg_expr(r2, '_tmp', w)}")
                lines.append("}")
            elif ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.MEMORY:
                r = ins.op0_register
                width = 64 if r in GPR_64 else 32
                mem_addr = self.mem_addr_expr(ins, 1)
                lines.append("{")
                lines.append(f"    uint{width}_t *_mptr = (uint{width}_t*)({mem_addr});")
                # XCHG with memory is always locked
                lines.append(f"    uint{width}_t _val = (uint{width}_t){self.get_reg_expr(r, width)}, _tmp;")
                lines.append(f"    if (((uintptr_t)_mptr & {width // 8 - 1}) == 0) _tmp = __atomic_exchange_n(_mptr, _val, __ATOMIC_SEQ_CST);")
                lines.append(f"    else {{ _tmp = *_mptr; *_mptr = _val; }}")
                lines.append("    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */")
                lines.append(f"    {self.set_reg_expr(r, '_tmp', width)}")
                lines.append("}")
            elif ins.op0_kind == OpKind.MEMORY and ins.op1_kind == OpKind.REGISTER:
                r = ins.op1_register
                width = 64 if r in GPR_64 else 32
                mem_addr = self.mem_addr_expr(ins, 0)
                lines.append("{")
                lines.append(f"    uint{width}_t *_mptr = (uint{width}_t*)({mem_addr});")
                # XCHG with memory is always locked
                lines.append(f"    uint{width}_t _val = (uint{width}_t){self.get_reg_expr(r, width)}, _tmp;")
                lines.append(f"    if (((uintptr_t)_mptr & {width // 8 - 1}) == 0) _tmp = __atomic_exchange_n(_mptr, _val, __ATOMIC_SEQ_CST);")
                lines.append(f"    else {{ _tmp = *_mptr; *_mptr = _val; }}")
                lines.append("    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */")
                lines.append(f"    {self.set_reg_expr(r, '_tmp', width)}")
                lines.append("}")
            return lines

        if m == Mnemonic.CMPXCHG:
            # Flags as CMP accumulator, dest. Memory form is a real atomic CAS.
            self.supported_hist[m] += 1
            w = self.operand_width(ins, 0)
            acc = {64: Register.RAX, 32: Register.EAX, 16: Register.AX, 8: Register.AL}[w]
            src = self.get_reg_expr(ins.op1_register)
            lines.append("{")
            lines.append(f"    uint{w}_t expected = (uint{w}_t){self.get_reg_expr(acc)};")
            if ins.op0_kind == OpKind.MEMORY:
                lines.append(f"    uint{w}_t *p = (uint{w}_t*)({self.mem_addr_expr(ins, 0)});")
                lines.append(f"    uint{w}_t old = expected;")
                # AArch64 atomics fault on misaligned addresses (x86 allows them): plain CAS there
                lines.append(f"    int ok;")
                lines.append(f"    if (((uintptr_t)p & {w // 8 - 1}) == 0) ok = __atomic_compare_exchange_n(p, &old, (uint{w}_t)({src}), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);")
                lines.append(f"    else {{ old = *p; ok = old == expected; if (ok) *p = (uint{w}_t)({src}); }}")
                lines.append("    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* x86 locked ops are full barriers */")
            else:
                d = ins.op0_register
                lines.append(f"    uint{w}_t old = (uint{w}_t){self.get_reg_expr(d)};")
                lines.append("    int ok = old == expected;")
                lines.append(f"    if (ok) {{ {self.set_reg_expr(d, src, w)} }}")
            lines.append(f"    uint{w}_t res = expected - old;")
            for f_line in set_flags_sub("res", "expected", "old", w):
                lines.append(f"    {f_line}")
            lines.append(f"    if (!ok) {{ {self.set_reg_expr(acc, 'old', w)} }}")
            lines.append("}")
            return lines
        if m == Mnemonic.CMPXCHG16B:
            self.supported_hist[m] += 1
            addr = self.mem_addr_expr(ins, 0)
            return [
                "{",
                f"    uint64_t* _p = (uint64_t*)({addr});",
                "    uint64_t _lo, _hi;",
                "    ctx->zf = x64_cas128(_p, ctx->rax, ctx->rdx, ctx->rbx, ctx->rcx, &_lo, &_hi);",
                "    if (!ctx->zf) { ctx->rax = _lo; ctx->rdx = _hi; }",
                "    __atomic_thread_fence(__ATOMIC_SEQ_CST);",
                "}"
            ]

        if m == Mnemonic.IDIV:
            self.supported_hist[m] += 1
            reg = ins.op0_register if ins.op0_kind == OpKind.REGISTER else None
            w = 64 if reg in GPR_64 else 32
            s_val = self.get_reg_expr(reg, w) if reg else f"*(const int{w}_t*)({self.mem_addr_expr(ins, 0)})"
            if w == 64:
                lines.append("{")
                lines.append(f"    int64_t _d = {s_val};")
                lines.append("    if (_d != 0) {")
                lines.append("        __int128 _num = (((__int128)ctx->rdx) << 64) | ctx->rax;")
                lines.append("        ctx->rax = (uint64_t)(_num / _d);")
                lines.append("        ctx->rdx = (uint64_t)(_num % _d);")
                lines.append("    }")
                lines.append("}")
            elif w == 32:
                lines.append("{")
                lines.append(f"    int32_t _d = (int32_t)({s_val});")
                lines.append("    if (_d != 0) {")
                lines.append("        int64_t _num = (((int64_t)(int32_t)ctx->rdx) << 32) | (uint32_t)ctx->rax;")
                lines.append("        ctx->rax = (uint32_t)(_num / _d);")
                lines.append("        ctx->rdx = (uint32_t)(_num % _d);")
                lines.append("    }")
                lines.append("}")
            return lines

        # Unimplemented fallback
        self.unsupported_hist[m] += 1
        rva = ins.ip - self.base_address
        lines.append(f"x64_unimpl(ctx, 0x{rva:x}ULL, \"{m_name(m)}\");")
        return lines

    def generate_c(self) -> str:
        out = []
        out.append("/* Auto-generated by x64recomp for Nintendo Switch Lite (AArch64) */")
        out.append('#pragma GCC diagnostic ignored "-Wunused-label"')
        out.append('#include "runtime/x64ctx.h"')
        out.append('#include <string.h>')
        out.append('#include <math.h>')
        out.append('')

        # Function forward declarations
        for func_entry in sorted(self.functions.keys()):
            rva = func_entry - self.base_address
            out.append(f"void f_0x{rva:x}(X64Ctx *ctx);")
        out.append('')

        # Function implementations
        for func_entry, ins_list in self.functions.items():
            func_rva = func_entry - self.base_address
            self.current_func_ips = set(ins.ip for ins in ins_list)
            out.append(f"void f_0x{func_rva:x}(X64Ctx *ctx) {{")
            for ins in ins_list:
                rva = ins.ip - self.base_address
                out.append(f"L_0x{rva:x}:")
                translated = self.translate_instruction(ins)
                for line in translated:
                    out.append(f"    {line}")
            out.append("}")
            out.append('')

        # Dispatch Table
        out.append("const X64DispatchEntry g_x64_dispatch_table[] = {")
        for func_entry in sorted(self.functions.keys()):
            rva = func_entry - self.base_address
            out.append(f"    {{ 0x{rva:x}ULL, f_0x{rva:x} }},")
        out.append("};")
        out.append(f"const size_t g_x64_dispatch_count = {len(self.functions)};")
        out.append('')

        return '\n'.join(out)

    def generate_report(self) -> dict:
        total = sum(self.mnemonic_hist.values())
        supp = sum(self.supported_hist.values())
        unsupp = sum(self.unsupported_hist.values())
        pct = (supp / total * 100.0) if total > 0 else 0.0

        return {
            "total_instructions": total,
            "supported_count": supp,
            "unsupported_count": unsupp,
            "coverage_pct": round(pct, 2),
            "function_count": len(self.functions),
            "supported_mnemonics": {m_name(m): c for m, c in self.supported_hist.most_common()},
            "unsupported_mnemonics": {m_name(m): c for m, c in self.unsupported_hist.most_common()},
        }


def parse_elf64(elf_path: Path):
    data = elf_path.read_bytes()
    magic, ei_class, _ = struct.unpack('<4sBB', data[:6])
    if magic != b'\x7fELF' or ei_class != 2:
        raise ValueError(f"{elf_path} is not a 64-bit ELF file")
    e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags, e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack('<HHIQQQIHHHHHH', data[16:64])

    sections = []
    if e_shnum > 0 and 0 <= e_shstrndx < e_shnum:
        for i in range(e_shnum):
            sh = struct.unpack('<IIQQQQIIQQ', data[e_shoff + i*64 : e_shoff + (i+1)*64])
            sections.append(dict(name_idx=sh[0], type=sh[1], flags=sh[2], addr=sh[3], offset=sh[4], size=sh[5], link=sh[6]))

        shstrtab = data[sections[e_shstrndx]['offset'] : sections[e_shstrndx]['offset'] + sections[e_shstrndx]['size']]
        text_sec = None
        symtab_sec = None
        for s in sections:
            name = shstrtab[s['name_idx']:].split(b'\x00')[0].decode('latin1')
            s['name'] = name
            if name == '.text' or (s['flags'] & 4):
                if not text_sec or s['name'] == '.text':
                    text_sec = s
            if s['type'] == 2:
                symtab_sec = s

        if not text_sec:
            raise ValueError("No executable code section found in ELF")

        code_bytes = data[text_sec['offset'] : text_sec['offset'] + text_sec['size']]
        base_address = text_sec['addr']
        entry_points = [e_entry] if e_entry else [base_address]

        if symtab_sec:
            strtab_sec = sections[symtab_sec['link']]
            strtab = data[strtab_sec['offset'] : strtab_sec['offset'] + strtab_sec['size']]
            sym_count = symtab_sec['size'] // 24
            for i in range(sym_count):
                st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack(
                    '<IBBHQQ', data[symtab_sec['offset'] + i*24 : symtab_sec['offset'] + (i+1)*24]
                )
                sym_type = st_info & 0xf
                sym_name = strtab[st_name:].split(b'\x00')[0].decode('latin1')
                if st_value >= base_address and st_value < base_address + text_sec['size']:
                    # STT_FUNC or named functions like test_fib
                    if sym_type == 2 or (sym_type == 0 and sym_name.startswith("test_")):
                        entry_points.append(st_value)
    else:
        # Fallback to Program Headers (e.g. PS4 eboot.elf or stripped binaries)
        text_ph = None
        for i in range(e_phnum):
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack(
                '<IIQQQQQQ', data[e_phoff + i*56 : e_phoff + (i+1)*56]
            )
            # PT_LOAD (1) and executable flag PF_X (1)
            if p_type == 1 and (p_flags & 1):
                text_ph = (p_offset, p_vaddr, p_filesz)
                break
        if not text_ph:
            raise ValueError("No executable LOAD segment found in ELF program headers")

        offset, base_address, size = text_ph
        code_bytes = data[offset : offset + size]
        entry_points = [e_entry] if e_entry else [base_address]

    return code_bytes, base_address, sorted(set(entry_points))


def main():
    parser = argparse.ArgumentParser(description="x86-64 to C Static Recompiler")
    parser.add_argument("--elf", type=Path, help="Input x86-64 ELF executable")
    parser.add_argument("--blob", type=Path, help="Raw code blob")
    parser.add_argument("--base", type=lambda s: int(s, 16), default=0x400000, help="Base virtual address (hex)")
    parser.add_argument("--entry", type=lambda s: int(s, 16), action="append", help="Entry point RVA/address (hex)")
    parser.add_argument("--out", type=Path, help="Output C source file")
    parser.add_argument("--report", action="store_true", help="Print/output JSON report")
    args = parser.parse_args()

    if args.elf:
        if not args.elf.is_file():
            print(f"Error: ELF {args.elf} not found", file=sys.stderr)
            sys.exit(1)
        code, base_addr, entries = parse_elf64(args.elf)
        if args.entry:
            entries = sorted(set(entries + args.entry))
    elif args.blob:
        if not args.blob.is_file():
            print(f"Error: blob {args.blob} not found", file=sys.stderr)
            sys.exit(1)
        code = args.blob.read_bytes()
        base_addr = args.base
        entries = args.entry or [base_addr]
    else:
        print("Error: must specify either --elf or --blob", file=sys.stderr)
        sys.exit(1)

    recomp = X64Recompiler(code, base_addr, entries)
    recomp.decode_all()
    recomp.discover_functions()

    c_code = recomp.generate_c()
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(c_code, encoding="utf-8")
        print(f"Generated C code written to {args.out}")

    rep = recomp.generate_report()
    if args.report:
        print(json.dumps(rep, indent=2))
    else:
        print(f"Decoded {rep['total_instructions']} instructions across {rep['function_count']} functions. "
              f"Coverage: {rep['coverage_pct']}% ({rep['supported_count']}/{rep['total_instructions']})")


if __name__ == "__main__":
    main()
