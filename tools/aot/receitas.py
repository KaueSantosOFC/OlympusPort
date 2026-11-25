#!/usr/bin/env python3
"""Program lines for tools/aot "gerar" from GOW3rehooked's recipes (development; our own recipes later).

    receitas.py <saida.tsv> [--pares arquivo] [--max-alvos N]

Reads out/shader_scan/{recipes.tsv, pipelines.tsv} (tools/recipes/recipe_dump.cpp), out/shader_scan/pairs.tsv (the VS->PS
pairs next to each other in the game's WADs, tools/shader_scan.py) and out/shader_scan/hashmap.tsv (our code hash <-> their
AES code hash). For every WAD pair whose VS and PS have recipes, every VS variant with every PS variant, and the colour
targets they were drawn with (the recipes' pipelines when they hold the pair, else the formats the game uses for that
export format), one line in the console's ingredients layout (A174) the tool reads:

    0  vs  ps  targets  rect  id  ubo0  ubo1  PSIN ...  COL ...  RVS ...  RPS ...  RFETCH ...

--pares: only the pairs listed (two hex code hashes a line: our VS and PS), e.g. the ones a console log holds.
Nothing of the game's code is written: only hashes, register values and formats.
"""
import argparse
import collections
import itertools
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCAN = os.path.join(ROOT, 'out/shader_scan')

# VkFormat (their pipelines) -> CB data format, number type (ours, as the console logs a target)
VK_TO_CB = {43: (10, 9), 37: (10, 0), 50: (10, 9), 44: (10, 0), 83: (5, 7), 100: (4, 7), 97: (12, 7), 76: (2, 7), 103: (11, 7),
            109: (14, 7), 9: (1, 0), 16: (3, 0), 64: (9, 0), 91: (12, 0), 77: (5, 0)}
# CB format -> conversion and swizzle the console logged with it (A175 COL tokens)
CB_EXTRA = {(10, 9): '0/{e}/6547', (10, 0): '0/{e}/6547', (5, 7): '0/{e}/5400', (4, 7): '0/{e}/4000'}
# without a pipeline: the CB formats the game draws to with each export format (A175: 1244 of 1305 targets)
EXPORT_CANDIDATES = {4: [(10, 9), (10, 0)], 9: [(10, 9), (4, 7)]}


def col_token(cb, fmt, export):
    extra = CB_EXTRA.get(fmt)
    if extra is None:
        return None
    return '%d:%d/%d/%s' % (cb, fmt[0], fmt[1], extra.format(e=export))


