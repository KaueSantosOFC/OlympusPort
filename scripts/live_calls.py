#!/usr/bin/env python3
"""Calls that sync only what is read (A277), after scripts/abi_calls.py.

abi_calls.py left every direct call storing all the argument registers (rax, rcx, rdx, rsi, rdi, r8-r11, rsp and
xmm0-7) into X64Ctx and reloading every caller-saved register, the flags and xmm0-15 after it. Between two calls the
reloads feed the next call's stores, so GCC can drop none of them: two calls to f_0x1fb0d0 (a 40-instruction frustum
test that reads rdi, rsp and xmm0) took ~70 loads and stores of the context each. Profile of 2026-12-06: 17.7% of the
game threads' time on the call lines and the vector context helpers.

Per function (promoted ones), a liveness analysis of its locals (R_*, F_*, V*) over its labels and gotos, with the
callees' read sets found by a fixpoint over the call graph:
  read set of f   the locals live at f's entry (what its prologue must load from the context)
  before a call   a store is kept if the callee may read it (its read set; everything for x64_dispatch, a function that
                  is not promoted, or one with a hook that reads the context) or if the local is live after the call
  after a call    a reload is kept if the local is live after the call
  prologue        a local not live at entry starts at 0 instead of being loaded
A local still read after a call gets exactly what it got before (stored, then reloaded: the callee's value if it wrote
it). A dropped store or reload is one of a value nobody reads. Returns, tail calls, spin points and x64_unimpl keep their
spills (their tokens count as uses). Conservative where unsure: an assignment kills a local only as a whole single
statement outside any if/for/switch/else; anything else only uses.

Usage: live_calls.py [--dry]   (every game_NNN.c at once: the read sets cross files; refuses files already done)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAME = ROOT / 'switch/source/game'
MARK = '/* calls sync only what is read (scripts/live_calls.py) */'

GPRS = ['rax', 'rcx', 'rdx', 'rbx', 'rsp', 'rbp', 'rsi', 'rdi', 'r8', 'r9', 'r10', 'r11', 'r12', 'r13', 'r14', 'r15']
FLAGS = ['cf', 'pf', 'af', 'zf', 'sf', 'of', 'df']
NAMES = ['R_' + g for g in GPRS] + ['F_' + f for f in FLAGS] + ['V%d' % i for i in range(16)]
BIT = {n: 1 << i for i, n in enumerate(NAMES)}
ALL = (1 << len(NAMES)) - 1
TOK_RE = re.compile(r'\b(R_r(?:ax|cx|dx|bx|sp|bp|si|di|8|9|1[0-5])|F_(?:cf|pf|af|zf|sf|of|df)|V(?:1[0-5]|[0-9]))\b')

FUNC_RE = re.compile(r'^void (f_0x[0-9a-f]+)\(X64Ctx \*ctx\) \{\n', re.M)
PRO_RE = re.compile(r'^    (const )?(uint64_t|uint8_t|xv128) (\w+) = (ctx->\w+|xv_ctx_ld\(&ctx->vec\[\d+\]\));$')
LABEL_RE = re.compile(r'^(L_0x[0-9a-f]+):\s*$')
GOTO_RE = re.compile(r'\bgoto (L_0x[0-9a-f]+);')
CALL_RE = re.compile(r'^(?P<ind>\s*)\(\{ (?P<pre>[^\n]*?)(?P<call>X64_CALL_DIRECT\([^;\n]*?\)|x64_dispatch\(ctx, [^;\n]*?\)); (?P<post>[^\n]*?) \}\);\s*$')
DIRECT_RE = re.compile(r'^X64_CALL_DIRECT\(ctx, 0x[0-9a-f]+ULL, (f_0x[0-9a-f]+)\)$')
STORE_RE = re.compile(r'ctx->(\w+) = ([RF]_\w+); ?')
VSTORE_RE = re.compile(r'xv_ctx_st\(&ctx->vec\[(\d+)\], (V\d+)\); ?')
LOAD_RE = re.compile(r'([RF]_\w+) = ctx->(\w+); ?')
VLOAD_RE = re.compile(r'(V\d+) = xv_ctx_ld\(&ctx->vec\[(\d+)\]\); ?')
SIMPLE_RE = re.compile(r'^\s*(R_\w+|F_\w+|V\d+) = ([^;{}]*);\s*$')
COMMENT_RE = re.compile(r'/\*.*?\*/')
COND_RE = re.compile(r'\b(if|else|for|while|switch|do|case|default)\b')
# calls given the context that the analysis knows (anything else taking ctx makes the function opaque)
CTX_CALL_RE = re.compile(r'\b(\w+)\(\s*(?:struct X64Ctx \*\))?ctx\s*[,)]')
KNOWN_CTX_CALLS = {'X64_CALL_DIRECT', 'x64_dispatch', 'x64_spin_yield', 'x64_unimpl', 'xv_ctx_ld', 'xv_ctx_st'}
REG_FIELDS = set(GPRS) | set(FLAGS)
CTX_FIELD_RE = re.compile(r'ctx->(\w+)')

STATS = {'functions': 0, 'promoted': 0, 'opaque': 0, 'calls': 0, 'stores_cut': 0, 'vstores_cut': 0,
         'loads_cut': 0, 'vloads_cut': 0, 'prologue_cut': 0, 'rounds': 0}
WHY_OPAQUE = {}


def mask(text):
    m = 0
    for t in TOK_RE.findall(text):
        m |= BIT[t]
    return m


def parse_items(text, store):
    """the stores (ctx->x = R_x / xv_ctx_st) or the reloads of a call's spill: [(local, text)]"""
    items = []
    pos = 0
    rx = (STORE_RE, VSTORE_RE) if store else (LOAD_RE, VLOAD_RE)
    while pos < len(text):
        m = rx[0].match(text, pos) or rx[1].match(text, pos)
        if not m:
            return None
        local = m.group(2) if (store and m.re is STORE_RE) or (store and m.re is VSTORE_RE) else m.group(1)
        items.append((local, m.group(0)))
        pos = m.end()
    return items


