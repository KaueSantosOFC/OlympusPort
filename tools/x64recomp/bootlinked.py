# SPDX-License-Identifier: GPL-2.0-or-later
"""Reader for out/boot-linked.bin ("G3PROBE5"), the linked image the Switch loader consumes.

Layout (little-endian u64 unless noted), mirrored from switch/source/main.c:load_game_image:
  magic[8], size, entry, nsegments, nrelocs, nimports, flags, procparam, main_tls[4],
  nmodules, modules[n]{base,size,init,tls_address,tls_memsz,tls_filesz,tls_module},
  nbindings, bindings[n]{import_index, vaddr, _}, segments[n]{vaddr,memsz,flags},
  import_names[n][128], relocs[n]{target, kind, value(i64), addend(i64)}, image[size]
"""
import struct
from pathlib import Path


class BootLinked:
    def __init__(self, path):
        d = Path(path).read_bytes()
        if d[:8] != b'G3PROBE5':
            raise ValueError('not a G3PROBE5 image')
        o = 8
        (self.size, self.entry, ns, nr, ni, self.flags, self.procparam) = struct.unpack_from('<7Q', d, o)
        o += 56
        self.main_tls = struct.unpack_from('<4Q', d, o)
        o += 32
        mc, = struct.unpack_from('<Q', d, o)
        o += 8
        self.modules = [dict(zip(('base', 'size', 'init', 'tls_address', 'tls_memsz', 'tls_filesz', 'tls_module'),
                                 struct.unpack_from('<7Q', d, o + 56 * i))) for i in range(mc)]
        o += 56 * mc
        bc, = struct.unpack_from('<Q', d, o)
        o += 8
        self.bindings = [struct.unpack_from('<3Q', d, o + 24 * i) for i in range(bc)]
        o += 24 * bc
        self.segments = [struct.unpack_from('<3Q', d, o + 24 * i) for i in range(ns)]
        o += 24 * ns
        self.import_names = [d[o + 128 * i:o + 128 * (i + 1)].split(b'\0')[0].decode() for i in range(ni)]
        o += 128 * ni
        self.relocs = [struct.unpack_from('<QQqq', d, o + 32 * i) for i in range(nr)]
        o += 32 * nr
        self.image = d[o:o + self.size]

    def plt_address(self, import_index, plt_start=0x2e9c90):
        return plt_start + 16 * import_index


if __name__ == '__main__':
    import sys
    b = BootLinked(sys.argv[1] if len(sys.argv) > 1 else 'out/boot-linked.bin')
    print('size', hex(b.size), 'entry', hex(b.entry), 'main_tls', [hex(x) for x in b.main_tls])
    for m in b.modules:
        print({k: hex(v) for k, v in m.items()})
    print(len(b.import_names), 'imports;', len(b.relocs), 'relocs;', len(b.bindings), 'bindings')
