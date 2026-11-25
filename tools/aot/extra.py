#!/usr/bin/env python3
"""A round of the console's own recipes (A182): the extra pre-loading cache, small enough for the network.

    extra.py <pasta da geracao> <dksh_pack.idx principal> <saida>

<pasta da geracao>: the output of `gow3_aot gerar` on every receitas_proprias*.tsv (tcache_aot.bin/.idx and
dksh_pack.bin/.idx). Writes to <saida>:
  tcache_aot_extra.bin / .idx   its programs, as they are (the console reads it next to tcache_aot)
  dksh_extra.bin / .idx         its modules missing from the main pack (the console looks there after dksh_pack)
All four go to sdmc:/switch/gow3/ (tools/swbot.py put); the main cache and pack stay as they are.
"""
import os
import shutil
import struct
import sys

PACK_MAGIC = 0x584B4447
PACK_ENTRY = struct.Struct('<QII')


def pack_hashes(idx_path):
    d = open(idx_path, 'rb').read()
    if len(d) < 8 or struct.unpack_from('<II', d, 0) != (PACK_MAGIC, 1):
        sys.exit('%s: pacote invalido' % idx_path)
    return {PACK_ENTRY.unpack_from(d, at)[0] for at in range(8, len(d) - PACK_ENTRY.size + 1, PACK_ENTRY.size)}


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    made, main_idx, out = sys.argv[1:]
    os.makedirs(out, exist_ok=True)
    shutil.copyfile(os.path.join(made, 'tcache_aot.bin'), os.path.join(out, 'tcache_aot_extra.bin'))
    shutil.copyfile(os.path.join(made, 'tcache_aot.idx'), os.path.join(out, 'tcache_aot_extra.idx'))
    have = pack_hashes(main_idx)
    idx = open(os.path.join(made, 'dksh_pack.idx'), 'rb').read()
    entries, at_out = [], 0
    with open(os.path.join(made, 'dksh_pack.bin'), 'rb') as src, open(os.path.join(out, 'dksh_extra.bin'), 'wb') as dst:
        for at in range(8, len(idx) - PACK_ENTRY.size + 1, PACK_ENTRY.size):
            h, offset, size = PACK_ENTRY.unpack_from(idx, at)
            if h in have:
                continue
            src.seek(offset)
            data = src.read(size)
            if len(data) != size or data[:4] != b'DKSH':
                continue
            dst.write(data)
            entries.append(PACK_ENTRY.pack(h, at_out, size))
            at_out += size
    with open(os.path.join(out, 'dksh_extra.idx'), 'wb') as f:
        f.write(struct.pack('<II', PACK_MAGIC, 1) + b''.join(entries))
    count = struct.unpack_from('<I', open(os.path.join(out, 'tcache_aot_extra.idx'), 'rb').read(), 12)[0]
    print('extra: %d programas (%.1f KB), %d modulos novos (%.1f KB)' % (
        count, os.path.getsize(os.path.join(out, 'tcache_aot_extra.bin')) / 1024, len(entries), at_out / 1024))


if __name__ == '__main__':
    main()
