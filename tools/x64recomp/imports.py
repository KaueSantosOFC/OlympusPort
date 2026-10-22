#!/usr/bin/env python3
"""List the game's imports: index, NID, symbol name (src/import_names.inc) and HLE coverage.

Usage: imports.py [filter-regex]
HLE coverage: 'nid' = registered by NID in switch/source/hle_*.c, 'idx' = legacy index chain in
x64ctx.c, '---' = none (falls back to returning 0).
"""
import re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parent))
from bootlinked import BootLinked  # noqa: E402

NAMES = dict(re.findall(r'\{"([^"]+)","([^"]+)"\}', (ROOT / 'src/import_names.inc').read_text()))


def coverage():
    src = (ROOT / 'switch/source/x64ctx.c').read_text()
    by_idx = {int(x) for x in re.findall(r'import_idx == (\d+)', src)}
    by_nid = set()
    for p in (ROOT / 'switch/source').glob('hle_*.c'):
        by_nid |= set(re.findall(r'"([A-Za-z0-9+_-]{11})#', p.read_text()))
    return by_idx, by_nid


def main():
    flt = re.compile(sys.argv[1]) if len(sys.argv) > 1 else None
    b = BootLinked(ROOT / 'out/boot-linked.bin')
    by_idx, by_nid = coverage()
    for i, nid_lib in enumerate(b.import_names):
        nid = nid_lib.split('#')[0]
        name = NAMES.get(nid_lib, '?')
        cov = 'nid' if nid in by_nid else 'idx' if i in by_idx else '---'
        line = f'{i}\t{cov}\t{nid_lib}\t{name}'
        if not flt or flt.search(line):
            print(line)


if __name__ == '__main__':
    main()
