#!/usr/bin/env python3
"""PS1 disc image reader (AntStation Toolkit, PS1 layer): ISO 9660 on a raw CD image.

    psxdisc.py ls IMAGE.bin [DIR]            list a directory (default the root)
    psxdisc.py boot IMAGE.bin                the boot program SYSTEM.CNF names
    psxdisc.py extract IMAGE.bin NAME OUT    copy one file out (NAME as on the disc, e.g. ACE3.BIN)

Takes 2352-byte raw sectors (a .bin as its .cue says MODE2/2352 or MODE1/2352) or 2048-byte user-data images
(.iso). For MODE2 the user data of a Form 1 sector starts at byte 24, for MODE1 at 16. Only data files are read
(XA/STR streams are Form 2 sectors: the runtime's CD-ROM reads those itself). Our own code; ISO 9660 as in ECMA-119.
"""
import os, struct, sys


class Disc:
    def __init__(self, path):
        self.f = open(path, 'rb')
        size = os.path.getsize(path)
        self.raw = size % 2352 == 0 and size % 2048 != 0 or self._looks_raw()
        self.ss = 2352 if self.raw else 2048
        if self.raw:
            self.f.seek(16 * 2352 + 15)
            mode = self.f.read(1)[0]
            self.off = 24 if mode == 2 else 16
        else:
            self.off = 0
        pvd = self.sector(16)
        assert pvd[1:6] == b'CD001', 'no ISO 9660 volume descriptor at sector 16'
        self.root = self._entry(pvd, 156)

    def _looks_raw(self):
        self.f.seek(0)
        return self.f.read(12) == b'\x00' + b'\xff' * 10 + b'\x00'

    def sector(self, lsn):
        self.f.seek(lsn * self.ss + self.off)
        return self.f.read(2048)

    def read(self, lsn, size):
        out = bytearray()
        while len(out) < size:
            out += self.sector(lsn)
            lsn += 1
        return bytes(out[:size])

    @staticmethod
    def _entry(b, o):
        n = b[o]
        lsn, size = struct.unpack_from('<I', b, o + 2)[0], struct.unpack_from('<I', b, o + 10)[0]
        flags, nl = b[o + 25], b[o + 32]
        name = b[o + 33:o + 33 + nl].decode('latin-1')
        return {'len': n, 'lsn': lsn, 'size': size, 'dir': bool(flags & 2), 'name': name}

    def listdir(self, d):
        data = self.read(d['lsn'], d['size'])
        out, o = [], 0
        while o < len(data):
            n = data[o]
            if n == 0:
                o = (o // 2048 + 1) * 2048
                continue
            e = self._entry(data, o)
            if e['name'] not in ('\x00', '\x01'):
                e['name'] = e['name'].split(';')[0]
                out.append(e)
            o += n
        return out

    def find(self, path):
        d = self.root
        for part in [p for p in path.replace('\\', '/').split('/') if p]:
            for e in self.listdir(d):
                if e['name'].upper() == part.upper():
                    d = e
                    break
            else:
                return None
        return d

    def file(self, path):
        e = self.find(path)
        if e is None or e['dir']:
            raise SystemExit('not on the disc: %s' % path)
        return self.read(e['lsn'], e['size'])

    def boot(self):
        cnf = self.file('SYSTEM.CNF').decode('latin-1')
        for line in cnf.splitlines():
            k, _, v = line.partition('=')
            if k.strip().upper() == 'BOOT':
                v = v.strip()
                v = v.split(':', 1)[1] if ':' in v else v
                return v.lstrip('\\/').split(';')[0]
        return None


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    cmd, img = sys.argv[1], sys.argv[2]
    d = Disc(img)
    if cmd == 'ls':
        e = d.find(sys.argv[3]) if len(sys.argv) > 3 else d.root
        for x in d.listdir(e):
            print('%-24s %10d  lsn %7d%s' % (x['name'], x['size'], x['lsn'], '  <dir>' if x['dir'] else ''))
    elif cmd == 'boot':
        print(d.boot())
    elif cmd == 'extract':
        data = d.file(sys.argv[3])
        os.makedirs(os.path.dirname(os.path.abspath(sys.argv[4])), exist_ok=True)
        with open(sys.argv[4], 'wb') as f:
            f.write(data)
        print('%s: %d bytes' % (sys.argv[3], len(data)))
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
