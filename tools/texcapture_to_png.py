#!/usr/bin/env python3
"""Guest textures dumped by the deko3d capture (L+R+ZL+ZR) to PNGs.

Usage: texcapture_to_png.py <rtdump dir> [out dir]
Files: f<frame>_tex_<address>_<w>x<h>_<data>_<number>.bin, the loaded level, detiled
(BC1 = data 35, BC3 = 37 as 4x4 blocks; 8_8_8_8 = 10 and 8 = 1 as texels).
"""
import io
import os
import re
import struct
import sys

from PIL import Image


def dds(data, w, h, fourcc):
    head = struct.pack("<4sIIIIIII44sII4sIIIIIIIIII", b"DDS ", 124, 0x81007, h, w, len(data), 0, 1, b"\0" * 44,
                       32, 4, fourcc, 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0)
    return Image.open(io.BytesIO(head + data))


def main():
    src = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else src
    os.makedirs(out, exist_ok=True)
    pat = re.compile(r"f(\d+)_tex_([0-9a-f]+)_(\d+)x(\d+)_(\d+)_(\d+)\.bin")
    for name in sorted(os.listdir(src)):
        m = pat.fullmatch(name)
        if not m:
            continue
        w, h, dfmt = int(m[3]), int(m[4]), int(m[5])
        with open(os.path.join(src, name), "rb") as f:
            data = f.read()
        try:
            if dfmt == 35:
                img = dds(data, w, h, b"DXT1")
            elif dfmt == 37:
                img = dds(data, w, h, b"DXT5")
            elif dfmt == 10:
                img = Image.frombytes("RGBA", (w, h), data[: w * h * 4])
            elif dfmt == 1:
                img = Image.frombytes("L", (w, h), data[: w * h])
            else:
                print(f"{name}: formato {dfmt} nao suportado")
                continue
            img.convert("RGBA").save(os.path.join(out, name[:-4] + ".png"))
            print(f"{name}: {w}x{h} formato {dfmt}")
        except Exception as e:  # a short or odd file: reported, the rest go on
            print(f"{name}: {e}")


if __name__ == "__main__":
    main()
