#!/usr/bin/env python3
"""insn_compare.py insn.elf-results native-results DIR: reports translator differences by instruction form."""
import struct, sys, re, math, collections
a = open(sys.argv[1], 'rb').read(); b = open(sys.argv[2], 'rb').read()
src = open(sys.argv[3] + '/native.c').read()
words = [int(x, 16) for x in re.search(r'test_words\[\] = \{(.*?)\}', src).group(1).split(',')]
data = open(sys.argv[3] + '/data.bin', 'rb').read()
states = [int(x) for x in re.search(r'test_state\[\] = \{(.*?)\}', src).group(1).split(',')]
print('records', len(a) // 784, len(b) // 784, 'tests', len(words))
def asf(u): return struct.unpack('<f', struct.pack('<I', u))[0]
def close(x, y):
    if x == y: return True
    fx, fy = asf(x), asf(y)
    if math.isnan(fx) and math.isnan(fy): return True
    if math.isinf(fx) or math.isinf(fy) or math.isnan(fx) or math.isnan(fy): return False
    return abs(fx - fy) <= max(abs(fx), abs(fy)) * 2e-5 + 1e-30 or abs(fx - fy) < 1e-6
def name(i):
    if i < 128: return 'v[m%dc%dr%d]' % (i // 16, (i // 4) % 4, i % 4)
    if i < 160: return 'f%d' % (i - 128)
    if i < 192: return 'r%d' % (i - 160)
    return ['hi', 'lo', 'fcr', 'vcc'][i - 192]
def cls(w):
    op = w >> 26
    if op in (0x18, 0x19, 0x1b): return 'op%02x/%d' % (op, (w >> 23) & 7)
    if op == 0x34: return 'op34 %02x/%d/%d' % (w >> 24, (w >> 21) & 7, (w >> 16) & 31)
    if op == 0x3c: return 'op3c %d/%x' % ((w >> 23) & 7, (w >> 16) & 15)
    if op == 0: return 'sp%02x' % (w & 63)
    if op == 0x11: return 'fpu%02x/%02x' % ((w >> 21) & 31, w & 63)
    if op == 0x12: return 'cop2 %d' % ((w >> 21) & 31)
    return 'op%02x' % op
bad = collections.Counter(); total = collections.Counter(); sample = {}
n = min(len(a), len(b)) // 784
for t in range(n):
    ra = struct.unpack_from('<196I', a, t * 784); rb = struct.unpack_from('<196I', b, t * 784)
    c = cls(words[t]); total[c] += 1
    diffs = []
    for i in range(196):
        x, y = ra[i], rb[i]
        if x == y: continue
        if i == 194:
            if (x ^ y) & (1 << 23): diffs.append(i)
            continue
        if i == 195:
            if (x ^ y) & 0x3f: diffs.append(i)
            continue
        if i >= 160 and i < 194:
            diffs.append(i); continue
        if not close(x, y): diffs.append(i)
    if diffs:
        bad[c] += 1
        if c not in sample:
            sample[c] = (t, words[t], [(name(i), hex(ra[i]), hex(rb[i]), round(asf(ra[i]), 5), round(asf(rb[i]), 5)) for i in diffs[:4]])
print('forms with differences (ppsspp, native):')
for c, k in sorted(bad.items()):
    print(c, k, '/', total[c], 'word %08x state %d' % (sample[c][1], states[sample[c][0]]), sample[c][2][:3])
print('clean forms:', len(total) - len(bad), 'of', len(total), 'tests', n)
