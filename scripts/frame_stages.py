#!/usr/bin/env python3
"""A260: marks the stages of the game's frame loop f_0x1ea670 in the recompiled code (switch/source/game/*.c).

    python3 scripts/frame_stages.py          instrument (idempotent)
    python3 scripts/frame_stages.py --check  report whether it is instrumented

Before every call of f_0x1ea670 (direct, x64_dispatch to an import or through a vtable) it puts
gow3_stage(<call RVA>, <target>), and gow3_stage(1, 0) before its returns; x64ctx.c accumulates each stage's wall
time and main's time off its host in it, reported every 300 frames as [ETAPAS] in gow3.log. Run again after
scripts/recompile_all.py regenerates the game code (as scripts/game_hooks.py).
"""
import glob
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "switch", "source", "game")
FUNC = "void f_0x1ea670(X64Ctx *ctx) {"
MARK = "    /* gow3 frame_stages (scripts/frame_stages.py, A260) */"
DECL = "void gow3_stage(uint32_t site, uint64_t target); /* x64ctx.c (A260) */"


def main():
    path = None
    for p in sorted(glob.glob(os.path.join(ROOT, "game_*.c"))):
        with open(p, encoding="utf-8", errors="replace") as f:
            if "\n" + FUNC + "\n" in f.read():
                path = p
                break
    if not path:
        print("f_0x1ea670 nao encontrada")
        return 1
    with open(path, encoding="utf-8") as f:
        lines = f.read().split("\n")
    start = lines.index(FUNC)
    end = start + 1
    while lines[end] != "}":
        end += 1
    done = lines[start + 1] == MARK
    if "--check" in sys.argv:
        print("%s: %s" % (os.path.basename(path), "instrumentada" if done else "sem instrumentacao"))
        return 0
    if done:
        print("ja instrumentada (%s)" % os.path.basename(path))
        return 0
    label = None
    calls = rets = 0
    for i in range(start + 1, end):
        line = lines[i]
        m = re.match(r"^L_0x([0-9a-f]+):$", line)
        if m:
            label = m.group(1)
            continue
        new = re.sub(r"X64_CALL_DIRECT\(ctx, (0x[0-9a-f]+)ULL, ",
                     lambda m: "gow3_stage(0x%s, %sULL); X64_CALL_DIRECT(ctx, %sULL, " % (label, m.group(1), m.group(1)), line)
        new = re.sub(r"x64_dispatch\(ctx, ([^;]+)\);",
                     lambda m: "gow3_stage(0x%s, (uint64_t)(%s)); x64_dispatch(ctx, %s);" % (label, m.group(1), m.group(1)), new)
        if new != line:
            calls += 1
        new2 = re.sub(r"(^|\s)return;", r"\1gow3_stage(1, 0); return;", new)
        if new2 != new:
            rets += 1
        lines[i] = new2
    lines.insert(start + 1, MARK)
    # the declaration after the file's last #include
    last_inc = max(i for i, l in enumerate(lines) if l.startswith("#include"))
    if DECL not in lines:
        lines.insert(last_inc + 1, DECL)
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))
    print("%s: %d chamadas e %d retornos marcados" % (os.path.basename(path), calls, rets))
    return 0


if __name__ == "__main__":
    sys.exit(main())
