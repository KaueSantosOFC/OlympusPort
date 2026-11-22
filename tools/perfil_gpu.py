#!/usr/bin/env python3
"""GPU thread profile (session 218).

perfil_gpu.py funcoes <perfil.txt> <symbols_demangled.txt> <first window> [n]
perfil_gpu.py pilhas  <perfil_gpu_pilhas.txt> <symbols_demangled.txt> <first window>
symbols: `aarch64-none-elf-nm -n -C --defined-only gow3_switch.elf` of the SAME build
(out/symbols/<md5>_demangled.txt)."""
import bisect, collections, re, sys

def load(path):
    addrs, names = [], []
    for line in open(path):
        p = line.rstrip('\n').split(' ', 2)
        if len(p) < 3 or p[1] not in 'tTwW':
            continue
        addrs.append(int(p[0], 16)); names.append(p[2])
    return addrs, names

def namer(addrs, names):
    def fn(a):
        if not a:
            return '-'
        i = bisect.bisect_right(addrs, a) - 1
        f = names[i] if i >= 0 else '?'
        f = f.replace('(anonymous namespace)::', '')
        f = re.sub(r'\(.*', '', f)
        f = re.sub(r'<.*', '<>', f)
        return f[:70]
    return fn

def funcoes(prof, fn, first, top):
    win = -1; c = collections.Counter(); tot = 0
    for line in open(prof):
        m = re.match(r'janela (\d+) amostras (\d+)', line)
        if m:
            win = int(m[1]); continue
        if win < first:
            continue
        p = line.split()
        if len(p) != 3 or p[0] != 'thread_gpu':
            continue
        h = int(p[2]); c[fn(int(p[1], 16))] += h; tot += h
    print('amostras thread_gpu', tot)
    for f, n in c.most_common(top):
        print(f'{100 * n / tot:5.1f}%  {f}')

LIB = re.compile(r'^(std::|_malloc|_free|__malloc|_memalign|malloc|free|memalign|operator new|operator delete|memmove|memcpy|memset|mutex|rmutex|__aarch64|__gnu_cxx|_realloc|realloc|calloc|_calloc|__libc|__cxa|svc|condvar|Allocate|pthread_mutex)')
GROUPS = {
    'malloc/free': r'^(_malloc_r|_free_r|__malloc|_memalign_r|_realloc_r|_calloc_r|malloc|free|operator new|operator delete)',
    'mutex/tp': r'^(mutex|rmutex|__aarch64_read_tp)',
    'trava (svcArbitrateLock)': r'^svcArbitrateLock',
    'hashtable': r'^std::(_Hashtable|__detail|pair)',
    'memmove/memset': r'^(memmove|memcpy|memset)',
    'svcSendSyncRequest': r'^svcSendSyncRequest',
    'svcWait': r'^svcWaitSynchronization',
    'guest_readable': r'^gow3_guest_readable',
}

def pilhas(path, fn, first):
    groups = {g: re.compile(r) for g, r in GROUPS.items()}
    win = -1; tot = 0
    gc = {g: collections.Counter() for g in groups}; gt = collections.Counter()
    for line in open(path):
        m = re.match(r'janela (\d+)', line)
        if m:
            win = int(m[1]); continue
        if win < first:
            continue
        p = line.split()
        if len(p) != 6:
            continue
        h = int(p[0]); st = [int(x, 16) for x in p[1:]]
        tot += h
        f0 = fn(st[0])
        for g, rx in groups.items():
            if rx.match(f0):
                gt[g] += h
                caller = ''
                for a in st[1:]:
                    f = fn(a)
                    if f and f != '-' and not LIB.match(f) and f != f0:
                        caller = f; break
                gc[g][caller or '?(' + fn(st[1]) + ')'] += h
                break
    print('amostras', tot)
    for g in groups:
        if not gt[g]:
            continue
        print(f'\n== {g}: {100 * gt[g] / tot:.1f}%')
        for c, n in gc[g].most_common(8):
            print(f'  {100 * n / tot:5.2f}%  {c}')

if __name__ == '__main__':
    mode, data, syms, first = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
    fn = namer(*load(syms))
    if mode == 'funcoes':
        funcoes(data, fn, first, int(sys.argv[5]) if len(sys.argv) > 5 else 40)
    else:
        pilhas(data, fn, first)
