#!/usr/bin/env python3
"""Read a decrypted PSP module (ELF/PRX): segments, sections, module info, imports, exports."""
import struct, sys

class Elf:
    def __init__(self, path):
        self.d = d = open(path, 'rb').read()
        if d[:4] != b'\x7fELF':
            raise SystemExit('not an ELF: ' + path)
        (self.type, self.machine, _, self.entry, phoff, shoff, self.flags, _, phes, phn,
         shes, shn, shstr) = struct.unpack_from('<HHIIIIIHHHHHH', d, 16)
        self.ph = [struct.unpack_from('<8I', d, phoff + i * phes) for i in range(phn)]
        self.sh = []
        for i in range(shn):
            self.sh.append(struct.unpack_from('<10I', d, shoff + i * shes))
        strs = self.sh[shstr][4] if shn else 0
        self.names = []
        for s in self.sh:
            e = d.index(0, strs + s[0])
            self.names.append(d[strs + s[0]:e].decode('latin1'))

    def load(self):
        """vaddr -> file map as if loaded at base 0 (PRX) or its fixed address."""
        return [(p[2], p[1], p[4], p[5], p[6]) for p in self.ph if p[0] == 1]

    def off(self, va):
        for v, o, fs, ms, _ in self.load():
            if v <= va < v + fs:
                return o + va - v
        raise KeyError(hex(va))

    def u32(self, va):
        return struct.unpack_from('<I', self.d, self.off(va))[0]

    def cstr(self, va):
        o = self.off(va)
        return self.d[o:self.d.index(0, o)].decode('latin1')

    def modinfo(self):
        """Module info lives at p_paddr of the first segment (file offset) for a PRX."""
        for i, n in enumerate(self.names):
            if n == '.rodata.sceModuleInfo':
                return self.sh[i][4]
        return self.ph[0][3] & 0x7fffffff

    def modinfo_va(self):
        return self.sh[self.names.index('.rodata.sceModuleInfo')][3]

    def imports(self):
        o = self.modinfo()
        attr, ver, name, gp, ent, ent_end, stub, stub_end = struct.unpack_from('<HH28sIIIII', self.d, o)
        self.modname = name.split(b'\0')[0].decode('latin1')
        self.gp = gp; self.ent = (ent, ent_end)
        out = []
        va = stub
        while va < stub_end:
            o = self.off(va)
            nm, ver, fl, esz, vars_, funcs, nids, stubs = struct.unpack_from('<IHHBBHII', self.d, o)
            size = esz * 4 or 0x14
            out.append(dict(name=self.cstr(nm) if nm else '', funcs=funcs, vars=vars_,
                            nids=[self.u32(nids + 4 * i) for i in range(funcs)],
                            stub=stubs, flags=fl))
            va += size
        return out

    def exports(self):
        out = []
        va, end = self.ent
        while va < end:
            o = self.off(va)
            nm, ver, fl, esz, vars_, funcs, tbl = struct.unpack_from('<IHHBBHI', self.d, o)
            size = esz * 4 or 0x10
            out.append(dict(name=self.cstr(nm) if nm else '(system)', funcs=funcs, vars=vars_, table=tbl))
            va += size
        return out

if __name__ == '__main__':
    e = Elf(sys.argv[1])
    print('type %#x machine %#x entry %#x flags %#x' % (e.type, e.machine, e.entry, e.flags))
    for p in e.ph:
        print('ph type=%#x off=%#x va=%#x pa=%#x fsz=%#x msz=%#x fl=%#x al=%#x' % p)
    for n, s in zip(e.names, e.sh):
        if s[5]:
            print('sh %-24s type=%#x addr=%#x off=%#x size=%#x' % (n, s[1], s[3], s[4], s[5]))
    imps = e.imports()
    print('module', e.modname, 'gp %#x' % e.gp, 'exports', e.exports())
    print('imports: %d libs, %d functions' % (len(imps), sum(i['funcs'] for i in imps)))
    for i in imps:
        print('%-28s funcs=%-4d vars=%d stub=%#x' % (i['name'], i['funcs'], i['vars'], i['stub']))
