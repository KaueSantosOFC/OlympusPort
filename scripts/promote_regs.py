#!/usr/bin/env python3
"""Register promotion for the recompiled game code (switch/source/game/game_NNN.c).

The recompiler keeps the x86 registers in X64Ctx (ctx->rax, ctx->vec[3], ctx->zf...). Guest
memory is written through plain pointers, which may alias the context, so GCC reloads and
stores every register around every instruction: a vector multiply was two 32-byte loads, a
memset and a 32-byte store (log 142: one function, 0x1e08c0, was 15.6% of all CPU samples).

Here each function's registers become locals (R_rax, V3, F_zf; IMG for the constant
image_base). Their address is never taken (except in a few memcpy forms, still correct), so GCC
keeps them in registers. The context is written back (only the registers the function writes)
before anything that reads it, and read again after:
  * x64_dispatch(ctx, ...)   calls; the tail form `x64_dispatch(...); return;` is not reloaded
  * x64_unimpl(ctx, ...)
  * X64_SPIN_POINT(ctx)      only in its rare branch (x64_spin_yield switches threads)
  * return, and the end of the function
xv_ucomi(ctx, a, b) becomes XV_UCOMI_L(a, b), which sets the flag locals.

Functions with many calls for their size are left as they are (the spills would cost more).
Usage: promote_regs.py [files...]   (default: every game_NNN.c; files already done are skipped)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* registers promoted (scripts/promote_regs.py) */'

GPRS = ['rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi',
        'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15']
FLAGS = ['cf', 'pf', 'af', 'zf', 'sf', 'of', 'df']
UCOMI_FLAGS = ['of', 'sf', 'zf', 'pf', 'cf']

# Vector registers stay in the context: X64Vec is a 32-byte union, GCC keeps such a local in a
# stack slot anyway (and broadcasts through memory): promoted, 0x1e08c0 had 11% more memory
# operations, not fewer
FIELD_RE = re.compile(r'ctx->(image_base|' + '|'.join(GPRS + FLAGS) + r')\b')
FUNC_RE = re.compile(r'^void (f_0x[0-9a-f]+)\(X64Ctx \*ctx\) \{$', re.M)
TAIL_RE = re.compile(r'x64_dispatch\(ctx, ([^;]*)\); return;')
CALL_RE = re.compile(r'x64_dispatch\(ctx, ')
UNIMPL_RE = re.compile(r'x64_unimpl\(ctx, ')
RETURN_RE = re.compile(r'(?<![A-Za-z0-9_])return;')
SPIN = 'X64_SPIN_POINT(ctx)'
TAIL_RETURN = '__GOW3_TAIL_RETURN__'
UCOMI = 'xv_ucomi(ctx, '

# Vector registers as native 128-bit locals (convert_vectors)
VECTORS = True
# GOW3_VEC_FILES=a-b: vectors only in game_a..game_b (bisecting a bad conversion);
# GOW3_VEC_FUNCS=f_0x..,f_0x..: only in those functions
import os
_vf = os.environ.get('GOW3_VEC_FILES')
VEC_FILES = tuple(int(x) for x in _vf.split('-')) if _vf else None
VEC_FUNCS = set(os.environ['GOW3_VEC_FUNCS'].split(',')) if os.environ.get('GOW3_VEC_FUNCS') else None
CURRENT_FILE = [0]
STATS = {'vec_ok': 0, 'vec_skip': 0}

# Calls per instruction above which a function is left alone
MAX_CALL_DENSITY = 1 / 6


RSQRT4_LOOP = 'for (int i = 0; i < 4; i++) { r[i] = 1.0f / sqrtf(XV_f32(a)[i]); }'
RSQRT4_NEON = 'r = xv_rsqrt4(a);'  # estimate + Newton step (x64simd.h, log 214)
RCP4_LOOP = 'for (int i = 0; i < 4; i++) { r[i] = 1.0f / XV_f32(a)[i]; }'
RCP4_NEON = 'r = xv_rcp4(a);'
# cmpps EQ_OQ / LT_OS / LE_OS: NEON compares (false on NaN, as x86)
CMP4_NEON = [('for (int i = 0; i < 4; i++) { r[i] = xv_fcmp(XV_f32(a)[i], XV_f32(b)[i], 0) ? ~0ULL : 0; }', 'r = (xv_u32)vceqq_f32((float32x4_t)a, (float32x4_t)b);'), ('for (int i = 0; i < 4; i++) { r[i] = xv_fcmp(XV_f32(a)[i], XV_f32(b)[i], 1) ? ~0ULL : 0; }', 'r = (xv_u32)vcltq_f32((float32x4_t)a, (float32x4_t)b);'), ('for (int i = 0; i < 4; i++) { r[i] = xv_fcmp(XV_f32(a)[i], XV_f32(b)[i], 2) ? ~0ULL : 0; }', 'r = (xv_u32)vcleq_f32((float32x4_t)a, (float32x4_t)b);')]
# cvtps2dq / cvttps2dq (x86 out-of-range value kept, x64simd.h) and haddps: NEON (log 212)
CVT4_NEON = [('for (int i = 0; i < 4; i++) { r[i] = xv_cvt_f2i32(XV_f32(a)[i], 0); }', 'r = xv_cvt4_f2i32(a, 0);'), ('for (int i = 0; i < 4; i++) { r[i] = xv_cvt_f2i32(XV_f32(a)[i], 1); }', 'r = xv_cvt4_f2i32(a, 1);')]
HADDPS_RE = re.compile('r\\[0\\] = XV_f32\\(a\\)\\[0\\] \\+ XV_f32\\(a\\)\\[1\\]; r\\[1\\] = XV_f32\\(a\\)\\[2\\] \\+ XV_f32\\(a\\)\\[3\\];\\n\\s*r\\[2\\] = XV_f32\\(b\\)\\[0\\] \\+ XV_f32\\(b\\)\\[1\\]; r\\[3\\] = XV_f32\\(b\\)\\[2\\] \\+ XV_f32\\(b\\)\\[3\\];')
HADDPS_NEON = 'r = (xv_f32)vpaddq_f32((float32x4_t)a, (float32x4_t)b);'

def local_name(field):
    if field.startswith('vec['):
        return 'V' + field[4:-1]
    if field == 'image_base':
        return 'IMG'
    if field in FLAGS:
        return 'F_' + field
    return 'R_' + field


def field_expr(field):
    return 'ctx->' + field


def written(body, name):
    n = re.escape(name)
    assign = r'(?:[+\-*/%&|^]|<<|>>)?=(?!=)'
    member = r'(?:\.[a-z0-9_]+)?(?:\[[^\]]*\])*'
    return bool(re.search(r'\b' + n + member + r'\s*' + assign, body) or
                re.search(r'\b' + n + r'\s*(?:\+\+|--)', body) or
                re.search(r'(?:\+\+|--)\s*' + n + r'\b', body) or
                re.search(r'&\s*' + n + r'\b', body))


def find_matching_paren(text, open_at):
    depth = 0
    for i in range(open_at, len(text)):
        c = text[i]
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return i
    return -1


# --- vector registers -------------------------------------------------------------------------
LANE_TYPES = ['u8', 's8', 'u16', 's16', 'u32', 's32', 'u64', 's64', 'f32', 'f64']
LANE_BYTES = {'u8': 1, 's8': 1, 'u16': 2, 's16': 2, 'u32': 4, 's32': 4, 'u64': 8, 's64': 8, 'f32': 4, 'f64': 8}
LT = '(' + '|'.join(LANE_TYPES) + ')'
UPPER_KEEP_RE = re.compile(r'r\.u64\[2\] = ctx->vec\[\d+\]\.u64\[2\]; r\.u64\[3\] = ctx->vec\[\d+\]\.u64\[3\];')
CTX_LANE_RE = re.compile(r'ctx->vec\[(\d+)\]\.' + LT + r'\[')
CTX_VEC_RE = re.compile(r'ctx->vec\[(\d+)\]')
LOOP_RE = re.compile(r'for \(int i = (\d+); i(?: \+ (\d+))? < (\d+); i\+\+\)')
INDEX_RE = re.compile(r'\.' + LT + r'\[([^\[\]]*(?:\[[^\[\]]*\][^\[\]]*)*)\]')
SIMPLE_INDEX = re.compile(r'^[0-9i+\-*() ]+$')


def fits_128(body):
    """False when the function touches bits above 127 (AVX-256), which the locals do not hold"""
    if '&ctx->vec' in body or re.search(r'xv_(load|store)\([^;]*, 32\)', body):
        return False
    for line in body.split('\n'):
        loop = LOOP_RE.search(line)
        for m in INDEX_RE.finditer(line):
            t, expr = m.group(1), m.group(2).strip()
            if expr.isdigit():
                top = int(expr)
            elif SIMPLE_INDEX.match(expr) and loop and 'i' in expr:
                lo, hi = int(loop.group(1)), int(loop.group(3)) - int(loop.group(2) or 0)
                top = max(eval(expr.replace('i', str(v))) for v in (lo, hi - 1))
            elif expr.startswith('0 + (') and '.u8[' in expr:
                top = 15  # pshufb-style selection inside lane 0 (masked)
            else:
                return False
            if (top + 1) * LANE_BYTES[t] > 16:
                return False
    return True


def convert_block(lines):
    """One `{ X64Vec ... }` block: native vector temporaries. None when it does not fit."""
    decls, rest = [], []
    for line in lines:
        (decls if line.strip().startswith('X64Vec ') else rest).append(line)
    variables = {}  # name -> init expression or None ('zero')
    for line in decls:
        for stmt in [x.strip() for x in line.split(';') if x.strip()]:
            m = re.fullmatch(r'X64Vec (\w+)(?: = (.+))?', stmt)
            if m:
                variables[m.group(1)] = m.group(2)
                continue
            m = re.fullmatch(r'memset\(&(\w+), 0, sizeof\(\1\)\)', stmt)
            if m and m.group(1) in variables:
                variables[m.group(1)] = None
                continue
            return None
    text = '\n'.join(rest)
    types = {}
    for v in variables:
        writes = set(re.findall(r'\b' + v + r'\.' + LT + r'\[[^=;]*?\]\s*(?:[+\-*/%&|^]|<<|>>)?=(?!=)', text))
        if len(writes) > 1:
            return None
        types[v] = writes.pop() if writes else 'u32'
    out = []
    for v, init in variables.items():
        t = types[v]
        if init is None:
            out.append(f'xv_{t} {v} = {{0}};')
            continue
        m = re.fullmatch(r'ctx->vec\[(\d+)\]', init)
        if m:
            src = 'V' + m.group(1)
        elif init.startswith('xv_load('):
            src = 'xv_ld(' + init[len('xv_load('):]
        elif init in variables:
            src = init
        else:
            return None
        out.append(f'xv_{t} {v} = (xv_{t})({src});')
    indent = decls[0][:len(decls[0]) - len(decls[0].lstrip())] if decls else '        '
    body = []
    for line in rest:
        for v, t in types.items():
            line = re.sub(r'\b' + v + r'\.' + LT + r'\[', lambda m, t=t, v=v: (v + '[') if m.group(1) == t else f'XV_{m.group(1)}({v})[', line)
        line = re.sub(r'xv_store\(([^;]*), &(\w+), (\d+)\);', lambda m: f'xv_st({m.group(1)}, (xv128)({m.group(2)}), {m.group(3)});', line)
        m = re.fullmatch(r'(\s*)ctx->vec\[(\d+)\] = (\w+);', line)
        if m and m.group(3) in types:
            line = f'{m.group(1)}V{m.group(2)} = (xv128)({m.group(3)});'
        line = re.sub(r'(?<![\w.\]])(\w+) = (\w+);',
                      lambda m: f'{m.group(1)} = (xv_{types[m.group(1)]})({m.group(2)});'
                      if m.group(1) in types and m.group(2) in types else m.group(0), line)
        body.append(line)
    # an address still taken (memcpy and the like): the block is not understood
    if any(re.search(r'[(,]\s*&(' + '|'.join(variables) + r')\b', line) for line in body):
        return None
    return [indent + ' '.join(out)] + body


ZERO256_RE = re.compile(r'(\n    \{\n        X64Vec a = ctx->vec\[(\d+)\]; X64Vec b = ctx->vec\[\2\]; X64Vec r; memset\(&r, 0, sizeof\(r\)\);\n'
                        r'        for \(int i = 0; i < )4(; i\+\+\) \{ r\.u64\[i\] = a\.u64\[i\] \^ b\.u64\[i\]; \}\n'
                        r'        ctx->vec\[(\d+)\] = r;\n    \})')
STORE32_RE = re.compile(r'(\n    \{\n        X64Vec r = ctx->vec\[(\d+)\];\n        xv_store\()(X64_ADDR\([^;\n]*?\)), &r, 32\);\n    \}')
EVENT_RE = re.compile(r'\n(L_0x[0-9a-f]+):|x64_dispatch\(|x64_unimpl\(|x64_spin_yield\(|X64_SPIN_POINT\(')


def narrow_zero256(body):
    """The 256-bit forms the PS4 compiler uses to clear stack memory (log 214: f_0x214ef0, 8.7% of
    the samples in fights, and f_0x1fcf30 kept every vector register in memory for them):
    "vxorps ymmD, ymmA, ymmA" zeroes all of ymmD, and a 32-byte store of a register whose upper half
    is known to be zero is a 16-byte store plus 16 zero bytes. Upper halves are zero after such an
    xor until a call (the callee may write them) or a jump target (another path joins); 128-bit
    writes keep them so (VEX clears, legacy SSE keeps). None when a 32-byte access is not of that
    kind."""
    targets = set(re.findall(r'goto (L_0x[0-9a-f]+);', body))
    zero = set()
    out = []
    pos = 0
    events = []
    for m in ZERO256_RE.finditer(body):
        events.append((m.start(), 'zero', m))
    for m in STORE32_RE.finditer(body):
        events.append((m.start(), 'store', m))
    for m in EVENT_RE.finditer(body):
        events.append((m.start(), 'label' if m.group(1) else 'call', m))
    events.sort(key=lambda e: e[0])
    for at, kind, m in events:
        if kind == 'label':
            if m.group(1) in targets:
                zero.clear()
        elif kind == 'call':
            zero.clear()
        elif kind == 'zero':
            out.append(body[pos:m.start()])
            out.append(m.group(1) + '2' + m.group(3))
            pos = m.end()
            zero.add(int(m.group(4)))
        elif kind == 'store':
            n = int(m.group(2))
            if n not in zero:
                return None
            out.append(body[pos:m.start()])
            out.append(f'{m.group(1)}{m.group(3)}, &r, 16);\n        xv_st_zero16(({m.group(3)}) + 16);\n    }}')
            pos = m.end()
    out.append(body[pos:])
    return ''.join(out)


def convert_vectors(body):
    """(body, registers) with the vector registers as native locals V<n>, or None"""
    if 'ctx->vec' not in body:
        return body, set()
    if not fits_128(body):
        narrowed = narrow_zero256(body)
        if narrowed is None or not fits_128(narrowed):
            return None
        body = narrowed
    body = UPPER_KEEP_RE.sub('', body).replace('xv_zero_upper(&r);', '')
    lines = body.split('\n')
    out = []
    i = 0
    while i < len(lines):
        line = lines[i]
        if line == '    {' and i + 1 < len(lines) and 'X64Vec ' in lines[i + 1]:
            j = i + 1
            while j < len(lines) and lines[j] != '    }':
                j += 1
            if j == len(lines):
                return None
            block = convert_block(lines[i + 1:j])
            if block is None:
                return None
            out.append(line)
            out += block
            out.append(lines[j])
            i = j + 1
            continue
        out.append(line)
        i += 1
    body = '\n'.join(out)
    body = CTX_LANE_RE.sub(lambda m: f'XV_{m.group(2)}(V{m.group(1)})[', body)
    regs = {int(n) for n in re.findall(r'\bV(\d+)\b', body)}
    if 'X64Vec' in body or 'ctx->vec' in body or 'xv_load(' in body or 'xv_store(' in body:
        return None
    return body, regs


def promote(name, body):
    """body: the text between the function's opening line and its closing brace"""
    fields = {m.group(1) for m in FIELD_RE.finditer(body)}
    if UCOMI in body:
        fields |= set(UCOMI_FLAGS)
    if not fields:
        return None
    calls = len(CALL_RE.findall(body))
    instructions = body.count('\nL_0x') + 1
    if calls and calls / instructions > MAX_CALL_DENSITY:
        return None
    body = FIELD_RE.sub(lambda m: local_name(m.group(1)), body)
    if 'IMG' in {local_name(f) for f in fields} and written(body, 'IMG'):
        return None  # image_base written: leave the function alone
    vec_regs = set()
    vec_on = VECTORS and (not VEC_FILES or VEC_FILES[0] <= CURRENT_FILE[0] <= VEC_FILES[1]) and \
        (not VEC_FUNCS or name in VEC_FUNCS)
    if vec_on:
        converted = convert_vectors(body)
        if converted is not None:
            body, vec_regs = converted
            STATS['vec_ok'] += 1
        elif 'ctx->vec' in body:
            STATS['vec_skip'] += 1
    order = sorted(fields, key=lambda f: (f.startswith('vec['), f))
    decls = []
    for f in order:
        ln = local_name(f)
        if f == 'image_base':
            decls.append(f'const uint64_t IMG = ctx->image_base;')
        elif f.startswith('vec['):
            decls.append(f'X64Vec {ln} = {field_expr(f)};')
        elif f in FLAGS:
            decls.append(f'uint8_t {ln} = {field_expr(f)};')
        else:
            decls.append(f'uint64_t {ln} = {field_expr(f)};')
    ucomi = set(UCOMI_FLAGS) if UCOMI in body else set()
    dirty = [f for f in order if f != 'image_base' and (f in ucomi or written(body, local_name(f)))]
    vdirty = sorted(n for n in vec_regs if re.search(r'\bV%d\s*=(?!=)' % n, body))
    vspill = ' '.join(f'xv_ctx_st(&ctx->vec[{n}], V{n});' for n in vdirty)
    vreload = ' '.join(f'V{n} = xv_ctx_ld(&ctx->vec[{n}]);' for n in sorted(vec_regs))
    decls += [f'xv128 V{n} = xv_ctx_ld(&ctx->vec[{n}]);' for n in sorted(vec_regs)]
    spill = ' '.join([f'{field_expr(f)} = {local_name(f)};' for f in dirty] + ([vspill] if vspill else []))
    # flags are dead across a call (no compiler keeps them live over call/ret): not stored there
    call_spill = ' '.join([f'{field_expr(f)} = {local_name(f)};' for f in dirty if f not in FLAGS] + ([vspill] if vspill else []))
    reload = ' '.join([f'{local_name(f)} = {field_expr(f)};' for f in order if f != 'image_base'] + ([vreload] if vreload else []))

    # xv_ucomi -> flag locals (before the spill/reload rewrites)
    body = body.replace(UCOMI, 'XV_UCOMI_L(')
    # tail calls: spill, call, return
    # (their return is a placeholder until the plain returns are done: a second spill after the
    # call would overwrite what the callee left in the context, its rax among others)
    body = TAIL_RE.sub(lambda m: '{ ' + spill + ' x64_dispatch(ctx, ' + m.group(1) + '); ' + TAIL_RETURN + ' }', body)
    # other calls: inside an expression statement, the call is wrapped with spill and reload
    out = []
    pos = 0
    for m in re.finditer(r'(x64_dispatch|x64_unimpl)\(ctx, ', body):
        start = m.start()
        close = find_matching_paren(body, body.index('(', start))
        if close < 0:
            continue
        # already part of a rewritten tail call: leave it
        if body.startswith('; ' + TAIL_RETURN, close + 1):
            continue
        out.append(body[pos:start])
        out.append('({ ' + call_spill + ' ' + body[start:close + 1] + '; ' + reload + ' })')
        pos = close + 1
    out.append(body[pos:])
    body = ''.join(out)
    # spin points: spill and reload only when the counter wraps
    body = body.replace(SPIN, 'do { if (__builtin_expect((++ctx->spin_counter & 0xFFF) == 0, 0)) { ' + spill +
                        ' x64_spin_yield(ctx); ' + reload + ' } } while (0)')
    # rsqrtps / rcpps: one NEON division (and square root) for the four lanes, the same IEEE results
    # as the per-lane loop (log 212: rsqrtps was 54% of f_0x1e3aa0's samples)
    body = body.replace(RSQRT4_LOOP, RSQRT4_NEON).replace(RCP4_LOOP, RCP4_NEON)
    for loop, neon in CMP4_NEON:
        body = body.replace(loop, neon)
    for loop, neon in CVT4_NEON:
        body = body.replace(loop, neon)
    body = HADDPS_RE.sub(HADDPS_NEON, body)
    # plain returns (the tail calls above already spilled)
    pieces = []
    pos = 0
    for m in RETURN_RE.finditer(body):
        pieces.append(body[pos:m.start()])
        pieces.append('{ ' + spill + ' return; }')
        pos = m.end()
    pieces.append(body[pos:])
    body = ''.join(pieces).replace(TAIL_RETURN, 'return;')
    head = '    ' + MARK + '\n' + ''.join('    ' + d + '\n' for d in decls)
    tail = '    ' + spill + '\n' if spill else ''
    return head + body + tail


def process(path):
    text = path.read_text()
    m = re.search(r'game_(\d+)\.c$', str(path))
    CURRENT_FILE[0] = int(m.group(1)) if m else -1
    if MARK in text:
        return 0, 0
    out = []
    pos = 0
    done = total = 0
    for m in FUNC_RE.finditer(text):
        end = text.find('\n}\n', m.end())
        if end < 0:
            continue
        total += 1
        body = text[m.end():end + 1]
        new = promote(m.group(1), body)
        out.append(text[pos:m.end()])
        if new is None:
            out.append(body)
        else:
            out.append('\n' + new.lstrip('\n') if not new.startswith('\n') else new)
            done += 1
        pos = end + 1
    out.append(text[pos:])
    path.write_text(''.join(out))
    return done, total


def main():
    files = [Path(a) for a in sys.argv[1:]] or sorted(GAME.glob('game_*.c'))
    for path in files:
        done, total = process(path)
        print(f'{path.name}: {done}/{total} funcoes promovidas')
    print(f"vetores: {STATS['vec_ok']} funcoes convertidas, {STATS['vec_skip']} mantidas no contexto")


if __name__ == '__main__':
    main()
