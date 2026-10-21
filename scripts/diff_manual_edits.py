#!/usr/bin/env python3
"""List translated functions whose C differs from a fresh translation of the binary (hand edits).

Usage:
  diff_manual_edits.py [--files recompiled_extra.c ...] [--show 0x17ba90]
Prints: file, function, labels in function, number of differing lines.
Pure HLE replacements (few/no instruction labels) are reported as 'HLE' and never touched.
"""
import argparse, difflib, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))
from scripts.add_cluster_auto import translate, TEXT_END  # noqa: E402
from scripts.add_missing_functions import get_function_instructions, JUMP_TABLES  # noqa: E402
from scripts.csource import functions  # noqa: E402
from recompiler import X64Recompiler  # noqa: E402

LABEL_RE = re.compile(r'^L_0x([0-9a-f]+):', re.M)


def norm(text):
    return [l.strip() for l in text.splitlines() if l.strip()]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--files', nargs='*', default=None)
    ap.add_argument('--show', default=None)
    args = ap.parse_args()
    code = (ROOT / 'out/eboot.elf').read_bytes()[0x4000:0x4000 + TEXT_END]
    recomp = X64Recompiler(b'', 0)
    recomp.functions = {}
    recomp.jump_tables = JUMP_TABLES
    paths = [ROOT / 'switch/source' / f for f in args.files] if args.files else \
        sorted((ROOT / 'switch/source').glob('recompiled_*.c'))
    for path in paths:
        text = path.read_text()
        for fn, start, end in functions(text):
            if fn >= TEXT_END:
                continue
            body = text[start:end]
            labels = set(LABEL_RE.findall(body))
            want = {f'{i.ip:x}' for i in get_function_instructions(code, fn)}
            fresh = translate(recomp, code, fn)
            d = [l for l in difflib.unified_diff(norm(fresh), norm(body), lineterm='', n=0)
                 if l[:1] in '+-' and not l.startswith(('+++', '---'))]
            if not d:
                continue
            kind = 'HLE' if len(labels & want) < 0.5 * max(1, len(want)) else 'EDIT'
            print(f'{path.name}\tf_0x{fn:x}\t{kind}\tlabels={len(labels & want)}/{len(want)}\tdiff={len(d)}')
            if args.show and int(args.show, 16) == fn:
                print('\n'.join(d))


if __name__ == '__main__':
    main()
