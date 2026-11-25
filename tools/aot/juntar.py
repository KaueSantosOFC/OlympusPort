#!/usr/bin/env python3
"""Joins the output of several tools/aot "gerar" runs (one per core, each on a share of the program lines) into the
files the console reads from sdmc:/switch/gow3/ (A176):

    juntar.py <saida> <pasta1> [pasta2 ...]

tcache_aot.bin / tcache_aot.idx  the pre-loading cache and its index (gow3_render_dk.cpp OpenAotCache): one record per
                                 program and specialization (the first one met), the index rebuilt
dksh_pack.bin / dksh_pack.idx    the module pack (OpenModulePack), one copy per module hash

A folder with only dksh_pack.bin/.idx (the console's pack, copied from the SD) adds its modules: the ones the console
compiled itself, which its own translation cache (tcache_r2.bin) still names (A180: lost with a new pack, they were
looked for one by one at start).
"""
import os
import struct
import sys

AOT_MAGIC, IDX_MAGIC, PACK_MAGIC = 0x31415447, 0x31495447, 0x584B4447
ENTRY = struct.Struct('<QQQB7xQI4x')  # AotIndexEntry, 48 bytes
PACK_ENTRY = struct.Struct('<QII')


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out, shards = sys.argv[1], sys.argv[2:]
    os.makedirs(out, exist_ok=True)
    version = None
    programs = set()
    entries = []
    modules = set()
    pack_entries = []
    with open(os.path.join(out, 'tcache_aot.bin'), 'wb') as tc, open(os.path.join(out, 'dksh_pack.bin'), 'wb') as pk:
        tc_at, pk_at = 12, 0
        tc.write(b'\0' * 12)
        for d in shards:
            idx_path = os.path.join(d, 'tcache_aot.idx')
            if os.path.exists(idx_path):
                idx = open(idx_path, 'rb').read()
                magic, ver, count = struct.unpack_from('<IQI', idx, 0)
                if magic != IDX_MAGIC:
                    sys.exit('%s: indice invalido' % d)
                if version is None:
                    version = ver
                elif ver != version:
                    sys.exit('%s: outra versao do cache (%016x, esperado %016x)' % (d, ver, version))
                with open(os.path.join(d, 'tcache_aot.bin'), 'rb') as src:
                    for i in range(count):
                        vs, ps, targets, rect, offset, size = ENTRY.unpack_from(idx, 16 + i * ENTRY.size)
                        src.seek(offset)
                        rec = src.read(size)
                        if len(rec) != size or struct.unpack_from('<QQQ', rec, 0) != (vs, ps, targets):
                            print('%s: registro %d cortado ou fora do lugar' % (d, i))
                            continue
                        spec = struct.unpack_from('<Q', rec, 32)[0]
                        if (vs, ps, targets, rect, spec) in programs:
                            continue
                        programs.add((vs, ps, targets, rect, spec))
                        tc.write(struct.pack('<I', size) + rec)
                        entries.append(ENTRY.pack(vs, ps, targets, rect, tc_at + 4, size))
                        tc_at += 4 + size
            pidx = open(os.path.join(d, 'dksh_pack.idx'), 'rb').read()
            if len(pidx) < 8 or struct.unpack_from('<II', pidx, 0) != (PACK_MAGIC, 1):
                sys.exit('%s: pacote de modulos invalido' % d)
            psize = os.path.getsize(os.path.join(d, 'dksh_pack.bin'))
            with open(os.path.join(d, 'dksh_pack.bin'), 'rb') as src:
                for at in range(8, len(pidx) - PACK_ENTRY.size + 1, PACK_ENTRY.size):
                    h, offset, size = PACK_ENTRY.unpack_from(pidx, at)
                    if h in modules or offset + size > psize:
                        continue
                    src.seek(offset)
                    data = src.read(size)
                    if data[:4] != b'DKSH':
                        continue
                    modules.add(h)
                    pk.write(data)
                    pack_entries.append(PACK_ENTRY.pack(h, pk_at, size))
                    pk_at += size
        if version is None:
            sys.exit('nenhuma pasta com tcache_aot.idx')
        tc.seek(0)
        tc.write(struct.pack('<IQ', AOT_MAGIC, version))
    with open(os.path.join(out, 'tcache_aot.idx'), 'wb') as f:
        f.write(struct.pack('<IQI', IDX_MAGIC, version, len(entries)))
        f.write(b''.join(entries))
    with open(os.path.join(out, 'dksh_pack.idx'), 'wb') as f:
        f.write(struct.pack('<II', PACK_MAGIC, 1))
        f.write(b''.join(pack_entries))
    print('%d programas (%.1f MB), %d modulos (%.1f MB), versao %016x' % (len(entries), tc_at / 1048576, len(modules), pk_at / 1048576, version))


if __name__ == '__main__':
    main()
