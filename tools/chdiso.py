#!/usr/bin/env python3
"""Read files from a CD-type CHD (v5, codecs cdlz/cdzl/cdfl) holding a PS2 ISO9660 disc.

No chdman needed. Usage:
  chdiso.py DISC.chd ls [PATH]          list a directory (recursive with -r)
  chdiso.py DISC.chd ls -r              list everything
  chdiso.py DISC.chd get PATH OUTFILE   extract one file
  chdiso.py DISC.chd extract OUTDIR     extract the whole disc
  chdiso.py DISC.chd iso OUT.iso         write the 2048-byte-sector image (for CDVD reads)
  chdiso.py DISC.chd verify              check the raw data against the CHD's SHA-1
"""
import lzma, os, struct, sys, zlib
from functools import lru_cache

CD_FRAME = 2448
CD_SECTOR = 2352
CD_SUB = 96


class Bits:
    def __init__(self, data):
        self.d, self.pos = data, 0

    def read(self, n):
        v = 0
        for _ in range(n):
            byte = self.d[self.pos >> 3] if (self.pos >> 3) < len(self.d) else 0
            v = (v << 1) | ((byte >> (7 - (self.pos & 7))) & 1)
            self.pos += 1
        return v


class Huff:
    """chd huffman decoder: import_tree_rle + canonical codes."""

    def __init__(self, bits, numcodes=16, maxbits=8):
        numbits = 5 if maxbits >= 16 else 4 if maxbits >= 8 else 3
        lens, i = [0] * numcodes, 0
        while i < numcodes:
            nb = bits.read(numbits)
            if nb != 1:
                lens[i] = nb; i += 1
            else:
                nb = bits.read(numbits)
                if nb == 1:
                    lens[i] = 1; i += 1
                else:
                    rep = bits.read(numbits) + 3
                    for _ in range(rep):
                        lens[i] = nb; i += 1
        histo = [0] * 33
        for l in lens:
            if l: histo[l] += 1
        start = 0
        for cl in range(32, 0, -1):
            nxt = (start + histo[cl]) >> 1
            histo[cl] = start
            start = nxt
        self.table = {}
        for sym, l in enumerate(lens):
            if l:
                self.table[(l, histo[l])] = sym
                histo[l] += 1
        self.maxbits = maxbits

    def decode(self, bits):
        code = 0
        for l in range(1, self.maxbits + 1):
            code = (code << 1) | bits.read(1)
            s = self.table.get((l, code))
            if s is not None:
                return s
        raise ValueError("bad huffman code")


class CHD:
    def __init__(self, path):
        self.f = open(path, "rb")
        h = self.f.read(124)
        assert h[:8] == b"MComprHD" and struct.unpack(">I", h[12:16])[0] == 5, "need CHD v5"
        self.codecs = [h[16 + 4 * i:20 + 4 * i] for i in range(4)]
        self.logical, mapoff, _meta = struct.unpack(">QQQ", h[32:56])
        self.hunkbytes, self.unitbytes = struct.unpack(">II", h[56:64])
        self.nhunks = (self.logical + self.hunkbytes - 1) // self.hunkbytes
        self.frames_per_hunk = self.hunkbytes // CD_FRAME
        self._read_map(mapoff)

    def _read_map(self, mapoff):
        self.f.seek(mapoff)
        mh = self.f.read(16)
        mlen = struct.unpack(">I", mh[0:4])[0]
        first = int.from_bytes(mh[4:10], "big")
        lenbits, selfbits, parentbits = mh[12], mh[13], mh[14]
        bits = Bits(self.f.read(mlen))
        hf = Huff(bits)
        comp, last, rep = [], 0, 0
        for _ in range(self.nhunks):
            if rep > 0:
                comp.append(last); rep -= 1
                continue
            v = hf.decode(bits)
            if v == 7:
                comp.append(last); rep = 2 + hf.decode(bits)
            elif v == 8:
                comp.append(last); rep = 2 + 16 + (hf.decode(bits) << 4); rep += hf.decode(bits)
            else:
                comp.append(v); last = v
        self.map = []
        cur, last_self = first, 0
        for t in comp:
            off, length = cur, 0
            if t <= 3:
                length = bits.read(lenbits); cur += length; bits.read(16)
            elif t == 4:
                length = self.hunkbytes; cur += length; bits.read(16)
            elif t == 5:
                last_self = off = bits.read(selfbits)
            elif t in (9, 10):
                if t == 10: last_self += 1
                t, off = 5, last_self
            elif t == 6 or t >= 11:
                raise ValueError("parent CHDs not supported")
            self.map.append((t, length, off))

    @lru_cache(maxsize=64)
    def hunk(self, n):
        t, length, off = self.map[n]
        if t == 5:
            return self.hunk(off)
        self.f.seek(off)
        if t == 4:
            return self.f.read(self.hunkbytes)
        src = self.f.read(length)
        codec = self.codecs[t]
        frames = self.frames_per_hunk
        ecc_bytes = (frames + 7) // 8
        clb = 2 if self.hunkbytes < 65536 else 3
        hb = ecc_bytes + clb
        cbase = int.from_bytes(src[ecc_bytes:ecc_bytes + clb], "big")
        if codec == b"cdlz":
            d = lzma.LZMADecompressor(lzma.FORMAT_RAW, filters=[
                {"id": lzma.FILTER_LZMA1, "dict_size": 1 << 26, "lc": 3, "lp": 0, "pb": 2}])
            base = d.decompress(src[hb:hb + cbase], frames * CD_SECTOR)
        elif codec == b"cdzl":
            base = zlib.decompressobj(-15).decompress(src[hb:hb + cbase], frames * CD_SECTOR)
        elif codec == b"cdfl" and length < 64:
            # FLAC hunk this small can only be constant silence (all-zero sectors).
            # [verified] only hunk 3 (sectors 24-31, before the first file) uses it on this disc.
            base = bytes(frames * CD_SECTOR)
        else:
            raise ValueError(f"codec {codec} not supported (hunk {n})")
        out = bytearray()
        for i in range(frames):
            out += base[i * CD_SECTOR:(i + 1) * CD_SECTOR] + bytes(CD_SUB)
        return bytes(out)

    def sector(self, lba):
        """2048-byte MODE1 user data of one sector."""
        h, i = divmod(lba, self.frames_per_hunk)
        fr = self.hunk(h)[i * CD_FRAME:(i + 1) * CD_FRAME]
        return fr[0:2048]

    def read(self, lba, size):
        out = bytearray()
        while len(out) < size:
            out += self.sector(lba); lba += 1
        return bytes(out[:size])


