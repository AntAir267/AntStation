#!/usr/bin/env python3
"""Writes the toy program erx_test translates (python2/DESIGN.md stage 4), all our own bytes, no game code:

  main.elf  an executable at 0x100000: main() puts 5 in a0 and calls the liberx import stub of library "mod"
            entry 0 (break / addiu zero, zero, 0 until linked), stores the result at 0x180000; host() (exported
            as library "host" entry 0) returns a0 + 0x100.
  mod.erx   a relocatable module (placed at 0x207f80 by the build, so its data pointer's low half is 0x8000 and
            the HI16 half must round): modA(a0) loads a pointer to modB through a HI16/LO16 pair, calls it with jalr
            (modB calls modC through a relocated jal: modC returns a0 * 2), then calls host() through its own
            import stub. Relocations: R_MIPS_32 (the pointer, the export entry, the import record's fields),
            R_MIPS_26 (jal modC, jal stub), R_MIPS_HI16 + R_MIPS_LO16, and a lone R_MIPS_LO16 first.
  So main's result is host(modC(5)) = 5 * 2 + 0x100 = 0x10a.

    erx_make.py OUTDIR
"""
import os, struct, sys

def I(op, rs, rt, imm): return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff)
def R(f, rs, rt, rd, sa=0): return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | f
def J(op, t): return (op << 26) | ((t >> 2) & 0x3ffffff)
ZERO, V0, V1, A0, T0, T1, T2, SP, RA = 0, 2, 3, 4, 8, 9, 10, 29, 31
NOP = 0
def addiu(rt, rs, v): return I(9, rs, rt, v)
def lui(rt, v): return I(0xf, 0, rt, v)
def lw(rt, off, base): return I(0x23, base, rt, off)
def sw(rt, off, base): return I(0x2b, base, rt, off)
def jr(rs): return R(8, rs, 0, 0)
def jalr(rs): return R(9, rs, 0, RA)
def sll(rd, rt, sa): return R(0, 0, rt, rd, sa)
def move(rd, rs): return R(0x21, rs, 0, rd)
STUB = [0x0000004D, 0x24000000]          # liberx import stub, entry 0

def words(ws): return b''.join(struct.pack('<I', w) for w in ws)

def shstrtab(names):
    tab, offs = b'\0', {}
    for n in names:
        offs[n] = len(tab)
        tab += n.encode() + b'\0'
    return tab, offs

def elf(etype, entry, sections, phdrs=()):
    """sections: [(name, type, flags, addr, data, link, info, entsize)]; data placed after the headers."""
    names = [s[0] for s in sections] + ['.shstrtab']
    tab, offs = shstrtab(names)
    body, placed = b'', []
    start = 52 + 32 * len(phdrs)
    for s in sections:
        while (start + len(body)) % 16:
            body += b'\0'
        placed.append(start + len(body))
        body += s[4] if s[1] != 8 else b''
    tab_off = start + len(body)
    body += tab
    while (start + len(body)) % 4:
        body += b'\0'
    shoff = start + len(body)
    sh = [b'\0' * 40]
    for s, off in zip(sections, placed):
        name, typ, flags, addr, data, link, info, ent = s
        sh.append(struct.pack('<10I', offs[name], typ, flags, addr, off, len(data), link, info, 4, ent))
    sh.append(struct.pack('<10I', offs['.shstrtab'], 3, 0, 0, tab_off, len(tab), 0, 0, 1, 0))
    ph = b''.join(struct.pack('<8I', 1, placed[k], va, va, fsz, msz, 7, 16) for k, va, fsz, msz in phdrs)
    hdr = b'\x7fELF\x01\x01\x01' + b'\0' * 9 + struct.pack('<HHIIIIIHHHHHH', etype, 8, 1, entry, 52 if phdrs else 0, shoff,
                                                        0x20924001, 52, 32, len(phdrs), 40, len(sh), len(sh) - 1)
    return hdr + ph + body + b''.join(sh)

def export_table(name_at, entries):
    return b'eRxLiB\x00A' + b'\0' * 8 + struct.pack('<II', name_at, 0x0101) + b'\0' * 8 + words(entries + [0xffffffff])

