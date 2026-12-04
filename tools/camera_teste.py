#!/usr/bin/env python3
"""Camera test (A270): loads a harvested checkpoint, records the camera every frame (live_cmd "camlog 1") while Kratos
walks left and right to the edges of the framing (sys-botbase setStick), then fetches gow3.log and camlog.bin.

    CMDS="vigia cam 40 144" python3 tools/camera_teste.py <checkpoint> <rounds> <nro|-> <tag> [out dir]

CMDS: extra live commands ("|" between them) sent with camlog 1, after the checkpoint loaded. Each round: full left
3 s, stop, full right 3 s, stop, half left 3 s, stop, half right 3 s, stop. MOVES="x,y,s|x,y,s|..." replaces the
round (left stick x, y in -32767..32767, y > 0 up, for s seconds, then 0.8 s stopped). MENU_CAM=1: after the
rounds, opens the settings menu (+ and -), saves Sistema > Camera (A272) and fetches the newest diagnostico/camera_*.bin.
SHOTS=1: a screenshot after each move (<tag>_r<round>_<move>.jpg). MENU_SHOT=1: the settings menu opened, shot, closed.
Sys-botbase only at home.
"""
import os
import subprocess
import sys
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(ROOT, "tools"))
os.chdir(ROOT)
import colheita  # noqa: E402

LIVE = "/switch/gow3/live_cmd.txt"


def walk(c, x, secs, y=0):
    c.stick("LEFT", x, y)
    time.sleep(secs)
    c.stick("LEFT", 0, 0)
    time.sleep(0.8)


def main():
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    name, rounds, nro, tag = sys.argv[1:5]
    out = sys.argv[5] if len(sys.argv) > 5 else "out/capturas/2026-12-02_camera"
    os.makedirs(out, exist_ok=True)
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
            time.sleep(20)
            cmds = ["camlog 1"] + [x.strip() for x in os.environ.get("CMDS", "").split("|") if x.strip()]
            c.write(LIVE, "\n".join(cmds) + "\n")
            time.sleep(5)  # the watchdog reads live_cmd.txt every ~3 s
            img = c.shot()
            if img:
                img.save(f"{out}/{tag}_inicio.jpg")
            moves = [(-32767, 0, 3.0), (32767, 0, 3.0), (-16000, 0, 3.0), (16000, 0, 3.0)]
            if os.environ.get("MOVES"):
                moves = [tuple(float(v) for v in m.split(",")) for m in os.environ["MOVES"].split("|") if m.strip()]
            for r in range(int(rounds)):
                for i, (x, y, secs) in enumerate(moves):
                    walk(c, int(x), secs, int(y))
                    if os.environ.get("SHOTS") == "1":
                        img = c.shot()
                        if img:
                            img.save(f"{out}/{tag}_r{r}_{i}.jpg")
                print(f"rodada {r + 1} feita", flush=True)
            img = c.shot()
            if img:
                img.save(f"{out}/{tag}_fim.jpg")
            if os.environ.get("MENU_SHOT") == "1":  # the settings menu over the game, shot, closed (nothing saved)
                c.send("press PLUS")
                c.send("press MINUS")
                time.sleep(0.3)
                c.send("release MINUS")
                c.send("release PLUS")
                time.sleep(1.5)
                img = c.shot()
                if img:
                    img.save(f"{out}/{tag}_menu.jpg")
                c.click("B")
                time.sleep(1.0)
            if os.environ.get("MENU_CAM") == "1":
                c.send("press PLUS")
                c.send("press MINUS")
                time.sleep(0.3)
                c.send("release MINUS")
                c.send("release PLUS")
                time.sleep(1.5)
                for _ in range(4):  # Video, Clock, Overlay, Jogo, Sistema
                    c.click("R")
                    time.sleep(0.4)
                c.click("DDOWN")
                time.sleep(0.4)
                c.click("A")
                time.sleep(1.5)
                img = c.shot()
                if img:
                    img.save(f"{out}/{tag}_menu.jpg")
                c.click("B")
                time.sleep(1.0)
            c.write(LIVE, "camlog 0\n")
            time.sleep(5)
    finally:
        try:
            c.stick("LEFT", 0, 0)
            c.write(colheita.USER + "colheita_atual", "0")
            print("colheita_atual = 0", flush=True)
        except OSError:
            print("AVISO: colheita_atual nao voltou para 0", flush=True)
    try:
        c.bot.s.close()
    except OSError:
        pass
    subprocess.run(["python3", "tools/swbot.py", colheita.IP, "raw", "killGame"], timeout=60)
    time.sleep(4)
    files = [("/switch/gow3/gow3.log", f"{tag}_gow3.log"), ("/switch/gow3/camlog.bin", f"{tag}_camlog.bin")]
    if os.environ.get("MENU_CAM") == "1":
        import swbot
        b = swbot.Bot(colheita.IP)
        cams = sorted(os.path.basename(n.split(" ")[-1]) for n in b.file_list("/switch/gow3/diagnostico") if "camera_" in n)
        b.s.close()
        print("gravacoes da camera:", cams, flush=True)
        if cams:
            files.append(("/switch/gow3/diagnostico/" + cams[-1], f"{tag}_menu_camera.bin"))
    for src, dst in files:
        subprocess.run(["python3", "tools/swbot.py", colheita.IP, "get", src, f"{out}/{dst}"], timeout=300)
    return 0


if __name__ == "__main__":
    sys.exit(main())
