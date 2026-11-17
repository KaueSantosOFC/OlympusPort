#!/usr/bin/env python3
"""Profile-guided optimisation of the recompiled game code (switch/Makefile PGO=gen / PGO=use).

    pgo.py <ip> pull      the counts (.gcda) the console wrote to sdmc:/switch/gow3/pgo -> out/pgo
    pgo.py status         what out/pgo holds

Step 1: build with `make PGO=gen`, install switch/gow3_switch_pgogen.nro as the game, play, and send
live_cmd "pgo" (the counts are written to the SD card; each send adds what came after the last).
Step 2: `pgo.py <ip> pull`, then `make PGO=use` (build_pgouse) gives switch/gow3_switch.nro.

libgcov names each file after its object file's absolute path with '/' as '#'
(#w#switch#build_pgogen#game_015.gcda); the use build reads it under its own object directory
(#w#switch#build_pgouse#...), so the files are renamed on the way.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

REMOTE = "/switch/gow3/pgo"
LOCAL = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "out", "pgo"))


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == "status":
        names = sorted(os.listdir(LOCAL)) if os.path.isdir(LOCAL) else []
        total = sum(os.path.getsize(os.path.join(LOCAL, n)) for n in names)
        print(f"{len(names)} arquivos, {total / 1048576:.1f} MB em {LOCAL}")
        return 0
    if len(sys.argv) < 3 or sys.argv[2] != "pull":
        print(__doc__)
        return 2
    from swbot import Bot  # noqa: E402

    bot = Bot(sys.argv[1], timeout=120)
    lines = bot.file_list(REMOTE)
    names = [line.split(" ", 2)[2] for line in lines if line.startswith("F ") and line.endswith(".gcda")]
    if not names:
        print("nenhum .gcda em " + REMOTE)
        return 1
    os.makedirs(LOCAL, exist_ok=True)
    total = 0
    for i, name in enumerate(sorted(names)):
        data = bot.file_read(f"{REMOTE}/{name}")
        local = name.replace("#build_pgogen#", "#build_pgouse#")
        with open(os.path.join(LOCAL, local), "wb") as f:
            f.write(data)
        total += len(data)
        print(f"  {i + 1}/{len(names)} {local} ({len(data) >> 10} KB)")
    print(f"{len(names)} arquivos, {total / 1048576:.1f} MB -> {LOCAL}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
