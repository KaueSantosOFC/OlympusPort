#!/usr/bin/env python3
"""Automatic fight benchmark (A200+) through sys-botbase: everyone immortal (live_cmd "vidainf 3"), Kratos attacking
by himself (a combo of Y = Square and X = Triangle, the stick pushed now and then so he turns to the enemies), FPS
read from live.txt. Run from the repo root, with the game in a fight (the opening one: its enemies keep coming).

    bench_luta.py <seconds> [--ab "A | B"] [--sem-vida] [--cmd "linha"] [--entrar]

--ab "A | B"   an in-game A/B (abcmd 6) over the same stretch, the console's own count of each side's frames
--sem-vida     leaves "vidainf" alone (otherwise it is set to 3 at the start and back to 0 at the end)
--cmd "linha"  one more live_cmd line at the start (e.g. "gpuperfil 60"; sys-botbase serves one client at a time)
--entrar       right after loading the "Cidade de Olimpia" save (4th in the list): Kratos starts by a cave; out of it
               (left, then forward until a short cutscene), then a double jump gliding forward lands in the plaza
               where the Helios fight is (2026-12-14). Check with a screenshot that the fight is on.

Local testing only: the controller sys-botbase attaches is a virtual one; the player can put the real one down."""
import os
import re
import sys
import time

sys.path.insert(0, 'tools')
from swbot import Bot, console_ip

IP = console_ip()
COMBO = ['Y', 'Y', 'Y', 'X', 'Y', 'Y', 'X', 'X']


def put_cmd(bot, line):
    bot.file_write('/switch/gow3/live_cmd.txt', (line + '\n').encode())


def fps_lines(text):
    return [(int(m.group(1)), float(m.group(2))) for m in re.finditer(r'\[FPS\] t=(\d+)s frame \d+: ([\d.]+) fps', text)]


def entrar(pad):
    """From the save's cave to the Helios fight's plaza (the camera turns sideways after the first steps)"""
    pad.send('setStick LEFT -0x7FFF 0x0000')
    time.sleep(5)
    pad.send('setStick LEFT 0x0000 0x7FFF')  # forward: out of the cave, a short cutscene, then the rocks
    time.sleep(6)
    pad.send('click B')  # Cross: jump, again and held: glide
    time.sleep(0.35)
    pad.send('press B')
    time.sleep(2.5)
    pad.send('release B')
    time.sleep(1.0)
    pad.send('setStick LEFT 0x0000 0x0000')
    time.sleep(32)  # the titan's cutscene, then the landing in the plaza (tested 2026-12-14: the fight on by then)


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    seconds = float(args[0])
    ab = args[args.index('--ab') + 1] if '--ab' in args else None
    vida = '--sem-vida' not in args
    extra = args[args.index('--cmd') + 1] if '--cmd' in args else None
    pad = files = Bot(IP, timeout=60)  # one connection (sys-botbase serves one client): buttons and files
    if '--entrar' in args:
        entrar(pad)
    if vida:
        put_cmd(files, 'vidainf 3')
        time.sleep(4)
    if ab:
        put_cmd(files, f'abcmd 6 {ab}')
        time.sleep(4)
    if extra:
        put_cmd(files, extra)
        time.sleep(4)
    seen = {}
    # live.txt also keeps some lines from the session's start: only windows after this point count
    start_t = max([t for t, f in fps_lines(files.file_read('/switch/gow3/live.txt').decode('utf-8', 'replace'))] or [0])
    t0 = time.time()
    last_read = t0
    i = 0
    try:
        while time.time() - t0 < seconds:
            b = COMBO[i % len(COMBO)]
            pad.send(f'click {b}')
            i += 1
            if i % 24 == 0:  # turn a little: the enemies around stay in reach
                pad.send('setStick LEFT 0x4000 0x0000')
                time.sleep(0.25)
                pad.send('setStick LEFT 0x0000 0x0000')
            time.sleep(0.33)
            if time.time() - last_read >= 10:
                last_read = time.time()
                text = files.file_read('/switch/gow3/live.txt').decode('utf-8', 'replace')
                for t, f in fps_lines(text):
                    if t > start_t and t not in seen:
                        seen[t] = f
                        print(f'  t={t}s {f:.1f} fps', flush=True)
    finally:
        pad.send('setStick LEFT 0x0000 0x0000')
        text = files.file_read('/switch/gow3/live.txt').decode('utf-8', 'replace')
        first = text.split('\n', 1)[0]
        for t, f in fps_lines(text):
            if t > start_t:
                seen.setdefault(t, f)
        if ab:
            print('A/B:', first[first.find('A/B'):][:480] if 'A/B' in first else '(sem resultado no live.txt)')
            put_cmd(files, f'abcmd 0 {ab.split("|")[1].strip()}')
            time.sleep(4)
        if vida:
            put_cmd(files, 'vidainf 0')
    vals = [f for t, f in sorted(seen.items())][1:]  # the first window began before the run
    if vals:
        vals_sorted = sorted(vals)
        print(f'FPS em {len(vals)} janelas de 10 s: media {sum(vals) / len(vals):.2f}, min {vals_sorted[0]:.1f}, '
              f'max {vals_sorted[-1]:.1f}')


if __name__ == '__main__':
    main()
