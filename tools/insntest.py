#!/usr/bin/env python3
"""Instruction check against PCSX2.

    insntest.py build GAME.ELF OUTDIR [--cases N] [--config DIR]
                                            write OUTDIR/insn.elf, OUTDIR/insn_gen.c, OUTDIR/cases.txt
                                            (DIR: the game's config/, for CODE_END)
    insntest.py compare OUTDIR OURS.txt PCSX2.txt

For every instruction the game uses (taken from the game's own encodings, with the register
fields patched), runs N cases with random inputs. Each case loads a fixed register set (a0-a2,
HI/LO, f1-f4/ACC, FCR31, SA, VU0 clip, vf1-vf5/ACC/Q, a 64-byte memory buffer), runs the
instruction and stores the same set. A print routine then writes all results as hex through the
EE serial port (0x1000f180). The same ELF runs in PCSX2 (which logs that port) and through
tools/eec.py + tests/insn_main.c (which prints it), so the two outputs compare line by line.
"""
import os, sys, struct, random, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rabbitizer as R
import eec

R.config.pseudos_enablePseudos = False
GAME = None    # the game's ELF (build's first argument)
BASE = 0x100000
IN_SZ, OUT_SZ = 256, 272
A0, A1, A2, T0, T1, T2, T3, T4, T5, T6, T7, T8, T9, SP, RA = 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 29, 31


def dis(w, a=0):
    i = R.Instruction(w, a, R.InstrCategory.R5900)
    n = i.getOpcodeName() if i.isValid() else None
    if n == 'c1' and (w >> 26) == 0x11 and (w >> 21) & 31 == 0x10 and w & 63 == 4:
        n = 'sqrt.s'          # rabbitizer's name for R5900 sqrt.s with fs != 0 (see eec.py)
    return n


