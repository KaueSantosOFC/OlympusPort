#!/usr/bin/env python3
"""PS4 shader binaries in the game's WADs (session 218, pre-loading investigation).

shader_scan.py <WAD dir> <out dir>
For every "OrbShdr" footer (AmdGpu::BinaryInfo): the code is found back through its first
instruction (s_mov_b32 vcc_hi, imm: code + (imm+1)*8 = footer), hashed like the renderer's
ShaderCode (FNV-1a 64 over the dwords up to the first s_endpgm). Writes shaders.tsv (one line
per occurrence: wad, offset, type, length, hash) and a summary. Local analysis only: the output
is derived from the game and is never distributed."""
import mmap, struct, glob, os, sys, collections

def scan(path):
    out = []
    with open(path, 'rb') as fh:
        if os.path.getsize(path) == 0:
            return out
        mm = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)
        i = mm.find(b'OrbShdr')
        while i != -1:
            if i + 12 <= len(mm):
                bits = struct.unpack_from('<I', mm, i + 8)[0]
                typ, length = (bits >> 2) & 0xf, bits >> 8
                lo = max(0, i - length - 4096)
                j = mm.rfind(b'\xff\x03\xeb\xbe', lo, i)
                code = None
                while j != -1:
                    if j + 8 <= len(mm) and j + (struct.unpack_from('<I', mm, j + 4)[0] + 1) * 8 == i:
                        code = j
                        break
                    j = mm.rfind(b'\xff\x03\xeb\xbe', lo, j)
                h = 0
                if code is not None:
                    h = 1469598103934665603
                    for w in range(16384):
                        if code + 4 * w + 4 > len(mm):
                            break
                        x = struct.unpack_from('<I', mm, code + 4 * w)[0]
                        h = ((h ^ x) * 1099511628211) & 0xffffffffffffffff
                        if x == 0xbf810000:
                            break
                out.append((code if code is not None else -1, i, typ, length, h))
            i = mm.find(b'OrbShdr', i + 7)
        mm.close()
    return out

def main():
    src, dst = sys.argv[1], sys.argv[2]
    os.makedirs(dst, exist_ok=True)
    by_type = collections.defaultdict(set)
    pairs = set()
    nocode = 0
    with open(os.path.join(dst, 'shaders.tsv'), 'w') as tsv:
        for path in sorted(glob.glob(os.path.join(src, '*.WAD'))):
            wad = os.path.basename(path)
            prev = None
            for code, foot, typ, length, h in scan(path):
                if code < 0:
                    nocode += 1
                tsv.write(f'{wad}\t{code}\t{typ}\t{length}\t{h:016x}\n')
                by_type[typ].add(h)
                if prev and prev[2] == 1 and typ == 0 and code >= 0 and code - prev[1] < 1 << 16:
                    pairs.add((prev[4], h))
                prev = (code, foot, typ, length, h)
    with open(os.path.join(dst, 'summary.txt'), 'w') as s:
        for t in sorted(by_type):
            s.write(f'tipo {t}: {len(by_type[t])} unicos\n')
        s.write(f'pares VS->PS adjacentes unicos: {len(pairs)}\nsem codigo achado: {nocode}\n')
    with open(os.path.join(dst, 'pairs.tsv'), 'w') as p:
        for vs, ps in sorted(pairs):
            p.write(f'{vs:016x}\t{ps:016x}\n')
    print(open(os.path.join(dst, 'summary.txt')).read())

if __name__ == '__main__':
    main()
