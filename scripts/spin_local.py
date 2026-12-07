#!/usr/bin/env python3
"""Spin points on a local countdown (A278), on the generated game sources (any order with the other passes).

Every backward branch of translated code carries a spin point: after 4096 of them the thread yields
(x64_spin_yield -> hle_thread_preempt_spin), so a guest thread spinning on a flag set by another coroutine of the same
host cannot starve it. The count was ++ctx->spin_counter: a load, an add and a store through the context on every loop
iteration (GCC cannot keep it in a register: the loop's guest stores may alias the context), on the loop's own path.
Profile of 2026-12-06: the spin-point lines held ~6% of the game threads' samples (with the loop branch itself).

Here each function that has spin points counts down in a local instead:

    uint32_t spin_n = 0x1000;                     (at the top of the function)
    if (__builtin_expect(--spin_n == 0, 0)) { spin_n = 0x1000; <spill>; x64_spin_yield(ctx); <reload> }

(subs + b.eq on the fast path). Still a yield every 4096 back-edges of one loop; a wait loop never runs on a fresh
counter, since the counter lives as long as the function's frame. Calls keep their own preemption (X64_CALL_DIRECT's
preempt_tick). X64_SPIN_POINT (the macro, 3 uses) is left as it was.

Usage: spin_local.py [--dry]   (every game_NNN.c; refuses files already done)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* spin points on a local countdown (scripts/spin_local.py) */'
OLD = '(++ctx->spin_counter & 0xFFF) == 0, 0)) {'
NEW = '--spin_n == 0, 0)) { spin_n = 0x1000;'
FUNC_RE = re.compile(r'^void (f_0x[0-9a-f]+)\(X64Ctx \*ctx\) \{$')


def process(text):
    lines = text.split('\n')
    out, funcs, points, i = [], 0, 0, 0
    while i < len(lines):
        line = lines[i]
        if FUNC_RE.match(line):
            j = i + 1
            while j < len(lines) and lines[j] != '}':
                j += 1
            body = lines[i + 1:j]
            n = sum(b.count(OLD) for b in body)
            out.append(line)
            if n:
                out.append('    uint32_t spin_n = 0x1000; /* scripts/spin_local.py */')
                out.extend(b.replace(OLD, NEW) for b in body)
                funcs += 1
                points += n
            else:
                out.extend(body)
            i = j
            continue
        out.append(line)
        i += 1
    return '\n'.join(out), funcs, points


def main():
    dry = '--dry' in sys.argv
    files = sorted(GAME.glob('game_*.c'))
    for path in files:
        if MARK in path.read_text()[:4096]:
            raise SystemExit('%s: already processed' % path.name)
    tf = tp = left = 0
    for path in files:
        new, f, p = process(path.read_text())
        tf += f
        tp += p
        left += new.count('++ctx->spin_counter')
        if not dry:
            path.write_text(MARK + '\n' + new)
    print('%d spin points in %d functions%s; %d left on the context' % (tp, tf, ' (dry)' if dry else '', left))


if __name__ == '__main__':
    main()
