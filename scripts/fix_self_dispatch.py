#!/usr/bin/env python3
"""Regenerate functions that dispatch into their own body (incomplete original boundaries).

A `x64_dispatch(ctx, 0xT)` whose target T is an instruction of the same function (per CFG
discovery) means the original translation cut the function short and relied on a separate
mid-function stub. Fresh translation turns those into local gotos.

Usage: fix_self_dispatch.py [--dry-run] [--keep-hle]
"""
import argparse, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))
from scripts.add_cluster_auto import translate, TEXT_END  # noqa: E402
from scripts.add_missing_functions import get_function_instructions, JUMP_TABLES  # noqa: E402
from scripts.csource import functions  # noqa: E402
from scripts.regen_edited import HOST_RE  # noqa: E402
from recompiler import X64Recompiler  # noqa: E402

DISPATCH_RE = re.compile(r'x64_dispatch\(ctx, 0x([0-9a-f]+)ULL\)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dry-run', action='store_true')
    args = ap.parse_args()
    code = (ROOT / 'out/eboot.elf').read_bytes()[0x4000:0x4000 + TEXT_END]
    recomp = X64Recompiler(b'', 0)
    recomp.functions = {}
    recomp.jump_tables = JUMP_TABLES
    for path in sorted((ROOT / 'switch/source').glob('recompiled_*.c')):
        text = path.read_text()
        edits, kept = [], []
        for fn, start, end in functions(text):
            if fn >= TEXT_END or fn < 0x100:
                continue
            body = text[start:end]
            own = {i.ip for i in get_function_instructions(code, fn)}
            inner = {int(t, 16) for t in DISPATCH_RE.findall(body)} & (own - {fn})
            if not inner:
                continue
            if HOST_RE.search(body):
                kept.append(fn)
                continue
            edits.append((start, end, translate(recomp, code, fn) + '\n'))
        if edits or kept:
            print(f'{path.name}: regenerar {len(edits)}; com HLE (mantidas) {len(kept)}: '
                  + ' '.join(hex(k) for k in kept))
        if edits and not args.dry_run:
            for start, end, rep in sorted(edits, reverse=True):
                text = text[:start] + rep + text[end:]
            path.write_text(text)


if __name__ == '__main__':
    main()
