#!/usr/bin/env python3
"""Automated fight benchmark over sys-botbase (log 214): the same inputs every round.

    fight_bench.py <ip> [--load 35] [--fight 90] [--period 6] [--ab "urgent 1 | urgent 0"] [--ab "..."]

Several --ab run one after the other in the same fight, each for --fight seconds.

With the game open on its main menu (nothing pressed yet): B twice (the PS4's cross: continue
and load the save), wait --load seconds for the level, start the in-game A/B (live_cmd "abcmd"),
press Y (the PS4's square: light attack) about 7 times a second for --fight seconds while the
left stick swings from side to side (it breaks the enemies' grabs) and B (cross: a jump, or
"restart from the last checkpoint" after a death) every 10 s, then read live.txt's first line
(fps and audio faults of each side) and stop the A/B (side B, the reference, is applied again).
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from swbot import Bot  # noqa: E402

LIVE = "/switch/gow3/live.txt"
CMD = "/switch/gow3/live_cmd.txt"


def first_line(bot):
    try:
        return bot.file_read(LIVE).decode("utf-8", "replace").split("\n", 1)[0]
    except Exception as e:  # the file is rewritten every 6 s; a read can catch it mid-rename
        return f"(live.txt: {e})"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ip")
    ap.add_argument("--load", type=float, default=35.0, help="seconds from the second B to the fight")
    ap.add_argument("--fight", type=float, default=90.0, help="seconds of attacking")
    ap.add_argument("--period", type=int, default=6, help="A/B side length in seconds")
    ap.add_argument("--ab", action="append", help='"<command A> | <command B>" (repeatable)')
    ap.add_argument("--no-menu", action="store_true", help="already in the level: skip the B presses and the wait")
    a = ap.parse_args()
    if not a.ab:
        a.ab = ["urgent 1 | urgent 0"]
    bot = Bot(a.ip, timeout=60)

    before = first_line(bot)
    time.sleep(6.5)
    if first_line(bot) == before:
        print("o jogo nao parece estar aberto (live.txt parado)")
        return 1
    if not a.no_menu:
        print("menu: B, B")
        bot.send("click B")
        time.sleep(1.5)
        bot.send("click B")
        t_end = time.time() + a.load
        while time.time() < t_end:
            time.sleep(min(10.0, max(0.0, t_end - time.time())))
            print("  carregando:", first_line(bot)[:110])
    results = []
    for ab in a.ab:
        a_cmd, b_cmd = [s.strip() for s in ab.split("|", 1)]
        bot.file_write(CMD, f"abcmd {a.period} {a_cmd} | {b_cmd}\n".encode())
        print(f"A/B [{a_cmd}] | [{b_cmd}] a cada {a.period} s; atacando por {a.fight:.0f} s")
        start = time.time()
        next_report = start + 15
        next_jump = start + 10
        side = 1
        while time.time() - start < a.fight:
            bot.send("click Y")
            side = -side
            bot.send(f"setStick LEFT {32767 if side > 0 else -32768} 0")
            time.sleep(0.14)
            if time.time() >= next_jump:
                next_jump += 10
                bot.send("click B")
            if time.time() >= next_report:
                next_report += 15
                print(f"  {time.time() - start:4.0f} s:", first_line(bot)[first_line(bot).find("| audio"):])
        bot.send("setStick LEFT 0 0")
        time.sleep(6.5)  # one more live.txt with the last side counted
        result = first_line(bot)
        # back to side B (the reference) so the next --ab starts clean; the watchdog reads the
        # command file every 3 s, so wait for it before the next one is written
        bot.file_write(CMD, f"abcmd 0 {b_cmd}\n".encode())
        time.sleep(4)
        print("RESULTADO:", result)
        results.append((ab, result))
    print()
    for ab, r in results:
        print(f"[{ab}] ->", r[r.find("A/B"):] if "A/B" in r else r)
    return 0


if __name__ == "__main__":
    sys.exit(main())
