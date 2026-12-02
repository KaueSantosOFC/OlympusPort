#!/usr/bin/env python3
"""Colheita (harvest, A259): opens every recorded checkpoint on the console and plays a little in each one, so the
renderer translates (and records in receitas_proprias.tsv) the programs of every place someone has reached.

    colheita.py [--tempo 60] [--so NOME,NOME] [--refazer] [--lista]

The runtime (src/runtime_savedata.c) copies every save the game opens or writes to
sdmc:/switch/gow3/user/colheita/<WAD>_<camera>/. Here, for each one: writes its name to
sdmc:/switch/gow3/user/colheita_atual (every save the game then opens to read is that checkpoint, and its writes go
to colheita_lixo/: the player's saves stay as they were), opens the game from the HOME menu, skips the intro, opens
Carregar and confirms the first save, waits for the load, moves Kratos around for --tempo seconds (walks, rolls,
attacks, jumps), takes a screenshot to out/colheita/<name>.jpg and closes the game. The screens are recognised by
comparing regions of the screenshot with out/colheita/modelos (menu, dificuldade, dialogo).
Progress: out/colheita/feitos.tsv (done checkpoints are skipped unless --refazer). colheita_atual always goes back to
"0" at the end, Ctrl+C included. Console control through sys-botbase: only at home, while testing.
"""
import io
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import swbot  # noqa: E402
from PIL import Image, ImageChops, ImageStat  # noqa: E402

IP = swbot.console_ip()
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
OUT = os.path.join(ROOT, "out", "colheita")
USER = "/switch/gow3/user/"
REGIONS = {"menu": (270, 95, 690, 225), "dificuldade": (270, 95, 690, 225), "dialogo": (262, 140, 1018, 200)}
LIMIT = 6.0  # mean difference (0-255) under which a screen matches its model


def log(*a):
    print("[colheita]", *a, flush=True)


class Console:
    def __init__(self):
        self.bot = swbot.Bot(IP, timeout=120.0)
        self.models = {}
        for name, box in REGIONS.items():
            img = Image.open(os.path.join(OUT, "modelos", name + ".jpg"))
            self.models[name] = self.crop(img, box)

    @staticmethod
    def crop(img, box):
        return img.convert("L").crop(box).resize((84, 26))

    def reconnect(self):
        try:
            self.bot.s.close()
        except OSError:
            pass
        self.bot = swbot.Bot(IP, timeout=120.0)

    def send(self, line):
        for attempt in range(3):
            try:
                self.bot.send(line)
                return
            except OSError:
                time.sleep(2)
                self.reconnect()

    def kill(self):
        try:
            self.bot.cmd("killGame")  # answers one line ("err none" with no game open)
        except OSError:
            self.reconnect()

    def click(self, button):
        self.send("click " + button)

    def stick(self, side, x, y):
        self.send("setStick %s %d %d" % (side, x, y))

    def shot(self):
        for attempt in range(3):
            try:
                return Image.open(io.BytesIO(self.bot.screenshot()))
            except (OSError, ValueError):
                time.sleep(2)
                self.reconnect()
        return None

    def screen(self, img):
        if img is None:
            return None, 999.0
        best, dist = None, 999.0
        for name, model in self.models.items():
            d = ImageStat.Stat(ImageChops.difference(self.crop(img, REGIONS[name]), model)).mean[0]
            if d < dist:
                best, dist = name, d
        return (best if dist < LIMIT else None), dist

    def write(self, path, text):
        self.bot.file_write(path, text.encode())

    def checkpoints(self):
        names = []
        for line in self.bot.file_list(USER + "colheita"):
            kind, name = line.split(" ", 1)[0], line.split(" ")[-1]
            if kind == "D" and not name.endswith(".sce_sys"):
                names.append(name)
        return sorted(names)


def open_game(c):
    c.kill()
    time.sleep(4)
    c.click("A")  # HOME: the last played tile
    time.sleep(6)
    c.click("A")  # our launcher: start now
    return time.time()


