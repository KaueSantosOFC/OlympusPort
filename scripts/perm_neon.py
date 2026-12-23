#!/usr/bin/env python3
"""A334: two-source lane shuffles as two AArch64 permutes instead of one two-register TBL.

shuffles.py (A278) writes shufps/unpck*/movlhps/movhlps as __builtin_shuffle(a, b, mask). GCC does a mask that one
AArch64 permute covers (zip1/zip2/uzp1/uzp2/trn1/trn2/ext/ins) in one instruction and every other one as a TBL over
the register pair {a, b}: it loads the index constant, copies a and b into two consecutive registers and, in about a
third of the cases (854 of 2461 in the v0.1.6 NRO), builds that pair through the stack (stp + ldp: a store-to-load
round trip in the middle of the chain). On the Cortex-A57 every one-instruction permute has a latency of 3 and a
two-register TBL 6 (plus the copies). Every mask the game uses is two permutes deep (latency 6, no constant, no pair):

    {0, 1, 6, 4}  (shufps 0x24)  ins(ins(a, 2, b, 2), 3, b, 0)
    {0, 1, 4, 4}  (shufps 0x04)  zip1.2d(a, dup(b[0]))      ...

found by a search over those permutes (latency first, then instruction count, then the fewest inserts into b, which
the translated code often still needs: an insert overwrites its base). The intermediate result goes through an empty
asm (no instruction): without it GCC, whose arm_neon.h writes zip/uzp/ext as __builtin_shuffle, folds the two
permutes back into the same TBL. Masks one instruction does are left to GCC. Same bits in every lane: a pure
permutation, checked here against the mask for every rewritten pattern.

Run after the other passes (pacote.py PASSES); refuses processed files.
Usage: perm_neon.py [--dry]
"""
import collections
import re
import sys
from pathlib import Path

GAME = Path(__file__).resolve().parent.parent / 'switch' / 'source' / 'game'
MARK = '/* two-source shuffles as two permutes (scripts/perm_neon.py) */'
SHUF = re.compile(r'__builtin_shuffle\(a, b, \(xv_u32\)\{([0-7]), ([0-7]), ([0-7]), ([0-7])\}\)')

A, B = (0, 1, 2, 3), (4, 5, 6, 7)


def binary(x, y):
    """(name, lanes) of every permute of the vectors x, y (lane values: 0-3 come from a, 4-7 from b)"""
    yield ('zip1',), (x[0], y[0], x[1], y[1])
    yield ('zip2',), (x[2], y[2], x[3], y[3])
    yield ('uzp1',), (x[0], x[2], y[0], y[2])
    yield ('uzp2',), (x[1], x[3], y[1], y[3])
    yield ('trn1',), (x[0], y[0], x[2], y[2])
    yield ('trn2',), (x[1], y[1], x[3], y[3])
    for k in (1, 2, 3):
        yield ('ext', k), (x + y)[k:k + 4]
    yield ('zip1d',), (x[0], x[1], y[0], y[1])
    yield ('zip2d',), (x[2], x[3], y[2], y[3])
    for i in range(4):
        for j in range(4):
            r = list(x)
            r[i] = y[j]
            yield ('ins', i, j), tuple(r)
    for i in range(2):
        for j in range(2):
            r = list(x)
            r[2 * i:2 * i + 2] = y[2 * j:2 * j + 2]
            yield ('insd', i, j), tuple(r)


def unary(x):
    for lane in range(4):
        yield ('dup', lane), (x[lane],) * 4
    yield ('rev64',), (x[1], x[0], x[3], x[2])


def search():
    """lanes -> (depth, instructions, inserts into b, inserts into a, tree), up to two permutes deep"""
    best = {A: (0, 0, 0, 0, 'a'), B: (0, 0, 0, 0, 'b')}

    def offer(table, lanes, cand):
        old = table.get(lanes)
        if old is None or cand[:4] < old[:4]:
            table[lanes] = cand

    for depth in (1, 2):
        new = {}
        items = list(best.items())
        for x, cx in items:
            if cx[0] == depth - 1:
                for op, r in unary(x):
                    offer(new, r, (depth, cx[1] + 1, cx[2], cx[3], (op, cx[4])))
            for y, cy in items:
                if max(cx[0], cy[0]) != depth - 1:
                    continue
                for op, r in binary(x, y):
                    shared = cx[4] == cy[4] and cx[1]
                    ins = op[0] in ('ins', 'insd')
                    offer(new, r, (depth, cx[1] + cy[1] + 1 - shared, cx[2] + cy[2] + (ins and cx[4] == 'b'),
                                   cx[3] + cy[3] + (ins and cx[4] == 'a'), (op, cx[4], cy[4])))
        for lanes, cand in new.items():
            offer(best, lanes, cand)
    return best


