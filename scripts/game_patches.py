#!/usr/bin/env python3
"""Behaviour patches on the recompiled game code (switch/source/game/game_NNN.c), applied before
scripts/promote_regs.py. The sites are SpartanPort's (src/graphics_hook.h, CUSA01623 v01.02);
there they are x86 detours, here a condition in the translated C.

  Shadows      f_0x1b01e0 (the per-frame shadow job builder, casters list in rsi): with
               g_gfx_shadows == 0 rsi is cleared, the builder takes its own "no casters" path
               and no shadow map is drawn.
  Motion blur  0x16af5e, the `je` after `test dl, dl` in MotionBlurFX::execute (the camera-cut
               skip of the blur queue): taken when g_gfx_motion_blur == 0.
  Frame step   f_0x1ef9e0 (the engine's per-frame time step): the clamp of the frames elapsed
               (400 % / 4.0, rodata 0x35dca8 / 0x35dcac) read from g_engine_step instead.
  Bloom        0x161f05, the `je` after `cmp byte [rbx+0x469], 0` in fxBloom (its inactive path): taken when
               g_gfx_bloom == 0 and none of the title / pause / power-up menu flags (dwords at 0x4203d0, d4, d8)
               is set (GOW3rehooked's Bloom toggle). A256 applied it to the promoted game_012.c by hand.
  Health       0x503fe, `vmovss [r13+0x1cc], xmm0` (the character's health store; GOW3rehooked's
               InfiniteHealth, from Celogamez's GoldHEN cheat): with g_cheat_health and the byte at
               r13+0x298 zero (the player) the maximum at r13+0x1d0 is stored. Test runs only
               (live_cmd "vidainf 1"). A199 applied it to the promoted game_002.c by hand: on a
               regeneration it is to be added here in the pre-promotion form.

Usage: game_patches.py [files...]   (default: every game_NNN.c; files already patched are skipped)
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* game patches (scripts/game_patches.py) */'

PATCHES = [
    ('sombras',
     'void f_0x1b01e0(X64Ctx *ctx) {\n',
     'void f_0x1b01e0(X64Ctx *ctx) {\n    ' + MARK + '\n    if (!g_gfx_shadows) ctx->rsi = 0;\n'),
    ('motion blur',
     'L_0x16af5e:\n    if (ctx->zf) goto L_0x16b0cc;\n',
     'L_0x16af5e:\n    if (ctx->zf || !g_gfx_motion_blur) goto L_0x16b0cc; ' + MARK + '\n'),
    ('bloom',
     'L_0x161f05:\n    if (ctx->zf) goto L_0x1626ea;\n',
     'L_0x161f05:\n    { ' + MARK + ' extern volatile uint8_t g_gfx_bloom; if (ctx->zf || !(g_gfx_bloom || '
     '*(volatile uint32_t *)(ctx->image_base + 0x4203d0ULL) || *(volatile uint32_t *)(ctx->image_base + 0x4203d4ULL) || '
     '*(volatile uint32_t *)(ctx->image_base + 0x4203d8ULL))) goto L_0x1626ea; }\n'),
    ('passo do motor (limite)',
     'X64Vec b = xv_load((ctx->image_base + 0x35dca8ULL), 4);',
     'X64Vec b = xv_load((uintptr_t)&g_engine_step[0], 4);'),
    ('passo do motor (multiplicador)',
     'X64Vec r = xv_load((ctx->image_base + 0x35dcacULL), 4);',
     'X64Vec r = xv_load((uintptr_t)&g_engine_step[1], 4);'),
]


def process(path):
    text = path.read_text()
    if MARK in text:
        return []
    done = []
    for name, old, new in PATCHES:
        if text.count(old) == 1:
            text = text.replace(old, new)
            done.append(name)
    if done:
        path.write_text(text)
    return done


def main():
    files = [Path(a) for a in sys.argv[1:]] or sorted(GAME.glob('game_*.c'))
    applied = []
    for path in files:
        for name in process(path):
            applied.append(f'{name} ({path.name})')
    print('patches: ' + (', '.join(applied) if applied else 'nenhum'))


if __name__ == '__main__':
    main()
