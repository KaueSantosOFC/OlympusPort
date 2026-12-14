#!/usr/bin/env python3
"""GPU time by program from live_cmd "gpuperfil N" (2026-12-14): N frames, one every 30, measured draw by draw with a
wait for idle before each stamp; the renderer writes sdmc:/switch/gow3/gpuperfil.tsv when they are done.

    gpu_perfil.py baixar <saida.tsv>        fetch the table from the console (sys-botbase), then show it
    gpu_perfil.py <tabela.tsv> [--top N]    the costliest programs, by kind, the light loops' share
    gpu_perfil.py <a.tsv> <b.tsv>           two measurements side by side (same place: before and after a change)

The waits serialize the frame: the draws' sum is more than a normal frame takes. The fixed cost of a stamp (a wait
for idle and a report with nothing between, measured at the start of each of those frames) is taken off each draw:
the "ms" column is that net time, "ms_medido" the raw one. The shares are what counts. The occlusion by the pre-pass
works as in any frame (a draw it skips costs about nothing)."""
import sys

COLS_F = {'ms', 'pct', 'draws', 'vertices', 'amostras', 'voltas_luz', 'sem_amostra', 'ms_sem_amostra', 'ms_equal',
          'ms_escreve', 'ms_testa', 'ms_sem_prof', 'ms_medido'}
EFEITOS = {0: '', 1: 'dof', 2: 'dof', 3: 'part. distorcao', 4: 'part. suave', 5: 'part. difusa', 6: 'sombra contato'}


def ler(path):
    head, rows = {}, []
    with open(path, encoding='utf-8') as f:
        first = f.readline().strip()
        for kv in first.lstrip('# ').split()[1:]:
            k, v = kv.split('=')
            head[k] = float(v)
        cols = f.readline().rstrip('\n').split('\t')
        for line in f:
            vals = line.rstrip('\n').split('\t')
            if len(vals) != len(cols):
                continue
            r = dict(zip(cols, vals))
            r.setdefault('ms_medido', r['ms'])
            for k in COLS_F:
                r[k] = float(r[k])
            for k in ('programa', 'laco_luz', 'vs_rapido', 'vs_regs', 'ps_regs', 'efeito'):
                r[k] = int(r[k])
            rows.append(r)
    return head, rows


def tipo(r):
    kinds = {'EQUAL': r['ms_equal'], 'escreve prof': r['ms_escreve'], 'testa prof': r['ms_testa'], 'sem prof': r['ms_sem_prof']}
    return max(kinds, key=kinds.get)


def mostrar(path, top):
    head, rows = ler(path)
    total = sum(r['ms'] for r in rows) or 1
    print(f"{path}: {int(head.get('quadros', 0))} quadros; GPU {head.get('gpu_ms', 0):.1f} ms/quadro com as esperas, "
          f"draws {head.get('draws_ms', 0):.1f} ms medidos, {head.get('liquido_ms', head.get('draws_ms', 0)):.1f} ms liquidos "
          f"(carimbo {head.get('carimbo_us', 0):.1f} us), resto (troca de alvo, copias, compute) {head.get('resto_ms', 0):.1f} ms")
    grupos = {}
    for r in rows:
        g = 'VS com laco de luz' if r['laco_luz'] else (EFEITOS.get(r['efeito']) or tipo(r))
        a = grupos.setdefault(g, [0.0, 0.0, 0])
        a[0] += r['ms']
        a[1] += r['draws']
        a[2] += 1
    print('Por grupo:')
    for g, (ms, dr, n) in sorted(grupos.items(), key=lambda x: -x[1][0]):
        print(f'  {g:22s} {ms:6.2f} ms ({100 * ms / total:4.1f}%)  {dr:7.0f} draws  {n:4d} programas')
    sem = sum(r['ms_sem_amostra'] for r in rows)
    print(f'Draws que nao deixaram amostra: {sem:.2f} ms ({100 * sem / total:.1f}%), {sum(r["sem_amostra"] for r in rows):.0f} por quadro')
    lit = [r for r in rows if r['laco_luz']]
    if lit:
        v = sum(r['vertices'] for r in lit)
        voltas = sum(r['voltas_luz'] * r['vertices'] for r in lit) / v if v else 0
        rap = sum(r['ms'] for r in lit if r['vs_rapido'])
        print(f'Laco de luz: {sum(r["ms"] for r in lit):.2f} ms em {len(lit)} programas, {v / 1000:.0f} mil vertices, '
              f'{voltas:.1f} voltas por vertice; {rap:.2f} ms deles ja com o VS rapido')
    print(f'Os {top} programas mais caros:')
    print('  prog     ms     %   draws  mil vert  mil amostras  voltas  tipo           VS/PS regs  efeito')
    for r in rows[:top]:
        print(f"  {r['programa']:4d} {r['ms']:6.2f} {r['pct']:5.1f} {r['draws']:7.1f} {r['vertices'] / 1000:9.0f} "
              f"{r['amostras'] / 1000:13.0f} {r['voltas_luz']:7.1f}  {tipo(r):13s} {r['vs_regs']:4d}/{r['ps_regs']:<4d}"
              f"  {EFEITOS.get(r['efeito'], '')}{' luz' if r['laco_luz'] else ''}{' rapido' if r['vs_rapido'] else ''}")


def comparar(pa, pb, top):
    ha, ra = ler(pa)
    hb, rb = ler(pb)
    print(f"A {pa}: GPU {ha.get('gpu_ms', 0):.1f} ms, draws {ha.get('draws_ms', 0):.1f} ms, resto {ha.get('resto_ms', 0):.1f} ms")
    print(f"B {pb}: GPU {hb.get('gpu_ms', 0):.1f} ms, draws {hb.get('draws_ms', 0):.1f} ms, resto {hb.get('resto_ms', 0):.1f} ms")
    # programs are numbered per session: matched by their code
    key = lambda r: (r['vs_code'], r['ps_code'])
    a = {key(r): r for r in ra}
    b = {key(r): r for r in rb}
    rows = []
    for k in set(a) | set(b):
        ma = a[k]['ms'] if k in a else 0.0
        mb = b[k]['ms'] if k in b else 0.0
        rows.append((mb - ma, ma, mb, a.get(k) or b.get(k)))
    rows.sort(key=lambda x: -abs(x[0]))
    print('Maiores diferencas (B - A):')
    for d, ma, mb, r in rows[:top]:
        print(f"  {d:+6.2f} ms  {ma:6.2f} -> {mb:6.2f}  prog {r['programa']} ({tipo(r)}{', luz' if r['laco_luz'] else ''})")


def main():
    args = sys.argv[1:]
    top = 25
    if '--top' in args:
        i = args.index('--top')
        top = int(args[i + 1])
        del args[i:i + 2]
    if not args:
        sys.exit(__doc__)
    if args[0] == 'baixar':
        sys.path.insert(0, 'tools')
        from swbot import Bot, console_ip
        data = Bot(console_ip(), timeout=60).file_read('/switch/gow3/gpuperfil.tsv')
        with open(args[1], 'wb') as f:
            f.write(data)
        mostrar(args[1], top)
    elif len(args) == 2:
        comparar(args[0], args[1], top)
    else:
        mostrar(args[0], top)


if __name__ == '__main__':
    main()
