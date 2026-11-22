#!/usr/bin/env python3
"""Differential test of scripts/promote_regs.py on the host (see harness.c).

Usage: run.py <work dir> [file indices, e.g. 0-34] [trials]
For each game file: the original (out/game_orig) renamed o_0x..., the promoted one renamed
c_0x..., a table of the pairs whose vector registers were converted, the harness; built with
the host gcc (run it inside the gow3-uam-build container) and run.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
import promote_regs  # noqa: E402

FUNC_RE = re.compile(r'^void (f_0x[0-9a-f]+)\(X64Ctx \*ctx\) \{$', re.M)


def strip(text):
    return text.replace('#include "../../include/runtime_nx.h"', '').replace('#include "../../include/x64ctx.h"', '#include "x64ctx.h"')


def main():
    work = Path(sys.argv[1])
    lo, hi = (int(x) for x in (sys.argv[2] if len(sys.argv) > 2 else '0-34').split('-'))
    trials = sys.argv[3] if len(sys.argv) > 3 else '4'
    work.mkdir(parents=True, exist_ok=True)
    for k in range(lo, hi + 1):
        src = ROOT / f'out/game_orig/game_{k:03d}.c'
        if not src.exists():
            continue
        conv = work / f'conv_{k:03d}.c'
        conv.write_text(src.read_text())
        promote_regs.process(conv)
        conv_text = conv.read_text()
        names = []
        for m in FUNC_RE.finditer(conv_text):
            end = conv_text.find('\n}\n', m.end())
            if promote_regs.MARK in conv_text[m.end():end]:
                names.append(m.group(1))
        (work / f'o_{k:03d}.c').write_text(strip(src.read_text()).replace('f_0x', 'o_0x'))
        conv.write_text(strip(conv_text).replace('f_0x', 'c_0x'))
        table = ['#include "x64ctx.h"', 'typedef void (*Fn)(X64Ctx *);',
                 'typedef struct { const char *name; Fn orig, conv; } Pair;']
        for n in names:
            table.append(f'void o_{n[2:]}(X64Ctx *); void c_{n[2:]}(X64Ctx *);')
        table.append('const Pair g_pairs[] = {')
        table += [f'    {{"{n}", o_{n[2:]}, c_{n[2:]}}},' for n in names]
        table.append('};')
        table.append(f'const int g_pair_count = {len(names)};')
        (work / f'table_{k:03d}.c').write_text('\n'.join(table) + '\n')
        exe = work / f'diff_{k:03d}'
        flags = ['-O2', '-w', '-ffp-contract=off', '-fno-strict-aliasing', f'-I{ROOT}/switch/include']
        objs = []
        for part in ('o', 'conv', 'table'):
            c = work / f'{part}_{k:03d}.c'
            o = c.with_suffix('.o')
            subprocess.run(['gcc', *flags, '-c', str(c), '-o', str(o)], check=True)
            objs.append(str(o))
        subprocess.run(['gcc', *flags, str(ROOT / 'tools/promote_diff/harness.c'), *objs, '-o', str(exe), '-lm',
                        '-Wl,--unresolved-symbols=ignore-all', '-no-pie'], check=True)
        out = subprocess.run([str(exe), trials], capture_output=True, text=True)
        print(f'== game_{k:03d}: {len(names)} pares')
        print(out.stdout.strip() or f'(saida vazia, codigo {out.returncode}) {out.stderr.strip()[:300]}')
        sys.stdout.flush()


if __name__ == '__main__':
    main()
