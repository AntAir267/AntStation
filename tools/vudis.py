#!/usr/bin/env python3
"""AntStation: VU micro-code disassembler (VU0/VU1), from the documented opcode tables.

    vudis.py PROGRAM.bin [START [END]]     a raw image (e.g. from `vuc.py ELF --dump DIR`), byte addresses

Prints one line per pair: address, upper | lower (or the I-register constant), with the E/M/D/T bits.
"""
import struct, sys

BC = 'xyzw'
UP = {0x1c: 'MULq', 0x1d: 'MAXi', 0x1e: 'MULi', 0x1f: 'MINIi', 0x20: 'ADDq', 0x21: 'MADDq', 0x22: 'ADDi',
      0x23: 'MADDi', 0x24: 'SUBq', 0x25: 'MSUBq', 0x26: 'SUBi', 0x27: 'MSUBi', 0x28: 'ADD', 0x29: 'MADD',
      0x2a: 'MUL', 0x2b: 'MAX', 0x2c: 'SUB', 0x2d: 'MSUB', 0x2e: 'OPMSUB', 0x2f: 'MINI'}
UPBC = ['ADD', 'SUB', 'MADD', 'MSUB', 'MAX', 'MINI', 'MUL']
SP = {0x10: 'ITOF0', 0x11: 'ITOF4', 0x12: 'ITOF12', 0x13: 'ITOF15', 0x14: 'FTOI0', 0x15: 'FTOI4', 0x16: 'FTOI12',
      0x17: 'FTOI15', 0x1c: 'MULAq', 0x1d: 'ABS', 0x1e: 'MULAi', 0x1f: 'CLIP', 0x20: 'ADDAq', 0x21: 'MADDAq',
      0x22: 'ADDAi', 0x23: 'MADDAi', 0x24: 'SUBAq', 0x25: 'MSUBAq', 0x26: 'SUBAi', 0x27: 'MSUBAi', 0x28: 'ADDA',
      0x29: 'MADDA', 0x2a: 'MULA', 0x2c: 'SUBA', 0x2d: 'MSUBA', 0x2e: 'OPMULA', 0x2f: 'NOP'}
SPBC = {0: 'ADDA', 1: 'SUBA', 2: 'MADDA', 3: 'MSUBA', 6: 'MULA'}
LO = {0x00: 'LQ', 0x01: 'SQ', 0x04: 'ILW', 0x05: 'ISW', 0x08: 'IADDIU', 0x09: 'ISUBIU', 0x10: 'FCEQ', 0x11: 'FCSET',
      0x12: 'FCAND', 0x13: 'FCOR', 0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND', 0x17: 'FSOR', 0x18: 'FMEQ',
      0x1a: 'FMAND', 0x1b: 'FMOR', 0x1c: 'FCGET', 0x20: 'B', 0x21: 'BAL', 0x24: 'JR', 0x25: 'JALR', 0x28: 'IBEQ',
      0x29: 'IBNE', 0x2c: 'IBLTZ', 0x2d: 'IBGTZ', 0x2e: 'IBLEZ', 0x2f: 'IBGEZ'}
LOSP = {0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD', 0x38: 'DIV', 0x39: 'SQRT',
        0x3a: 'RSQRT', 0x3b: 'WAITQ', 0x3c: 'MTIR', 0x3d: 'MFIR', 0x3e: 'ILWR', 0x3f: 'ISWR', 0x40: 'RNEXT',
        0x41: 'RGET', 0x42: 'RINIT', 0x43: 'RXOR', 0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP', 0x6c: 'XGKICK',
        0x70: 'ESADD', 0x71: 'ERSADD', 0x72: 'ELENG', 0x73: 'ERLENG', 0x74: 'EATANxy', 0x75: 'EATANxz', 0x76: 'ESUM',
        0x78: 'ESQRT', 0x79: 'ERSQRT', 0x7a: 'ERCPR', 0x7b: 'WAITP', 0x7c: 'ESIN', 0x7d: 'EATAN', 0x7e: 'EEXP'}


def dm(d):
    return ''.join(c for i, c in enumerate('xyzw') if d & (8 >> i))


def upper(w):
    dest, ft, fs, fd, f = (w >> 21) & 15, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    d = dm(dest)
    if f < 0x3c:
        if f < 0x1c:
            return '%s%s.%s vf%02d, vf%02d, vf%02d%s' % (UPBC[f >> 2], BC[f & 3], d, fd, fs, ft, BC[f & 3])
        n = UP.get(f, '?up%02x' % f)
        if n in ('MULq', 'ADDq', 'MADDq', 'SUBq', 'MSUBq'):
            return '%s.%s vf%02d, vf%02d, Q' % (n, d, fd, fs)
        if n.endswith('i'):
            return '%s.%s vf%02d, vf%02d, I' % (n, d, fd, fs)
        return '%s.%s vf%02d, vf%02d, vf%02d' % (n, d, fd, fs, ft)
    ix = ((w >> 6) & 31) * 4 + (w & 3)
    if ix < 0x10 or 0x18 <= ix < 0x1c:
        return '%s%s.%s ACC, vf%02d, vf%02d%s' % (SPBC[ix >> 2], BC[ix & 3], d, fs, ft, BC[ix & 3])
    n = SP.get(ix, '?sp%02x' % ix)
    if n == 'NOP':
        return 'NOP'
    if n == 'CLIP':
        return 'CLIPw.xyz vf%02d, vf%02dw' % (fs, ft)
    if n.startswith(('ITOF', 'FTOI')) or n == 'ABS':
        return '%s.%s vf%02d, vf%02d' % (n, d, ft, fs)
    if n.endswith('q'):
        return '%s.%s ACC, vf%02d, Q' % (n, d, fs)
    if n.endswith('i'):
        return '%s.%s ACC, vf%02d, I' % (n, d, fs)
    return '%s.%s ACC, vf%02d, vf%02d' % (n, d, fs, ft)


