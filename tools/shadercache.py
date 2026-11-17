#!/usr/bin/env python3
"""The Switch's shader caches kept on the PC and loaded back over the network (sys-botbase).

    shadercache.py <ip> status          what is on the Switch and on the PC
    shadercache.py <ip> pull            Switch -> PC (out/shadercache/): translation caches and
                                        the DKSH modules the PC does not have yet
    shadercache.py <ip> push            PC -> Switch: the modules the Switch lacks, and each
                                        translation cache when the PC's copy is the larger one

The caches (switch/gpulib/shim/gow3_render_dk.cpp):
  sdmc:/switch/gow3/tcache*.bin   translation records (GCN -> GLSL results), one file per safe level
  sdmc:/switch/gow3/dksh/*.dksh   compiled modules, named by the hash of their GLSL and UAM options
A module's name fixes its content, so modules are only ever added. A translation cache is a log of
records appended by the game; the larger copy holds every record of the smaller one when both come
from the same history (pull after playing, push after the SD lost or cut its copy).
Only run it with the game closed: the game keeps the translation cache open for appends.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from swbot import Bot  # noqa: E402

REMOTE = "/switch/gow3"
LOCAL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "out", "shadercache")


def remote_listing(bot, path):
    """name -> size of the files in a Switch directory ({} when it does not exist)"""
    out = {}
    try:
        lines = bot.file_list(path)
    except (OSError, ValueError):
        return out  # no such directory
    for line in lines:
        parts = line.split(" ", 2)  # "F <size> <name>" or "D <name>"
        if parts[0] == "F" and len(parts) == 3:
            out[parts[2]] = int(parts[1])
    return out


def local_listing(path):
    if not os.path.isdir(path):
        return {}
    return {n: os.path.getsize(os.path.join(path, n)) for n in os.listdir(path) if os.path.isfile(os.path.join(path, n))}


def caches(listing):
    return {n: s for n, s in listing.items() if n.startswith("tcache") and n.endswith(".bin")}


def main():
    if len(sys.argv) < 3 or sys.argv[2] not in ("status", "pull", "push"):
        print(__doc__)
        return 2
    bot = Bot(sys.argv[1], timeout=120)
    op = sys.argv[2]
    os.makedirs(os.path.join(LOCAL, "dksh"), exist_ok=True)
    r_top, r_mod = caches(remote_listing(bot, REMOTE)), remote_listing(bot, REMOTE + "/dksh")
    l_top, l_mod = caches(local_listing(LOCAL)), local_listing(os.path.join(LOCAL, "dksh"))
    r_mod = {n: s for n, s in r_mod.items() if n.endswith(".dksh")}
    print(f"Switch: {len(r_mod)} modulos, caches {r_top}")
    print(f"PC:     {len(l_mod)} modulos, caches {l_top}")
    if op == "status":
        print(f"so no Switch: {len(set(r_mod) - set(l_mod))} modulos; so no PC: {len(set(l_mod) - set(r_mod))} modulos")
        return 0
    if op == "pull":
        names = sorted(set(r_mod) - set(l_mod))
        for i, n in enumerate(names):
            data = bot.file_read(f"{REMOTE}/dksh/{n}")
            with open(os.path.join(LOCAL, "dksh", n), "wb") as f:
                f.write(data)
            if i % 100 == 99:
                print(f"  {i + 1}/{len(names)} modulos")
        for n, size in r_top.items():
            if size > l_top.get(n, 0):
                data = bot.file_read(f"{REMOTE}/{n}")
                with open(os.path.join(LOCAL, n), "wb") as f:
                    f.write(data)
                print(f"  {n}: {size} bytes trazidos")
        print(f"{len(names)} modulos trazidos para {os.path.normpath(LOCAL)}")
        return 0
    # push
    names = sorted(set(l_mod) - set(r_mod))
    for i, n in enumerate(names):
        with open(os.path.join(LOCAL, "dksh", n), "rb") as f:
            data = f.read()
        tmp = f"{REMOTE}/dksh/{n}.tmp"
        bot.file_write(tmp, data)
        bot.cmd(f"fileRename {tmp} {REMOTE}/dksh/{n}")
        if i % 100 == 99:
            print(f"  {i + 1}/{len(names)} modulos")
    for n, size in l_top.items():
        if size > r_top.get(n, 0):
            with open(os.path.join(LOCAL, n), "rb") as f:
                data = f.read()
            print(f"  {n}: {bot.file_write(f'{REMOTE}/{n}', data)} ({size} bytes)")
    print(f"{len(names)} modulos enviados ao Switch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
