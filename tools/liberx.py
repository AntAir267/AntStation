#!/usr/bin/env python3
"""liberx: EE relocatable modules (ERX/ERL) and the liberx library tables, for tools/eec.py (multi-image builds),
python2/tools/erxinfo.py and the tests. Ours (Unlicense). python2/runtime/erx.c does the same placement and
linking at run time; both must give the same bytes.

ERX placement [guess: python2/DESIGN.md "Overlays and ERX modules"; to confirm on the first plain ERX file]:
  an ELF whose allocated sections (SHF_ALLOC) sit at module-relative addresses (sh_addr), NOBITS ones zero-filled;
  every SHT_REL section's entries are module-relative offsets, relocated as the IOP core's IRX loader does
  (runtime/iopcore.c relocate, non-v2): 2 R_MIPS_32 (+base), 4 R_MIPS_26 (+base >> 2 in the low 26 bits),
  5 R_MIPS_HI16 (held until the next 6 R_MIPS_LO16, which completes the pair: value = (hi << 16) + (s16)lo + base,
  the HI16 half rounded for the LO16's sign), 6 alone (+base on the low 16). The module's entry is e_entry + base.

liberx tables [verified: the byte layout of TD3's boot program tables, read by a script 2026-11-30 (29 export
tables, 5 import records); field meanings guess]:
  export: "eRxLiB\\0A" (8), 8 zero bytes, +16 the library name's address, +20 version (u32, 0x0101 = 1.1),
          8 zero bytes, +32 entry addresses (index 0..), ended by 0xFFFFFFFF [guess: seen before the next table]
  import: "ErXsTuB\\0" (8), 8 zero bytes, +16 the library name's address, +20 version, +24 first stub, +28 the
          end of the stubs; each stub is 8 bytes {0x0000004D (break), 0x24000000 | index (addiu zero, zero, i)}.
          Linking writes `j target; nop` over a stub.
"""
import struct

EXP_MAGIC = b'eRxLiB\x00'
IMP_MAGIC = b'ErXsTuB\x00'
STUB_W0 = 0x0000004D
EXP_END = 0xFFFFFFFF


def fnv64(data):
    """FNV-1a 64 of the final bytes: the build's record of an ERX image (erx.c checks it at load)."""
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


class ElfFile:
    def __init__(self, data):
        if data[:4] != b'\x7fELF':
            raise ValueError('not an ELF')
        self.d = data
        (self.type, self.machine, _, self.entry, self.phoff, self.shoff, _, _, phes, self.phn,
         shes, self.shn, shstr) = struct.unpack_from('<HHIIIIIHHHHHH', data, 16)
        self.ph = [struct.unpack_from('<8I', data, self.phoff + i * phes) for i in range(self.phn)] if self.phoff else []
        self.sh = [struct.unpack_from('<10I', data, self.shoff + i * shes) for i in range(self.shn)] if self.shoff else []
        strs = self.sh[shstr][4] if self.sh else 0
        self.names = [data[strs + s[0]:data.index(0, strs + s[0])].decode('latin1') for s in self.sh] if self.sh else []

    def is_relocatable(self):
        return any(s[1] == 9 for s in self.sh)


def place_erx(data, base):
    """(image bytes at `base`, entry address, executable ranges as (start, end) absolute)."""
    e = ElfFile(data)
    size = 0
    for s in e.sh:
        if s[2] & 2 and s[5]:
            size = max(size, s[3] + s[5])
    m = bytearray(size)
    code = []
    for s in e.sh:
        typ, flags, addr, off, sz = s[1], s[2], s[3], s[4], s[5]
        if not (flags & 2) or not sz:
            continue
        if typ != 8:
            m[addr:addr + sz] = data[off:off + sz]
        if flags & 4:
            code.append((base + addr, base + addr + sz))
    relocate(m, data, e, base)
    return bytes(m), base + e.entry, sorted(code)


