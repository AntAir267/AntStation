#!/usr/bin/env python3
"""Load the PS2 game ELF: segments, sections, VU1 overlay table, memory reads by address.

  ps2elf.py SLUS_214.49            summary
  ps2elf.py SLUS_214.49 overlays   VU1 overlay chunks and programs
"""
import collections, struct, sys

EXPECTED_SHA256 = "8ccd621cf9a4349e984f0d93a3350f06cccd5aa24eb63e245ecf3f708478b8a2"


class Elf:
    def __init__(self, path):
        self.path = path
        self.d = d = open(path, "rb").read()
        if d[:4] != b"\x7fELF":
            raise SystemExit("not an ELF: " + path)
        (self.type, self.machine, _, self.entry, phoff, shoff, self.flags, _, phes, phn,
         shes, shn, shstr) = struct.unpack_from("<HHIIIIIHHHHHH", d, 16)
        self.ph = [struct.unpack_from("<8I", d, phoff + i * phes) for i in range(phn)]
        self.sh = [struct.unpack_from("<10I", d, shoff + i * shes) for i in range(shn)]
        strs = self.sh[shstr][4] if shn else 0
        self.names = [d[strs + s[0]:d.index(0, strs + s[0])].decode("latin1") for s in self.sh]

    # sections ------------------------------------------------------------
    def section(self, name):
        """(vaddr, file offset, size, type) of the first section with this name."""
        i = self.names.index(name)
        s = self.sh[i]
        return s[3], s[4], s[5], s[1]

    def sections(self):
        for n, s in zip(self.names, self.sh):
            if n:
                yield n, s[3], s[4], s[5], s[1], s[2]

    def code_ranges(self):
        """EE code sections: (name, start, end).

        .data is also flagged executable in this ELF, but it holds data and the VU1 microcode
        (see overlays()), so only the .text* sections count [verified: the linker script's
        '.textWriteDMA' and '.text' are the only executable sections apart from .data].
        """
        out = []
        for n, va, off, size, typ, flags in self.sections():
            if n.startswith(".text") and flags & 4 and flags & 2 and va:
                out.append((n, va, va + size))
        return out

    # memory --------------------------------------------------------------
    def segments(self):
        """(vaddr, file offset, filesz, memsz) for PT_LOAD."""
        return [(p[2], p[1], p[4], p[5]) for p in self.ph if p[0] == 1]

    def off(self, va):
        for v, o, fs, ms in self.segments():
            if v <= va < v + fs:
                return o + va - v
        raise KeyError(hex(va))

    def in_image(self, va):
        return any(v <= va < v + ms for v, o, fs, ms in self.segments())

    def u32(self, va):
        return struct.unpack_from("<I", self.d, self.off(va))[0]

    def bytes_at(self, va, n):
        o = self.off(va)
        return self.d[o:o + n]

    def words(self, start, end):
        o = self.off(start)
        return struct.unpack_from("<%dI" % ((end - start) // 4), self.d, o)

    # VU1 microcode overlays ----------------------------------------------
    def overlays(self):
        """Chunks from .DVP.ovlytab: (name, lma in .data, vma in VU micro memory, size, group, index).

        [verified 2026-11-06] Entries are (strtab offset, lma, vma); the lma lies inside .data,
        and each chunk's size is the size of the matching .DVP.overlay section. Names are
        '.DVP.overlay..0x<vma>.<group>.<n>.<index>'; one group = one VU1 program.
        """
        _, toff, tsize, _ = self.section(".DVP.ovlytab")
        _, soff, _, _ = self.section(".DVP.ovlystrtab")
        secsize = {}
        for n, s in zip(self.names, self.sh):
            if n.startswith(".DVP.overlay"):
                secsize.setdefault(n, []).append(s[5])
        out = []
        for i in range(tsize // 12):
            no, lma, vma = struct.unpack_from("<III", self.d, toff + i * 12)
            name = self.d[soff + no:self.d.index(0, soff + no)].decode("latin1")
            parts = name.split(".")
            group, index = int(parts[5]), int(parts[7])
            out.append(dict(name=name, lma=lma, vma=vma, group=group, index=index,
                            size=secsize[name].pop(0) if name in secsize else None))
        return out

    def vu1_programs(self):
        progs = collections.OrderedDict()
        for o in self.overlays():
            progs.setdefault(o["group"], []).append(o)
        return progs


def main():
    import hashlib
    e = Elf(sys.argv[1])
    what = sys.argv[2] if len(sys.argv) > 2 else "summary"
    if what == "summary":
        sha = hashlib.sha256(e.d).hexdigest()
        print("sha256", sha, "(expected)" if sha == EXPECTED_SHA256 else "(NOT the supported version)")
        print("entry", hex(e.entry), "flags", hex(e.flags))
        for v, o, fs, ms in e.segments():
            print(f"load {v:08x}-{v + ms:08x} file {fs:#x} mem {ms:#x}")
        for n, a, b in e.code_ranges():
            print(f"code {n:16} {a:08x}-{b:08x} ({(b - a) // 4} instructions)")
    elif what == "overlays":
        for g, chunks in e.vu1_programs().items():
            total = sum(c["size"] for c in chunks)
            print(f"program {g}: {len(chunks)} chunks, {total} bytes ({total // 8} instruction pairs)")
            for c in chunks:
                print(f"   data {c['lma']:08x} -> VU1 {c['vma']:#06x}  {c['size']:5} bytes  {c['name']}")


if __name__ == "__main__":
    main()
