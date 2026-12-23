#!/usr/bin/env python3
"""A337: a translated ret no longer stores its return address in ctx->rip.

The recompiler writes x86 "ret" as "ctx->rip = *(uint64_t*)rsp; rsp += 8; return;": a load from the guest stack and a
store to the context at each of the ~9000 returns. Nothing reads ctx->rip to decide anything: the C return is the
return, and the only readers are the crash report, the watchdog and a few logs, which print it. X64_CALL_DIRECT stopped
writing it in the same change (x64ctx.h), so ctx->rip now holds the last target or return address of the dispatcher
(x64ctx.c), and the history of calls stays in rva_hist. The return lines were 1165 of 69457 samples of the game
threads (Olympia, 2026-12-19), 147 of them on the store and ~190 on the load.

Run after the other passes (pacote.py PASSES; game_hooks.py matches the original text); refuses processed files.
Usage: ret_rip.py [--dry]
"""
import re
import sys
from pathlib import Path

GAME = Path(__file__).resolve().parent.parent / 'switch' / 'source' / 'game'
MARK = '/* returns without the ctx->rip store (scripts/ret_rip.py) */'
RET = re.compile(r'ctx->rip = \*\(uint64_t\*\)(R_rsp|ctx->rsp); (?=\1 \+= 8;)')


def main():
    dry = '--dry' in sys.argv
    total = 0
    for path in sorted(GAME.glob('game_*.c')):
        text = path.read_text()
        if MARK in text[:4096]:
            raise SystemExit('%s: already processed' % path.name)
        new, n = RET.subn('', text)
        total += n
        if n and not dry:
            path.write_text(MARK + '\n' + new)
    left = sum(p.read_text().count('ctx->rip = *(uint64_t*)') for p in GAME.glob('game_*.c')) if not dry else 0
    print('%d returns without the ctx->rip store%s%s' % (total, ' (dry)' if dry else '',
                                                        ', %d left' % left if left else ''))


if __name__ == '__main__':
    main()