class Func:
    __slots__ = ('name', 'path', 'start', 'end', 'lines', 'pro', 'opaque', 'units', 'callees', 'writes', 'unknown', 'all_callees',
                 'passthru')


def parse_function(name, body):
    """lines of a promoted function -> prologue, per-line records grouped in units; None fields when opaque"""
    lines = body.split('\n')
    f = Func()
    f.name = name
    f.lines = lines
    f.opaque = None
    f.callees = set()
    # promote_regs stores before a call only what the function itself writes: a register it leaves alone reaches its
    # callees through the context, as its own caller left it (A277b: f_0x23f630 hands rdi on to f_0x23f350 that way).
    # (callee or None for "anything", the registers stored there): what a callee reads and is not stored there is read
    # from this function's entry
    f.passthru = []
    # what it may write into the context itself: every store in it (call spills, returns, spin points), a superset
    f.writes = 0
    for m in STORE_RE.finditer(body):
        fld = m.group(1)
        f.writes |= BIT.get('R_' + fld, 0) | BIT.get('F_' + fld, 0)
    for m in VSTORE_RE.finditer(body):
        f.writes |= BIT['V' + m.group(1)]
    # a call whose target is not known here, or x64_unimpl (it emulates an instruction on the context)
    f.unknown = 'x64_dispatch(' in body or 'x64_unimpl(' in body
    f.all_callees = set(re.findall(r'X64_CALL_DIRECT\(ctx, 0x[0-9a-f]+ULL, (f_0x[0-9a-f]+)\)', body))
    i = 0
    while i < len(lines) and 'registers promoted' not in lines[i]:
        i += 1
    i += 1
    pro = {}
    while i < len(lines):
        m = PRO_RE.match(lines[i])
        if not m:
            break
        pro[m.group(3)] = i
        i += 1
    f.pro = pro
    # units: [label, [records]]; record = (kind, line_index, a, b, c)
    #   'T' gen kill        straight-line statement
    #   'B' targets         a branch that may be taken (gotos inside the line)
    #   'X' gen targets     a statement nothing after it in the unit runs past (return, goto, tail call)
    #   'C' callee storemask gen   a call line (callee None: everything may be read)
    units = [[None, []]]
    stack = []
    for j in range(i, len(lines)):
        raw = lines[j]
        m = LABEL_RE.match(raw)
        if m:
            units.append([m.group(1), []])
            continue
        line = COMMENT_RE.sub('', raw)
        s = line.strip()
        if not s:
            continue
        recs = units[-1][1]
        cond = any(stack)
        depth0 = not stack
        for cm in CTX_CALL_RE.finditer(line):
            if cm.group(1) not in KNOWN_CTX_CALLS and f.opaque is None:
                f.opaque = 'chama %s(ctx)' % cm.group(1)
        cm = CALL_RE.match(line)
        if cm and 'return;' not in line:
            pre = parse_items(cm.group('pre'), True)
            post = parse_items(cm.group('post'), False)
            if pre is None or post is None:
                if f.opaque is None:
                    f.opaque = 'chamada fora do formato: ' + s[:80]
            else:
                dm = DIRECT_RE.match(cm.group('call'))
                callee = dm.group(1) if dm else None
                if callee:
                    f.callees.add(callee)
                smask = 0
                for local, _ in pre:
                    smask |= BIT[local]
                recs.append(('C', j, callee, smask, mask(cm.group('call'))))
                f.passthru.append((callee, smask))
            # braces of ({ }) are balanced on the line
            continue
        # unknown reads of the context's registers
        rest = STORE_RE.sub('', VSTORE_RE.sub('', LOAD_RE.sub('', VLOAD_RE.sub('', line))))
        for fm in CTX_FIELD_RE.finditer(rest):
            fld = fm.group(1)
            if (fld in REG_FIELDS or fld == 'vec') and f.opaque is None:
                # "ctx->rip = *(uint64_t*)R_rsp" stores rip, not a register of ours
                f.opaque = 'le ctx->%s: %s' % (fld, s[:80])
        if 'X64_CALL_DIRECT(' in line or 'x64_dispatch(' in line or 'x64_unimpl(' in line:
            # a tail call, a call inside a condition, x64_unimpl: its own stores, the rest passes through
            smask = 0
            for sm2 in STORE_RE.finditer(line):
                fld = sm2.group(1)
                smask |= BIT.get('R_' + fld, 0) | BIT.get('F_' + fld, 0)
            for sm2 in VSTORE_RE.finditer(line):
                smask |= BIT['V' + sm2.group(1)]
            dm2 = re.search(r'X64_CALL_DIRECT\(ctx, 0x[0-9a-f]+ULL, (f_0x[0-9a-f]+)\)', line)
            known = dm2 and 'x64_dispatch(' not in line and 'x64_unimpl(' not in line
            if known:
                f.callees.add(dm2.group(1))
            f.passthru.append((dm2.group(1) if known else None, smask))
        targets = tuple(GOTO_RE.findall(line))
        has_ret = 'return;' in line
        terminal = depth0 and (s.startswith('goto ') or s.startswith('ctx->rip =') or s.startswith('return;') or
                               (s.startswith('{') and has_ret and s.endswith('}')))
        sm = SIMPLE_RE.match(line)
        if terminal:
            recs.append(('X', j, mask(line), targets, 0))
        elif sm and not cond and sm.group(1) in BIT and not (mask(sm.group(2)) & BIT[sm.group(1)]):
            recs.append(('T', j, mask(sm.group(2)), BIT[sm.group(1)], 0))
        else:
            if targets:
                recs.append(('B', j, targets, 0, 0))
            recs.append(('T', j, mask(line), 0, 0))
        # brace context for the next lines
        k = 0
        for k, ch in enumerate(line):
            if ch == '{':
                seg = line[:k]
                cut = max(seg.rfind(';'), seg.rfind('}'), seg.rfind('{'))
                stack.append(bool(COND_RE.search(seg[cut + 1:])))
            elif ch == '}':
                if stack:
                    stack.pop()
                elif f.opaque is None:
                    f.opaque = 'chaves desbalanceadas'
    f.units = units
    return f