def reach_load(c, t0, limit=180):
    """From the launch to the confirmed save: True when the load started"""
    last_b = 0
    while time.time() - t0 < limit:
        img = c.shot()
        name, dist = c.screen(img)
        now = time.time()
        if name == "menu":
            c.click("DDOWN")
            time.sleep(1.0)
            c.click("B")  # Carregar
            time.sleep(3.0)
            continue
        if name == "dialogo":
            c.click("B")  # the first save (every read is the checkpoint anyway)
            return True
        if name == "dificuldade":
            c.click("A")  # back to the menu (a B landed on Novo Jogo)
            time.sleep(2.0)
            continue
        if now - t0 > 25 and now - last_b > 8:
            c.click("B")  # skips the intro video
            last_b = now
        time.sleep(2.5)
    return False


def play(c, seconds):
    """Walks, rolls, attacks and jumps around the checkpoint (the camera follows Kratos)"""
    end = time.time() + seconds
    rnd = random.Random(1)
    dirs = [(0, 32767), (32767, 0), (0, -32767), (-32767, 0), (23000, 23000), (-23000, 23000), (23000, -23000),
            (-23000, -23000)]
    while time.time() < end:
        x, y = dirs[rnd.randrange(len(dirs))]
        c.stick("LEFT", x, y)
        for _ in range(rnd.randrange(2, 5)):
            act = rnd.random()
            if act < 0.35:
                c.click("Y")  # Square: light attack
            elif act < 0.55:
                c.click("X")  # Triangle: heavy attack
            elif act < 0.70:
                c.click("B")  # Cross: jump
            elif act < 0.85:
                c.stick("RIGHT", x, y)  # roll
                time.sleep(0.2)
                c.stick("RIGHT", 0, 0)
            time.sleep(0.6)
        c.stick("LEFT", 0, 0)
        time.sleep(0.3)
    c.stick("LEFT", 0, 0)
    c.stick("RIGHT", 0, 0)


def main():
    args = sys.argv[1:]
    seconds, only, redo, list_only = 60.0, None, False, False
    i = 0
    while i < len(args):
        if args[i] == "--tempo":
            seconds = float(args[i + 1])
            i += 2
        elif args[i] == "--so":
            only = set(args[i + 1].split(","))
            i += 2
        elif args[i] == "--refazer":
            redo = True
            i += 1
        elif args[i] == "--lista":
            list_only = True
            i += 1
        else:
            print(__doc__)
            return 2
    os.makedirs(OUT, exist_ok=True)
    done_path = os.path.join(OUT, "feitos.tsv")
    done = set()
    if os.path.exists(done_path) and not redo:
        for line in open(done_path):
            p = line.rstrip("\n").split("\t")
            if len(p) >= 2 and p[1] == "ok":
                done.add(p[0])
    c = Console()
    names = c.checkpoints()
    log("%d checkpoints no console" % len(names))
    if list_only:
        for n in names:
            print(("feito  " if n in done else "       ") + n)
        return 0
    todo = [n for n in names if (only is None or n in only) and n not in done]
    log("%d a visitar, %.0f s em cada" % (len(todo), seconds))
    try:
        for k, name in enumerate(todo):
            start = time.time()
            c.write(USER + "colheita_atual", name)
            ok = False
            for attempt in range(2):
                t0 = open_game(c)
                if reach_load(c, t0):
                    ok = True
                    break
                log("%s: nao cheguei ao Carregar (tentativa %d)" % (name, attempt + 1))
            if ok:
                time.sleep(25)  # the load
                play(c, seconds)
                img = c.shot()
                if img is not None:
                    img.save(os.path.join(OUT, name + ".jpg"))
            c.kill()
            time.sleep(3)
            with open(done_path, "a") as f:
                f.write("%s\t%s\t%.0f\n" % (name, "ok" if ok else "falhou", time.time() - start))
            log("[%d/%d] %s: %s em %.0f s" % (k + 1, len(todo), name, "ok" if ok else "falhou", time.time() - start))
    finally:
        try:
            c.write(USER + "colheita_atual", "0")
            log("colheita_atual = 0")
        except OSError:
            log("AVISO: nao consegui voltar colheita_atual para 0 no console")
    return 0


if __name__ == "__main__":
    sys.exit(main())