def relocate(m, data, e, base):
    def get(at):
        return struct.unpack_from('<I', m, at)[0] if 0 <= at and at + 4 <= len(m) else 0

    def put(at, v):
        if 0 <= at and at + 4 <= len(m):
            struct.pack_into('<I', m, at, v & 0xffffffff)
    for s in e.sh:
        if s[1] != 9:
            continue
        off, count = s[4], s[5] // 8
        hi_at, hi_word = -1, 0
        for k in range(count):
            at, info = struct.unpack_from('<iI', data, off + k * 8)
            typ = info & 0xff
            insn = get(at)
            if typ == 2:
                put(at, insn + base)
            elif typ == 4:
                put(at, (insn & ~0x03ffffff) | (((insn & 0x03ffffff) + (base >> 2)) & 0x03ffffff))
            elif typ == 5:
                hi_at, hi_word = at, insn
            elif typ == 6:
                lo = insn & 0xffff
                lo = lo - 0x10000 if lo & 0x8000 else lo
                if hi_at >= 0:
                    value = ((hi_word << 16) + lo + base) & 0xffffffff
                    put(at, (insn & ~0xffff) | (value & 0xffff))
                    if value & 0x8000:
                        value = (value + 0x10000) & 0xffffffff
                    put(hi_at, (hi_word & ~0xffff) | (value >> 16))
                else:
                    put(at, (insn & ~0xffff) | ((lo + base) & 0xffff))
            else:
                raise ValueError('relocation type %d at module offset %#x not supported' % (typ, at))


class Mem:
    """Images by address: [(base, bytearray)]."""
    def __init__(self):
        self.segs = []

    def add(self, base, data):
        self.segs.append((base, data if isinstance(data, bytearray) else bytearray(data)))

    def find(self, a, n=4):
        for base, d in self.segs:
            if base <= a and a + n <= base + len(d):
                return d, a - base
        return None, 0

    def u32(self, a):
        d, o = self.find(a)
        return struct.unpack_from('<I', d, o)[0] if d is not None else None

    def put32(self, a, v):
        d, o = self.find(a)
        if d is not None:
            struct.pack_into('<I', d, o, v)

    def cstr(self, a, n=32):
        d, o = self.find(a, 1)
        if d is None:
            return None
        end = d.find(0, o, o + n)
        return bytes(d[o:end if end >= 0 else o + n]).decode('latin1')


def exports(mem):
    """{name: {'version', 'at', 'entries': [addresses]}} from every export table in mem."""
    out = {}
    for base, d in mem.segs:
        i = d.find(EXP_MAGIC)
        while i >= 0:
            if i % 4 == 0 and i + 32 <= len(d):
                at = base + i
                name = mem.cstr(struct.unpack_from('<I', d, i + 16)[0])
                ver = struct.unpack_from('<I', d, i + 20)[0]
                ents = []
                p = i + 32
                while p + 4 <= len(d):
                    v = struct.unpack_from('<I', d, p)[0]
                    if v == EXP_END:
                        break
                    ents.append(v)
                    p += 4
                if name:
                    out[name] = {'version': ver, 'at': at, 'entries': ents}
            i = d.find(EXP_MAGIC, i + 1)
    return out


def imports(mem):
    """[{'name', 'version', 'at', 'stubs': [(address, index)]}] from every import record in mem."""
    out = []
    for base, d in mem.segs:
        i = d.find(IMP_MAGIC)
        while i >= 0:
            if i % 4 == 0 and i + 32 <= len(d):
                name_at, ver, s0, s1 = struct.unpack_from('<4I', d, i + 16)
                stubs = []
                for a in range(s0, s1, 8):
                    w0, w1 = mem.u32(a), mem.u32(a + 4)
                    if w0 is None or w1 is None:
                        break
                    if w0 == STUB_W0 and w1 >> 16 == 0x2400:
                        stubs.append((a, w1 & 0xffff))
                    elif w0 >> 26 == 2 and w1 == 0:
                        stubs.append((a, None))         # already linked
                out.append({'name': mem.cstr(name_at), 'version': ver, 'at': base + i, 'stubs': stubs})
            i = d.find(IMP_MAGIC, i + 1)
    return out


def link(mem, only=None):
    """Write `j target; nop` over every import stub whose library and entry exist (stubs in `only`'s
    (start, end) range when given). Returns (linked, [(stub address, library, index, why)] left alone)."""
    exp = exports(mem)
    done, left = 0, []
    for rec in imports(mem):
        for a, idx in rec['stubs']:
            if idx is None or (only and not (only[0] <= a < only[1])):
                continue
            lib = exp.get(rec['name'])
            if lib is None:
                left.append((a, rec['name'], idx, 'no such library'))
                continue
            if idx >= len(lib['entries']):
                left.append((a, rec['name'], idx, 'no such entry'))
                continue
            t = lib['entries'][idx]
            if (t & 0xf0000000) != ((a + 4) & 0xf0000000):
                left.append((a, rec['name'], idx, 'target out of j range'))
                continue
            mem.put32(a, 0x08000000 | ((t >> 2) & 0x03ffffff))
            mem.put32(a + 4, 0)
            done += 1
    return done, left
