#!/usr/bin/env python3
"""Stage registers of every shader in the WADs (session 218, pre-loading step 1).

A linked shader in a WAD is the Gnmx header (fixed part 60 bytes for PS, 40 for VS; layout as GOW3rehooked's
shader_catalog.cpp Header() reads it: +3 usage slot count, +8 offset to the code, +12 0xffffffff, then the stage
registers), its input usage slots and semantics, then the ISA and the OrbShdr footer.
stage_regs.py <WAD dir> <hashmap.tsv> <out.tsv>: one line per (our code hash): stage and register words.
Local analysis only (derived from the game)."""
import mmap, struct, sys, os
src, hm, out = sys.argv[1], sys.argv[2], sys.argv[3]
maps = {}
def mm(w):
    if w not in maps:
        fh = open(os.path.join(src, w), 'rb')
        maps[w] = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)
    return maps[w]
done = {}
for l in open(hm):
    fnv, aes, t, fetch, w, o = l.rstrip('\n').split('\t')
    t, o = int(t), int(o)
    if fnv in done or t not in (0, 1):
        continue
    m = mm(w)
    hdr = -1
    for p in range(o - 4, max(0, o - 0x1000), -4):
        if struct.unpack_from('<I', m, p + 12)[0] == 0xffffffff and p + struct.unpack_from('<I', m, p + 8)[0] == o:
            hdr = p
            break
    if hdr < 0:
        done[fnv] = (t, None)
        continue
    if t == 0:   # PS: rsrc1 rsrc2 z_format col_format ena addr in_control baryc db_shader_control cb_shader_mask
        regs = struct.unpack_from('<10I', m, hdr + 16)
    else:        # VS: rsrc1 rsrc2 vs_out_config pos_format pa_cl_vs_out_cntl
        regs = struct.unpack_from('<5I', m, hdr + 16)
    done[fnv] = (t, regs, o - hdr, m[hdr + 3])
with open(out, 'w') as f:
    ok = 0
    for fnv, v in done.items():
        if v[1] is None:
            f.write(f'{fnv}\t{v[0]}\t-\n')
            continue
        ok += 1
        f.write(f'{fnv}\t{v[0]}\t' + ' '.join(f'{x:x}' for x in v[1]) + f'\t{v[2]}\t{v[3]}\n')
print(f'{len(done)} shaders, cabecalho achado em {ok}')
