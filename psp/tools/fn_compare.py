#!/usr/bin/env python3
"""fn_compare.py DIR [--diffs FILE]: compares fntest records (DIR/psp.bin, DIR/native.bin). Floats are compared exactly;
anything that differs is classed by how far apart the values are. --diffs lists differing function tests for a lockstep.
fn_compare.py --lockstep EBOOT.elf LOCKSTEP.txt: groups a lockstep's differences by the guilty instruction."""
import collections, os, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
if sys.argv[1] == '--lockstep':
    import mipsc
    im = mipsc.Image(sys.argv[2], 0x08804000)
    def nm(w):
        op = w >> 26
        if op == 0x34 and w >> 24 == 0xd0:
            g, s = (w >> 21) & 3, (w >> 16) & 31
            if g == 0: return {0: 'vmov', 1: 'vabs', 2: 'vneg', 4: 'vsat0', 5: 'vsat1', 16: 'vrcp', 17: 'vrsq', 18: 'vsin', 19: 'vcos', 20: 'vexp2', 21: 'vlog2', 22: 'vsqrt', 23: 'vasin', 24: 'vnrcp', 26: 'vnsin', 28: 'vrexp2'}.get(s, 'd0/%d' % s)
            return 'd0g%d/%d' % (g, s)
        if op == 0x34: return 'd%x' % (w >> 24)
        if op == 0x19: return ['vmul', 'vdot', 'vscl', '?', 'vhdp', 'vcrs', 'vdet', '?'][(w >> 23) & 7]
        if op == 0x18: return ['vadd', 'vsub', 'vsbn', '?', '?', '?', '?', 'vdiv'][(w >> 23) & 7]
        if op == 0x3c:
            if (w >> 23) & 7 == 7: return 'vrot' if (w >> 21) & 7 == 5 else 'vmtx'
            return ['vmmul', 'vtfm2', 'vtfm3', 'vtfm4', 'vmscl', 'vcrsp/vqmul', '?', ''][(w >> 23) & 7]
        if op == 0x1b: return ['vcmp', '?', 'vmin', 'vmax', '?', 'vscmp', 'vsge', 'vslt'][(w >> 23) & 7]
        if op == 0x11 and (w >> 21) & 31 == 0x10: return 'fpu.' + {0: 'add', 1: 'sub', 2: 'mul', 3: 'div', 4: 'sqrt', 5: 'abs', 6: 'mov', 7: 'neg', 12: 'round', 13: 'trunc', 14: 'ceil', 15: 'floor', 0x24: 'cvtws'}.get(w & 63, hex(w & 63))
        return 'op%02x/%02x' % (op, w & 63)
    asf = lambda u: struct.unpack('<f', struct.pack('<I', u))[0]
    agg = collections.defaultdict(collections.Counter); sites = collections.defaultdict(set); ex = {}; mx = collections.Counter()
    bits = lambda u: (u & 0x7fffffff) if u < 0x80000000 else -(u & 0x7fffffff)
    for l in open(sys.argv[3]):
        p = l.split()
        if len(p) < 3 or p[2] != 'reg':
            if len(p) > 1 and p[0] == 'tests': print(l.strip())
            elif 'DIFFERENT' in l or 'path' in l or 'ended' in l or 'status' in l: print(l.strip())
            continue
        pc, i, x, y = int(p[1], 16), int(p[3]), int(p[4], 16), int(p[5], 16)
        w = im.w(pc)
        k = nm(w) if (w >> 26 not in (1, 2, 4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17)) else 'delay slot: ' + nm(im.w(pc + 4))
        if i >= 160: c = 'integer'
        else:
            fx, fy = asf(x), asf(y)
            if fx != fx and fy != fy: c = 'nan bits'
            elif fx != fx or fy != fy: c = 'nan vs number'
            elif fx == 0 and fy == 0: c = 'zero sign'
            else:
                u, ab = abs(bits(x) - bits(y)), abs(fx - fy)
                c = 'ulp<=4' if u <= 4 else 'ulp<=64' if u <= 64 else 'tiny (abs<1e-15)' if ab < 1e-15 else 'LARGE'
                mx[k] = max(mx[k], ab)
        agg[k][c] += 1; sites[k].add(pc)
        ex.setdefault((k, c), '%08x w=%08x reg %d ppsspp %08x (%g) native %08x (%g)' % (pc, w, i, x, asf(x), y, asf(y)))
    for k in sorted(agg):
        print('%s: %s, %d sites, largest absolute %.3g' % (k, dict(agg[k]), len(sites[k]), mx[k]))
        for c in agg[k]: print('    %s e.g. %s' % (c, ex[(k, c)]))
    sys.exit()
