#!/usr/bin/env python3
"""Unattended test run on the console through sys-botbase (the user allowed it on 2026-11-30).

    autotest.py <nro> <out dir> [flag=value ...] [--launch DRIGHT,A] [--shots 25,35,45] [--keep]

Closes the game, installs the NRO (checked by md5) and the sdmc:/switch/gow3/<flag> files, starts the game from the
HOME menu with the --launch buttons (default: A, the last played tile), presses A on the launcher, takes screenshots
at the --shots seconds after the launch, closes the game (unless --keep) and fetches gow3.log into <out dir>.
"""
import hashlib
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import swbot  # noqa: E402

IP = swbot.console_ip()
GOW3 = "/switch/gow3/"


def bot():
    return swbot.Bot(IP, timeout=120.0)


def run(cmd):
    rc = os.system(cmd)
    if rc:
        raise SystemExit("falhou: " + cmd)


def main():
    args = sys.argv[1:]
    nro, out = args[0], args[1]
    flags, launch, shots, keep = [], ["A"], [25, 35, 45], False
    i = 2
    while i < len(args):
        a = args[i]
        if a == "--launch":
            launch = args[i + 1].split(",")
            i += 2
        elif a == "--shots":
            shots = [float(x) for x in args[i + 1].split(",")]
            i += 2
        elif a == "--keep":
            keep = True
            i += 1
        else:
            flags.append(a.split("=", 1))
            i += 1
    os.makedirs(out, exist_ok=True)
    me = os.path.join(os.path.dirname(os.path.abspath(__file__)), "swbot.py")
    sw = "timeout 400 python3 %s %s " % (me, IP)
    print("[auto] fechando o jogo", flush=True)
    os.system(sw + "raw killGame >/dev/null 2>&1")
    time.sleep(4)
    if nro != "-":
        print("[auto] instalando " + nro, flush=True)
        run(sw + "put %s %sgow3_switch.nro >/dev/null" % (nro, GOW3))
        check = os.path.join(out, "check.nro")
        run(sw + "get %sgow3_switch.nro %s >/dev/null" % (GOW3, check))
        want = hashlib.md5(open(nro, "rb").read()).hexdigest()
        got = hashlib.md5(open(check, "rb").read()).hexdigest()
        os.remove(check)
        if want != got:
            raise SystemExit("[auto] md5 diferente no console: %s x %s" % (got, want))
    for name, value in flags:
        local = os.path.join(out, "flag_" + name)
        with open(local, "w") as f:
            f.write(value)
        run(sw + "put %s %s%s >/dev/null" % (local, GOW3, name))
        print("[auto] %s = %s" % (name, value), flush=True)
    print("[auto] abrindo pelo HOME: " + ",".join(launch), flush=True)
    os.system(sw + "shot %s >/dev/null 2>&1" % os.path.join(out, "home.jpg"))
    for b in launch:
        run(sw + "click " + b)
        time.sleep(1.5)
    t0 = time.time()
    time.sleep(6)
    run(sw + "click A")  # the launcher: start now
    for t in shots:
        delay = t0 + t - time.time()
        if delay > 0:
            time.sleep(delay)
        name = os.path.join(out, "t%03d.jpg" % int(t))
        os.system(sw + "shot %s >/dev/null 2>&1" % name)
        print("[auto] captura de tela " + name, flush=True)
    if not keep:
        os.system(sw + "raw killGame >/dev/null 2>&1")
        time.sleep(3)
    run(sw + "get %sgow3.log %s >/dev/null" % (GOW3, os.path.join(out, "gow3.log")))
    print("[auto] log em " + os.path.join(out, "gow3.log"), flush=True)


if __name__ == "__main__":
    main()
