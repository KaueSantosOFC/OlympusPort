#!/usr/bin/env python3
"""Same place, two builds (A277): installs an NRO, opens the game, loads the checkpoint in colheita_atual (Carregar,
the first save), leaves Kratos standing there (everyone immortal, live_cmd "vidainf 3") for --tempo seconds and
fetches gow3.log and perfil.txt. colheita_atual is left as it was (it is not this tool's to reset).

    bench_ponto.py <nro> <out dir> [--tempo 150] [--ab CMD] [--espera 90]

--ab CMD     after --espera seconds standing, writes "CMD 1" / "CMD 0" to live_cmd.txt every 30 s (an A/B in one
             session: tools/bench_comparar.py --por CMD splits the FPS lines by the [CMD] line before them)

Console control through sys-botbase: only at home, while testing (the user allowed it on 2026-11-30).
"""
import hashlib
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import colheita  # noqa: E402

GOW3 = "/switch/gow3/"


def main():
    args = sys.argv[1:]
    nro, out = args[0], args[1]
    seconds = float(args[args.index("--tempo") + 1]) if "--tempo" in args else 150.0
    ab = args[args.index("--ab") + 1] if "--ab" in args else None
    wait_ab = float(args[args.index("--espera") + 1]) if "--espera" in args else 90.0
    os.makedirs(out, exist_ok=True)
    c = colheita.Console()
    print("[bench] colheita_atual =", c.bot.file_read(colheita.USER + "colheita_atual").decode().strip(), flush=True)
    c.kill()
    time.sleep(4)
    if nro != "-":
        data = open(nro, "rb").read()
        c.bot.file_write(GOW3 + "gow3_switch.nro", data)
        got = hashlib.md5(c.bot.file_read(GOW3 + "gow3_switch.nro")).hexdigest()
        if got != hashlib.md5(data).hexdigest():
            raise SystemExit("[bench] md5 diferente no console")
        print("[bench] instalada", nro, got[:8], flush=True)
    t0 = colheita.open_game(c)
    if not colheita.reach_load(c, t0):
        raise SystemExit("[bench] nao cheguei ao Carregar")
    print("[bench] carregando (%.0f s depois de abrir)" % (time.time() - t0), flush=True)
    time.sleep(30)
    c.write(GOW3 + "live_cmd.txt", "vidainf 3\n")
    start = time.time()
    print("[bench] parado no ponto por %.0f s" % seconds, flush=True)
    side = 1
    for k in range(int(seconds // 30)):
        time.sleep(30)
        img = c.shot()
        if img is not None:
            img.save(os.path.join(out, "t%03d.jpg" % int(time.time() - start)))
        if ab and time.time() - start >= wait_ab:
            c.write(GOW3 + "live_cmd.txt", "%s %d\n" % (ab, side))
            print("[bench] %s %d" % (ab, side), flush=True)
            side ^= 1
    time.sleep(max(0.0, seconds - (time.time() - start)))
    c.write(GOW3 + "live_cmd.txt", "vidainf 0\n" + ("%s 1\n" % ab if ab else ""))
    time.sleep(2)
    c.kill()
    time.sleep(4)
    for name in ("gow3.log", "perfil.txt"):
        open(os.path.join(out, name), "wb").write(c.bot.file_read(GOW3 + name))
    print("[bench] log e perfil em", out, flush=True)


if __name__ == "__main__":
    main()
