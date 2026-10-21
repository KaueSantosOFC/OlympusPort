#!/usr/bin/env python3
"""Regenerate hand-edited translated functions (guards/workarounds) from the binary.

Keeps functions whose hand-written lines call host services (heap, files, GPU, threads, ...),
since those are semantic HLE replacements rather than symptom patches.

Usage: regen_edited.py [--dry-run] FILE...
"""
import argparse, difflib, re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools/x64recomp'))
from scripts.add_cluster_auto import translate, TEXT_END  # noqa: E402
from scripts.add_missing_functions import get_function_instructions, JUMP_TABLES  # noqa: E402
from scripts.csource import functions  # noqa: E402
from scripts.diff_manual_edits import norm, LABEL_RE  # noqa: E402
from recompiler import X64Recompiler  # noqa: E402

# Host services used by hand-written HLE code
HOST_RE = re.compile(r'guest_heap|gow3_heap|malloc|free\(|memalign|fopen|fread|fwrite|deko3d|svc|thread|'
                     r'mutex|Mutex|armGetSystemTick|sdmc|fios|FIOS')
# Direct C calls to other recompiled functions also mark hand-written glue in non-generated files
KEEP_RE = re.compile(HOST_RE.pattern + r'|f_0x[0-9a-f]+\(ctx\)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('files', nargs='+')
    args = ap.parse_args()
    code = (ROOT / 'out/eboot.elf').read_bytes()[0x4000:0x4000 + TEXT_END]
    recomp = X64Recompiler(b'', 0)
    recomp.functions = {}
    recomp.jump_tables = JUMP_TABLES
    for name in args.files:
        path = ROOT / 'switch/source' / name
        text = path.read_text()
        edits, kept = [], []
        for fn, start, end in functions(text):
            if fn >= TEXT_END or fn < 0x100:
                continue
            body = text[start:end]
            want = {f'{i.ip:x}' for i in get_function_instructions(code, fn)}
            if len(set(LABEL_RE.findall(body)) & want) < 0.5 * max(1, len(want)):
                continue  # pure HLE replacement
            fresh = translate(recomp, code, fn)
            added = [l for l in difflib.unified_diff(norm(fresh), norm(body), lineterm='', n=0)
                     if l.startswith('+') and not l.startswith('+++')]
            if not added:
                continue
            if any(KEEP_RE.search(l) for l in added):
                kept.append(fn)
                continue
            edits.append((start, end, fresh + '\n'))
        print(f'{name}: regenerar {len(edits)}, manter {len(kept)}: ' + ' '.join(hex(k) for k in kept))
        if edits and not args.dry_run:
            for start, end, rep in sorted(edits, reverse=True):
                text = text[:start] + rep + text[end:]
            path.write_text(text)


if __name__ == '__main__':
    main()
