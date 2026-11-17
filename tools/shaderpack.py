#!/usr/bin/env python3
"""The Switch's compiled shader modules packed into one file, for the game to load at start.

    shaderpack.py [dir]       dir: the PC's copy of the shader cache (default out/shadercache),
                              holding dksh/*.dksh and, when copied back from the Switch, the
                              dksh_pack.bin/.idx the game appended to

Writes <dir>/pack/dksh_pack.bin and <dir>/pack/dksh_pack.idx; both go to sdmc:/switch/gow3/ (over
DBI's MTP). Format (switch/gpulib/shim/gow3_render_dk.cpp, OpenModulePack):
  dksh_pack.bin  the modules back to back
  dksh_pack.idx  "GDKX", version 1 (u32 each), then per module: hash u64, offset u32, size u32
A module's file name is its hash (%016x.dksh): the hash of its GLSL and UAM options, so modules
with the same hash are the same and later copies are skipped.
"""
import os
import struct
import sys

MAGIC = 0x584B4447  # "GDKX"


def read_pack(base):
    """hash -> bytes from an existing pack (the game's appends included)"""
    out = {}
    idx_path, bin_path = base + ".idx", base + ".bin"
    if not (os.path.exists(idx_path) and os.path.exists(bin_path)):
        return out
    idx = open(idx_path, "rb").read()
    data = open(bin_path, "rb").read()
    if len(idx) < 8 or struct.unpack_from("<II", idx, 0) != (MAGIC, 1):
        return out
    for at in range(8, len(idx) - 15, 16):
        h, off, size = struct.unpack_from("<QII", idx, at)
        if off + size <= len(data) and size > 64:
            out.setdefault(h, data[off:off + size])
    return out


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "out", "shadercache")
    root = os.path.normpath(root)
    modules = {}
    for name in sorted(os.listdir(os.path.join(root, "dksh"))):
        if not name.endswith(".dksh") or len(name) != 21:
            continue
        data = open(os.path.join(root, "dksh", name), "rb").read()
        if len(data) > 64:
            modules[int(name[:16], 16)] = data
    files = len(modules)
    for h, data in read_pack(os.path.join(root, "dksh_pack")).items():
        modules.setdefault(h, data)
    out_dir = os.path.join(root, "pack")
    os.makedirs(out_dir, exist_ok=True)
    offset = 0
    with open(os.path.join(out_dir, "dksh_pack.bin"), "wb") as b, open(os.path.join(out_dir, "dksh_pack.idx"), "wb") as i:
        i.write(struct.pack("<II", MAGIC, 1))
        for h in sorted(modules):
            data = modules[h]
            b.write(data)
            i.write(struct.pack("<QII", h, offset, len(data)))
            offset += len(data)
    print(f"{len(modules)} modulos ({files} de arquivos, {len(modules) - files} de um pacote), {offset / 1048576:.1f} MB -> {out_dir}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
