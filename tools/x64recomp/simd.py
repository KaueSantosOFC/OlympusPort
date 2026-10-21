# SPDX-License-Identifier: GPL-2.0-or-later
"""SSE/AVX translation for the x86-64 -> C recompiler.

Every vector instruction becomes:
    { X64Vec a = <src1>, b = <src2>, r = <seed>; <lane ops on r>; <write r to destination> }

Semantics handled generically:
  * width: 256 bits when an operand is a YMM register (or a 32-byte memory operand), else 128;
  * VEX writes to an XMM register clear bits 255:128, legacy SSE writes keep them;
  * memory operands are loaded/stored with their exact size (iced MemorySize), zero-extended;
  * lane-structured ops (unpack, shuffles, byte shifts, hadd...) repeat per 128-bit lane.

Helpers used by the generated code live in switch/include/x64simd.h.
"""

from iced_x86 import MemorySizeExt, Mnemonic, OpKind, Register

XMM = {getattr(Register, f'XMM{i}'): i for i in range(16)}
YMM = {getattr(Register, f'YMM{i}'): i for i in range(16)}

MNEMONIC_NAME = {getattr(Mnemonic, k): k for k in dir(Mnemonic) if not k.startswith('_')}

ETYPE_BITS = {'f32': 32, 'f64': 64, 'u8': 8, 's8': 8, 'u16': 16, 's16': 16,
              'u32': 32, 's32': 32, 'u64': 64, 's64': 64}


class Op:
    def __init__(self, rc, ins):
        self.rc, self.ins = rc, ins
        self.name = MNEMONIC_NAME.get(ins.mnemonic, '?')
        self.vex = rc_code_name(ins).startswith('VEX_')
        self.ops = [i for i in range(ins.op_count) if ins.op_kind(i) not in IMM_KINDS]
        self.imm = ins.immediate(ins.op_count - 1) if ins.op_count and ins.op_kind(ins.op_count - 1) in IMM_KINDS else 0
        self.width = 128
        for i in self.ops:
            if ins.op_kind(i) == OpKind.REGISTER and ins.op_register(i) in YMM:
                self.width = 256
        self.mem_size = MemorySizeExt.size(ins.memory_size) if any(ins.op_kind(i) == OpKind.MEMORY for i in self.ops) else 0
        if self.mem_size == 32:
            self.width = 256

    def is_mem(self, i):
        return self.ins.op_kind(i) == OpKind.MEMORY

    def reg(self, i):
        return self.ins.op_register(i)

    def vidx(self, i):
        r = self.reg(i)
        return XMM.get(r, YMM.get(r))

    def addr(self, i):
        return self.rc.mem_addr_expr(self.ins, i)

    def src(self, i, nbytes=None):
        """X64Vec expression for operand i (register or memory)."""
        if self.is_mem(i):
            return f"xv_load({self.addr(i)}, {nbytes or self.mem_size or self.width // 8})"
        idx = self.vidx(i)
        if idx is None:
            return None
        return f"ctx->vec[{idx}]"

    def gpr(self, i):
        return self.rc.get_reg_expr(self.reg(i))

    def lanes(self, etype, width=None):
        return (width or self.width) // ETYPE_BITS[etype]

    def write(self, lines, i=None, nbytes=None, zero_upper=None):
        """Emit the store of `r` into operand i (default: destination)."""
        i = self.ops[0] if i is None else i
        if self.is_mem(i):
            lines.append(f"    xv_store({self.addr(i)}, &r, {nbytes or self.mem_size or self.width // 8});")
            return
        idx = self.vidx(i)
        if zero_upper is None:
            zero_upper = self.vex and self.width == 128
        if zero_upper:
            lines.append("    xv_zero_upper(&r);")
        elif self.width == 128 and not self.vex:
            lines.append(f"    r.u64[2] = ctx->vec[{idx}].u64[2]; r.u64[3] = ctx->vec[{idx}].u64[3];")
        lines.append(f"    ctx->vec[{idx}] = r;")

    def binary_srcs(self):
        """(a, b) for dst = a op b: VEX three-operand or legacy dst = dst op src."""
        if len(self.ops) >= 3:
            return self.src(self.ops[1]), self.src(self.ops[2])
        return self.src(self.ops[0]), self.src(self.ops[1])


IMM_KINDS = {getattr(OpKind, k) for k in dir(OpKind) if k.startswith('IMMEDIATE')}

try:
    from iced_x86 import Code
    _CODE_NAME = {getattr(Code, k): k for k in dir(Code) if not k.startswith('_')}
except ImportError:  # pragma: no cover
    _CODE_NAME = {}


def rc_code_name(ins):
    return _CODE_NAME.get(ins.code, '')


def block(op, body, a=None, b=None, seed='zero', write=True, extra=None):
    lines = ["{"]
    decl = []
    if a is not None:
        decl.append(f"X64Vec a = {a};")
    if b is not None:
        decl.append(f"X64Vec b = {b};")
    if seed == 'zero':
        decl.append("X64Vec r; memset(&r, 0, sizeof(r));")
    elif seed:
        decl.append(f"X64Vec r = {seed};")
    lines.append("    " + " ".join(decl))
    lines += ["    " + l for l in body]
    if write:
        op.write(lines)
    if extra:
        lines += ["    " + l for l in extra]
    lines.append("}")
    return lines


