#!/usr/bin/env python3
"""A338: the hottest pure imports called from the translated code's locals, without the dispatcher.

A call to an import goes through its PLT entry: the translated code stores every register the function wrote (the
dispatcher may read any), calls x64_dispatch, which finds the import's handler (s_imp_fast) and runs it on the context,
and reloads every register still live. _FSin (sinf/cosf), memset and memcpy are ~600000 calls a second in Olympia
(the watchdog's import counts); a call to _FSin stored 6 general and 6 vector registers and reloaded 5 of them.

For the imports below, each call site in a promoted function becomes

    if (g_imp_direct[i]) { the import's work on the locals } else { the original push, stores, dispatch, reloads }

g_imp_direct[i] (x64ctx.c) is set once the dispatcher has classed import i as the very handler the model does the
work of (imp_direct_ok), so the direct branch does what the original one does:

  reads    the import's arguments: the local when the original stored it at this call, the context otherwise (the
           function never wrote that register, so the context holds it, as the original's handler would read it)
  writes   the import's results (rax, xmm0): to the local when the original reloads it, to the context otherwise
  others   a register stored and reloaded at this call is unchanged by the import: both dropped. A register reloaded
           without a store (flags, xmm8-15) reads the context the import does not touch: kept as is. A register stored
           and not reloaded: dropped, as live_calls.py drops stores nobody reads (every later call that may read it
           stores it again; returns write back from the locals)
  stack    the return address push and the handler's pop cancel out; nothing reads the slot (ret_rip.py)

Not done here: the RVA history entry, the sampled import count (the watchdog's list) and the preemption tick of a
dispatched import. Sites in any other form are left as they are.

Run after the other passes (pacote.py PASSES); refuses processed files.
Usage: import_calls.py [--dry]
"""
import collections
import re
import sys
from pathlib import Path

GAME = Path(__file__).resolve().parent.parent / 'switch' / 'source' / 'game'
MARK = '/* hot pure imports called from the locals (scripts/import_calls.py) */'
PLT0 = 0x2E9C90  # import i's PLT entry: PLT0 + 16 * i

# import index: (name, general registers read, vector registers read, result) for this EBOOT's import table; the
# runtime check (x64ctx.c imp_direct_ok) confirms each index is bound to that handler before a site uses it
MODELS = {
    20: ('strlen', ['rdi'], [], 'rax = x64_imp_strlen({rdi})'),
    21: ('memcpy', ['rdi', 'rsi', 'rdx'], [], 'rax = x64_imp_memcpy({rdi}, {rsi}, {rdx})'),
    25: ('memmove', ['rdi', 'rsi', 'rdx'], [], 'rax = x64_imp_memmove({rdi}, {rsi}, {rdx})'),
    26: ('_FSin', ['rdi'], [0], 'xmm0 = x64_imp_fsin({V0}, {rdi}); rax = 0'),
    28: ('acosf', [], [0], 'xmm0 = x64_imp_acosf({V0}); rax = 0'),
    29: ('memset', ['rdi', 'rsi', 'rdx'], [], 'rax = x64_imp_memset({rdi}, {rsi}, {rdx})'),
    35: ('atanf', [], [0], 'xmm0 = x64_imp_atanf({V0}); rax = 0'),
    42: ('asinf', [], [0], 'xmm0 = x64_imp_asinf({V0}); rax = 0'),
    44: ('expf', [], [0], 'xmm0 = x64_imp_expf({V0}); rax = 0'),
    46: ('atan2f', [], [0, 1], 'xmm0 = x64_imp_atan2f({V0}, {V1}); rax = 0'),
}

PUSH = re.compile(r'^    R_rsp -= 8; \*\(uint64_t\*\)R_rsp = IMG \+ 0x[0-9a-f]+ULL;$')
CALL = re.compile(r'^    \(\{ (?P<pre>(?:[^;{}]+; )*)x64_dispatch\(ctx, 0x(?P<a>[0-9a-f]+)ULL\); (?P<post>(?:[^;{}]+; )*)\}\);$')
STORE_G = re.compile(r'^ctx->(\w+) = ([RF]_\w+)$')
STORE_V = re.compile(r'^xv_ctx_st\(&ctx->vec\[(\d+)\], V(\d+)\)$')
LOAD_G = re.compile(r'^([RF]_\w+) = ctx->(\w+)$')
LOAD_V = re.compile(r'^V(\d+) = xv_ctx_ld\(&ctx->vec\[(\d+)\]\)$')


