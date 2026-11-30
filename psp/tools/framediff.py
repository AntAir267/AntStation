#!/usr/bin/env python3
# Two runs with --every, same seed: which race frames differ, biggest first, and a sheet of the worst: A, B, difference.
# Usage: framediff.py runA runB [out.png] [--from VBLANK]. Frames in RUN/shots (--shot-every N RUN/shots), from VBLANK on (default 0;
# MCLR used 7700, where free roam starts). MCLR: with one run drawing everything (MCLR_INST=0,0,0) what differs is what the other leaves out.
import sys, os
from PIL import Image, ImageChops
args = sys.argv[1:]
first = 0
if '--from' in args:
    i = args.index('--from'); first = int(args[i + 1]); del args[i:i + 2]
sys.argv = sys.argv[:1] + args
a, b = sys.argv[1], sys.argv[2]
sa, sb = a + '/shots', b + '/shots'; rows = []
for f in sorted(set(os.listdir(sa)) & set(os.listdir(sb))):
    if int(f[1:7]) < first: continue
    ia = Image.open(sa + '/' + f).convert('RGB'); ib = Image.open(sb + '/' + f).convert('RGB')
    d = ImageChops.difference(ia, ib).convert('L').point(lambda v: 255 if v > 20 else 0)
    rows.append((d.histogram()[255] / (d.width * d.height), f, d.getbbox()))
rows.sort(reverse=True)
for r in rows[:12]: print(r[1], '%.2f%%' % (r[0] * 100), r[2])
print('%d frames, median %.3f%%, over 0.5%%: %d' % (len(rows), sorted(x[0] for x in rows)[len(rows) // 2] * 100, sum(x[0] > 0.005 for x in rows)))
if len(sys.argv) > 3 and rows:
    w = 640; n = min(4, len(rows)); first = Image.open(sa + '/' + rows[0][1]); h = first.height * w // first.width
    s = Image.new('RGB', (w * 3, h * n))
    for i in range(n):
        f = rows[i][1]
        ia = Image.open(sa + '/' + f).convert('RGB'); ib = Image.open(sb + '/' + f).convert('RGB')
        d = ImageChops.difference(ia, ib).point(lambda v: min(255, v * 4))
        for k, im in enumerate((ia, ib, d)): s.paste(im.resize((w, h)), (k * w, i * h))
    s.save(sys.argv[3])