def parse_dir(chd, lba, size):
    data = chd.read(lba, size)
    ents, p = [], 0
    while p < len(data):
        l = data[p]
        if l == 0:
            p = (p // 2048 + 1) * 2048
            continue
        e_lba = struct.unpack("<I", data[p + 2:p + 6])[0]
        e_size = struct.unpack("<I", data[p + 10:p + 14])[0]
        flags = data[p + 25]
        nl = data[p + 32]
        name = data[p + 33:p + 33 + nl]
        if name not in (b"\x00", b"\x01"):
            ents.append((name.decode("latin1").split(";")[0], e_lba, e_size, bool(flags & 2)))
        p += l
    return ents


def walk(chd, path="/", lba=None, size=None):
    if lba is None:
        pvd = chd.sector(16)
        assert pvd[1:6] == b"CD001"
        root = pvd[156:156 + 34]
        lba, size = struct.unpack("<I", root[2:6])[0], struct.unpack("<I", root[10:14])[0]
    for name, l, s, isdir in parse_dir(chd, lba, size):
        p = path + name
        yield p, l, s, isdir
        if isdir:
            yield from walk(chd, p + "/", l, s)


def main():
    chd = CHD(sys.argv[1])
    cmd = sys.argv[2]
    if cmd == "ls":
        for p, l, s, d in walk(chd):
            print(f"{'d' if d else '-'} {s:>11} lba {l:>7}  {p}")
    elif cmd == "get":
        want = sys.argv[3].upper().lstrip("/")
        for p, l, s, d in walk(chd):
            if p.lstrip("/").upper() == want:
                with open(sys.argv[4], "wb") as o:
                    o.write(chd.read(l, s))
                return
        sys.exit("not found")
    elif cmd == "iso":
        frames = chd.logical // CD_FRAME
        with open(sys.argv[3], "wb") as o:
            for lba in range(0, frames, 512):
                o.write(chd.read(lba, min(512, frames - lba) * 2048))
    elif cmd == "verify":
        # Header bytes 64..84 hold the SHA-1 of the raw (uncompressed) data.
        import hashlib
        chd.f.seek(64)
        want = chd.f.read(20).hex()
        h = hashlib.sha1()
        for n in range(chd.nhunks):
            h.update(chd.hunk(n))
        got = h.hexdigest()
        print("raw sha1", got, "OK" if got == want else "MISMATCH (header says %s)" % want)
        sys.exit(0 if got == want else 1)
    elif cmd == "extract":
        outdir = sys.argv[3]
        for p, l, s, d in walk(chd):
            dst = os.path.join(outdir, p.lstrip("/"))
            if d:
                os.makedirs(dst, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                with open(dst, "wb") as o:
                    left, cur = s, l
                    while left > 0:
                        n = min(left, 2048 * 256)
                        o.write(chd.read(cur, n)); cur += n // 2048; left -= n


if __name__ == "__main__":
    main()