def tokens(text):
    return [t for t in (x.strip() for x in text.split(';')) if t]


def direct(idx, pre, post):
    """the direct branch's statements, or None when the stores/reloads are not all of the known forms"""
    name, greads, vreads, result = MODELS[idx]
    stored_g, stored_v = set(), set()
    for t in tokens(pre):
        m = STORE_G.match(t)
        if m and m.group(2) == ('R_' if m.group(1) not in ('cf', 'pf', 'af', 'zf', 'sf', 'of', 'df') else 'F_') + m.group(1):
            stored_g.add(m.group(1))
            continue
        m = STORE_V.match(t)
        if m and m.group(1) == m.group(2):
            stored_v.add(int(m.group(1)))
            continue
        return None
    loaded_g, loaded_v = set(), set()
    for t in tokens(post):
        m = LOAD_G.match(t)
        if m and m.group(1)[2:] == m.group(2):
            loaded_g.add(m.group(2))
            continue
        m = LOAD_V.match(t)
        if m and m.group(1) == m.group(2):
            loaded_v.add(int(m.group(1)))
            continue
        return None
    args = {g: ('R_' + g if g in stored_g else 'ctx->' + g) for g in greads}
    args.update({'V%d' % v: ('V%d' % v if v in stored_v else 'xv_ctx_ld(&ctx->vec[%d])' % v) for v in vreads})
    out = []
    written_g, written_v = set(), set()
    for part in result.split('; '):
        dst, expr = part.split(' = ', 1)
        expr = expr.format(**args)
        if dst == 'rax':
            written_g.add('rax')
            out.append(('R_rax = %s;' if 'rax' in loaded_g else 'ctx->rax = %s;') % expr)
        elif dst == 'xmm0':
            written_v.add(0)
            out.append(('V0 = %s;' if 0 in loaded_v else 'xv_ctx_st(&ctx->vec[0], %s);') % expr)
        else:
            raise SystemExit('bad model %s' % part)
    # reloads of what the import leaves alone and this call did not store: the context, as the original reads it
    for g in sorted(loaded_g - stored_g - written_g):
        out.append('%s%s = ctx->%s;' % ('F_' if g in ('cf', 'pf', 'af', 'zf', 'sf', 'of', 'df') else 'R_', g, g))
    for v in sorted(loaded_v - stored_v - written_v):
        out.append('V%d = xv_ctx_ld(&ctx->vec[%d]);' % (v, v))
    return ' '.join(out)


def main():
    dry = '--dry' in sys.argv
    plt = {PLT0 + 16 * i: i for i in MODELS}
    done = collections.Counter()
    left = collections.Counter()
    for path in sorted(GAME.glob('game_*.c')):
        text = path.read_text()
        if MARK in text[:4096]:
            raise SystemExit('%s: already processed' % path.name)
        lines = text.split('\n')
        out = []
        n = 0
        i = 0
        while i < len(lines):
            line = lines[i]
            m = CALL.match(line) if i > 0 and PUSH.match(lines[i - 1]) else None
            idx = plt.get(int(m.group('a'), 16)) if m else None
            if idx is not None:
                d = direct(idx, m.group('pre'), m.group('post'))
                if d is None:
                    left[MODELS[idx][0]] += 1
                else:
                    push = out.pop()
                    out.append('    if (__builtin_expect(g_imp_direct[%d], 1)) { %s } else {' % (idx, d))
                    out.append(push)
                    out.append(line + ' }')
                    done[MODELS[idx][0]] += 1
                    n += 1
                    i += 1
                    continue
            elif 'x64_dispatch(ctx, 0x' in line:
                a = re.search(r'x64_dispatch\(ctx, 0x([0-9a-f]+)ULL\)', line)
                if a and int(a.group(1), 16) in plt:
                    left[MODELS[plt[int(a.group(1), 16)]][0]] += 1
            out.append(line)
            i += 1
        if n and not dry:
            path.write_text(MARK + '\n' + '\n'.join(out))
    print('%d import calls direct%s: %s' % (sum(done.values()), ' (dry)' if dry else '',
                                            ', '.join('%s %d' % kv for kv in done.most_common())))
    if left:
        print('left as they were: ' + ', '.join('%s %d' % kv for kv in left.most_common()))


if __name__ == '__main__':
    main()