def lower(w, pc):
    op = w >> 25
    dest, ft, fs = (w >> 21) & 15, (w >> 16) & 31, (w >> 11) & 31
    it, is_ = ft & 15, fs & 15
    d = dm(dest)
    imm11 = w & 0x7ff
    s11 = imm11 - 0x800 if imm11 & 0x400 else imm11
    tgt = (pc + 8 + s11 * 8) & 0x3fff
    if op == 0x40:
        if (w & 0x3c) == 0x3c:
            ix = ((w >> 6) & 31) * 4 + (w & 3)
            n = LOSP.get(ix, '?ls%02x' % ix)
            fsf, ftf = BC[(w >> 21) & 3], BC[(w >> 23) & 3]
            if n in ('MOVE', 'MR32'):
                return '%s.%s vf%02d, vf%02d' % (n, d, ft, fs)
            if n in ('LQI', 'LQD'):
                return '%s.%s vf%02d, (vi%02d%s)' % (n, d, ft, is_, '++' if n == 'LQI' else '--')
            if n in ('SQI', 'SQD'):
                return '%s.%s vf%02d, (vi%02d%s)' % (n, d, fs, it, '++' if n == 'SQI' else '--')
            if n in ('DIV', 'RSQRT'):
                return '%s Q, vf%02d%s, vf%02d%s' % (n, fs, fsf, ft, ftf)
            if n == 'SQRT':
                return 'SQRT Q, vf%02d%s' % (ft, ftf)
            if n in ('WAITQ', 'WAITP'):
                return n
            if n == 'MTIR':
                return 'MTIR vi%02d, vf%02d%s' % (it, fs, fsf)
            if n == 'MFIR':
                return 'MFIR.%s vf%02d, vi%02d' % (d, ft, is_)
            if n in ('ILWR', 'ISWR'):
                return '%s.%s vi%02d, (vi%02d)' % (n, d, it, is_)
            if n in ('XTOP', 'XITOP'):
                return '%s vi%02d' % (n, it)
            if n == 'XGKICK':
                return 'XGKICK vi%02d' % is_
            if n == 'MFP':
                return 'MFP.%s vf%02d, P' % (d, ft)
            if n.startswith('E'):
                return '%s P, vf%02d%s' % (n, fs, fsf if n in ('ESQRT', 'ERSQRT', 'ERCPR', 'ESIN', 'EATAN', 'EEXP') else '')
            return '%s vf%02d, vf%02d' % (n, ft, fs)
        f = w & 0x3f
        idd = (w >> 6) & 31
        names = {0x30: 'IADD', 0x31: 'ISUB', 0x32: 'IADDI', 0x34: 'IAND', 0x35: 'IOR'}
        n = names.get(f, '?l%02x' % f)
        if n == 'IADDI':
            im = (w >> 6) & 31
            im = im - 32 if im & 16 else im
            return 'IADDI vi%02d, vi%02d, %d' % (it, is_, im)
        return '%s vi%02d, vi%02d, vi%02d' % (n, idd & 15, is_, it)
    n = LO.get(op, '?op%02x' % op)
    if n in ('LQ', 'SQ'):
        return '%s.%s vf%02d, %d(vi%02d)' % (n, d, ft if n == 'LQ' else fs, s11, is_ if n == 'LQ' else it)
    if n in ('ILW', 'ISW'):
        return '%s.%s vi%02d, %d(vi%02d)' % (n, d, it, s11, is_)
    if n in ('IADDIU', 'ISUBIU'):
        return '%s vi%02d, vi%02d, 0x%x' % (n, it, is_, ((w >> 10) & 0x7800) | imm11)
    if n in ('FCEQ', 'FCAND', 'FCOR', 'FCSET'):
        return '%s vi01, 0x%06x' % (n, w & 0xffffff)
    if n in ('FSEQ', 'FSAND', 'FSOR', 'FSSET'):
        return '%s vi%02d, 0x%03x' % (n, it, ((w >> 10) & 0x800) | imm11)
    if n in ('FMEQ', 'FMAND', 'FMOR'):
        return '%s vi%02d, vi%02d' % (n, it, is_)
    if n == 'FCGET':
        return 'FCGET vi%02d' % it
    if n in ('B', 'BAL'):
        return '%s %svi%02d -> %04x' % (n, '' if n == 'B' else 'vi%02d, ' % it, 0, tgt) if n == 'BAL' else 'B -> %04x' % tgt
    if n in ('JR', 'JALR'):
        return '%s vi%02d' % (n, is_) if n == 'JR' else 'JALR vi%02d, vi%02d' % (it, is_)
    if n in ('IBEQ', 'IBNE'):
        return '%s vi%02d, vi%02d -> %04x' % (n, it, is_, tgt)
    return '%s vi%02d -> %04x' % (n, is_, tgt)


def main():
    d = open(sys.argv[1], 'rb').read()
    start = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0
    end = int(sys.argv[3], 0) if len(sys.argv) > 3 else len(d)
    for pc in range(start & ~7, min(end, len(d)), 8):
        lo, hi = struct.unpack_from('<II', d, pc)
        bits = ''.join(c for b, c in ((31, 'I'), (30, 'E'), (29, 'M'), (28, 'D'), (27, 'T')) if hi >> b & 1)
        lw = 'I=%08x (%g)' % (lo, struct.unpack('<f', struct.pack('<I', lo))[0]) if hi >> 31 & 1 else lower(lo, pc)
        print('%04x %-3s %-40s | %s' % (pc, bits, upper(hi & 0x07ffffff), lw))


if __name__ == '__main__':
    main()
