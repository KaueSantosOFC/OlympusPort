#!/usr/bin/env python3
"""Registers of translated shaders with the constant buffers as SSBOs or as UBOs (ConvertToUbo).

Usage (inside gow3-uam-build): ubo_regs.py <glsl dir> <work dir> [max shaders]
The dumps (glsl/dk_pNNN_vs|ps.glsl) already went through BoundStorageAccesses: the bounds are
removed first, then each variant is compiled with out/uam_host/uam and the DKSH register count
read (programs_off + 8, as DkshCost does).
  ssbo:  the dump as is (bounded storage reads)
  pick:  uvec4 blocks, gow3u_pick(data[i >> 2], i & 3) (what the renderer does now)
  float: float blocks of 16384 with std140 (stride 16: only 4096 words, for comparison)
"""
import re
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UAM = ROOT / 'out/uam_host/uam'
PICK = ("float gow3u_pick(vec4 v, uint c) { vec2 h = mix(v.xy, v.zw, bvec2(c >= 2u)); return mix(h.x, h.y, (c & 1u) != 0u); }\n"
        "uint gow3u_pick(uvec4 v, uint c) { return floatBitsToUint(gow3u_pick(uintBitsToFloat(v), c)); }\n"
        "int gow3u_pick(ivec4 v, uint c) { return floatBitsToInt(gow3u_pick(intBitsToFloat(v), c)); }\n")


def unbound(text):
    text = '\n'.join(l for l in text.split('\n') if not re.match(r'(uint|int) gow3_bi\(', l))
    out, i = [], 0
    while True:
        j = text.find('gow3_bi(', i)
        if j < 0:
            out.append(text[i:])
            return ''.join(out)
        out.append(text[i:j])
        k, depth, comma = j + 8, 1, -1
        while depth:
            c = text[k]
            if c == '(':
                depth += 1
            elif c == ')':
                depth -= 1
            elif c == ',' and depth == 1:
                comma = k
            k += 1
        out.append('(' + text[j + 8:comma] + ')')
        i = k


def matching(text, at):
    depth = 0
    for k in range(at, len(text)):
        if text[k] == '[':
            depth += 1
        elif text[k] == ']':
            depth -= 1
            if depth == 0:
                return k
    return -1


def to_ubo(text, mode):
    decl = re.compile(r'layout\(binding = (\d+), std430\) readonly buffer (\w+)\n\{\n    (float|uint|int) data\[\];\n\} (\w+);')
    blocks = {}

    def repl(m):
        b, blk, t, inst = int(m[1]), m[2], m[3], m[4]
        if b >= 14:
            return m[0]
        blocks[inst] = t
        vec = {'float': 'vec4', 'uint': 'uvec4', 'int': 'ivec4'}[t]
        return f'layout(binding = {b + 2}, std140) uniform {blk}_u\n{{\n    {vec} data[4096];\n}} gow3u_{inst};'
    text = decl.sub(repl, text)
    if not blocks:
        return text
    for inst in blocks:
        use = inst + '.data['
        pos = 0
        while True:
            u = text.find(use, pos)
            if u < 0:
                break
            if u and (text[u - 1].isalnum() or text[u - 1] == '_'):
                pos = u + 1
                continue
            o = u + len(inst) + 5
            c = matching(text, o)
            idx = text[o + 1:c]
            new = f'gow3u_pick(gow3u_{inst}.data[uint({idx}) >> 2u], uint({idx}) & 3u)'
            text = text[:u] + new + text[c + 1:]
            pos = u + len(new)
    first = text.find('uniform ')
    semi = text.find(';', text.find('}', first))
    return text[:semi + 1] + '\n' + PICK + text[semi + 1:]


def regs(src, stage, work, name):
    g = work / f'{name}.glsl'
    o = work / f'{name}.dksh'
    g.write_text(src)
    r = subprocess.run([str(UAM), '-s', stage, '-o', str(o), str(g)], capture_output=True)
    if r.returncode or not o.exists():
        return None
    d = o.read_bytes()
    off = struct.unpack_from('<I', d, 16)[0]
    return struct.unpack_from('<I', d, off + 8)[0]


def main():
    src_dir, work = Path(sys.argv[1]), Path(sys.argv[2])
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 60
    work.mkdir(parents=True, exist_ok=True)
    rows = []
    for f in sorted(src_dir.glob('dk_p*_vs.glsl'))[:limit] + sorted(src_dir.glob('dk_p*_ps.glsl'))[:limit]:
        stage = 'vert' if f.name.endswith('_vs.glsl') else 'frag'
        base = unbound(f.read_text())
        if 'readonly buffer' not in base:
            continue
        a = regs(f.read_text(), stage, work, f.stem + '_ssbo')
        b = regs(to_ubo(base, 'pick'), stage, work, f.stem + '_pick')
        if a and b:
            rows.append((f.stem, a, b))
    for name, a, b in rows:
        if b != a:
            print(f'{name}: ssbo {a} regs, ubo(pick) {b} regs')
    if rows:
        print(f'media: ssbo {sum(r[1] for r in rows) / len(rows):.1f}, ubo(pick) {sum(r[2] for r in rows) / len(rows):.1f} ({len(rows)} shaders)')


if __name__ == '__main__':
    main()