# ------------------------------------------------------------------------- encoders
def Rt(rs, rt, rd, sa, f, op=0): return (op << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | f
def It(op, rs, rt, imm): return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff)
def lui(rt, v): return It(0xf, 0, rt, v >> 16)
def ori(rt, rs, v): return It(0xd, rs, rt, v)
def addiu(rt, rs, v): return It(9, rs, rt, v)
def la(rt, v): return [lui(rt, v & 0xffff0000), ori(rt, rt, v & 0xffff)]
def lq(rt, off, b): return It(0x1e, b, rt, off)
def sq(rt, off, b): return It(0x1f, b, rt, off)
def ld(rt, off, b): return It(0x37, b, rt, off)
def sd(rt, off, b): return It(0x3f, b, rt, off)
def lw(rt, off, b): return It(0x23, b, rt, off)
def sw(rt, off, b): return It(0x2b, b, rt, off)
def sb(rt, off, b): return It(0x28, b, rt, off)
def lwc1(ft, off, b): return It(0x31, b, ft, off)
def swc1(ft, off, b): return It(0x39, b, ft, off)
def lqc2(ft, off, b): return It(0x36, b, ft, off)
def sqc2(ft, off, b): return It(0x3e, b, ft, off)
def mthi(rs): return Rt(rs, 0, 0, 0, 0x11)
def mtlo(rs): return Rt(rs, 0, 0, 0, 0x13)
def mfhi(rd): return Rt(0, 0, rd, 0, 0x10)
def mflo(rd): return Rt(0, 0, rd, 0, 0x12)
def mthi1(rs): return Rt(rs, 0, 0, 0, 0x11, 0x1c)
def mtlo1(rs): return Rt(rs, 0, 0, 0, 0x13, 0x1c)
def mfhi1(rd): return Rt(0, 0, rd, 0, 0x10, 0x1c)
def mflo1(rd): return Rt(0, 0, rd, 0, 0x12, 0x1c)
def mtc1(rt, fs): return (0x11 << 26) | (4 << 21) | (rt << 16) | (fs << 11)
def cfc1(rt, fs): return (0x11 << 26) | (2 << 21) | (rt << 16) | (fs << 11)
def ctc1(rt, fs): return (0x11 << 26) | (6 << 21) | (rt << 16) | (fs << 11)
def fops(fd, fs, ft, f): return (0x11 << 26) | (0x10 << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f
def mtsab(rs, imm): return It(1, rs, 0x18, imm)
def mfsa(rd): return Rt(0, 0, rd, 0, 0x28)
def cfc2(rt, rd): return (0x12 << 26) | (2 << 21) | (rt << 16) | (rd << 11)
def ctc2(rt, rd): return (0x12 << 26) | (6 << 21) | (rt << 16) | (rd << 11)
def vsp1(dest, ft, fs, fd, f): return (0x12 << 26) | (1 << 25) | (dest << 21) | (ft << 16) | (fs << 11) | (fd << 6) | f
def vsp2(dest, ft, fs, opc): return (0x12 << 26) | (1 << 25) | (dest << 21) | (ft << 16) | (fs << 11) | ((opc >> 2) << 6) | 0x3c | (opc & 3)
def vdiv(fs, fsf, ft, ftf): return (0x12 << 26) | (1 << 25) | (ftf << 23) | (fsf << 21) | (ft << 16) | (fs << 11) | (0xe << 6) | 0x3c
def jal(t): return (3 << 26) | ((t >> 2) & 0x3ffffff)
def jr(rs): return Rt(rs, 0, 0, 0, 8)
def srlv(rd, rt, rs): return Rt(rs, rt, rd, 0, 6)
def andi(rt, rs, v): return It(0xc, rs, rt, v)
def sltiu(rt, rs, v): return It(0xb, rs, rt, v)
def bne(rs, rt, off): return It(5, rs, rt, off)
def bgez(rs, off): return It(1, rs, 1, off)
def syscall(): return 0xc
DI = 0x42000039
NOP = 0

# self-check of the frame encoders against rabbitizer
for w, want in [(fops(0, 4, 5, 0x18), 'adda.s'), (fops(6, 9, 9, 0x1c), 'madd.s'), (mtsab(T0, 0), 'mtsab'),
                (mfsa(T0), 'mfsa'), (cfc2(T0, 18), 'cfc2.ni'), (ctc2(T0, 18), 'ctc2.ni'),
                (vsp1(15, 9, 9, 6, 0x08), 'vmaddx'), (vsp1(15, 0, 9, 7, 0x20), 'vaddq'),
                (vsp2(15, 8, 4, 0x18), 'vmulax'), (vdiv(5, 0, 8, 0), 'vdiv'), (mthi1(T0), 'mthi1'),
                (mflo1(T0), 'mflo1'), (DI, 'di'), (mtc1(0, 5), 'mtc1'), (ctc1(T0, 31), 'ctc1')]:
    assert dis(w) == want, (hex(w), dis(w), want)


# ------------------------------------------------------------------------- what to test
SKIP = {'bc0f', 'bc0t', 'bc0fl', 'bc0tl', 'eret',   # COP0 condition = DMA state; eret = a return (eec.py)
        'syscall', 'break', 'cache', 'sync', 'sync.l', 'sync.p', 'mfc0', 'mtc0', 'ei', 'di', 'jr', 'jalr', 'j',
        'jal', 'cfc1', 'ctc1', 'ctc2.ni', 'ctc2.i', 'vnop', 'vwaitq', 'pref'}
BRANCH = {'beq': (4, 0), 'bne': (5, 0), 'blez': (6, 0), 'bgtz': (7, 0), 'beql': (0x14, 0), 'bnel': (0x15, 0),
          'blezl': (0x16, 0), 'bgtzl': (0x17, 0), 'bltz': (1, 0), 'bgez': (1, 1), 'bltzl': (1, 2), 'bgezl': (1, 3),
          'bc1f': (0x11, 0), 'bc1t': (0x11, 1), 'bc1fl': (0x11, 2), 'bc1tl': (0x11, 3)}
MEMSZ = {'lb': 1, 'lbu': 1, 'sb': 1, 'lh': 2, 'lhu': 2, 'sh': 2, 'lw': 4, 'lwu': 4, 'sw': 4, 'lwc1': 4, 'swc1': 4,
         'ld': 8, 'sd': 8, 'lq': 1, 'sq': 1, 'lqc2': 1, 'sqc2': 1, 'lwl': 1, 'lwr': 1, 'swl': 1, 'swr': 1,
         'ldl': 1, 'ldr': 1, 'sdl': 1, 'sdr': 1}
SHIFT_SA = {'sll', 'srl', 'sra', 'dsll', 'dsrl', 'dsra', 'dsll32', 'dsrl32', 'dsra32', 'psllh', 'psrlh', 'psrah',
            'psllw', 'psrlw', 'psraw'}


def game_samples():
    im = eec.Image(GAME, eec.CONFIG['code_end'])
    seen = {}
    for a in range(im.text[0], im.text[1], 4):
        w = im.w(a)
        n = dis(w, a)
        if n == 'c1' and (w >> 21) & 31 == 0x10 and w & 63 == 4:
            n = 'sqrt.s'      # rabbitizer's name for R5900 sqrt.s with fs != 0 (see eec.py)
        if n and n not in seen and w:
            seen[n] = w
    return seen


def first_valid(name, words):
    for w in words:
        if dis(w) == name:
            return w
    return words[0]


def patch(name, w, rnd):
    """The game's encoding with test registers and a random immediate/shift."""
    op = w >> 26
    if name in MEMSZ:
        sz = MEMSZ[name]
        off = rnd.randrange(-16, 41)
        off -= off % sz
        rt = 1 if name in ('lwc1', 'swc1', 'lqc2', 'sqc2') else A1
        return (w & 0xfc000000) | (T7 << 21) | (rt << 16) | (off & 0xffff)
    if op == 0x11:                                            # COP1
        if name in ('mfc1',): return (w & 0xffe00000) | (A2 << 16) | (1 << 11)
        if name in ('mtc1',): return (w & 0xffe00000) | (A1 << 16) | (3 << 11)
        return first_valid(name, [(w & ~0x1fffc0) | (ft << 16) | (1 << 11) | (fd << 6) for ft, fd in ((2, 3), (2, 0), (0, 3))])
    if op == 0x12:                                            # COP2
        if name.startswith('qmfc2'): return (w & ~0x1ff800) | (A2 << 16) | (1 << 11)
        if name.startswith('qmtc2'): return (w & ~0x1ff800) | (A1 << 16) | (3 << 11)
        if name.startswith('cfc2'): return (w & ~0x1ff800) | (A2 << 16) | (18 << 11)
        if (w & 0x3c) == 0x3c:                                # special2: ft, fs only
            if name in ('vmove', 'vmr32') or name.startswith(('vftoi', 'vitof', 'vabs')):
                return (w & ~0x1ff800) | (3 << 16) | (1 << 11)
            return first_valid(name, [(w & ~0x1ff800) | (ft << 16) | (fs << 11) for ft, fs in ((2, 1), (2, 0), (0, 1))])
        return first_valid(name, [(w & ~0x1fffc0) | (ft << 16) | (1 << 11) | (fd << 6) for ft, fd in ((2, 3), (2, 0), (0, 3))])
    if op in (0, 0x1c):                                       # SPECIAL, MMI
        sa = rnd.randrange(32) if name in SHIFT_SA else (w >> 6) & 31
        regs = ((A0, A1, A2), (0, A1, A2), (A0, A1, 0), (0, 0, A2), (A0, 0, 0), (A0, 0, A2))
        return first_valid(name, [(w & 0xfc00003f) | (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) for rs, rt, rd in regs])
    if name in ('mtsab', 'mtsah'):
        return (w & 0xffff0000 & ~(31 << 21)) | (A0 << 21) | rnd.randrange(16)
    if op == 0xf:
        return (w & 0xffe00000) | (A2 << 16) | rnd.randrange(0x10000)
    if 8 <= op <= 0xf or op in (0x18, 0x19):                  # immediate arithmetic
        return (w & 0xfc000000) | (A0 << 21) | (A2 << 16) | rnd.randrange(0x10000)
    raise ValueError(name)


def branch_word(name):
    op, kind = BRANCH[name]
    if op == 1: return It(1, A0, kind, 2)
    if op == 0x11: return (0x11 << 26) | (8 << 21) | (kind << 16) | 2
    return It(op, A0, A1 if op in (4, 5, 0x14, 0x15) else 0, 2)


FSPECIAL = [0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f7fffff, 0xff7fffff, 0x00000001, 0x7f800000,
            0x7fc00000, 0x7fffffff, 0x40490fdb, 0xc61c4000, 0x00800000, 0x34000000]


def rand_word(rnd, kind):
    if kind == 'f':
        if rnd.random() < 0.25:
            return rnd.choice(FSPECIAL)
        return struct.unpack('<I', struct.pack('<f', rnd.choice([1, -1]) * rnd.uniform(0, 1) * 10 ** rnd.randrange(-6, 8)))[0]
    r = rnd.random()
    if r < 0.2: return rnd.randrange(-6, 7) & 0xffffffff
    if r < 0.3: return rnd.choice([0x7fffffff, 0x80000000, 0xffffffff, 0x0000ffff, 0x00008000, 0x80000001])
    return rnd.getrandbits(32)


def gpr_value(rnd):
    lo = rand_word(rnd, 'i')
    r = rnd.random()
    if r < 0.6: lo64 = lo | (0xffffffff00000000 if lo & 0x80000000 else 0)     # a normal sign-extended value
    else: lo64 = lo | (rnd.getrandbits(32) << 32)
    return lo64 | (rnd.getrandbits(64) << 64)


def make_input(rnd, name):
    b = bytearray(IN_SZ)
    vals = [gpr_value(rnd) for _ in range(3)]
    if name in ('beq', 'bne', 'beql', 'bnel', 'movz', 'movn') and rnd.random() < 0.4:
        vals[1] = vals[0] if name.startswith('b') else vals[1] & ~0xffffffffffffffff
    if name in ('movz', 'movn') and rnd.random() < 0.4:
        vals[1] = 0
    for k, v in enumerate(vals):
        struct.pack_into('<QQ', b, k * 16, v & (2 ** 64 - 1), v >> 64)
    for k in range(4):
        struct.pack_into('<Q', b, 48 + k * 8, gpr_value(rnd) & (2 ** 64 - 1))
    intf = name in ('cvt.s.w',)
    for k in range(4):
        struct.pack_into('<I', b, 80 + k * 4, rand_word(rnd, 'i' if intf and k == 0 else 'f'))
    struct.pack_into('<IIII', b, 96, rnd.choice([0, 0x800000]), rnd.randrange(16), rnd.getrandbits(24), 0)
    for k in range(5 * 4):
        struct.pack_into('<I', b, 112 + k * 4, rand_word(rnd, 'i' if name.startswith('vitof') and k < 4 else 'f'))
    for k in range(64):
        b[192 + k] = rnd.getrandbits(8)
    return bytes(b)


def case_code(test_words, in_addr, out_addr, buf, const):
    c = []
    c += la(T8, in_addr) + la(T9, out_addr) + la(T3, const)
    c += [lq(A0, 0, T8), lq(A1, 16, T8), lq(A2, 32, T8)]
    c += [ld(T0, 48, T8), mthi(T0), ld(T0, 56, T8), mthi1(T0), ld(T0, 64, T8), mtlo(T0), ld(T0, 72, T8), mtlo1(T0)]
    c += [lwc1(1, 80, T8), lwc1(2, 84, T8), lwc1(3, 88, T8), lwc1(4, 92, T8), mtc1(0, 5), fops(0, 4, 5, 0x18)]
    c += [lw(T0, 96, T8), ctc1(T0, 31), lw(T0, 100, T8), mtsab(T0, 0), lw(T0, 104, T8), ctc2(T0, 18)]
    c += [lqc2(8, 0, T3), lqc2(9, 16, T3)]
    c += [lqc2(1, 112, T8), lqc2(2, 128, T8), lqc2(3, 144, T8), lqc2(4, 160, T8), lqc2(5, 176, T8)]
    c += [vsp2(15, 8, 4, 0x18), vdiv(5, 0, 8, 0)]                    # ACC = vf4 * 1, Q = vf5.x / 1
    c += la(T7, buf)
    for k in range(4):
        c += [lq(T0, 192 + 16 * k, T8), sq(T0, 16 * k, T7)]
    c += [addiu(T7, T7, 16), addiu(T4, 0, 0), addiu(T5, 0, 0)]
    c += test_words
    c += [sq(A0, 0, T9), sq(A1, 16, T9), sq(A2, 32, T9)]
    c += [mfhi(T0), sd(T0, 48, T9), mfhi1(T0), sd(T0, 56, T9), mflo(T0), sd(T0, 64, T9), mflo1(T0), sd(T0, 72, T9)]
    c += [swc1(1, 80, T9), swc1(2, 84, T9), swc1(3, 88, T9), mtc1(0, 9), fops(6, 9, 9, 0x1c), swc1(6, 92, T9)]
    c += [cfc1(T0, 31), sw(T0, 96, T9), mfsa(T0), sw(T0, 100, T9), sw(T4, 104, T9), sw(T5, 108, T9)]
    c += [sqc2(1, 112, T9), sqc2(2, 128, T9), sqc2(3, 144, T9)]
    c += [vsp1(15, 9, 9, 6, 0x08), sqc2(6, 160, T9), vsp1(15, 0, 9, 7, 0x20), sqc2(7, 176, T9)]
    c += [cfc2(T0, 18), sw(T0, 192, T9)]
    c += [addiu(T7, T7, -16)]
    for k in range(4):
        c += [lq(T0, 16 * k, T7), sq(T0, 208 + 16 * k, T9)]
    c += [jr(RA), NOP]
    return c


def print_routine():
    """a0 = start, a1 = end: each word as 8 hex digits, a newline after every 4 words."""
    c = la(T0, 0x1000f180)
    loop_w = len(c)
    c += [lw(T1, 0, A0), addiu(T2, 0, 28)]
    loop_n = len(c)
    c += [srlv(T3, T1, T2), andi(T3, T3, 15), sltiu(T4, T3, 10), bne(T4, 0, 2), addiu(T3, T3, 48), addiu(T3, T3, 39)]
    c += [sb(T3, 0, T0), addiu(T2, T2, -4)]
    c += [bgez(T2, (loop_n - (len(c) + 1)) & 0xffff), NOP]
    c += [addiu(A0, A0, 4), andi(T5, A0, 15), bne(T5, 0, 3), NOP, addiu(T3, 0, 10), sb(T3, 0, T0)]
    c += [bne(A0, A1, (loop_w - (len(c) + 1)) & 0xffff), NOP, jr(RA), NOP]
    return c


def build(outdir, ncases):
    rnd = random.Random(1234)
    samples = game_samples()
    names = sorted(n for n in samples if n not in SKIP and n not in BRANCH) + sorted(BRANCH)
    cases = []
    for n in names:
        for k in range(ncases):
            if n in BRANCH:
                tw = [branch_word(n), addiu(T4, 0, 1), addiu(T5, 0, 1)]
            else:
                w = patch(n, samples[n], rnd)
                assert dis(w) == n, (n, hex(samples[n]), hex(w), dis(w))
                tw = [w]
            cases.append((n, tw, make_input(rnd, n)))
    # layout: main, print routine, cases, then data
    main_len = 4 + 4 + 3 * len(cases) + 6 + 4 * 6 + 4
    pr = print_routine()
    case_lens = [len(case_code(tw, 0, 0, 0, 0)) for _, tw, _ in cases]
    code_words = main_len + len(pr) + sum(case_lens)
    data = (BASE + code_words * 4 + 0xff) & ~0xff
    const = data
    buf = const + 0x40
    in_base = buf + 0x80
    out_base = in_base + IN_SZ * len(cases)
    end = out_base + OUT_SZ * len(cases)
    pr_addr = BASE + main_len * 4
    case_addr, a = [], pr_addr + len(pr) * 4
    for L in case_lens:
        case_addr.append(a)
        a += L * 4
    main = [DI] + la(SP, 0x01f00000) + [NOP]
    main += la(T6, 0) + [NOP, NOP]
    for ca in case_addr:
        main += [jal(ca), NOP, NOP]
    main += la(A0, out_base) + la(A1, end) + [jal(pr_addr), NOP]
    for ch in b'END\n':
        main += la(T0, 0x1000f180) + [addiu(T1, 0, ch), sb(T1, 0, T0), NOP, NOP]
    main += [addiu(3, 0, 4), syscall(), NOP, NOP]
    assert len(main) == main_len, (len(main), main_len)
    code = main + pr
    for k, (_, tw, _) in enumerate(cases):
        code += case_code(tw, in_base + k * IN_SZ, out_base + k * OUT_SZ, buf, const)
    img = bytearray(end - BASE)
    for k, w in enumerate(code):
        struct.pack_into('<I', img, k * 4, w)
    struct.pack_into('<4f', img, const - BASE, 1.0, 1.0, 1.0, 1.0)
    for k, (_, _, inp) in enumerate(cases):
        img[in_base - BASE + k * IN_SZ: in_base - BASE + (k + 1) * IN_SZ] = inp
    os.makedirs(outdir, exist_ok=True)
    elf = bytearray(0x1000) + img
    struct.pack_into('<4sBBBB8xHHIIIIIHHHHHH', elf, 0, b'\x7fELF', 1, 1, 1, 0, 2, 8, 1, BASE, 0x34, 0, 0x20924000, 0x34, 0x20, 1, 0, 0, 0)
    struct.pack_into('<8I', elf, 0x34, 1, 0x1000, BASE, BASE, len(img), len(img), 7, 0x10)
    open(os.path.join(outdir, 'insn.elf'), 'wb').write(elf)
    open(os.path.join(outdir, 'inputs.bin'), 'wb').write(b''.join(inp for _, _, inp in cases))
    with open(os.path.join(outdir, 'cases.txt'), 'w') as f:
        for k, (n, tw, _) in enumerate(cases):
            f.write('%d %s %s\n' % (k, n, ' '.join('%08x' % w for w in tw)))
    # our side: translate the same ELF
    code_end = BASE + len(code) * 4
    im = eec.Image(os.path.join(outdir, 'insn.elf'), code_end=code_end)
    hard = {BASE} | {x for x in case_addr} | {pr_addr}
    tr = eec.Trans(im, hard, set(), {})
    ents = tr.entries
    with open(os.path.join(outdir, 'insn_gen.c'), 'w') as f:
        f.write('#include "ee.h"\n')
        f.write(''.join('void f_%08x(CPU *c);\n' % e for e in ents))
        for i, e in enumerate(ents):
            f.write(tr.function(e, ents[i + 1] if i + 1 < len(ents) else code_end) + '\n')
        f.write('const u32 guest_text_start = 0x%08x, guest_text_end = 0x%08x;\n' % (BASE, code_end))
        f.write('const guest_fn_t guest_table[1] = {0};\nvoid (*const insn_entry)(CPU *) = f_%08x;\n' % BASE)
    if tr.unimpl:
        print('UNIMPL in test translation:', dict(tr.unimpl))
    print('%d mnemonics, %d cases, code %d words, image %#x-%#x' % (len(names), len(cases), len(code), BASE, end))


FIELDS = [('a0', 0, 16), ('a1', 16, 16), ('a2', 32, 16), ('hi', 48, 8), ('hi1', 56, 8), ('lo', 64, 8), ('lo1', 72, 8),
          ('f1', 80, 4), ('f2', 84, 4), ('f3', 88, 4), ('facc', 92, 4), ('fcr31', 96, 4), ('sa', 100, 4),
          ('delay', 104, 4), ('fall', 108, 4), ('vf1', 112, 16), ('vf2', 128, 16), ('vf3', 144, 16),
          ('vacc', 160, 16), ('Q', 176, 16), ('clip', 192, 4), ('mem', 208, 64)]


def load_dump(path):
    """Hex lines (4 words each) after the last header, as bytes."""
    words = []
    for line in open(path, errors='replace'):
        line = line.strip()
        parts = line.split()
        if not parts:
            continue
        cand = parts[-1]
        if len(cand) == 32 and all(ch in '0123456789abcdef' for ch in cand):
            words += [int(cand[i:i + 8], 16) for i in range(0, 32, 8)]
    return struct.pack('<%dI' % len(words), *words)


def compare(outdir, ours, theirs):
    cases = [l.split() for l in open(os.path.join(outdir, 'cases.txt'))]
    a, b = load_dump(ours), load_dump(theirs)
    print('dump sizes ours %d pcsx2 %d (expected %d)' % (len(a), len(b), len(cases) * OUT_SZ))
    bad = collections.defaultdict(list)
    total = collections.Counter()
    for k, cs in enumerate(cases):
        n = cs[1]
        total[n] += 1
        x, y = a[k * OUT_SZ:(k + 1) * OUT_SZ], b[k * OUT_SZ:(k + 1) * OUT_SZ]
        if len(y) < OUT_SZ:
            break
        diffs = [f for f, o, s in FIELDS if x[o:o + s] != y[o:o + s]]
        if diffs:
            bad[n].append((k, diffs))
    for n in sorted(total):
        if bad[n]:
            fields = collections.Counter(f for _, ds in bad[n] for f in ds)
            print('%-10s %2d/%2d differ: %s  e.g. case %d' % (n, len(bad[n]), total[n], dict(fields), bad[n][0][0]))
    print('clean: %d of %d mnemonics' % (sum(1 for n in total if not bad[n]), len(total)))


def show(outdir, ours, theirs, k):
    cases = [l.split() for l in open(os.path.join(outdir, 'cases.txt'))]
    a, b = load_dump(ours), load_dump(theirs)
    elf = open(os.path.join(outdir, 'insn.elf'), 'rb').read()
    print('case', cases[k])
    inp = open(os.path.join(outdir, 'inputs.bin'), 'rb').read()[k * IN_SZ:(k + 1) * IN_SZ]
    IN = [('a0', 0, 16), ('a1', 16, 16), ('a2', 32, 16), ('f1-4', 80, 16), ('fcr/sa/clip', 96, 12), ('vf1', 112, 16), ('vf2', 128, 16), ('vf3', 144, 16), ('vacc', 160, 16), ('Qsrc', 176, 4)]
    print('   in: ' + '  '.join('%s=%s' % (f, ' '.join('%08x' % w for w in struct.unpack_from('<%dI' % (sz // 4), inp, o))) for f, o, sz in IN))
    x, y = a[k * OUT_SZ:(k + 1) * OUT_SZ], b[k * OUT_SZ:(k + 1) * OUT_SZ]
    for f, o, s in FIELDS:
        mark = '  ' if x[o:o + s] == y[o:o + s] else '!!'
        fmt = lambda b: ' '.join('%08x' % w for w in struct.unpack('<%dI' % (len(b) // 4), b))
        print('%s %-6s ours %s  pcsx2 %s' % (mark, f, fmt(x[o:o + s]), fmt(y[o:o + s])))


if __name__ == '__main__':
    if sys.argv[1] == 'build':
        n = int(sys.argv[sys.argv.index('--cases') + 1]) if '--cases' in sys.argv else 12
        if '--config' in sys.argv:
            eec.load_config(sys.argv[sys.argv.index('--config') + 1])
        GAME = sys.argv[2]
        build(sys.argv[3], n)
    elif sys.argv[1] == 'compare':
        compare(sys.argv[2], sys.argv[3], sys.argv[4])
    elif sys.argv[1] == 'show':
        show(sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5]))
