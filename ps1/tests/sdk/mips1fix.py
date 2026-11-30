#!/usr/bin/env python3
"""Puts a nop after every load in clang's MIPS assembly, so code built by LLVM (which doesn't keep MIPS I load
delays) runs right on an R3000. Build with -mllvm -disable-mips-delay-filler so no load sits in a branch delay
slot. Our own code.   mips1fix.py IN.s OUT.s"""
import re, sys

LOADS = {'lb', 'lbu', 'lh', 'lhu', 'lw', 'lwl', 'lwr', 'mfc0', 'mfc2', 'cfc2'}
out, n = [], 0
for line in open(sys.argv[1]):
    out.append(line)
    m = re.match(r'^\s+([a-z0-9.]+)\s', line)
    if m and m.group(1) in LOADS:
        out.append('\tnop\n')
        n += 1
open(sys.argv[2], 'w').write(''.join(out))
print('%s: %d nops after loads' % (sys.argv[2], n))
