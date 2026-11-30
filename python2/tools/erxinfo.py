#!/usr/bin/env python3
"""Lists an EE program's or ERX module's liberx export tables and import records (tools/liberx.py has the layouts):
library names, versions, entry and stub counts. Reads names and numbers only.

    erxinfo.py FILE [FILE...]      an executable ELF at its own addresses; a relocatable (ERX) placed at 0
"""
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'))
import liberx


def load(path):
    d = open(path, 'rb').read()
    e = liberx.ElfFile(d)
    mem = liberx.Mem()
    if e.is_relocatable():
        m, entry, code = liberx.place_erx(d, 0)
        mem.add(0, m)
        return 'ERX (ELF type %#x), %#x bytes, entry %#x' % (e.type, len(m), entry), mem
    for typ, off, va, pa, fsz, msz, fl, al in e.ph:
        if typ == 1 and msz:
            mem.add(va, d[off:off + fsz] + b'\0' * (msz - fsz))
    return 'executable (ELF type %#x), entry %#x' % (e.type, e.entry), mem


def main():
    for path in sys.argv[1:]:
        what, mem = load(path)
        print('%s: %s' % (path, what))
        for name, lib in sorted(liberx.exports(mem).items()):
            print('  export %-14s v%d.%d  %3d entries  table at %08x' % (name, lib['version'] >> 8, lib['version'] & 0xff,
                                                                     len(lib['entries']), lib['at']))
        for rec in liberx.imports(mem):
            idx = ' '.join(str(i) for _, i in rec['stubs'] if i is not None)
            print('  import %-14s v%d.%d  %3d stubs (%s)  record at %08x' % (rec['name'], rec['version'] >> 8,
                                                                          rec['version'] & 0xff, len(rec['stubs']), idx, rec['at']))


if __name__ == '__main__':
    main()