def targets_key(cols):
    """GetProgram's ps_targets from (cb, dfmt, nfmt, export)"""
    k = 0
    for cb, df, nf, ex in cols:
        k ^= ((df << 8) | (nf << 4) | ex) << (cb * 8)
    return k & 0xFFFFFFFFFFFFFFFF


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('saida')
    ap.add_argument('--pares')
    ap.add_argument('--max-alvos', type=int, default=4)
    ap.add_argument('--segundo-alvo', action='store_true', help='without a pipeline, also with an unwritten second RGBA8 target')
    ap.add_argument('--todas', action='store_true', help='every VS variant with every PS one, also for pairs with pipelines')
    a = ap.parse_args()

    recipes = {}
    by_code = collections.defaultdict(list)
    for line in open(os.path.join(SCAN, 'recipes.tsv')):
        f = line.rstrip('\n').split('\t')
        r = dict(id=f[0], type=int(f[1]), code=int(f[2], 16), fetch_hash=int(f[3], 16), stage=int(f[4]), rect=int(f[5]),
                 col_format=int(f[10], 16), cntl=f[11].split(), mrt_class=[int(x, 16) for x in f[12].split()],
                 spec=f[14].split(), fetch=f[15].split())
        if r['fetch_hash'] and not r['fetch']:
            continue  # the engine's fetch shader not kept with it: cannot be built
        recipes[r['id']] = r
        by_code[r['code']].append(r)
    pipes = collections.defaultdict(set)
    for line in open(os.path.join(SCAN, 'pipelines.tsv')):
        p = line.rstrip('\n').split('\t')
        n = int(p[3])
        pipes[(p[0], p[1])].add(tuple(int(x) for x in p[7].split()[:n]))
    fnv2aes = {}
    for line in open(os.path.join(SCAN, 'hashmap.tsv')):
        p = line.rstrip('\n').split('\t')
        try:
            fnv2aes[int(p[0], 16)] = int(p[1], 16)
        except (ValueError, IndexError):
            pass
    pairs = []
    for line in open(a.pares or os.path.join(SCAN, 'pairs.tsv')):
        p = line.split()
        try:
            pairs.append((int(p[0], 16), int(p[1], 16)))
        except (ValueError, IndexError):
            pass
    pairs = list(dict.fromkeys(pairs))

    stats = collections.Counter()
    seen = set()
    with open(a.saida, 'w') as out:
        for vs, ps in pairs:
            vrs = [r for r in by_code.get(fnv2aes.get(vs), []) if r['stage'] == 0]
            prs = [r for r in by_code.get(fnv2aes.get(ps), []) if r['stage'] == 1]
            if not vrs or not prs:
                stats['par sem receita'] += 1
                continue
            stats['pares'] += 1
            combos = list(itertools.product(vrs, prs))
            # the pair met in their runs: only the variants drawn together (each VS variant with every PS one is
            # 166 thousand programs for the game, mostly never drawn)
            drawn = [(vr, pr) for vr, pr in combos if (vr['id'], pr['id']) in pipes]
            if drawn and not a.todas:
                combos = drawn
            else:
                stats['pares sem pipeline'] += 1
            for vr, pr in combos:
                exports = [(cb, pr['col_format'] >> (4 * cb) & 15) for cb in range(8)]
                target_sets = []
                for formats in pipes.get((vr['id'], pr['id']), ()):
                    cols = []
                    for cb, vk in enumerate(formats):
                        if vk == 0:
                            continue
                        fmt = VK_TO_CB.get(vk)
                        if fmt is None:
                            cols = None
                            stats['formato Vk desconhecido %d' % vk] += 1
                            break
                        cols.append((cb, fmt, exports[cb][1]))
                    if cols is not None:
                        target_sets.append(cols)
                if not target_sets:
                    stats['sem pipeline'] += 1
                    choices = []
                    for cb, ex in exports:
                        if ex:
                            choices.append([(cb, fmt, ex) for fmt in EXPORT_CANDIDATES.get(ex, [])])
                    if any(not c for c in choices):
                        stats['exportacao sem alvo conhecido'] += 1
                        continue
                    target_sets = [list(t) for t in itertools.islice(itertools.product(*choices), a.max_alvos)]
                    # a second RGBA8 target the shader does not write (A175: 50 programs; their pipelines hold it)
                    if a.segundo_alvo and exports[0][1] and not any(ex for _, ex in exports[1:]):
                        target_sets += [t + [(1, (10, 0), 0)] for t in target_sets]
                for cols in target_sets:
                    toks = [col_token(cb, fmt, ex) for cb, fmt, ex in cols]
                    if None in toks:
                        stats['alvo sem conversao conhecida'] += 1
                        continue
                    key = targets_key([(cb, fmt[0], fmt[1], ex) for cb, fmt, ex in cols])
                    ident = (vs, ps, key, vr['rect'], vr['id'], pr['id'])
                    if ident in seen:
                        continue
                    seen.add(ident)
                    out.write('0\t%016x\t%016x\t%016x\t%d\tR%s%s\t3fff\t3fff\tPSIN %s\tCOL %s\tRVS %s\tRPS %s\tRFETCH %s\n' % (
                        vs, ps, key, vr['rect'], vr['id'][:8], pr['id'][:8], ' '.join(pr['cntl']), ' '.join(toks),
                        ' '.join(vr['spec']), ' '.join(pr['spec']), ' '.join(vr['fetch'])))
                    stats['linhas'] += 1
    for k, v in stats.most_common():
        print(v, k)


if __name__ == '__main__':
    sys.exit(main())
