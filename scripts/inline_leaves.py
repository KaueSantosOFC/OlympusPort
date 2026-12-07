#!/usr/bin/env python3
"""Small leaf functions inlined at their direct calls (A279), the last pass on the generated game sources.

After live_calls.py a direct call still costs the AArch64 call itself: GCC spills the caller's locals that live in
caller-saved host registers around it, the callee's prologue reloads its inputs from X64Ctx and its return stores its
outputs there for the caller to reload. For a short leaf that is most of the time: f_0x1fb0d0 (a 46-instruction
frustum test f_0x214ef0 calls four times per particle) had as many samples on its call lines, prologue and return as in
its body. Profile of 2026-12-06: ~2% of the game threads' time on those lines of f_0x1fb0d0 alone.

A candidate is a promoted function (scripts/promote_regs.py) with at most --max x86 instructions, no call of any kind
(X64_CALL_DIRECT, x64_dispatch, x64_unimpl, any other function taking ctx) and no spin point (no loop). Each file
that calls one directly gets a copy of it,

    static inline __attribute__((always_inline)) void fi_0x1fb0d0(X64Ctx *ctx) { <the same body> }

before its first function, and its direct calls X64_CALL_DIRECT(ctx, 0x1fb0d0ULL, f_0x1fb0d0) become fi_0x1fb0d0(ctx).
The body is the same text: same reads and writes of the context, so GCC now sees the caller's stores feed the callee's
loads (and the callee's stores the caller's reloads) and forwards them. What the call no longer does: ctx->rip = rva,
the rva_hist entry. The preempt tick stays (X64_LEAF_TICK, x64ctx.h): a wait loop whose only call is to a leaf has no
spin point, its call was what yielded (A279 without it: IntroLoaderThread polling the flip counter through f_0x1a1500
kept host 2 for ~10 s, brbDriver pinned there did not start and the boot crashed, 2026-12-07). The tick goes first in
the call's statement, before the stores of the context, so GCC still forwards those into the copy. f_0x... stays
defined for indirect calls (x64_dispatch).

Usage: inline_leaves.py [--dry] [--max N]   (every game_NNN.c; refuses files already done)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* small leaves inlined at their direct calls (scripts/inline_leaves.py) */'
FUNC_RE = re.compile(r'^void (f_0x[0-9a-f]+)\(X64Ctx \*ctx\) \{$')
CALL_RE = re.compile(r'X64_CALL_DIRECT\(ctx, (0x[0-9a-f]+)ULL, (f_0x[0-9a-f]+)\)')
LEAF_RE = re.compile(r'\bfi_0x[0-9a-f]+\(ctx\)')
# anything that leaves the function or yields: a leaf has none of these
NOT_LEAF = re.compile(r'X64_CALL|x64_dispatch|x64_unimpl|x64_spin|spin_n|spin_counter|X64_SPIN_POINT|\b\w+\(ctx\b|setjmp')


def functions(text):
    """{name: (first line index, body lines)} of the function definitions of one file"""
    lines = text.split('\n')
    out, i = {}, 0
    while i < len(lines):
        m = FUNC_RE.match(lines[i])
        if m:
            j = i + 1
            while lines[j] != '}':
                j += 1
            out[m.group(1)] = (i, lines[i + 1:j])
            i = j
        i += 1
    return out


def with_tick(line):
    """the preempt tick of the call replaced on this line (one per line): first in the statement that stores the
    context for it ("({ ctx->... = ...; fi_...(ctx); ... })"), or with the call as one statement"""
    m = LEAF_RE.search(line)
    if not m:
        return line
    body = line.lstrip()
    indent = line[:len(line) - len(body)]
    for brace in ('({ ', '{ '):
        if body.startswith(brace) and body.index(m.group(0)) > 0:
            return indent + brace + 'X64_LEAF_TICK(ctx); ' + body[len(brace):]
    return line.replace(m.group(0), 'do { X64_LEAF_TICK(ctx); %s; } while (0)' % m.group(0), 1)


def candidate(body, limit):
    text = '\n'.join(body)
    if 'registers promoted (scripts/promote_regs.py)' not in text:
        return False
    if NOT_LEAF.search(text):
        return False
    return sum(1 for b in body if b.startswith('L_0x')) <= limit


def main():
    dry = '--dry' in sys.argv
    limit = int(sys.argv[sys.argv.index('--max') + 1]) if '--max' in sys.argv else 60
    files = sorted(GAME.glob('game_*.c'))
    texts = {p: p.read_text() for p in files}
    for p, t in texts.items():
        if MARK in t[:4096]:
            raise SystemExit('%s: already processed' % p.name)
    bodies = {}
    for p, t in texts.items():
        for name, (_, body) in functions(t).items():
            bodies[name] = body
    leaves = {n for n, b in bodies.items() if candidate(b, limit)}
    total_sites = total_lines = used = 0
    used_names = set()
    for p, t in texts.items():
        need = []
        sites = 0

        def repl(m):
            nonlocal sites
            name = m.group(2)
            if name not in leaves or int(m.group(1), 16) != int(name[4:], 16):
                return m.group(0)
            if name not in need:
                need.append(name)
            sites += 1
            return 'fi_%s(ctx)' % name[2:]

        new = '\n'.join(with_tick(CALL_RE.sub(repl, line)) if 'X64_CALL_DIRECT' in line else line
                        for line in t.split('\n'))
        if not need:
            if not dry:
                p.write_text(MARK + '\n' + t)
            continue
        copies = []
        for name in sorted(need, key=lambda n: int(n[2:], 16)):
            copies.append('static inline __attribute__((always_inline)) void fi_%s(X64Ctx *ctx) {' % name[2:])
            copies.extend(bodies[name])
            copies.append('}')
            total_lines += len(bodies[name])
        lines = new.split('\n')
        first = next(i for i, l in enumerate(lines) if FUNC_RE.match(l))
        lines[first:first] = ['/* copies of small leaf functions for their direct calls here (scripts/inline_leaves.py) */']\
            + copies + ['']
        total_sites += sites
        used += len(need)
        used_names.update(need)
        if not dry:
            p.write_text(MARK + '\n' + '\n'.join(lines))
    print('%d leaves (<= %d instructions) of %d functions; %d of them called directly, at %d sites; %d copies, %d lines '
          'copied%s' % (len(leaves), limit, len(bodies), len(used_names), total_sites, used, total_lines,
                        ' (dry)' if dry else ''))


if __name__ == '__main__':
    main()