def import_record(name_at, s0, s1):
    return b'ErXsTuB\x00' + b'\0' * 8 + struct.pack('<4I', name_at, 0x0101, s0, s1)

def main_elf():
    B = 0x100000
    main = [addiu(SP, SP, -16), sw(RA, 0, SP), addiu(A0, ZERO, 5), J(3, B + 0x80), NOP,
            lui(T0, 0x18), sw(V0, 0, T0), lw(RA, 0, SP), jr(RA), addiu(SP, SP, 16)]
    host = [jr(RA), addiu(V0, A0, 0x100)]
    text = bytearray(0x100)
    text[0:len(main) * 4] = words(main)
    text[0x40:0x40 + 8] = words(host)
    text[0x80:0x88] = words(STUB)
    data = bytearray(0x100)
    data[0x00:0x00 + 36] = export_table(B + 0x180, [B + 0x40])
    data[0x40:0x60] = import_record(B + 0x188, B + 0x80, B + 0x88)
    data[0x80:0x85] = b'host\0'
    data[0x88:0x8c] = b'mod\0'
    img = bytes(text) + bytes(data)
    return elf(2, B, [('.text', 1, 6, B, bytes(text), 0, 0, 0), ('.data', 1, 3, B + 0x100, bytes(data), 0, 0, 0)],
               phdrs=[(0, B, len(img), len(img))]), img

def mod_erx():
    rel_text, rel_data = [], []
    code = [0] * 0x20
    def at(o, ws):
        for k, w in enumerate(ws):
            code[o // 4 + k] = w
    # modA (0x00)
    at(0x00, [addiu(SP, SP, -16), sw(RA, 0, SP), lui(T0, 0), lw(T1, 0x80, T0), jalr(T1), NOP,
              move(A0, V0), J(3, 0x60), NOP, lw(RA, 0, SP), jr(RA), addiu(SP, SP, 16)])
    rel_text += [(0x08, 5), (0x0c, 6), (0x1c, 4)]
    # modB (0x40): jal modC
    at(0x40, [addiu(SP, SP, -16), sw(RA, 0, SP), J(3, 0x70), NOP, lw(RA, 0, SP), jr(RA), addiu(SP, SP, 16)])
    rel_text += [(0x48, 4)]
    at(0x60, STUB)
    # modC (0x70): a lone LO16 first (its result unused), then a0 * 2
    at(0x70, [addiu(V1, ZERO, 0x10), jr(RA), sll(V0, A0, 1)])
    rel_text = [(0x70, 6)] + rel_text
    text = words(code)
    data = bytearray(0x80)
    struct.pack_into('<I', data, 0x00, 0x40)                     # PTR = modB
    data[0x10:0x10 + 40] = export_table(0x70 + 0x80, [0x00])     # name at 0xf0, entry modA
    data[0x40:0x60] = import_record(0x78 + 0x80, 0x60, 0x68)     # name at 0xf8, stub 0x60..0x68
    data[0x70:0x74] = b'mod\0'
    data[0x78:0x7d] = b'host\0'
    rel_data = [(0x80, 2), (0x90 + 16, 2), (0x90 + 32, 2), (0xc0 + 16, 2), (0xc0 + 24, 2), (0xc0 + 28, 2)]
    rel = lambda rs: b''.join(struct.pack('<II', o, t) for o, t in rs)
    secs = [('.text', 1, 6, 0x00, text, 0, 0, 0), ('.data', 1, 3, 0x80, bytes(data), 0, 0, 0),
            ('.rel.text', 9, 0, 0, rel(rel_text), 0, 1, 8), ('.rel.data', 9, 0, 0, rel(rel_data), 0, 2, 8)]
    return elf(0xff91, 0x00, secs)

if __name__ == '__main__':
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    e, img = main_elf()
    open(os.path.join(out, 'main.elf'), 'wb').write(e)
    open(os.path.join(out, 'mod.erx'), 'wb').write(mod_erx())
    print('wrote', out)
