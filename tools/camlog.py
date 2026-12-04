#!/usr/bin/env python3
"""Reads sdmc:/switch/gow3/camlog.bin (A270, camera_diag.c): one record per frame with the active camera's position,
Kratos' position and the axis the camera looks along. Prints the motion per frame and the frames where the camera
jumped (moved >= 3x both neighbours), with the frames around each.

    camlog.py <camlog.bin | camera_*.bin> [--todos] [--trocas]

A272 files start with "CAM2" and a record size: each record also has the selected camera's name, the one before, the
candidates (name, priority, weight), the script requests and the sticks. --trocas lists every change of the selected
camera with the frames around it.
"""
import math
import struct
import sys

REC = struct.Struct("<IIQ3f3f3fIIffIQQff10fffIffI")
REC2 = struct.Struct("<32s32sII" + "24sif" * 6 + "10f4iQ")


def cstr(b):
    return b.split(b"\0")[0].decode("latin-1")


def load(path):
    data = open(path, "rb").read()
    out = []
    base, size, v2 = 0, REC.size, False
    if data[:4] == b"CAM2":
        size = struct.unpack_from("<I", data, 4)[0]
        base, v2 = 8, True
        assert size == REC.size + REC2.size, size
    for i in range((len(data) - base) // size):
        v = REC.unpack_from(data, base + i * size)
        f, ms, cam, cx, cy, cz, kx, ky, kz, lx, ly, lz, flags, ticks, dt = v[:15]
        fov, nblend, node0, node1, w0, w1 = v[15:21]
        p0 = v[21:31]
        nfov0, nd4, def0, q_t, q_dur = v[31:36]
        r = dict(frame=f, ms=ms, cam=cam, c=(cx, cy, cz), k=(kx, ky, kz), look=(lx, ly, lz), flags=flags,
                 ticks=ticks, dt=dt, fov=fov, nblend=nblend, node0=node0, node1=node1, w0=w0, w1=w1, p0=p0,
                 nfov0=nfov0, nd4=nd4, def0=def0, q_t=q_t, q_dur=q_dur, sel="", prev="", cands=[], reqs=[],
                 p1=(), stick=(0, 0, 0, 0), buttons=0)
        if v2:
            w = REC2.unpack_from(data, base + i * size + REC.size)
            ncand, nreq = w[2], w[3]
            ents = [(cstr(w[4 + 3 * j]), w[5 + 3 * j], w[6 + 3 * j]) for j in range(6)]
            r.update(sel=cstr(w[0]), prev=cstr(w[1]), cands=ents[:min(ncand, 4)], ncand=ncand,
                     reqs=ents[4:4 + min(nreq, 2)], nreq=nreq, p1=w[22:32], stick=w[32:36], buttons=w[36])
        out.append(r)
    return out


def names(r):
    c = " ".join(f"{n}:{p}/{wt:.2f}" for n, p, wt in r["cands"]) + (" +" if r.get("ncand", 0) > 4 else "")
    q = " ".join(f"{n}x{p}/{wt:.2f}" for n, p, wt in r["reqs"])
    return f"sel {r['sel']} | cand {c}" + (f" | pedidos {q}" if q else "")


def dist(a, b):
    return math.sqrt(sum((x - y) ** 2 for x, y in zip(a, b)))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    recs = load(sys.argv[1])
    if len(recs) < 3:
        print("poucos registros:", len(recs))
        return 1
    for i, r in enumerate(recs):
        p = recs[i - 1] if i else None
        same = p is not None and p["cam"] == r["cam"] and r["frame"] == p["frame"] + 1
        r["dc"] = dist(r["c"], p["c"]) if same else None
        r["dk"] = dist(r["k"], p["k"]) if p is not None and r["flags"] & 2 and p["flags"] & 2 else None
        r["dl"] = dist(r["look"], p["look"]) if same else None
    spikes = []
    for i in range(1, len(recs) - 1):
        a, b, c = recs[i - 1]["dc"], recs[i]["dc"], recs[i + 1]["dc"]
        if None in (a, b, c):
            continue
        if b > 1e-4 and b >= 3 * max(a, c):
            spikes.append(i)
    cams = {}
    for r in recs:
        cams[r["cam"]] = cams.get(r["cam"], 0) + 1
    moving = [r["dc"] for r in recs if r["dc"] is not None]
    print(f"{len(recs)} quadros ({recs[0]['frame']}..{recs[-1]['frame']}, {(recs[-1]['ms'] - recs[0]['ms']) / 1000:.1f} s); "
          f"cameras: " + ", ".join(f"0x{c:x}={n}" for c, n in cams.items()))
    if moving:
        s = sorted(moving)
        print(f"camera por quadro: mediana {s[len(s) // 2]:.4f}, p90 {s[int(len(s) * 0.9)]:.4f}, max {s[-1]:.4f}; "
              f"{len(spikes)} picos (>= 3x os dois vizinhos)")
    changes = [i for i in range(1, len(recs)) if recs[i]["sel"] != recs[i - 1]["sel"]]
    if recs[0]["sel"] or changes:
        print(f"camera selecionada: {recs[0]['sel']!r} no inicio, {len(changes)} trocas")
    if "--trocas" in sys.argv:
        for i in changes:
            print(f"--- troca no quadro {recs[i]['frame']} (t={(recs[i]['ms'] - recs[0]['ms']) / 1000:.2f} s): "
                  f"{recs[i - 1]['sel']!r} -> {recs[i]['sel']!r}")
            for j in range(max(0, i - 4), min(len(recs), i + 3)):
                r = recs[j]
                d = dist(r["c"], r["k"])
                print(f"  {r['frame']:7d} kratos ({r['k'][0]:8.2f} {r['k'][1]:8.2f} {r['k'][2]:8.2f}) dist {d:5.1f} "
                      f"stick ({r['stick'][0]:6d},{r['stick'][1]:6d})  {names(r)}")
        return 0
    show = range(1, len(recs)) if "--todos" in sys.argv else sorted(spikes, key=lambda i: -recs[i]["dc"])[:12]
    for i in show:
        print(f"--- quadro {recs[i]['frame']} (t={recs[i]['ms'] / 1000:.2f} s)")
        for j in range(max(0, i - 3), min(len(recs), i + 4)):
            r = recs[j]
            dc = "-" if r["dc"] is None else f"{r['dc']:.4f}"
            dk = "-" if r["dk"] is None else f"{r['dk']:.4f}"
            dl = "-" if r["dl"] is None else f"{r['dl']:.4f}"
            mark = " <==" if j == i else ""
            print(f"  {r['frame']:7d} {r['ms'] / 1000:8.2f}s cam ({r['c'][0]:9.3f} {r['c'][1]:9.3f} {r['c'][2]:9.3f}) "
                  f"anda {dc:>8}  olhar muda {dl:>7}  kratos ({r['k'][0]:9.3f} {r['k'][1]:9.3f} {r['k'][2]:9.3f}) anda {dk:>8}{mark}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