def liveness(f, read_sets, want_calls=False):
    """live-in of each unit (fixpoint); with want_calls, also the live set after every call line"""
    units = f.units
    n = len(units)
    index = {u[0]: k for k, u in enumerate(units) if u[0]}
    live_in = [0] * n
    terminal_end = [bool(u[1]) and u[1][-1][0] == 'X' for u in units]
    after_call = {}
    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            recs = units[k][1]
            live = live_in[k + 1] if (k + 1 < n and not terminal_end[k]) else 0
            for r in reversed(recs):
                kind = r[0]
                if kind == 'T':
                    live = (live & ~r[3]) | r[2]
                elif kind == 'B':
                    for t in r[2]:
                        live |= live_in[index[t]]
                elif kind == 'X':
                    live = r[2]
                    for t in r[3]:
                        live |= live_in[index[t]]
                else:  # 'C'
                    if want_calls:
                        after_call[r[1]] = live
                    callee = r[2]
                    rs = read_sets.get(callee, ALL) if callee else ALL
                    live |= (rs & r[3]) | r[4]
            if live != live_in[k]:
                live_in[k] = live
                changed = True
    return live_in[0], after_call


def load_all(files):
    funcs = {}
    texts = {}
    for path in files:
        text = path.read_text()
        if MARK in text:
            sys.exit(f'{path.name}: ja processado (regenere os arquivos antes)')
        texts[path] = text
        for m in FUNC_RE.finditer(text):
            end = text.find('\n}\n', m.end())
            if end < 0:
                continue
            body = text[m.end():end + 1]
            STATS['functions'] += 1
            if 'registers promoted' not in body:
                continue
            STATS['promoted'] += 1
            f = parse_function(m.group(1), body)
            f.path, f.start, f.end = path, m.end(), end + 1
            if f.opaque:
                STATS['opaque'] += 1
                WHY_OPAQUE[f.name] = f.opaque
            funcs[f.name] = f
    return funcs, texts


