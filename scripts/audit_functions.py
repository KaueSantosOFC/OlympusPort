#!/usr/bin/env python3
"""Audit recompiled functions against the binary and optionally regenerate broken ones.

A function is flagged when the C body covers far fewer instructions than control-flow
discovery finds in the binary (truncated translation), or when no path ends in a
return/tail-dispatch.

Usage:
  audit_functions.py                 # report only
  audit_functions.py --fix           # regenerate flagged functions that have no hand-written code
  audit_functions.py --fix --force 0x27c5c0 ...   # also regenerate these even if hand-written
"""
import argparse, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))
from scripts.add_cluster_auto import translate, TEXT_END  # noqa: E402
from scripts.add_missing_functions import get_function_instructions, JUMP_TABLES  # noqa: E402
from recompiler import X64Recompiler  # noqa: E402
from scripts.csource import functions  # noqa: E402

LABEL_RE = re.compile(r'^L_0x([0-9a-f]+):', re.M)
MANUAL_RE = re.compile(r'fprintf|/\*|//|guest_heap|gow3_heap|entry_r|memset\(\(void')



def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--fix', action='store_true')
    ap.add_argument('--force', nargs='*', default=[])
    ap.add_argument('--ratio', type=float, default=0.5)
    ap.add_argument('--exclude', nargs='*', default=['recompiled_startup.c'],
                    help='arquivos com fronteiras de funcao originais (nao auditados)')
    args = ap.parse_args()
    force = {int(x, 16) for x in args.force}

    code = (ROOT / 'out/eboot.elf').read_bytes()[0x4000:0x4000 + TEXT_END]
    recomp = X64Recompiler(b'', 0)
    recomp.functions = {}
    recomp.jump_tables = JUMP_TABLES

    flagged = 0
    for path in sorted((ROOT / 'switch/source').glob('recompiled_*.c')):
        if path.name in args.exclude:
            continue
        text = path.read_text()
        edits = []
        for fn, start, end in functions(text):
            if fn >= TEXT_END or fn < 0x100:
                continue
            body = text[start:end]
            labels = {int(x, 16) for x in LABEL_RE.findall(body)}
            ins = get_function_instructions(code, fn)
            want = {i.ip for i in ins}
            covered = len(labels & want)
            manual = bool(MANUAL_RE.search(body))
            has_ret = 'return;' in body
            truncated = len(want) > 2 and covered < args.ratio * len(want)
            if not (truncated or not has_ret) and fn not in force:
                continue
            flagged += 1
            kind = 'MANUAL' if manual else 'auto'
            print(f'{path.name}: f_0x{fn:x} cobre {covered}/{len(want)} instr, ret={has_ret} [{kind}]')
            if args.fix and (not manual or fn in force):
                edits.append((start, end, translate(recomp, code, fn) + '\n'))
        if edits:
            for start, end, rep in sorted(edits, reverse=True):
                text = text[:start] + rep + text[end:]
            path.write_text(text)
            print(f'  -> {path.name}: {len(edits)} funcoes regeneradas')
    print(f'Total sinalizadas: {flagged}')


if __name__ == '__main__':
    main()
