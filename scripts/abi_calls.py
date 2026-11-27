#!/usr/bin/env python3
"""The x86-64 System V calling convention applied to the promoted game code (A201), after
scripts/promote_regs.py (and the direct calls): fewer context stores and loads around calls and returns.

promote_regs.py keeps the registers in locals and syncs them with X64Ctx around every call: before it, every
register the function writes; after it, every register it uses (A200 in the opening fight: ~17% of the game
code's time, 6.6% on the call lines, 7.8% in the vector context helpers, 3% in prologues). The compiler that
made the game follows the convention, so:

  before a call   rbx, rbp, r12-r15 (callee-saved) are not stored: the callee keeps them or puts back what it
                  found; xmm8-15 are not stored (never arguments)
  after a call    rbx, rbp, r12-r15 are not reloaded: the caller's locals still hold them
  at a return     only rax, rdx, rsp and xmm0-1 are written back (results and the stack pointer; the callee-saved
                  ones end as they began, everything else is the caller's to forget)

A caller that is not promoted reads the context itself: what a promoted callee no longer writes back is what
the caller had there. Checked before (A201): no function of the game saves rsp with the callee-saved registers
outside the stack (no fibers, no setjmp), and it imports no setjmp/longjmp/unwinding. Spin points
(x64_spin_yield) store and reload no callee-saved register (another guest thread runs meanwhile, with its own
context). Kept whole: tail calls (the target may be a split-off piece of the jumper), __stack_chk_fail calls,
x64_unimpl; a function with any of those left storing a callee-saved register, or entered by a tail call, writes
them back at its returns. Invariant: a function leaves rbx/rbp/r12-r15 in the context as it found them.

Usage: abi_calls.py [files...]   (default: every game_NNN.c; files already done are skipped)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* calling convention applied (scripts/abi_calls.py) */'
CALLEE_SAVED = {'rbx', 'rbp', 'r12', 'r13', 'r14', 'r15'}
RETURN_KEEP = {'rax', 'rdx', 'rsp'}

STORE_RE = re.compile(r'ctx->(\w+) = [RF]_\w+; ?')
VSTORE_RE = re.compile(r'xv_ctx_st\(&ctx->vec\[(\d+)\], V\d+\); ?')
LOAD_RE = re.compile(r'R_(\w+) = ctx->\w+; ?')
CALL_LINE_RE = re.compile(r'\(\{ (?P<pre>[^\n]*?)(?P<call>X64_CALL_DIRECT\([^;\n]*?\)|x64_dispatch\(ctx, [^;\n]*?\)); (?P<post>[^\n]*?) \}\)')
RETURN_RE = re.compile(r'\{ (?P<spill>[^\n{}]*?)return; \}')
TAIL_CALL_RE = re.compile(r'\{ (?P<spill>[^\n{}]*?)(?P<call>X64_CALL_DIRECT\([^;\n]*?\)|x64_dispatch\(ctx, [^;\n]*?\)); return; \}')
SPIN_RE = re.compile(r'(do \{ if \(__builtin_expect\(\(\+\+ctx->spin_counter & 0xFFF\) == 0, 0\)\) \{ )([^\n]*?)x64_spin_yield\(ctx\); ([^\n]*?)( \} \} while \(0\))')
CS_STORE_RE = re.compile(r'ctx->(?:rbx|rbp|r12|r13|r14|r15) = R_')
# __stack_chk_fail (import 4, thunk 0x2e9cd0): its handler (x64ctx.c) unwinds one frame through ctx->rbp
KEEP_FULL_RE = re.compile(r'x64_dispatch\(ctx, 0x2e9cd0ULL\)')
STATS = {'spins': 0, 'restoring_functions': 0, 'calls': 0, 'stores': 0, 'loads': 0, 'vstores': 0, 'returns': 0, 'ret_stores': 0, 'ret_vstores': 0, 'tails': 0}


def prune_pre(pre, keep_vec_below=8):
    def gpr(m):
        if m.group(1) in CALLEE_SAVED:
            STATS['stores'] += 1
            return ''
        return m.group(0)

    def vec(m):
        if int(m.group(1)) >= keep_vec_below:
            STATS['vstores'] += 1
            return ''
        return m.group(0)
    return VSTORE_RE.sub(vec, STORE_RE.sub(gpr, pre))


def prune_post(post):
    def gpr(m):
        if m.group(1) in CALLEE_SAVED:
            STATS['loads'] += 1
            return ''
        return m.group(0)
    return LOAD_RE.sub(gpr, post)


def prune_return(spill, restore=False):
    keep = RETURN_KEEP | CALLEE_SAVED if restore else RETURN_KEEP

    def gpr(m):
        if m.group(1) not in keep:
            STATS['ret_stores'] += 1
            return ''
        return m.group(0)

    def vec(m):
        if int(m.group(1)) >= 2:
            STATS['ret_vstores'] += 1
            return ''
        return m.group(0)
    return VSTORE_RE.sub(vec, STORE_RE.sub(gpr, spill))


TAIL_TARGET_RE = re.compile(r'(?:x64_dispatch\(ctx, 0x([0-9a-f]+)ULL\)|X64_CALL_DIRECT\(ctx, 0x([0-9a-f]+)ULL, f_0x[0-9a-f]+\)); return;')
TAIL_TARGETS = set()


def collect_tail_targets(files):
    """Functions entered by a jump from another (their returns write the callee-saved registers back: entered with
    the jumper's values in the context, they leave the context as a caller that did not store them expects)"""
    for path in files:
        for m in TAIL_TARGET_RE.finditer(path.read_text()):
            TAIL_TARGETS.add('f_0x' + (m.group(1) or m.group(2)).lstrip('0'))


def process_function(name, body):
    # tail calls first (their spill is a call's: arguments kept)
    # tail calls (a jmp to code of another C function) keep the full spill: the target may be a piece of a function
    # the recompiler split off, which goes on with the jumper's registers, callee-saved scratch values included

    def call(m):
        if KEEP_FULL_RE.search(m.group('call')):
            return m.group(0)
        STATS['calls'] += 1
        return '({ ' + prune_pre(m.group('pre')) + m.group('call') + '; ' + prune_post(m.group('post')) + ' })'
    body = CALL_LINE_RE.sub(call, body)

    # spin points (x64_spin_yield switches to another guest thread, which has its own context): the callee-saved
    # registers neither stored nor reloaded there (A201b: stored, a loop's scratch rbx stayed in the context after
    # the return, which no longer writes them back, and a caller that is not promoted read it: crash at start)
    def spin(m):
        STATS['spins'] += 1
        return m.group(1) + prune_pre(m.group(2), keep_vec_below=99) + 'x64_spin_yield(ctx); ' + prune_post(m.group(3)) + m.group(4)
    body = SPIN_RE.sub(spin, body)
    # what still stores a callee-saved register into the context (x64_unimpl, __stack_chk_fail: full sync) leaves
    # it changed there: such a function writes them back at its returns, as before
    # (looked for outside the return spills themselves, and outside the spill that ends the function)
    rest = RETURN_RE.sub(lambda m: m.group(0) if ('X64_CALL' in m.group('spill') or 'x64_dispatch' in m.group('spill')) else '', body)
    rest_lines = rest.rstrip('\n').split('\n')
    if rest_lines and re.fullmatch(r'    (?:(?:ctx->\w+ = [RF]_\w+|xv_ctx_st\(&ctx->vec\[\d+\], V\d+\)); ?)+', rest_lines[-1]):
        rest_lines = rest_lines[:-1]
    restore = bool(CS_STORE_RE.search('\n'.join(rest_lines))) or name in TAIL_TARGETS
    if restore:
        STATS['restoring_functions'] += 1

    def ret(m):
        if 'X64_CALL' in m.group('spill') or 'x64_dispatch' in m.group('spill'):
            return m.group(0)  # a tail call (done above): its arguments stay
        STATS['returns'] += 1
        return '{ ' + prune_return(m.group('spill'), restore) + 'return; }'
    body = RETURN_RE.sub(ret, body)
    # the spill before the closing brace (falling off the end)
    lines = body.rstrip('\n').split('\n')
    if lines and re.fullmatch(r'    (?:(?:ctx->\w+ = [RF]_\w+|xv_ctx_st\(&ctx->vec\[\d+\], V\d+\)); ?)+', lines[-1]):
        pruned = prune_return(lines[-1].strip() + ' ', restore).rstrip()
        lines[-1] = ('    ' + pruned) if pruned else ''
        STATS['returns'] += 1
    return '\n'.join(lines) + '\n'


def process(path):
    text = path.read_text()
    if MARK in text:
        return False
    out = []
    pos = 0
    for m in re.finditer(r'^void f_0x[0-9a-f]+\(X64Ctx \*ctx\) \{\n', text, re.M):
        end = text.find('\n}\n', m.end())
        if end < 0:
            continue
        body = text[m.end():end + 1]
        out.append(text[pos:m.end()])
        name = re.match(r'void (f_0x[0-9a-f]+)', m.group(0)).group(1)
        out.append(process_function(name, body) if 'registers promoted' in body else body)
        pos = end + 1
    out.append(text[pos:])
    path.write_text(MARK + '\n' + ''.join(out))
    return True


def main():
    files = [Path(a) for a in sys.argv[1:]] or sorted(GAME.glob('game_*.c'))
    collect_tail_targets(sorted(GAME.glob('game_*.c')))
    STATS['tail_targets'] = len(TAIL_TARGETS)
    done = sum(process(p) for p in files)
    print(f'{done} arquivos; ' + ', '.join(f'{k} {v}' for k, v in STATS.items()))


if __name__ == '__main__':
    main()
