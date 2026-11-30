#!/usr/bin/env python3
"""ELF (mipsel, linked with ps1.ld) -> PS-X EXE. Our own code.   elf2exe.py IN.elf OUT.exe"""
import struct, sys

d = open(sys.argv[1], 'rb').read()
assert d[:4] == b'\x7fELF' and d[4] == 1 and d[5] == 1, 'not a 32-bit little-endian ELF'
entry, phoff = struct.unpack_from('<II', d, 0x18)
phentsize, phnum = struct.unpack_from('<HH', d, 0x2a)
segs, bss = [], []
for i in range(phnum):
    typ, off, va, pa, fsz, msz, flg, al = struct.unpack_from('<8I', d, phoff + i * phentsize)
    if typ != 1 or not msz:
        continue
    if fsz:
        segs.append((va, d[off:off + fsz]))
    if msz > fsz:
        bss.append((va + fsz, msz - fsz))
lo = min(v for v, _ in segs)
hi = max(v + len(b) for v, b in segs)
img = bytearray(hi - lo)
for v, b in segs:
    img[v - lo:v - lo + len(b)] = b
img += b'\0' * (-len(img) % 2048)
b_addr = min((a for a, _ in bss), default=0)
b_end = max((a + n for a, n in bss), default=0)
hdr = bytearray(2048)
hdr[0:8] = b'PS-X EXE'
struct.pack_into('<10I', hdr, 0x10, entry, 0, lo, len(img), 0, 0, b_addr, b_end - b_addr, 0x801ffff0, 0)
hdr[0x4c:0x4c + 22] = b'AntStation test build '
open(sys.argv[2], 'wb').write(bytes(hdr) + bytes(img))
print('%s: entry %#x, text %#x+%#x, bss %#x+%#x' % (sys.argv[2], entry, lo, len(img), b_addr, b_end - b_addr))
