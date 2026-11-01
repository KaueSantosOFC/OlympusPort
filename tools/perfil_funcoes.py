#!/usr/bin/env python3
"""CPU profile (sdmc:/switch/gow3/perfil.txt) grouped by function and guest thread.

Usage: perfil_funcoes.py <perfil.txt> <symbols.txt> [first window] [last window]
symbols.txt: `aarch64-none-elf-nm -n --defined-only gow3_switch.elf` of the SAME build as the
NRO that wrote the profile (out/symbols/<md5 of the nro>.txt).
perfil.txt lines: "janela N amostras T ocioso I", then "<thread> 0x<pc_elf> <hits>".
"""
import bisect
import collections
import re
import sys


def load_symbols(path):
    addrs, names = [], []
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) < 3 or parts[1] not in "tTwW":
                continue
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def main():
    prof, syms = sys.argv[1], sys.argv[2]
    first = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    last = int(sys.argv[4]) if len(sys.argv) > 4 else 1 << 30
    addrs, names = load_symbols(syms)
    by_func = collections.Counter()
    by_thread = collections.Counter()
    by_thread_func = collections.defaultdict(collections.Counter)
    total = idle = 0
    window = -1
    with open(prof) as f:
        for line in f:
            m = re.match(r"janela (\d+) amostras (\d+) ocioso (\d+)", line)
            if m:
                window = int(m[1])
                if first <= window <= last:
                    total += int(m[2])
                    idle += int(m[3])
                continue
            if not (first <= window <= last):
                continue
            parts = line.split()
            if len(parts) != 3:
                continue
            thread, pc, hits = parts[0], int(parts[1], 16), int(parts[2])
            i = bisect.bisect_right(addrs, pc) - 1
            func = names[i] if i >= 0 else "?"
            by_func[func] += hits
            by_thread[thread] += hits
            by_thread_func[thread][func] += hits
    if not total:
        print("nenhuma amostra nas janelas pedidas")
        return
    pct = lambda n: 100.0 * n / total
    print(f"{total} amostras, ocioso {pct(idle):.1f}%")
    print("\n== funcoes (todas as threads)")
    for func, n in by_func.most_common(40):
        print(f"{pct(n):5.1f}%  {func}")
    for thread, n in by_thread.most_common():
        if pct(n) < 2:
            continue
        print(f"\n== {thread}: {pct(n):.1f}%")
        for func, k in by_thread_func[thread].most_common(15):
            print(f"{pct(k):5.1f}%  {func}")


if __name__ == "__main__":
    main()