def solve(funcs):
    """read sets: least fixpoint (0 for promoted functions, everything for the rest and the opaque ones)"""
    read_sets = {name: 0 for name, f in funcs.items() if not f.opaque}
    callers = {}
    for f in funcs.values():
        for c in f.callees:
            callers.setdefault(c, set()).add(f.name)
    work = list(read_sets)
    queued = set(work)
    while work:
        STATS['rounds'] += 1
        name = work.pop()
        queued.discard(name)
        f = funcs[name]
        entry, _ = liveness(f, read_sets)
        loaded = 0
        for local in f.pro:
            if local in BIT:
                loaded |= BIT[local]
        rs = entry & loaded
        for callee, smask in f.passthru:
            rs |= (read_sets.get(callee, ALL) if callee else ALL) & ~smask
        if rs != read_sets[name]:
            read_sets[name] = rs
            for c in callers.get(name, ()):
                if c in read_sets and c not in queued:
                    queued.add(c)
                    work.append(c)
    return read_sets


def solve_writes(funcs):
    """write sets: what a call to f may leave changed in the context, its callees' writes included (least fixpoint;
    everything for x64_dispatch, x64_unimpl, a function that is not promoted and an opaque one)"""
    writes = {}
    for name, f in funcs.items():
        if f.opaque or f.unknown or any(c not in funcs or funcs[c].opaque for c in f.all_callees):
            continue
        writes[name] = f.writes
    # a callee whose own set is everything makes its callers everything too
    changed = True
    while changed:
        changed = False
        for name in list(writes):
            f = funcs[name]
            w = f.writes
            for c in f.all_callees:
                if c not in writes:
                    w = ALL
                    break
                w |= writes[c]
            if w == ALL:
                del writes[name]
                changed = True
            elif w != writes[name]:
                writes[name] = w
                changed = True
    return writes


