#!/usr/bin/env python3
"""A287 (plan B): PSHUFB with a mask from a register (not a constant: shuffles.py leaves those) as one AArch64 TBL.

The recompiler writes pshufb as a loop over the 16 bytes (a branch per byte: bit 7 of the mask byte gives 0, else
the byte of the source its low 4 bits name). 2026-12-07, Olympus city fight: f_0x2beb90 (the top game function, 3.7% of
all samples, on WorkerThread0) spent most of its time in four of those loops back to back. TBL gives 0 for an index
>= 16, so tbl(a, b & 0x8F) is pshufb(a, b) exactly: bit 7 set leaves an index >= 128, else the index is b & 0x0F.
Run after the other passes (live_calls.py, shuffles.py, spin_local.py, inline_leaves.py); refuses processed files.
Usage: pshufb_tbl.py [--dry]
"""
import sys
from pathlib import Path

GAME = Path(__file__).resolve().parent.parent / 'switch' / 'source' / 'game'
MARK = '/* variable pshufb as one tbl (scripts/pshufb_tbl.py) */'
LOOP = 'for (int i = 0; i < 16; i++) r[0 + i] = (XV_u8(b)[0 + i] & 0x80) ? 0 : XV_u8(a)[0 + (XV_u8(b)[0 + i] & 15)];'
TBL = 'r = (xv_u8)vqtbl1q_u8((uint8x16_t)XV_u8(a), vandq_u8((uint8x16_t)XV_u8(b), vdupq_n_u8(0x8F)));'
# the unpromoted form (X64Vec unions, 32 bytes): only the low 16 bytes are set, the rest stays zero (memset before)
LOOP_U = 'for (int i = 0; i < 16; i++) r.u8[0 + i] = (b.u8[0 + i] & 0x80) ? 0 : a.u8[0 + (b.u8[0 + i] & 15)];'
TBL_U = 'vst1q_u8(r.u8, vqtbl1q_u8(vld1q_u8(a.u8), vandq_u8(vld1q_u8(b.u8), vdupq_n_u8(0x8F))));'


def main():
    dry = '--dry' in sys.argv
    files = sorted(GAME.glob('game_*.c'))
    for path in files:
        if MARK in path.read_text()[:4096]:
            raise SystemExit('%s: already processed' % path.name)
    total = 0
    for path in files:
        text = path.read_text()
        n = text.count(LOOP) + text.count(LOOP_U)
        total += n
        if n and not dry:
            path.write_text(MARK + '\n' + text.replace(LOOP, TBL).replace(LOOP_U, TBL_U))
    print('%d pshufb loops rewritten%s' % (total, ' (dry)' if dry else ''))


if __name__ == '__main__':
    main()