def lanes_of(tree):
    """the lanes a tree computes (the check, apart from the search)"""
    if tree == 'a':
        return A
    if tree == 'b':
        return B
    op = tree[0]
    x = lanes_of(tree[1])
    if len(tree) == 2:
        return (x[op[1]],) * 4 if op[0] == 'dup' else (x[1], x[0], x[3], x[2])
    y = lanes_of(tree[2])
    for o, r in binary(x, y):
        if o == op:
            return r
    raise ValueError(op)


def emit(tree):
    """C (GCC statement expression) computing the tree; every intermediate goes through an empty asm"""
    temps = []

    def u32(t):
        if t in ('a', 'b'):
            return '(uint32x4_t)%s' % t
        name = 'gow3_p%d' % len(temps)
        temps.append('uint32x4_t %s = %s; __asm__("" : "+w"(%s));' % (name, expr(t), name))
        return name

    def expr(t):
        op = t[0]
        if len(t) == 2:
            x = u32(t[1])
            return 'vdupq_laneq_u32(%s, %d)' % (x, op[1]) if op[0] == 'dup' else 'vrev64q_u32(%s)' % x
        x, y = u32(t[1]), u32(t[2])
        if op[0] in ('zip1', 'zip2', 'uzp1', 'uzp2', 'trn1', 'trn2'):
            return 'v%sq_u32(%s, %s)' % (op[0], x, y)
        if op[0] == 'ext':
            return 'vextq_u32(%s, %s, %d)' % (x, y, op[1])
        if op[0] in ('zip1d', 'zip2d'):
            return 'vreinterpretq_u32_u64(v%sq_u64(vreinterpretq_u64_u32(%s), vreinterpretq_u64_u32(%s)))' % (op[0][:4], x, y)
        if op[0] == 'ins':
            return 'vcopyq_laneq_u32(%s, %d, %s, %d)' % (x, op[1], y, op[2])
        return 'vreinterpretq_u32_u64(vcopyq_laneq_u64(vreinterpretq_u64_u32(%s), %d, vreinterpretq_u64_u32(%s), %d))' % (
            x, op[1], y, op[2])

    last = expr(tree)
    return '({ %s (xv_u32)%s; })' % (' '.join(temps), last)


def table(masks):
    """mask -> C for the masks worth rewriting (two permutes deep)"""
    best = search()
    out = {}
    for mask in masks:
        cand = best.get(mask)
        if cand is None or cand[0] < 2:
            continue  # one instruction: GCC does it
        if lanes_of(cand[4]) != mask:
            raise SystemExit('perm_neon: the tree for %s computes %s' % (mask, lanes_of(cand[4])))
        out[mask] = emit(cand[4])
    return out


def main():
    dry = '--dry' in sys.argv
    files = sorted(GAME.glob('game_*.c'))
    texts = {}
    masks = collections.Counter()
    for path in files:
        text = path.read_text()
        if MARK in text[:4096]:
            raise SystemExit('%s: already processed' % path.name)
        texts[path] = text
        for m in SHUF.finditer(text):
            masks[tuple(int(g) for g in m.groups())] += 1
    code = table(masks)
    total = 0
    for path, text in texts.items():
        n = [0]

        def sub(m):
            c = code.get(tuple(int(g) for g in m.groups()))
            if c is None:
                return m.group(0)
            n[0] += 1
            return c

        new = SHUF.sub(sub, text)
        total += n[0]
        if n[0] and not dry:
            path.write_text(MARK + '\n' + new)
    for mask in sorted(code, key=lambda k: -masks[k]):
        print('%5d %s %s' % (masks[mask], mask, code[mask]))
    print('%d shuffles rewritten (%d masks)%s' % (total, len(code), ' (dry)' if dry else ''))


if __name__ == '__main__':
    main()
