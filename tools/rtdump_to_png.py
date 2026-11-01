#!/usr/bin/env python3
"""Render targets dumped by the deko3d renderer (sdmc:/switch/gow3/dk_dump_targets) to PNGs.

Usage: rtdump_to_png.py <rtdump dir> [out dir]
Files: f<frame>_<address>_<w>x<h>_fmt<DkImageFormat>_s<swapped>.bin, linear texels.
"""
import os
import re
import sys

import numpy as np
from PIL import Image

# DkImageFormat values (deko3d.h)
R8, R16F, R32F, RG16F, RGBA8, RGBA16F, RGBA8_SRGB, RGB10A2, RG11B10F = 1, 5, 10, 17, 28, 32, 47, 52, 54


def unpack_11_11_10(v):
    def f(bits, mant):
        e = (bits >> mant) & 0x1f
        m = bits & ((1 << mant) - 1)
        out = np.where(e == 0, m / (1 << mant) * 2.0 ** -14, (1 + m / (1 << mant)) * 2.0 ** (e.astype(np.float64) - 15))
        return np.where(e == 31, 65504.0, out)
    return np.stack([f(v & 0x7ff, 6), f((v >> 11) & 0x7ff, 6), f((v >> 22) & 0x3ff, 5)], -1)


def to_rgb(data, w, h, fmt):
    if fmt in (RGBA8, RGBA8_SRGB):
        return np.frombuffer(data, np.uint8).reshape(h, w, 4)[..., :3].astype(np.float64) / 255, False
    if fmt == R8:
        a = np.frombuffer(data, np.uint8).reshape(h, w).astype(np.float64) / 255
        return np.stack([a] * 3, -1), False
    if fmt == RGBA16F:
        return np.frombuffer(data, np.float16).reshape(h, w, 4)[..., :3].astype(np.float64), True
    if fmt == RG16F:
        a = np.frombuffer(data, np.float16).reshape(h, w, 2).astype(np.float64)
        return np.concatenate([a, np.zeros((h, w, 1))], -1), True
    if fmt == R16F:
        a = np.frombuffer(data, np.float16).reshape(h, w).astype(np.float64)
        return np.stack([a] * 3, -1), True
    if fmt == R32F:
        a = np.frombuffer(data, np.float32).reshape(h, w).astype(np.float64)
        return np.stack([a] * 3, -1), True
    if fmt == RGB10A2:
        v = np.frombuffer(data, np.uint32).reshape(h, w)
        return np.stack([(v & 0x3ff), (v >> 10) & 0x3ff, (v >> 20) & 0x3ff], -1).astype(np.float64) / 1023, False
    if fmt == RG11B10F:
        return unpack_11_11_10(np.frombuffer(data, np.uint32).reshape(h, w)), True
    return None, False


def main():
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else src
    os.makedirs(out, exist_ok=True)
    pat = re.compile(r"f(\d+)_([0-9a-f]+)_(\d+)x(\d+)_fmt(\d+)_s(\d)\.bin")
    for name in sorted(os.listdir(src)):
        m = pat.fullmatch(name)
        if not m:
            continue
        w, h, fmt, swapped = int(m[3]), int(m[4]), int(m[5]), int(m[6])
        with open(os.path.join(src, name), "rb") as f:
            data = f.read()
        try:
            rgb, hdr = to_rgb(data, w, h, fmt)
        except ValueError:
            print(f"{name}: {len(data)} bytes, incompleto")
            continue
        if rgb is None:
            print(f"{name}: formato {fmt} nao suportado")
            continue
        if swapped:
            rgb = rgb[..., ::-1]
        rgb = np.nan_to_num(rgb)
        if hdr:  # HDR / data targets: scaled to their 99th percentile
            top = np.percentile(np.abs(rgb), 99) or 1.0
            rgb = np.abs(rgb) / top
        img = (np.clip(rgb, 0, 1) * 255).astype(np.uint8)
        Image.fromarray(img).save(os.path.join(out, name[:-4] + ".png"))
        print(f"{name}: {w}x{h} fmt {fmt}{' (BGRA)' if swapped else ''}")


if __name__ == "__main__":
    main()
