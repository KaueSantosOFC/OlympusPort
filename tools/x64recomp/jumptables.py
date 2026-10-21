#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Jump table recovery for clang/PS4 switch statements.

Recognizes the PIC relative-offset pattern emitted by the PS4 toolchain:

    cmp   idx, N          ; optional bound check
    ja    default
    lea   tbl, [rip+T]
    movsxd dst, dword [tbl + idx*4]
    add   dst, tbl
    jmp   dst

and returns the list of absolute targets (T + int32 entry).
"""

import struct

from iced_x86 import Decoder, DecoderOptions, FlowControl, Mnemonic, OpKind, Register

MAX_ENTRIES = 512
IMM_KINDS = {getattr(OpKind, k) for k in dir(OpKind) if k.startswith("IMMEDIATE")}


def _full(reg):
    """Map any general-purpose sub-register (64/32/16/8-bit) to its 64-bit parent."""
    return _SUB.get(reg, reg)


_SUB = {}
for _names in (
    ('RAX', 'RCX', 'RDX', 'RBX', 'RSP', 'RBP', 'RSI', 'RDI', 'R8', 'R9', 'R10', 'R11', 'R12', 'R13', 'R14', 'R15'),
    ('EAX', 'ECX', 'EDX', 'EBX', 'ESP', 'EBP', 'ESI', 'EDI', 'R8D', 'R9D', 'R10D', 'R11D', 'R12D', 'R13D', 'R14D', 'R15D'),
    ('AX', 'CX', 'DX', 'BX', 'SP', 'BP', 'SI', 'DI', 'R8W', 'R9W', 'R10W', 'R11W', 'R12W', 'R13W', 'R14W', 'R15W'),
    ('AL', 'CL', 'DL', 'BL', 'SPL', 'BPL', 'SIL', 'DIL', 'R8L', 'R9L', 'R10L', 'R11L', 'R12L', 'R13L', 'R14L', 'R15L'),
):
    for _i, _n in enumerate(_names):
        _SUB[getattr(Register, _n)] = getattr(Register, ('RAX', 'RCX', 'RDX', 'RBX', 'RSP', 'RBP', 'RSI', 'RDI',
                                                         'R8', 'R9', 'R10', 'R11', 'R12', 'R13', 'R14', 'R15')[_i])


def detect(code, prev, jmp, func_lo=None, func_hi=None):
    """prev: function instructions before `jmp` in address order (closest last).

    Returns (targets, index_reg) or None if the pattern is not recognized.
    """
    if jmp.mnemonic != Mnemonic.JMP or jmp.op0_kind != OpKind.REGISTER:
        return None
    dst = _full(jmp.op0_register)
    window = prev[-12:]

    # add dst, tbl
    i = len(window) - 1
    add = None
    while i >= 0:
        ins = window[i]
        if ins.mnemonic == Mnemonic.ADD and ins.op0_kind == OpKind.REGISTER and \
                ins.op1_kind == OpKind.REGISTER and _full(ins.op0_register) == dst:
            add = ins
            break
        i -= 1
    if add is None:
        return None
    tbl_reg = _full(add.op1_register)

    # movsxd dst, [tbl + idx*4]
    load = None
    j = i - 1
    while j >= 0:
        ins = window[j]
        if ins.mnemonic == Mnemonic.MOVSXD and _full(ins.op0_register) == dst and \
                ins.op1_kind == OpKind.MEMORY and _full(ins.memory_base) == tbl_reg and ins.memory_index_scale == 4:
            load = ins
            break
        j -= 1
    if load is None:
        return None
    idx_reg = _full(load.memory_index)

    # lea tbl, [rip+T] (the table base is often hoisted out of loops, so search the whole function;
    # it may also reach tbl through a register copy)
    table = None
    tbl_regs = {tbl_reg}
    for ins in reversed(prev[:len(prev) - len(window) + j]):
        if ins.mnemonic == Mnemonic.MOV and ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER \
                and _full(ins.op0_register) in tbl_regs:
            tbl_regs.add(_full(ins.op1_register))
            continue
        if ins.mnemonic == Mnemonic.LEA and _full(ins.op0_register) in tbl_regs and ins.is_ip_rel_memory_operand:
            table = ins.ip_rel_memory_address
            break
    if table is None:
        return None

    # bound: cmp idx, imm ; ja/jae. The compared register may be a copy of idx (in either order:
    # "mov eax, edx; cmp edx, 8" or "cmp r12d, 4; ...; mov eax, r12d"), and the check may sit in
    # another block of the function, so register copies are collected first.
    before = prev[:len(prev) - len(window) + j]
    aliases = {idx_reg}
    for _ in range(2):
        for ins in before[-24:]:
            if ins.mnemonic == Mnemonic.MOV and ins.op0_kind == OpKind.REGISTER and ins.op1_kind == OpKind.REGISTER:
                d, s_ = _full(ins.op0_register), _full(ins.op1_register)
                if d in aliases or s_ in aliases:
                    aliases |= {d, s_}

    by_ip = {ins.ip: ins for ins in prev}

    def reaches_table(start):
        """Whether execution from `start` falls through to the table load without leaving"""
        ip, steps = start, 0
        while ip != load.ip:
            ins = by_ip.get(ip)
            if ins is None or steps > 64 or ins.flow_control not in (
                    FlowControl.NEXT, FlowControl.CONDITIONAL_BRANCH, FlowControl.CALL):
                return False
            ip, steps = ins.ip + ins.len, steps + 1
        return True

    # "cmp idx, N; ja default" falls through to the table; "cmp idx, N; jbe table_block" jumps to
    # it. A check whose path to the table leaves on the way (another switch's bound on a copy of
    # the index) does not bound this one.
    def bound_at(seq):
        for k in range(len(seq) - 1, 0, -1):
            ins = seq[k]
            if ins.flow_control != FlowControl.CONDITIONAL_BRANCH or \
                    ins.mnemonic not in (Mnemonic.JA, Mnemonic.JAE, Mnemonic.JBE, Mnemonic.JB):
                continue
            cmp = seq[k - 1]
            if not (cmp.mnemonic == Mnemonic.CMP and cmp.op0_kind == OpKind.REGISTER and
                    _full(cmp.op0_register) in aliases and cmp.op1_kind in IMM_KINDS):
                continue
            to_table = ins.near_branch_target if ins.mnemonic in (Mnemonic.JBE, Mnemonic.JB) else ins.ip + ins.len
            if not reaches_table(to_table):
                continue
            imm = cmp.immediate(1) & 0xffffffff
            return imm + 1 if ins.mnemonic in (Mnemonic.JA, Mnemonic.JBE) else imm
        return None

    count = bound_at(before[-16:])
    if count is None:
        count = bound_at(before)
    if count is None or count > MAX_ENTRIES:
        count = MAX_ENTRIES  # unknown bound: the target validation below ends the table

    # Every target must be the start of a real instruction: linear decoding of the function up to
    # the (inline) table gives those boundaries. The table ends at the first entry that is not one,
    # which also trims counts taken from an unrelated bound check.
    starts = _instruction_starts(code, func_lo if func_lo is not None else jmp.ip - 0x1000, table)
    targets = []
    for n in range(min(count, MAX_ENTRIES)):
        off = table + n * 4
        if off + 4 > len(code):
            break
        tgt = table + struct.unpack_from('<i', code, off)[0]
        if tgt not in starts or (func_hi is not None and tgt >= func_hi):
            break
        targets.append(tgt)
    if not targets:
        return None
    return targets, idx_reg


_STARTS_CACHE = {}


def _instruction_starts(code, lo, hi):
    key = (lo, hi)
    if key not in _STARTS_CACHE:
        starts = set()
        dec = Decoder(64, code[lo:hi], ip=lo, options=DecoderOptions.NONE)
        for ins in dec:
            if ins.is_invalid:
                break
            starts.add(ins.ip)
        _STARTS_CACHE[key] = starts
    return _STARTS_CACHE[key]


def decode_one(code, ip):
    dec = Decoder(64, code[ip:ip + 16], ip=ip, options=DecoderOptions.NONE)
    return next(iter(dec), None)