def loop(n, stmt):
    return [f"for (int i = 0; i < {n}; i++) {{ {stmt} }}"]


def per_lane(op, fn):
    """fn(base_elem_offset_for_32bit, lane_index) -> list of statements, repeated per 128-bit lane."""
    out = []
    for lane in range(op.width // 128):
        out += fn(lane)
    return out


# ------------------------------------------------------------------------------------------
# Handlers
# ------------------------------------------------------------------------------------------

FBIN = {'ADD': '{a} + {b}', 'SUB': '{a} - {b}', 'MUL': '{a} * {b}', 'DIV': '{a} / {b}',
        'MIN': '({a} < {b}) ? {a} : {b}', 'MAX': '({a} > {b}) ? {a} : {b}'}
BITOP = {'AND': 'a.u64[i] & b.u64[i]', 'OR': 'a.u64[i] | b.u64[i]', 'XOR': 'a.u64[i] ^ b.u64[i]',
         'ANDN': '~a.u64[i] & b.u64[i]'}


def h_fpacked(op):
    base = op.name[1:] if op.name.startswith('V') else op.name
    kind, suffix = base[:-2], base[-2:]
    a, b = op.binary_srcs()
    if kind in BITOP:
        return block(op, loop(op.width // 64, f"r.u64[i] = {BITOP[kind]};"), a, b)
    et = 'f32' if suffix == 'PS' else 'f64'
    expr = FBIN[kind].format(a=f"a.{et}[i]", b=f"b.{et}[i]")
    return block(op, loop(op.lanes(et), f"r.{et}[i] = {expr};"), a, b)


def h_fscalar(op):
    base = op.name[1:] if op.name.startswith('V') else op.name
    kind, suffix = base[:-2], base[-2:]
    et = 'f32' if suffix == 'SS' else 'f64'
    a, b = op.binary_srcs()
    expr = FBIN[kind].format(a=f"a.{et}[0]", b=f"b.{et}[0]")
    return block(op, [f"r.{et}[0] = {expr};"], a, b, seed='a')


def h_sqrt(op):
    et = 'f32' if op.name.endswith(('PS', 'SS')) else 'f64'
    fn = 'sqrtf' if et == 'f32' else 'sqrt'
    if op.name.endswith(('SS', 'SD')):
        a, b = op.binary_srcs()
        return block(op, [f"r.{et}[0] = {fn}(b.{et}[0]);"], a, b, seed='a')
    return block(op, loop(op.lanes(et), f"r.{et}[i] = {fn}(a.{et}[i]);"), op.src(op.ops[1]))


def h_rcp(op):
    expr = '1.0f / sqrtf(a.f32[i])' if 'RSQRT' in op.name else '1.0f / a.f32[i]'
    return block(op, loop(op.lanes('f32'), f"r.f32[i] = {expr};"), op.src(op.ops[1]))


def h_cmp(op):
    a, b = op.binary_srcs()
    if op.name.endswith(('SS', 'SD')):
        et, mask = ('f32', 'u32') if op.name.endswith('SS') else ('f64', 'u64')
        return block(op, [f"r.{mask}[0] = xv_fcmp(a.{et}[0], b.{et}[0], {op.imm}) ? ~0ULL : 0;"], a, b, seed='a')
    et, mask = ('f32', 'u32') if op.name.endswith('PS') else ('f64', 'u64')
    return block(op, loop(op.lanes(et), f"r.{mask}[i] = xv_fcmp(a.{et}[i], b.{et}[i], {op.imm}) ? ~0ULL : 0;"), a, b)


def h_ucomi(op):
    et = 'f32' if op.name.endswith('SS') else 'f64'
    a = op.src(op.ops[0])
    b = op.src(op.ops[1])
    return ["{", f"    X64Vec a = {a}; X64Vec b = {b};", f"    xv_ucomi(ctx, a.{et}[0], b.{et}[0]);", "}"]


def h_mov_full(op):
    d, s = op.ops[0], op.ops[1]
    if op.is_mem(d):
        nbytes = op.width // 8
        return ["{", f"    X64Vec r = {op.src(s)};", f"    xv_store({op.addr(d)}, &r, {nbytes});", "}"]
    return block(op, [], seed=op.src(s, op.width // 8))


def h_movss(op):
    et, n = ('f32', 4) if op.name.endswith('SS') else ('f64', 8)
    d = op.ops[0]
    if op.is_mem(d):
        return ["{", f"    X64Vec r = {op.src(op.ops[1])};", f"    xv_store({op.addr(d)}, &r, {n});", "}"]
    if len(op.ops) == 2:  # load from memory (zero-extends) or legacy reg-reg merge
        if op.is_mem(op.ops[1]):
            return block(op, [], seed=op.src(op.ops[1], n), extra=None)
        return block(op, [f"r.{et}[0] = b.{et}[0];"], b=op.src(op.ops[1]), seed=op.src(d))
    return block(op, [f"r.{et}[0] = b.{et}[0];"], op.src(op.ops[1]), op.src(op.ops[2]), seed='a')


def h_movdq(op):
    """MOVD/MOVQ between GPR/memory and XMM, and MOVQ xmm, xmm."""
    d, s = op.ops[0], op.ops[1]
    n = 8 if op.name.endswith('Q') else 4
    if op.ins.op_kind(d) == OpKind.REGISTER and op.vidx(d) is not None:
        if op.is_mem(s):
            return block(op, [], seed=op.src(s, n), write=True)
        if op.vidx(s) is not None:  # movq xmm, xmm: copy low quadword
            return block(op, ["r.u64[0] = a.u64[0];"], op.src(s))
        return block(op, [f"r.u64[0] = (uint64_t)({'' if n == 8 else '(uint32_t)'}{op.gpr(s)});"])
    # destination is GPR or memory
    if op.is_mem(d):
        return ["{", f"    X64Vec r = {op.src(s)};", f"    xv_store({op.addr(d)}, &r, {n});", "}"]
    val = f"ctx->vec[{op.vidx(s)}].u{n * 8}[0]"
    return [op.rc.set_reg_expr(op.reg(d), val)]


def h_unpck(op):
    """UNPCKL/H PS/PD and PUNPCKL/H BW/WD/DQ/QDQ."""
    base = op.name[1:] if op.name.startswith('V') else op.name
    high = 'UNPCKH' in base
    et = {'PS': 'u32', 'PD': 'u64', 'BW': 'u8', 'WD': 'u16', 'DQ': 'u32', 'QDQ': 'u64'}[
        'QDQ' if base.endswith('QDQ') else base[-2:]]
    n = 128 // ETYPE_BITS[et]
    a, b = op.binary_srcs()

    def lane(l):
        stmts = []
        for i in range(n // 2):
            src = l * n + (n // 2 if high else 0) + i
            stmts.append(f"r.{et}[{l * n + 2 * i}] = a.{et}[{src}]; r.{et}[{l * n + 2 * i + 1}] = b.{et}[{src}];")
        return stmts
    return block(op, per_lane(op, lane), a, b)


def h_shufps(op):
    a, b = op.binary_srcs()
    imm = op.imm
    body = per_lane(op, lambda l: [
        f"r.u32[{l*4+0}] = a.u32[{l*4 + (imm & 3)}]; r.u32[{l*4+1}] = a.u32[{l*4 + ((imm >> 2) & 3)}];",
        f"r.u32[{l*4+2}] = b.u32[{l*4 + ((imm >> 4) & 3)}]; r.u32[{l*4+3}] = b.u32[{l*4 + ((imm >> 6) & 3)}];"])
    return block(op, body, a, b)


def h_shufpd(op):
    a, b = op.binary_srcs()
    imm = op.imm
    body = per_lane(op, lambda l: [
        f"r.u64[{l*2+0}] = a.u64[{l*2 + ((imm >> (l*2)) & 1)}]; r.u64[{l*2+1}] = b.u64[{l*2 + ((imm >> (l*2+1)) & 1)}];"])
    return block(op, body, a, b)


def h_pshufd(op):
    imm = op.imm
    if op.name.endswith('PSHUFD'):
        body = per_lane(op, lambda l: [f"r.u32[{l*4+i}] = a.u32[{l*4 + ((imm >> (2*i)) & 3)}];" for i in range(4)])
    elif op.name.endswith('PSHUFLW'):
        body = per_lane(op, lambda l: [f"r.u16[{l*8+i}] = a.u16[{l*8 + ((imm >> (2*i)) & 3)}];" for i in range(4)]
                        + [f"r.u64[{l*2+1}] = a.u64[{l*2+1}];"])
    else:  # PSHUFHW
        body = per_lane(op, lambda l: [f"r.u64[{l*2}] = a.u64[{l*2}];"]
                        + [f"r.u16[{l*8+4+i}] = a.u16[{l*8 + 4 + ((imm >> (2*i)) & 3)}];" for i in range(4)])
    return block(op, body, op.src(op.ops[1]))


def h_movhl(op):
    a, b = op.binary_srcs()
    if op.name.endswith('MOVHLPS'):
        body = ["r.u64[0] = b.u64[1]; r.u64[1] = a.u64[1];"]
    else:  # MOVLHPS
        body = ["r.u64[0] = a.u64[0]; r.u64[1] = b.u64[0];"]
    return block(op, body, a, b)


def h_movhlps_mem(op):
    """VMOVHPS/VMOVLPS/VMOVHPD/VMOVLPD with a 64-bit memory operand."""
    high = 'MOVH' in op.name
    d = op.ops[0]
    if op.is_mem(d):
        s = op.vidx(op.ops[1])
        return [f"memcpy((void*)(uintptr_t)({op.addr(d)}), &ctx->vec[{s}].u64[{1 if high else 0}], 8);"]
    a, b = op.binary_srcs()
    body = [f"r = a; r.u64[{1 if high else 0}] = b.u64[0];"]
    return block(op, body, a, b)


def h_movdup(op):
    if op.name.endswith('MOVSHDUP'):
        body = loop(op.lanes('u32') // 2, "r.u32[2*i] = a.u32[2*i+1]; r.u32[2*i+1] = a.u32[2*i+1];")
    elif op.name.endswith('MOVSLDUP'):
        body = loop(op.lanes('u32') // 2, "r.u32[2*i] = a.u32[2*i]; r.u32[2*i+1] = a.u32[2*i];")
    else:  # MOVDDUP
        body = loop(op.lanes('u64') // 2, "r.u64[2*i] = a.u64[2*i]; r.u64[2*i+1] = a.u64[2*i];")
    return block(op, body, op.src(op.ops[1]))


def h_insertps(op):
    imm = op.imm
    s_sel = 0 if op.is_mem(op.ops[2]) else (imm >> 6) & 3
    body = [f"r.u32[{(imm >> 4) & 3}] = b.u32[{s_sel}];"]
    body += [f"r.u32[{i}] = 0;" for i in range(4) if imm & (1 << i)]
    return block(op, body, op.src(op.ops[1]), op.src(op.ops[2], 4), seed='a')


def h_extractps(op):
    d, s = op.ops[0], op.ops[1]
    val = f"ctx->vec[{op.vidx(s)}].u32[{op.imm & 3}]"
    if op.is_mem(d):
        return [f"*(uint32_t*)(uintptr_t)({op.addr(d)}) = {val};"]
    return [op.rc.set_reg_expr(op.reg(d), val)]


def h_blend(op):
    a, b = op.src(op.ops[1]), op.src(op.ops[2])
    if op.name.endswith('BLENDVPS'):
        m = op.src(op.ops[3])
        return block(op, ["X64Vec m = " + m + ";"] + loop(op.lanes('u32'), "r.u32[i] = (m.u32[i] >> 31) ? b.u32[i] : a.u32[i];"), a, b)
    if op.name.endswith('BLENDVPD'):
        m = op.src(op.ops[3])
        return block(op, ["X64Vec m = " + m + ";"] + loop(op.lanes('u64'), "r.u64[i] = (m.u64[i] >> 63) ? b.u64[i] : a.u64[i];"), a, b)
    if op.name.endswith('PBLENDVB'):
        m = op.src(op.ops[3])
        return block(op, ["X64Vec m = " + m + ";"] + loop(op.lanes('u8'), "r.u8[i] = (m.u8[i] >> 7) ? b.u8[i] : a.u8[i];"), a, b)
    imm = op.imm  # BLENDPS
    return block(op, [f"r.u32[{i}] = b.u32[{i}];" for i in range(op.lanes('u32')) if imm & (1 << i)], a, b, seed='a')


def h_hadd(op):
    a, b = op.binary_srcs()
    sub = 'HSUB' in op.name
    s = '-' if sub else '+'
    if op.name.endswith('PS'):
        body = per_lane(op, lambda l: [
            f"r.f32[{l*4+0}] = a.f32[{l*4+0}] {s} a.f32[{l*4+1}]; r.f32[{l*4+1}] = a.f32[{l*4+2}] {s} a.f32[{l*4+3}];",
            f"r.f32[{l*4+2}] = b.f32[{l*4+0}] {s} b.f32[{l*4+1}]; r.f32[{l*4+3}] = b.f32[{l*4+2}] {s} b.f32[{l*4+3}];"])
    elif op.name.endswith('PD'):
        body = per_lane(op, lambda l: [f"r.f64[{l*2}] = a.f64[{l*2}] {s} a.f64[{l*2+1}]; r.f64[{l*2+1}] = b.f64[{l*2}] {s} b.f64[{l*2+1}];"])
    else:  # PHADDD
        body = per_lane(op, lambda l: [
            f"r.u32[{l*4+0}] = a.u32[{l*4+0}] + a.u32[{l*4+1}]; r.u32[{l*4+1}] = a.u32[{l*4+2}] + a.u32[{l*4+3}];",
            f"r.u32[{l*4+2}] = b.u32[{l*4+0}] + b.u32[{l*4+1}]; r.u32[{l*4+3}] = b.u32[{l*4+2}] + b.u32[{l*4+3}];"])
    return block(op, body, a, b)


def h_permilpd(op):
    if len(op.ops) == 2:  # immediate form
        imm = op.imm
        body = [f"r.u64[{i}] = a.u64[{(i & ~1) + ((imm >> i) & 1)}];" for i in range(op.lanes('u64'))]
        return block(op, body, op.src(op.ops[1]))
    body = loop(op.lanes('u64'), "r.u64[i] = a.u64[(i & ~1) + ((b.u64[i] >> 1) & 1)];")
    return block(op, body, op.src(op.ops[1]), op.src(op.ops[2]))


def h_broadcastss(op):
    return block(op, loop(op.lanes('u32'), "r.u32[i] = a.u32[0];"), op.src(op.ops[1], 4))


def h_insertf128(op):
    return block(op, [f"r.u64[{2*(op.imm & 1)}] = b.u64[0]; r.u64[{2*(op.imm & 1)+1}] = b.u64[1];"],
                 op.src(op.ops[1]), op.src(op.ops[2], 16), seed='a')


def h_extractf128(op):
    d = op.ops[0]
    s = op.vidx(op.ops[1])
    lane = op.imm & 1
    if op.is_mem(d):
        return [f"memcpy((void*)(uintptr_t)({op.addr(d)}), &ctx->vec[{s}].u64[{2*lane}], 16);"]
    lines = ["{", "    X64Vec r; memset(&r, 0, sizeof(r));",
             f"    r.u64[0] = ctx->vec[{s}].u64[{2*lane}]; r.u64[1] = ctx->vec[{s}].u64[{2*lane+1}];",
             f"    ctx->vec[{op.vidx(d)}] = r;", "}"]
    return lines


def h_cvt(op):
    n = op.name[1:] if op.name.startswith('V') else op.name
    if n == 'CVTDQ2PS':
        return block(op, loop(op.lanes('f32'), "r.f32[i] = (float)a.s32[i];"), op.src(op.ops[1]))
    if n in ('CVTPS2DQ', 'CVTTPS2DQ'):
        t = 1 if n.startswith('CVTT') else 0
        return block(op, loop(op.lanes('s32'), f"r.s32[i] = xv_cvt_f2i32(a.f32[i], {t});"), op.src(op.ops[1]))
    if n == 'CVTPS2PD':
        return block(op, loop(op.lanes('f64'), "r.f64[i] = (double)a.f32[i];"), op.src(op.ops[1], op.width // 16))
    if n in ('CVTSS2SD', 'CVTSD2SS'):
        a, b = op.binary_srcs()
        stmt = "r.f64[0] = (double)b.f32[0];" if n == 'CVTSS2SD' else "r.f32[0] = (float)b.f64[0];"
        return block(op, [stmt], a, b, seed='a')
    if n in ('CVTSI2SS', 'CVTSI2SD'):
        s = op.ops[-1]
        if op.is_mem(s):
            val = f"(*(const {'int64_t' if op.mem_size == 8 else 'int32_t'}*)(uintptr_t)({op.addr(s)}))"
        else:
            val = f"({'(int64_t)' if op.reg(s) in GPR64 else '(int32_t)'}ctx->{GPR_NAME[op.reg(s)]})"
        et = 'f32' if n.endswith('SS') else 'f64'
        cast = 'float' if et == 'f32' else 'double'
        a = op.src(op.ops[1]) if len(op.ops) == 3 else op.src(op.ops[0])
        return block(op, [f"r.{et}[0] = ({cast}){val};"], a, seed='a')
    if n in ('CVTTSS2SI', 'CVTTSD2SI', 'CVTSS2SI', 'CVTSD2SI'):
        t = 1 if n.startswith('CVTT') else 0
        et = 'f32' if 'SS2' in n else 'f64'
        d, s = op.ops[0], op.ops[1]
        src = f"{op.src(s, 4 if et == 'f32' else 8)}.{et}[0]" if op.is_mem(s) else f"ctx->vec[{op.vidx(s)}].{et}[0]"
        fn = 'xv_cvt_f2i64' if op.reg(d) in GPR64 else 'xv_cvt_f2i32'
        return [op.rc.set_reg_expr(op.reg(d), f"{fn}({src}, {t})")]
    return None


def h_round(op):
    if op.name.endswith('SS') or op.name.endswith('SD'):
        et, fn = ('f32', 'xv_roundf') if op.name.endswith('SS') else ('f64', 'xv_round')
        return block(op, [f"r.{et}[0] = {fn}(b.{et}[0], {op.imm});"], op.src(op.ops[1]), op.src(op.ops[2]), seed='a')
    et, fn = ('f32', 'xv_roundf') if op.name.endswith('PS') else ('f64', 'xv_round')
    return block(op, loop(op.lanes(et), f"r.{et}[i] = {fn}(a.{et}[i], {op.imm});"), op.src(op.ops[1]))


def h_movmsk(op):
    s = op.vidx(op.ops[1])
    n = op.lanes('u32') if op.name.endswith('PS') else op.lanes('u64')
    et = 'u32' if op.name.endswith('PS') else 'u64'
    bits = ETYPE_BITS[et] - 1
    expr = " | ".join(f"(((ctx->vec[{s}].{et}[{i}] >> {bits}) & 1) << {i})" for i in range(n))
    return [op.rc.set_reg_expr(op.reg(op.ops[0]), f"(uint32_t)({expr})")]


def h_pmovmskb(op):
    s = op.vidx(op.ops[1])
    return ["{", "    uint32_t m = 0;",
            f"    for (int i = 0; i < {op.width // 8}; i++) m |= (uint32_t)(ctx->vec[{s}].u8[i] >> 7) << i;",
            "    " + op.rc.set_reg_expr(op.reg(op.ops[0]), "m"), "}"]


IBIN = {
    'PADDB': ('u8', '{a} + {b}'), 'PADDW': ('u16', '{a} + {b}'), 'PADDD': ('u32', '{a} + {b}'), 'PADDQ': ('u64', '{a} + {b}'),
    'PSUBB': ('u8', '{a} - {b}'), 'PSUBW': ('u16', '{a} - {b}'), 'PSUBD': ('u32', '{a} - {b}'), 'PSUBQ': ('u64', '{a} - {b}'),
    'PMULLD': ('u32', '{a} * {b}'), 'PMULLW': ('u16', '{a} * {b}'),
    'PAND': ('u64', '{a} & {b}'), 'POR': ('u64', '{a} | {b}'), 'PXOR': ('u64', '{a} ^ {b}'), 'PANDN': ('u64', '~{a} & {b}'),
    'PCMPEQB': ('u8', '({a} == {b}) ? 0xFF : 0'), 'PCMPEQW': ('u16', '({a} == {b}) ? 0xFFFF : 0'),
    'PCMPEQD': ('u32', '({a} == {b}) ? 0xFFFFFFFFu : 0'), 'PCMPEQQ': ('u64', '({a} == {b}) ? ~0ULL : 0'),
    'PCMPGTB': ('s8', '({a} > {b}) ? -1 : 0'), 'PCMPGTW': ('s16', '({a} > {b}) ? -1 : 0'),
    'PCMPGTD': ('s32', '({a} > {b}) ? -1 : 0'), 'PCMPGTQ': ('s64', '({a} > {b}) ? -1 : 0'),
    'PMINSD': ('s32', '({a} < {b}) ? {a} : {b}'), 'PMAXSD': ('s32', '({a} > {b}) ? {a} : {b}'),
    'PMINUD': ('u32', '({a} < {b}) ? {a} : {b}'), 'PMAXUD': ('u32', '({a} > {b}) ? {a} : {b}'),
    'PMINUB': ('u8', '({a} < {b}) ? {a} : {b}'), 'PMAXUB': ('u8', '({a} > {b}) ? {a} : {b}'),
    'PMINSW': ('s16', '({a} < {b}) ? {a} : {b}'), 'PMAXSW': ('s16', '({a} > {b}) ? {a} : {b}'),
    'PAVGB': ('u8', '({a} + {b} + 1) >> 1'),
}


def h_ibin(op):
    base = op.name[1:] if op.name.startswith('V') else op.name
    et, expr = IBIN[base]
    a, b = op.binary_srcs()
    return block(op, loop(op.lanes(et), f"r.{et}[i] = {expr.format(a=f'a.{et}[i]', b=f'b.{et}[i]')};"), a, b)


def h_pmaddwd(op):
    a, b = op.binary_srcs()
    return block(op, loop(op.lanes('s32'), "r.s32[i] = (int32_t)a.s16[2*i] * b.s16[2*i] + (int32_t)a.s16[2*i+1] * b.s16[2*i+1];"), a, b)


def h_pmulhrsw(op):
    a, b = op.binary_srcs()
    return block(op, loop(op.lanes('s16'), "r.s16[i] = (int16_t)((((int32_t)a.s16[i] * b.s16[i]) >> 14) + 1 >> 1);"), a, b)


def h_psignw(op):
    a, b = op.binary_srcs()
    return block(op, loop(op.lanes('s16'), "r.s16[i] = b.s16[i] < 0 ? (int16_t)-a.s16[i] : (b.s16[i] == 0 ? 0 : a.s16[i]);"), a, b)


def h_packssdw(op):
    a, b = op.binary_srcs()
    body = per_lane(op, lambda l: [f"r.s16[{l*8+i}] = xv_sat16(a.s32[{l*4+i}]); r.s16[{l*8+4+i}] = xv_sat16(b.s32[{l*4+i}]);" for i in range(4)])
    return block(op, body, a, b)


def h_shift(op):
    base = op.name[1:] if op.name.startswith('V') else op.name
    kind, et_c = base[:4], base[4]
    et = {'W': 'u16', 'D': 'u32', 'Q': 'u64'}[et_c]
    bits = ETYPE_BITS[et]
    if op.ins.op_kind(op.ins.op_count - 1) in IMM_KINDS:
        a = op.src(op.ops[1]) if len(op.ops) == 2 else op.src(op.ops[0])
        cnt = f"{op.imm}ULL"
        bdecl = None
    else:
        a, bdecl = op.binary_srcs()
        cnt = "b.u64[0]"
    if kind == 'PSRA':
        st = 's' + et[1:]
        stmt = f"r.{st}[i] = ({cnt} >= {bits}) ? (a.{st}[i] >> {bits - 1}) : (a.{st}[i] >> {cnt});"
    else:
        sym = '<<' if kind == 'PSLL' else '>>'
        stmt = f"r.{et}[i] = ({cnt} >= {bits}) ? 0 : (a.{et}[i] {sym} {cnt});"
    return block(op, loop(op.lanes(et), stmt), a, bdecl)


def h_bytes_shift(op):
    left = 'PSLLDQ' in op.name
    n = min(op.imm, 16)
    a = op.src(op.ops[1]) if len(op.ops) == 2 else op.src(op.ops[0])

    def lane(l):
        if left:
            return [f"for (int i = {n}; i < 16; i++) r.u8[{l*16} + i] = a.u8[{l*16} + i - {n}];"]
        return [f"for (int i = 0; i + {n} < 16; i++) r.u8[{l*16} + i] = a.u8[{l*16} + i + {n}];"]
    return block(op, per_lane(op, lane), a)


def h_palignr(op):
    a, b = op.binary_srcs()
    n = op.imm

    def lane(l):
        return [f"for (int i = 0; i < 16; i++) {{ int k = i + {n}; r.u8[{l*16} + i] = k < 16 ? b.u8[{l*16} + k] : (k < 32 ? a.u8[{l*16} + k - 16] : 0); }}"]
    return block(op, per_lane(op, lane), a, b)


def h_pshufb(op):
    a, b = op.binary_srcs()

    def lane(l):
        return [f"for (int i = 0; i < 16; i++) r.u8[{l*16} + i] = (b.u8[{l*16} + i] & 0x80) ? 0 : a.u8[{l*16} + (b.u8[{l*16} + i] & 15)];"]
    return block(op, per_lane(op, lane), a, b)


def h_pmovx(op):
    base = op.name[1:] if op.name.startswith('V') else op.name
    signed = base.startswith('PMOVSX')
    pair = base[-2:]
    src_et = {'B': 'u8', 'W': 'u16', 'D': 'u32'}[pair[0]]
    dst_et = {'W': 'u16', 'D': 'u32', 'Q': 'u64'}[pair[1]]
    if signed:
        src_et, dst_et = 's' + src_et[1:], 's' + dst_et[1:]
    n = op.lanes(dst_et)
    nbytes = n * ETYPE_BITS[src_et] // 8
    return block(op, loop(n, f"r.{dst_et}[i] = a.{src_et}[i];"), op.src(op.ops[1], nbytes))


def h_pinsr(op):
    et = {'B': 'u8', 'W': 'u16', 'D': 'u32', 'Q': 'u64'}[op.name[-1]]
    s = op.ops[2]
    if op.is_mem(s):
        val = f"*(const {'uint' + et[1:]}_t*)(uintptr_t)({op.addr(s)})"
    else:
        val = f"(uint{et[1:]}_t)ctx->{GPR_NAME[op.reg(s)]}"
    lanes = 128 // ETYPE_BITS[et]
    return block(op, [f"r.{et}[{op.imm % lanes}] = {val};"], op.src(op.ops[1]), seed='a')


def h_pextr(op):
    et = {'B': 'u8', 'W': 'u16', 'D': 'u32', 'Q': 'u64'}[op.name[-1]]
    lanes = 128 // ETYPE_BITS[et]
    d = op.ops[0]
    val = f"ctx->vec[{op.vidx(op.ops[1])}].{et}[{op.imm % lanes}]"
    if op.is_mem(d):
        return [f"*({'uint' + et[1:]}_t*)(uintptr_t)({op.addr(d)}) = {val};"]
    return [op.rc.set_reg_expr(op.reg(d), f"(uint64_t){val}")]


def h_mxcsr(op):
    if op.name.endswith('STMXCSR'):
        return [f"*(uint32_t*)(uintptr_t)({op.addr(op.ops[0])}) = 0x1f80;"]
    return ["/* ldmxcsr: rounding/exception modes are not modelled */"]


GPR64 = {getattr(Register, r) for r in ('RAX', 'RCX', 'RDX', 'RBX', 'RSP', 'RBP', 'RSI', 'RDI',
                                         'R8', 'R9', 'R10', 'R11', 'R12', 'R13', 'R14', 'R15')}
GPR_NAME = {}
for _i, _n in enumerate(('rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi',
                         'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15')):
    for _w in (('RAX', 'RCX', 'RDX', 'RBX', 'RSP', 'RBP', 'RSI', 'RDI', 'R8', 'R9', 'R10', 'R11', 'R12', 'R13', 'R14', 'R15'),
               ('EAX', 'ECX', 'EDX', 'EBX', 'ESP', 'EBP', 'ESI', 'EDI', 'R8D', 'R9D', 'R10D', 'R11D', 'R12D', 'R13D', 'R14D', 'R15D')):
        GPR_NAME[getattr(Register, _w[_i])] = _n


HANDLERS = {}


def _reg(fn, *names):
    for n in names:
        for pre in ('', 'V'):
            if hasattr(Mnemonic, pre + n):
                HANDLERS[getattr(Mnemonic, pre + n)] = fn


_reg(h_fpacked, *[k + s for k in ('ADD', 'SUB', 'MUL', 'DIV', 'MIN', 'MAX', 'AND', 'OR', 'XOR', 'ANDN') for s in ('PS', 'PD')])
_reg(h_fscalar, *[k + s for k in ('ADD', 'SUB', 'MUL', 'DIV', 'MIN', 'MAX') for s in ('SS', 'SD')])
_reg(h_sqrt, 'SQRTPS', 'SQRTPD', 'SQRTSS', 'SQRTSD')
_reg(h_rcp, 'RCPPS', 'RSQRTPS')
_reg(h_cmp, 'CMPPS', 'CMPPD', 'CMPSS', 'CMPSD')
_reg(h_ucomi, 'UCOMISS', 'UCOMISD', 'COMISS', 'COMISD')
_reg(h_mov_full, 'MOVAPS', 'MOVUPS', 'MOVAPD', 'MOVUPD', 'MOVDQA', 'MOVDQU')
_reg(h_movss, 'MOVSS', 'MOVSD')
_reg(h_movdq, 'MOVD', 'MOVQ')
_reg(h_unpck, 'UNPCKLPS', 'UNPCKHPS', 'UNPCKLPD', 'UNPCKHPD', 'PUNPCKLBW', 'PUNPCKHBW', 'PUNPCKLWD',
     'PUNPCKHWD', 'PUNPCKLDQ', 'PUNPCKHDQ', 'PUNPCKLQDQ', 'PUNPCKHQDQ')
_reg(h_shufps, 'SHUFPS')
_reg(h_shufpd, 'SHUFPD')
_reg(h_pshufd, 'PSHUFD', 'PSHUFLW', 'PSHUFHW')
_reg(h_movhl, 'MOVHLPS', 'MOVLHPS')
_reg(h_movhlps_mem, 'MOVHPS', 'MOVLPS', 'MOVHPD', 'MOVLPD')
_reg(h_movdup, 'MOVSHDUP', 'MOVSLDUP', 'MOVDDUP')
_reg(h_insertps, 'INSERTPS')
_reg(h_extractps, 'EXTRACTPS')
_reg(h_blend, 'BLENDVPS', 'BLENDVPD', 'PBLENDVB', 'BLENDPS')
_reg(h_hadd, 'HADDPS', 'HSUBPS', 'HADDPD', 'PHADDD')
_reg(h_permilpd, 'PERMILPD')
_reg(h_broadcastss, 'BROADCASTSS')
_reg(h_insertf128, 'INSERTF128')
_reg(h_extractf128, 'EXTRACTF128')
_reg(h_cvt, 'CVTDQ2PS', 'CVTPS2DQ', 'CVTTPS2DQ', 'CVTPS2PD', 'CVTSS2SD', 'CVTSD2SS', 'CVTSI2SS', 'CVTSI2SD',
     'CVTTSS2SI', 'CVTTSD2SI', 'CVTSS2SI', 'CVTSD2SI')
_reg(h_round, 'ROUNDPS', 'ROUNDPD', 'ROUNDSS', 'ROUNDSD')
_reg(h_movmsk, 'MOVMSKPS', 'MOVMSKPD')
_reg(h_pmovmskb, 'PMOVMSKB')
_reg(h_ibin, *IBIN.keys())
_reg(h_pmaddwd, 'PMADDWD')
_reg(h_pmulhrsw, 'PMULHRSW')
_reg(h_psignw, 'PSIGNW')
_reg(h_packssdw, 'PACKSSDW')
_reg(h_shift, 'PSLLW', 'PSLLD', 'PSLLQ', 'PSRLW', 'PSRLD', 'PSRLQ', 'PSRAW', 'PSRAD')
_reg(h_bytes_shift, 'PSLLDQ', 'PSRLDQ')
_reg(h_palignr, 'PALIGNR')
_reg(h_pshufb, 'PSHUFB')
_reg(h_pmovx, 'PMOVZXBW', 'PMOVZXBD', 'PMOVZXBQ', 'PMOVZXWD', 'PMOVZXWQ', 'PMOVZXDQ',
     'PMOVSXBW', 'PMOVSXBD', 'PMOVSXBQ', 'PMOVSXWD', 'PMOVSXWQ', 'PMOVSXDQ')
_reg(h_pinsr, 'PINSRB', 'PINSRW', 'PINSRD', 'PINSRQ')
_reg(h_pextr, 'PEXTRB', 'PEXTRW', 'PEXTRD', 'PEXTRQ')
_reg(h_mxcsr, 'STMXCSR', 'LDMXCSR')


def translate_simd(rc, ins):
    """C lines for a SIMD instruction, or None when this module does not handle it."""
    fn = HANDLERS.get(ins.mnemonic)
    if fn is None:
        return None
    # MOVSD/CMPSD are also string instructions: only the forms with vector registers are SIMD
    if fn is not h_mxcsr and not any(ins.op_kind(i) == OpKind.REGISTER and (ins.op_register(i) in XMM or ins.op_register(i) in YMM)
               for i in range(ins.op_count)):
        return None
    return fn(Op(rc, ins))
