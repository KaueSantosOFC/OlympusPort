#!/usr/bin/env python3
"""Where the game threads' CPU goes, by kind (A277): the X64Ctx sync around calls, the translated code (memory, flags,
SIMD, the rest) and the runtime. Resolves every sampled PC of perfil.txt with addr2line -i (devkitA64 in its container)
against the build's ELF, and reads the generated sources of that build for the call lines.

    perfil_sincronia.py <perfil.txt> <elf> [first window] [last window]

The sources must be the ones the ELF was built from: switch/source/game as it is now, or FONTES=<dir> holding
switch/source/game of that build (e.g. a backup unpacked there)."""
import collections
import functools
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
THREADS = ('main', 'WorkerThread0', 'WorkerThread1', 'WorkerThread2', 'brbDriver')


def resolve(pcs, elf):
    with tempfile.TemporaryDirectory() as d:
        open(os.path.join(d, 'pcs.txt'), 'w').write('\n'.join('0x%x' % p for p in pcs) + '\n')
        rel = os.path.relpath(os.path.abspath(elf), os.path.abspath(ROOT))
        out = subprocess.run(['podman', 'run', '--rm', '--security-opt', 'label=disable', '-v', os.path.abspath(ROOT) + ':/w',
                              '-v', d + ':/sp', '-w', '/w', 'docker.io/devkitpro/devkita64:latest', 'sh', '-c',
                              '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-addr2line -a -i -e %s < /sp/pcs.txt' % rel],
                             capture_output=True, text=True, check=True).stdout
    chains, cur = {}, None
    for line in out.split('\n'):
        line = line.strip()
        if line.startswith('0x'):
            cur = int(line, 16)
            chains[cur] = []
        elif line and cur is not None:
            chains[cur].append(line)
    return chains


@functools.lru_cache(None)
def source(path):
    p = os.path.join(os.environ.get('FONTES', ROOT), path.replace('/w/', '', 1))
    try:
        return open(p, errors='replace').read().split('\n')
    except OSError:
        return []


def kind(chain):
    if not chain:
        return 'sem linha'
    m = re.match(r'(\S+):(\d+)', chain[0])
    if not m:
        return 'sem linha'
    base, ln = m.group(1).split('/')[-1], int(m.group(2))
    outer = [x for x in chain if '/game/game_' in x]
    if base == 'x64simd.h' and ln in (198, 199):
        return 'sincronia (vetores ctx)'
    if outer:
        mo = re.match(r'(\S+):(\d+)', outer[-1])
        lines = source(mo.group(1))
        t = lines[int(mo.group(2)) - 1] if lines else ''
        if 'X64_CALL' in t or 'ctx->r' in t:
            return 'sincronia (chamada/registradores)'
        if base.startswith('game_'):
            if 'F_' in t.split('=')[0]:
                return 'codigo traduzido: flags'
            if 'X64_ADDR' in t or 'xv_ld' in t or 'xv_st' in t:
                return 'codigo traduzido: memoria'
            return 'codigo traduzido: resto'
        if base == 'x64simd.h':
            return 'codigo traduzido: SIMD'
        return 'codigo traduzido: helper ' + base
    return 'runtime: ' + base


def main():
    perfil, elf = sys.argv[1], sys.argv[2]
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    last = int(sys.argv[4]) if len(sys.argv) > 4 else 1 << 30
    samples = collections.Counter()
    window = -1
    for line in open(perfil):
        m = re.match(r'janela (\d+)', line)
        if m:
            window = int(m.group(1))
            continue
        p = line.split()
        if first <= window <= last and len(p) == 3 and p[1].startswith('0x') and p[0] in THREADS:
            samples[int(p[1], 16)] += int(p[2])
    chains = resolve(sorted(samples), elf)
    by = collections.Counter()
    for pc, c in samples.items():
        by[kind(chains.get(pc, []))] += c
    total = sum(by.values())
    print('amostras', total)
    for k, v in by.most_common(14):
        print('%7d %5.1f%%  %s' % (v, 100.0 * v / total, k))


if __name__ == '__main__':
    main()
