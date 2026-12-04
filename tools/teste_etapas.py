#!/usr/bin/env python3
"""Fight test (A260): loads a harvested checkpoint on the console, runs tools/bench_luta.py, fetches gow3.log.

    AB="cmd A | cmd B" python3 tools/teste_etapas.py <checkpoint> <seconds> <nro|-> <tag> [out dir]

<nro> is installed first unless "-". The log goes to <out dir>/<tag>_gow3.log (default out/capturas/2026-12-02_etapas),
screenshots to <tag>_inicio.jpg / <tag>_fim.jpg. colheita_atual always goes back to "0". Console control through
sys-botbase: only at home, while testing.
"""
import os
import subprocess
import sys
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tools"))
os.chdir(ROOT)
import colheita  # noqa: E402


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    name, secs, nro, tag = sys.argv[1:5]
    out = sys.argv[5] if len(sys.argv) > 5 else "out/capturas/2026-12-02_etapas"
    os.makedirs(out, exist_ok=True)
    # sys-botbase serves one connection at a time: the install (its own connection) before ours
    subprocess.run(["python3", "tools/swbot.py", colheita.IP, "raw", "killGame"], timeout=60)
    time.sleep(3)
    if nro != "-":
        subprocess.run(["python3", "tools/swbot.py", colheita.IP, "put", nro, "/switch/gow3/gow3_switch.nro"], timeout=300)
    c = colheita.Console()
    try:
        c.write(colheita.USER + "colheita_atual", name)
        ok = False
        for attempt in range(2):
            t0 = colheita.open_game(c)
            if colheita.reach_load(c, t0):
                ok = True
                break
        print("carregou" if ok else "FALHOU", flush=True)
        if ok:
            time.sleep(30)
            img = c.shot()
            if img:
                img.save(f"{out}/{tag}_inicio.jpg")
            c.bot.s.close()
            ab = ["--ab", os.environ["AB"]] if os.environ.get("AB") else []
            subprocess.run(["python3", "tools/bench_luta.py", secs] + ab, timeout=int(float(secs)) + 120)
            c = colheita.Console()
            img = c.shot()
            if img:
                img.save(f"{out}/{tag}_fim.jpg")
    finally:
        try:
            c.write(colheita.USER + "colheita_atual", "0")
            print("colheita_atual = 0", flush=True)
        except OSError:
            print("AVISO: colheita_atual nao voltou para 0", flush=True)
    try:
        c.bot.s.close()
    except OSError:
        pass
    subprocess.run(["python3", "tools/swbot.py", colheita.IP, "raw", "killGame"], timeout=60)  # the open log cannot be read
    time.sleep(4)
    subprocess.run(["python3", "tools/swbot.py", colheita.IP, "get", "/switch/gow3/gow3.log", f"{out}/{tag}_gow3.log"], timeout=300)
    return 0


if __name__ == "__main__":
    sys.exit(main())