def rewrite(f, read_sets, writes):
    entry, after = liveness(f, read_sets, want_calls=True)
    lines = f.lines[:]
    for j, live in after.items():
        cm = CALL_RE.match(lines[j])
        pre = parse_items(cm.group('pre'), True)
        post = parse_items(cm.group('post'), False)
        dm = DIRECT_RE.match(cm.group('call'))
        rs = read_sets.get(dm.group(1), ALL) if dm else ALL
        ws = writes.get(dm.group(1), ALL) if dm else ALL
        # a local the callee leaves alone keeps its value across the call: neither stored nor reloaded for the code after
        live_w = live & ws
        keep_pre = []
        for local, txt in pre:
            if BIT[local] & (rs | live_w):
                keep_pre.append(txt)
            else:
                STATS['vstores_cut' if local[0] == 'V' else 'stores_cut'] += 1
        keep_post = []
        for local, txt in post:
            if BIT[local] & live_w:
                keep_post.append(txt)
            else:
                STATS['vloads_cut' if local[0] == 'V' else 'loads_cut'] += 1
        STATS['calls'] += 1
        pre_s = ''.join(t if t.endswith(' ') else t + ' ' for t in keep_pre)
        post_s = ' '.join(t.strip() for t in keep_post)
        lines[j] = cm.group('ind') + '({ ' + pre_s + cm.group('call') + '; ' + post_s + ' });'
    for local, j in f.pro.items():
        if local in BIT and not (BIT[local] & entry):
            m = PRO_RE.match(lines[j])
            init = '{0}' if m.group(2) == 'xv128' else '0'
            lines[j] = '    %s%s %s = %s; /* not read before written (live_calls.py) */' % (m.group(1) or '', m.group(2), local, init)
            STATS['prologue_cut'] += 1
    return '\n'.join(lines)


def main():
    dry = '--dry' in sys.argv
    files = sorted(GAME.glob('game_*.c'))
    funcs, texts = load_all(files)
    read_sets = solve(funcs)
    writes = solve_writes(funcs)
    STATS['precise_writes'] = len(writes)
    pieces = {p: [] for p in files}
    for f in funcs.values():
        if not f.opaque:
            pieces[f.path].append((f.start, f.end, rewrite(f, read_sets, writes)))
    if not dry:
        for path in files:
            text = texts[path]
            out = []
            pos = 0
            for start, end, new in sorted(pieces[path]):
                out.append(text[pos:start])
                out.append(new)
                pos = end
            out.append(text[pos:])
            path.write_text(MARK + '\n' + ''.join(out))
    hist = {}
    for rs in read_sets.values():
        n = bin(rs).count('1')
        hist[n] = hist.get(n, 0) + 1
    print(', '.join(f'{k} {v}' for k, v in STATS.items()))
    print('registradores lidos por funcao (quantas funcoes):', ' '.join(f'{k}:{hist[k]}' for k in sorted(hist)))
    whys = {}
    for w in WHY_OPAQUE.values():
        key = w.split(':')[0]
        whys[key] = whys.get(key, 0) + 1
    print('opacas:', whys)
    for name in ('f_0x1fb0d0', 'f_0x1fb350', 'f_0x214ef0', 'f_0x1fbbc0'):
        if name in read_sets:
            print(name, 'le', [n for n in NAMES if read_sets[name] & BIT[n]], 'escreve',
                  [n for n in NAMES if writes[name] & BIT[n]] if name in writes else 'tudo')
        elif name in WHY_OPAQUE:
            print(name, 'opaca:', WHY_OPAQUE[name])


if __name__ == '__main__':
    main()
