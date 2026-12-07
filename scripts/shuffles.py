#!/usr/bin/env python3
"""Lane shuffles as one permute (A278), on the generated game sources (any order with the other passes).

The translator writes shufps/pshufd/unpcklps/unpckhps/movlhps/movhlps/punpck*qdq as a vector built lane by lane:

        xv_u32 a = (xv_u32)(V0); xv_u32 r = {0};
        r[0] = a[2];
        r[1] = a[2];  ...

GCC -O2 keeps that literally: movi + one ins per lane (+ movs), a chain of 4 dependent ins (~15 cycles on the A57)
where one instruction does it (dup for a broadcast, zip1/zip2 for the unpacks, ext/rev/trn/uzp, a tbl from a constant
otherwise). Profile of 2026-12-06: ins was 6.2% of the game threads' samples. Here every such block whose lanes all
come from a and b at constant indices becomes

        xv_u32 r = __builtin_shuffle(a, b, (xv_u32){2, 2, 2, 2});

(the one-source form when only one of them is used). Same bits in every lane: a pure permutation. Blocks with a lane
left at zero, or anything else between the header and the end of the assignments, are left alone. Also the 64-bit form
(r[k] = XV_u64(a|b)[j], two lanes) and the broadcast loop "for (int i = 0; i < 4; i++) { r[i] = a[K]; }".

Usage: shuffles.py [--dry]   (every game_NNN.c; refuses files already done)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* lane shuffles as __builtin_shuffle (scripts/shuffles.py) */'

HEAD = re.compile(r'^(\s*)xv_u32 a = \(xv_u32\)\((.+?)\);( xv_u32 b = \(xv_u32\)\((.+?)\);)? (xv_u32|xv_u64) r = \{0\};\s*$')
ASG32 = re.compile(r'r\[([0-3])\] = ([ab])\[([0-3])\];')
ASG64 = re.compile(r'r\[([01])\] = XV_u64\(([ab])\)\[([01])\];')
BCAST = re.compile(r'^\s*for \(int i = 0; i < 4; i\+\+\) \{ r\[i\] = a\[([0-3])\]; \}\s*$')


def rewrite_block(lines, i):
    """(new header line, number of lines consumed) for the block whose header is lines[i], or None"""
    m = HEAD.match(lines[i])
    if not m:
        return None
    indent, has_b, rtype = m.group(1), m.group(3) is not None, m.group(5)
    nl = 4 if rtype == 'xv_u32' else 2
    asg = ASG32 if rtype == 'xv_u32' else ASG64
    lanes = {}
    j = i + 1
    if rtype == 'xv_u32' and j < len(lines) and BCAST.match(lines[j]):
        k = int(BCAST.match(lines[j]).group(1))
        lanes = {n: ('a', k) for n in range(4)}
        j += 1
    else:
        while j < len(lines):
            s = lines[j].strip()
            found = asg.findall(s)
            if not found or asg.sub('', s).strip():
                break
            for lane, src, idx in found:
                lanes[int(lane)] = (src, int(idx))
            j += 1
    if len(lanes) != nl:
        return None
    srcs = {s for s, _ in lanes.values()}
    if 'b' in srcs and not has_b:
        return None
    if len(srcs) == 2:
        mask = [(0 if lanes[n][0] == 'a' else nl) + lanes[n][1] for n in range(nl)]
        ops = 'a, b' if rtype == 'xv_u32' else 'XV_u64(a), XV_u64(b)'
    else:
        mask = [lanes[n][1] for n in range(nl)]
        src = srcs.pop()
        ops = src if rtype == 'xv_u32' else 'XV_u64(%s)' % src
    decls = lines[i][:lines[i].rindex(rtype + ' r = {0};')].rstrip()
    new = '%s %s r = __builtin_shuffle(%s, (%s){%s});' % (decls, rtype, ops, rtype, ', '.join(map(str, mask)))
    return new, j - i


def process(text):
    lines = text.split('\n')
    out, n, i = [], 0, 0
    while i < len(lines):
        r = rewrite_block(lines, i) if 'r = {0};' in lines[i] else None
        if r:
            out.append(r[0])
            i += r[1]
            n += 1
        else:
            out.append(lines[i])
            i += 1
    return '\n'.join(out), n


def main():
    dry = '--dry' in sys.argv
    total = 0
    files = sorted(GAME.glob('game_*.c'))
    for path in files:
        if MARK in path.read_text()[:4096]:
            raise SystemExit('%s: already processed' % path.name)
    for path in files:
        new, n = process(path.read_text())
        total += n
        if not dry:
            path.write_text(MARK + '\n' + new)
    print('%d blocks rewritten in %d files%s' % (total, len(files), ' (dry)' if dry else ''))


if __name__ == '__main__':
    main()