d = sys.argv[1]
a = open(d + '/psp.bin', 'rb').read()
b = open(d + '/native.bin', 'rb').read()
diffs_out = sys.argv[sys.argv.index('--diffs') + 1] if '--diffs' in sys.argv else None
keep = [tuple(int(x) for x in l.split()) for l in open(d + '/keep.txt')]
fns = {int(l.split()[0]): int(l.split()[1], 16) for l in open(d + '/funcs.txt')}
pfx = {}
for l in open(d + '/pfx.txt'):
    head, words = l.rsplit('|', 1)
    pfx[int(head.split()[0])] = (head.split(None, 1)[1].strip(), words.strip())
REC = 208 * 4
print('sizes', len(a), len(b), 'tests', len(keep))
def name(i):
    if i < 128: return 'v%d%d%d' % (i // 16, (i // 4) % 4, i % 4)
    if i < 160: return 'f%d' % (i - 128)
    if i < 192: return 'r%d' % (i - 160)
    return ['hi', 'lo', 'fcr', 'vcc'][i - 192] if i < 196 else 'md5scr' if i < 200 else 'md5dat'
def asf(u): return struct.unpack('<f', struct.pack('<I', u))[0]
def ulps(x, y):
    def k(u): return u if u < 0x80000000 else 0x80000000 - (u - 0x80000000) if False else (u & 0x7fffffff if u < 0x80000000 else -(u & 0x7fffffff))
    return abs(k(x) - k(y))
def fclass(x, y):
    fx, fy = asf(x), asf(y)
    if fx != fx and fy != fy: return 'nan-bits'
    if fx != fx or fy != fy: return 'nan-vs-number'
    if fx == 0 and fy == 0: return 'zero-sign'
    u = ulps(x, y)
    if u <= 1: return 'ulp1'
    if u <= 8: return 'ulp8'
    if u <= 1024: return 'ulp1024'
    return 'large'
ORDER = ['ulp1', 'zero-sign', 'nan-bits', 'ulp8', 'ulp1024', 'nan-vs-number', 'large', 'gpr', 'hilo', 'fcr', 'vcc', 'md5scr', 'md5dat']
off = 0
perfn = collections.defaultdict(lambda: collections.Counter())
samples = {}
counts = collections.Counter()
total_diff_tests = 0
badid = 0
difflist = []
pfxres = collections.defaultdict(list)
for t, (fi, st, dump) in enumerate(keep):
    ra = struct.unpack_from('<208I', a, off); rb = struct.unpack_from('<208I', b, off)
    if ra[0] != (fi << 8 | st) or rb[0] != (fi << 8 | st):
        badid += 1
        print('record %d id %x %x wanted %x: out of step, stopping' % (t, ra[0], rb[0], fi << 8 | st))
        break
    off += REC
    ga, gb = ra[4:], rb[4:]
    cls = collections.Counter(); det = []
    for i in range(196):
        x, y = ga[i], gb[i]
        if i == 194: x &= 0xffffffff; y &= 0xffffffff
        if i == 195: x &= 0x3f; y &= 0x3f
        if x == y: continue
        if i < 160: c = fclass(x, y)
        elif i < 192: c = 'gpr'
        elif i < 194: c = 'hilo'
        elif i == 194: c = 'fcr'
        else: c = 'vcc'
        cls[c] += 1; det.append('%s %08x %08x %s' % (name(i), x, y, c))
    if ga[196:200] != gb[196:200]: cls['md5scr'] += 1; det.append('md5scr')
    if ga[200:204] != gb[200:204]: cls['md5dat'] += 1; det.append('md5dat')
    if fi in pfx:
        pfxres[fi].append((st, det))
    if cls:
        difflist.append((fi, st, det))
        total_diff_tests += 1
        for c in cls: counts[c] += 1
        perfn[fi].update(cls)
        samples.setdefault(fi, (st, det[:8]))
tested = {fi for fi, _, _ in keep}
print('tests differing', total_diff_tests, 'of', len(keep), '; functions tested', len(tested & set(fns)), 'differing', len(set(perfn) & set(fns)))
print('tests by class', dict(counts))
if len(a) >= off + 16:
    print('code and read-only data intact at the end:', a[off:off + 16] == b[off:off + 16], a[off:off + 16].hex())
if diffs_out:
    with open(diffs_out, 'w') as f:
        for fi, st, det in difflist:
            if fi in fns: f.write('%08x %d\n' % (fns[fi], st))
print('--- prefix tests')
for fi in sorted(pfxres):
    bad = [x for x in pfxres[fi] if x[1]]
    print('%-34s %s  %d/%d clean %s' % (pfx[fi][0], pfx[fi][1], len(pfxres[fi]) - len(bad), len(pfxres[fi]), (bad[0][0], bad[0][1][:4]) if bad else ''))
print('--- functions differing')
for fi in sorted(perfn, key=lambda f: (-max(ORDER.index(c) for c in perfn[f]), f)):
    if fi in fns:
        print('%08x %s sample state %d %s' % (fns[fi], dict(perfn[fi]), samples[fi][0], samples[fi][1]))
