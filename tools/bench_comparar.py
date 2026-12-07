#!/usr/bin/env python3
"""Compares bench_ponto.py runs (A277): FPS, GPU time and the main thread's [ETAPAS] over the last N seconds of each
gow3.log (the standing stretch at the checkpoint).

    bench_comparar.py <dir> [<dir> ...] [--ultimos 120]
    bench_comparar.py <dir> --por CMD     the FPS lines of one session split by the last "[CMD] CMD N" before them
                                          (the first line after a switch is left out: its 10 s straddle both)
"""
import re
import sys


def summary(path, last):
    text = open(path, errors='replace').read()
    fps = [(int(m.group(1)), float(m.group(2)), float(m.group(3)))
           for m in re.finditer(r'\[FPS\] t=(\d+)s frame \d+: ([\d.]+) fps.*?GPU ([\d.]+) ms', text)]
    if not fps:
        return None
    end = fps[-1][0]
    sel = [f for f in fps if f[0] > end - last]
    etapas = [(float(m.group(1)), float(m.group(2)), float(m.group(3)))
              for m in re.finditer(r'\[ETAPAS\] 300 quadros: ([\d.]+) ms/quadro; main rodando ([\d.]+), bloqueado ([\d.]+)', text)]
    et = etapas[-max(1, len(sel) // 3):] if etapas else []
    mean = lambda xs: sum(xs) / len(xs) if xs else float('nan')
    rapid = re.findall(r'luzes rapidas \(luzrapida \d\): (\d+) programas com o VS rapido, (\d+) na fila', text)
    return {
        'janela': '%d-%d s' % (sel[0][0], sel[-1][0]),
        'fps': mean([f[1] for f in sel]),
        'gpu_ms': mean([f[2] for f in sel]),
        'quadro_ms': mean([e[0] for e in et]),
        'main_rodando': mean([e[1] for e in et]),
        'main_bloqueado': mean([e[2] for e in et]),
        'vs_rapido': rapid[-1] if rapid else '-',
        'crash': 'CRASH' if '[CRASH]' in text else '',
    }


def split_by(path, cmd):
    sides = {}
    state, fresh = None, False
    for line in open(path, errors='replace'):
        m = re.search(r'\[CMD\] %s (\d+)' % re.escape(cmd), line)
        if m:
            state, fresh = m.group(1), True
            continue
        m = re.search(r'\[FPS\] t=(\d+)s frame \d+: ([\d.]+) fps.*?GPU ([\d.]+) ms', line)
        if m and state is not None:
            if fresh:
                fresh = False
                continue
            sides.setdefault(state, []).append((float(m.group(2)), float(m.group(3))))
    for s in sorted(sides):
        v = sides[s]
        print('%s %s: %d linhas de 10 s, %.2f fps, GPU %.2f ms' % (cmd, s, len(v), sum(x[0] for x in v) / len(v),
                                                                sum(x[1] for x in v) / len(v)))


def main():
    args = sys.argv[1:]
    if '--por' in args:
        i = args.index('--por')
        split_by(args[0].rstrip('/') + '/gow3.log', args[i + 1])
        return
    last = 120
    if '--ultimos' in args:
        i = args.index('--ultimos')
        last = int(args[i + 1])
        del args[i:i + 2]
    for d in args:
        s = summary(d.rstrip('/') + '/gow3.log', last)
        if not s:
            print(d, 'sem linhas de FPS')
            continue
        print('%-40s %s: %.1f fps, GPU %.1f ms, quadro %.1f ms, main rodando %.1f / bloqueado %.1f ms, VS rapido %s %s' % (
            d, s['janela'], s['fps'], s['gpu_ms'], s['quadro_ms'], s['main_rodando'], s['main_bloqueado'], s['vs_rapido'], s['crash']))


if __name__ == '__main__':
    main()
