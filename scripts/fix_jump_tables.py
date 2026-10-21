#!/usr/bin/env python3
"""Find indirect `jmp reg` sites that are switch jump tables and make them local gotos.

Usage:
  fix_jump_tables.py [--dry-run]

- Auto-generated cluster files (recompiled_cluster*.c): the whole function is regenerated
  with jump-table aware discovery, so every case target gets a label.
- Hand-edited files: the dispatch line is patched in place with a switch when every case
  label already exists in the function; otherwise the site is only reported.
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

SITE_RE = re.compile(r'^L_0x([0-9a-f]+):\n(\s*)x64_dispatch\(ctx, (ctx->r[a-z0-9]+)\); return;\n', re.M)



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
        auto = path.name.startswith('recompiled_cluster')
        edits = []  # (start, end, replacement)
        for fn, start, end in functions(text):
            body = text[start:end]
            sites = [(int(m.group(1), 16), m) for m in SITE_RE.finditer(body)]
            if not sites:
                continue
            get_function_instructions(code, fn)
            tables = [(ip, m) for ip, m in sites if ip in JUMP_TABLES]
            if not tables:
                continue
            # Functions without hand-written code (logs/comments) are safe to regenerate too
            pristine = not re.search(r'fprintf|/\*|//', body)
            if auto or pristine:
                edits.append((start, end, translate(recomp, code, fn) + '\n'))
                print(f'{path.name}: f_0x{fn:x} regenerada ({len(tables)} jump table(s))')
                continue
            new_body = body
            for ip, m in tables:
                targets = sorted(set(JUMP_TABLES[ip][0]))
                missing = [t for t in targets if f'L_0x{t:x}:' not in body]
                if missing:
                    print(f'{path.name}: f_0x{fn:x} jmp@0x{ip:x} NAO corrigido; labels ausentes: '
                          + ' '.join(hex(t) for t in missing))
                    continue
                ind, reg = m.group(2), m.group(3)
                sw = [f'L_0x{ip:x}:', f'{ind}switch ({reg} - ctx->image_base) {{']
                sw += [f'{ind}    case 0x{t:x}ULL: goto L_0x{t:x};' for t in targets]
                sw += [f'{ind}    default: x64_dispatch(ctx, {reg}); return;', f'{ind}}}', '']
                new_body = new_body.replace(m.group(0), '\n'.join(sw), 1)
                print(f'{path.name}: f_0x{fn:x} jmp@0x{ip:x} -> switch com {len(targets)} casos')
            if new_body != body:
                edits.append((start, end, new_body))
        if edits and not args.dry_run:
            for start, end, rep in sorted(edits, reverse=True):
                text = text[:start] + rep + text[end:]
            path.write_text(text)


if __name__ == '__main__':
    main()
