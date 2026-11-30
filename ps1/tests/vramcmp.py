#!/usr/bin/env python3
"""Compares a VRAM dump (ps1run --dump-vram) with ps1-tests' reference vram.png, both 1024x512, at 5 bits a
channel (the console's 15-bit colour, however the reference scaled it to 8 bits). Prints one line: identical, or
the number of differing pixels (inside the 320x240 screen the programs draw on, and in all of VRAM: outside it
the console's VRAM held what earlier programs left), their bounding box and the first few; writes a diff picture (the reference
dimmed, differing pixels red) when asked.   vramcmp.py OURS.png REFERENCE.png [DIFF.png]     Our own code."""
import struct
import sys
import zlib


def read_png(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path
    pos, idat, plte, trns = 8, b'', None, None
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, lace = struct.unpack('>IIBBBBB', body)
            assert lace == 0, 'interlaced PNG'
        elif kind == b'PLTE':
            plte = [tuple(body[i:i + 3]) for i in range(0, len(body), 3)]
        elif kind == b'IDAT':
            idat += body
    raw = zlib.decompress(idat)
    chans = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bpp = max(1, chans * depth // 8)
    stride = (w * chans * depth + 7) // 8
    out, prev, i = [], bytearray(stride), 0
    for _ in range(h):
        f = raw[i]
        line = bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line
        row = []
        if depth < 8:
            per = 8 // depth
            for x in range(w):
                v = (line[x // per] >> (8 - depth * (x % per + 1))) & ((1 << depth) - 1)
                row.append(plte[v] if ctype == 3 else (v * 255 // ((1 << depth) - 1),) * 3)
        else:
            for x in range(w):
                px = line[x * chans:(x + 1) * chans]
                if ctype == 3: row.append(plte[px[0]])
                elif ctype in (0, 4): row.append((px[0],) * 3)
                else: row.append(tuple(px[:3]))
        out.append(row)
    return w, h, out


def write_png(path, w, h, rows):
    raw = b''.join(b'\0' + bytes(c for px in r for c in px) for r in rows)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def main():
    ow, oh, ours = read_png(sys.argv[1])
    rw, rh, ref = read_png(sys.argv[2])
    assert (ow, oh) == (rw, rh), f'sizes differ: {ow}x{oh} vs {rw}x{rh}'
    diffs = []
    for y in range(rh):
        for x in range(rw):
            a = tuple(c >> 3 for c in ours[y][x])
            b = tuple(c >> 3 for c in ref[y][x])
            if a != b: diffs.append((x, y, a, b))
    if len(sys.argv) > 3:
        rows = [[tuple(c // 3 for c in ref[y][x]) for x in range(rw)] for y in range(rh)]
        for x, y, _, _ in diffs: rows[y][x] = (255, 0, 0)
        write_png(sys.argv[3], rw, rh, rows)
    if not diffs:
        print('identical in all VRAM (pixel-exact at 15 bits)')
        return
    xs = [d[0] for d in diffs]; ys = [d[1] for d in diffs]
    inside = sum(1 for x, y, _, _ in diffs if x < 320 and y < 240)
    print(f'{inside} of the test screen\'s 76800 pixels (0-319 x 0-239) differ; in all VRAM {len(diffs)} pixels differ ({100.0 * len(diffs) / (rw * rh):.3f}%), within x {min(xs)}-{max(xs)}, y {min(ys)}-{max(ys)}; '
          'first: ' + ', '.join(f'({x},{y}) ours {a} ref {b}' for x, y, a, b in diffs[:4]))


main()
