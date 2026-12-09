#!/usr/bin/env python3
"""AntStation: summarise a PS2_PROF sample file (kernel.c) against the binary's symbols.

    profsum.py BINARY SAMPLES [TOP]

Prints the functions with the most samples, then totals by kind: translated EE code (f_*),
translated VU programs (vup_*), and the runtime's own functions by name."""
import bisect, subprocess, sys
from collections import Counter

def main():
    binary, samples = sys.argv[1], sys.argv[2]
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    syms = []
    for line in subprocess.run(['nm', '-n', '--defined-only', binary], capture_output=True, text=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3 and p[1] in 'tTwW':
            syms.append((int(p[0], 16), p[2]))
    syms.sort()
    addrs = [a for a, _ in syms]
    by_fn, total = Counter(), 0
    for line in open(samples):
        off, n = line.split()
        off, n = int(off, 16), int(n)
        i = bisect.bisect_right(addrs, off) - 1
        name = syms[i][1] if i >= 0 else '?'
        by_fn[name] += n
        total += n
    print('%d samples (1 ms of CPU each)' % total)
    kinds = Counter()
    for name, n in by_fn.items():
        k = 'translated EE (f_*)' if name.startswith('f_') else 'translated VU (vup_*)' if name.startswith('vup_') else name
        kinds[k] += n
    print('\nby kind:')
    for k, n in kinds.most_common(top):
        print('%6.2f%%  %s' % (100.0 * n / total, k))
    print('\ntop functions:')
    for name, n in by_fn.most_common(top):
        print('%6.2f%%  %s' % (100.0 * n / total, name))

if __name__ == '__main__':
    main()
