#!/usr/bin/env python3
"""PS1 instruction check: build the test program (AntStation Toolkit, PS1 layer).

    insncheck.py build OUTDIR [--exe PROGRAM] [--per-form N]

Writes OUTDIR/test.bin (a raw code image at 0x80010000: one small function per case), OUTDIR/entries.txt, and
OUTDIR/cases.h (the case table and the image as a C array for ps1/tests/insn_check.c), then translates test.bin
with psxc.py into OUTDIR/gen. ps1/tests/insn_check.c runs every case from many register states through the
translated code and through the oracle (the IOP core's R3000 interpreter, runtime/iopcore.c, with the R3000's
load delay added around it in ps1/tests/insn_oracle.c) and compares every register, HI/LO, COP0, the GTE
registers and a 4 KB memory buffer.

Cases:
- every MIPS I form, the COP0 moves and rfe, the GTE moves, loads/stores and a command (synthetic encodings:
  register choices including r0, equal registers, edge immediates, every alignment);
- with --exe, every distinct non-branch instruction word the program's reached code uses, up to N per mnemonic
  (default 12), as the game encodes it (registers as in the game; memory operands rebased onto the buffer);
- load-delay sequences: each delayed load (lb..lwr, mfc0, mfc2, cfc2) followed by each kind of instruction that
  notices the delay (reads it, overwrites it, loads it again, lwl/lwr merges, a branch reading it), and a third
  instruction that shows which value ended up in the register;
- control flow: every branch taken and not taken, links, jal/jalr, a jump table, a branch into a delay slot, a
  load in a branch delay slot, a tail call, a fall into the next function, a jump into the middle of another
  function, a jr through guest_fn, a backward loop (IRQ_CHECK).
Our own code (Unlicense).
"""
import os, random, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import psxc

BASE = 0x80010000
SENT = 0x80001000          # every case ends with j SENT; the oracle stops there, the translated side returns
BUF = 0x80100000           # 4 KB buffer the memory operands use (ps1/tests/insn_check.h)

# flags for the harness (insn_check.h)
F_MEM, F_EQ, F_ALIGN4, F_ALIGN2, F_ANY = 1, 2, 4, 8, 16


def R_(f, rs=0, rt=0, rd=0, sa=0): return (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | f
def I_(op, rs, rt, imm): return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff)
def J_(op, t): return (op << 26) | ((t >> 2) & 0x3ffffff)
def C0(sub, rt, rd): return (0x10 << 26) | (sub << 21) | (rt << 16) | (rd << 11)
def C2(sub, rt, rd): return (0x12 << 26) | (sub << 21) | (rt << 16) | (rd << 11)


NOP = 0
A0, A1, A2, A3, T0, T1, T2, T9, V0, V1, S0, S1, S2, AT, RA = 4, 5, 6, 7, 8, 9, 10, 25, 2, 3, 16, 17, 18, 1, 31
LOADOPS = {'lb': 0x20, 'lh': 0x21, 'lwl': 0x22, 'lw': 0x23, 'lbu': 0x24, 'lhu': 0x25, 'lwr': 0x26}
STOREOPS = {'sb': 0x28, 'sh': 0x29, 'swl': 0x2a, 'sw': 0x2b, 'swr': 0x2e}
ALIGN = {0x20: F_ANY, 0x24: F_ANY, 0x28: F_ANY, 0x21: F_ALIGN2, 0x25: F_ALIGN2, 0x29: F_ALIGN2,
         0x23: F_ALIGN4, 0x2b: F_ALIGN4, 0x22: F_ANY, 0x26: F_ANY, 0x2a: F_ANY, 0x2e: F_ANY, 0x32: F_ALIGN4, 0x3a: F_ALIGN4}


class Builder:
    def __init__(self):
        self.words = []
        self.cases = []          # (entry, name, flags, base register, immediate, eq a, eq b)
        self.entries = []
        self.data_fix = []

    @property
    def here(self): return BASE + 4 * len(self.words)

    def func(self, name, body, flags=0, base=0, imm=0, end=True, entry=True, eq=(0, 0)):
        a = self.here
        self.words += body
        if end:
            self.words += [J_(2, SENT), NOP]
        if entry:
            self.entries.append(a)
        if name:
            self.cases.append((a, name, flags, base, imm, eq[0], eq[1]))
        return a

    def mem_case(self, name, w):
        op, rs = w >> 26, (w >> 21) & 31
        self.func(name, [w, NOP], F_MEM | ALIGN[op], rs, psxc.s16(w & 0xffff))


def synthetic(b, rnd):
    regsets = [(V0, A0, A1), (A0, A0, A1), (V0, A1, A1), (0, A0, A1), (V0, 0, A1), (V0, A0, 0), (RA, S0, T9), (T0, T0, T0)]
    for nm, f in (('sll', 0), ('srl', 2), ('sra', 3)):
        for rd, _, rt in regsets[:6]:
            for sa in (0, 1, 15, 31):
                b.func('%s r%d,r%d,%d' % (nm, rd, rt, sa), [R_(f, 0, rt, rd, sa), NOP])
    for nm, f in (('sllv', 4), ('srlv', 6), ('srav', 7), ('add', 0x20), ('addu', 0x21), ('sub', 0x22), ('subu', 0x23),
                  ('and', 0x24), ('or', 0x25), ('xor', 0x26), ('nor', 0x27), ('slt', 0x2a), ('sltu', 0x2b)):
        for rd, rs, rt in regsets:
            b.func('%s r%d,r%d,r%d' % (nm, rd, rs, rt), [R_(f, rs, rt, rd), NOP])
            b.func('%s r%d,r%d,r%d eq' % (nm, rd, rs, rt), [R_(f, rs, rt, rd), NOP], F_EQ, eq=(rs, rt))
    for nm, f in (('mult', 0x18), ('multu', 0x19), ('div', 0x1a), ('divu', 0x1b)):
        for rs, rt in ((A0, A1), (A0, A0), (0, A1), (A0, 0), (S0, T9)):
            b.func('%s r%d,r%d' % (nm, rs, rt), [R_(f, rs, rt), NOP])
            b.func('%s r%d,r%d eq' % (nm, rs, rt), [R_(f, rs, rt), NOP], F_EQ, eq=(rs, rt))
    for nm, w in (('mfhi', R_(0x10, rd=V0)), ('mflo', R_(0x12, rd=V0)), ('mthi', R_(0x11, rs=A0)), ('mtlo', R_(0x13, rs=A0)),
                  ('mfhi r0', R_(0x10, rd=0)), ('mult+mflo+mfhi', None)):
        if w is None:
            b.func(nm, [R_(0x18, A0, A1), R_(0x12, rd=V0), R_(0x10, rd=V1), NOP])
        else:
            b.func(nm, [w, NOP])
    imms = [0, 1, 0x7fff, 0x8000, 0xffff, 0x1234, 0xfffe]
    for nm, op in (('addi', 8), ('addiu', 9), ('slti', 0xa), ('sltiu', 0xb), ('andi', 0xc), ('ori', 0xd), ('xori', 0xe), ('lui', 0xf)):
        for rt, rs in ((V0, A0), (A0, A0), (0, A0), (V0, 0)):
            for imm in imms + [rnd.getrandbits(16)]:
                b.func("%s r%d,r%d,%#x" % (nm, rt, rs, imm), [I_(op, 0 if op == 0xf else rs, rt, imm), NOP])
    for nm, op in list(LOADOPS.items()) + list(STOREOPS.items()):
        for rt, rs in ((V0, A0), (A0, A0), (0, A0), (S0, SPR := 29)):
            for imm in (0, 4, 0xfffc, 0x7f0, 0xf810, 1, 3):
                b.mem_case('%s r%d,%d(r%d)' % (nm, rt, psxc.s16(imm), rs), I_(op, rs, rt, imm))
    # COP0
    for r in (12, 13, 14, 15, 3, 7):
        b.func('mfc0 v0,$%d' % r, [C0(0, V0, r), NOP])
    for r in (12, 13, 14, 3, 7):
        b.func('mtc0 a0,$%d' % r, [C0(4, A0, r), NOP])
    b.func('rfe', [(0x10 << 26) | (0x10 << 21) | 0x10, NOP])
    # GTE moves, loads, stores, a command
    for r in range(32):
        b.func('mfc2 v0,$%d' % r, [C2(0, V0, r), NOP])
        b.func('cfc2 v0,$%d' % r, [C2(2, V0, r), NOP])
        b.func('mtc2 a0,$%d' % r, [C2(4, A0, r), NOP])
        b.func('ctc2 a0,$%d' % r, [C2(6, A0, r), NOP])
        b.mem_case('lwc2 $%d,8(a1)' % r, I_(0x32, A1, r, 8))
        b.mem_case('swc2 $%d,-8(a1)' % r, I_(0x3a, A1, r, 0xfff8))
    for cmd in (0x0180001, 0x0280030, 0x0400012):
        b.func('cop2 %#x' % cmd, [(0x12 << 26) | (1 << 25) | cmd, NOP])


def load_delay(b):
    """Each delayed load L into T (= t0), then F, then X = addu s2, t0, zero (what t0 holds after F), then nop."""
    T = T0
    loads = [('lw', I_(0x23, A0, T, 0)), ('lb', I_(0x20, A0, T, 1)), ('lbu', I_(0x24, A0, T, 2)), ('lh', I_(0x21, A0, T, 2)),
             ('lhu', I_(0x25, A0, T, 6)), ('lwl', I_(0x22, A0, T, 5)), ('lwr', I_(0x26, A0, T, 6)),
             ('mfc0', C0(0, T, 12)), ('mfc2', C2(0, T, 9)), ('cfc2', C2(2, T, 3))]
    follow = [('addu v0,t0,a1', R_(0x21, T, A1, V0)), ('addu v0,a1,t0', R_(0x21, A1, T, V0)), ('sw t0,8(a0)', I_(0x2b, A0, T, 8)),
              ('addiu t0,a1,1 (overwrites)', I_(9, A1, T, 1)), ('addiu t0,t0,1 (reads+overwrites)', I_(9, T, T, 1)),
              ('lw t0,12(a0) (double load)', I_(0x23, A0, T, 12)), ('lwl t0,11(a0) (merge)', I_(0x22, A0, T, 11)),
              ('lwr t0,9(a0) (merge)', I_(0x26, A0, T, 9)), ('lw v0,0(t0) (base)', None), ('mtc2 t0,$0', C2(4, T, 0)),
              ('mult t0,a1', R_(0x18, T, A1)), ('srl v0,t0,3', R_(2, 0, T, V0, 3)), ('mfc2 t0,$1 (second delayed)', C2(0, T, 1)),
              ('addu t0,t0,t0', R_(0x21, T, T, T))]
    X = R_(0x21, T, 0, S2)
    for ln, lw in loads:
        for fn, fw in follow:
            if fw is None:
                continue            # a base register loaded from memory: would point anywhere
            b.func('delay %s; %s' % (ln, fn), [lw, fw, X, NOP], F_MEM | F_ALIGN4, A0, 0)
        # three loads in a row into the same register, then use
        b.func('delay %s; lwl; lwr; use' % ln, [lw, I_(0x22, A0, T, 7), I_(0x26, A0, T, 4), X, NOP], F_MEM | F_ALIGN4, A0, 0)
        b.func('delay %s; lw; use' % ln, [lw, I_(0x23, A0, T, 16), R_(0x21, T, A1, V0), X, NOP], F_MEM | F_ALIGN4, A0, 0)
    # a branch reading the loaded register (the condition sees the old value; the delay slot sees the new one)
    for bn, bw in (('beq t0,a1', I_(4, T, A1, 3)), ('bne t0,zero', I_(5, T, 0, 3)), ('bgez t0', I_(1, T, 1, 3)),
                   ('bltz t0', I_(1, T, 0, 3)), ('blez t0', I_(6, T, 0, 3)), ('bgtz t0', I_(7, T, 0, 3))):
        for ln, lw in loads[:2] + loads[7:9]:
            body = [lw, bw, R_(0x21, T, 0, S0), I_(9, V0, V0, 1), I_(9, V1, V1, 1), NOP, I_(9, A3, A3, 1)]
            b.func('delay %s; %s; slot reads it' % (ln, bn), body, F_MEM | F_ALIGN4, A0, 0)
    # the loaded register is the jal's target? (jalr reads it): handled by the translator's commit; checked with a
    # register that points at a helper (see control_flow)


def control_flow(b):
    helper = b.func(None, [I_(9, V0, V0, 7), R_(8, RA), I_(9, V1, V1, 3)], end=False)
    tailee = b.func(None, [I_(9, V0, V0, 5)])
    for nm, w, flags in (('beq a0,a1', I_(4, A0, A1, 3), F_EQ), ('bne a0,a1', I_(5, A0, A1, 3), F_EQ), ('beq a0,a0', I_(4, A0, A0, 3), 0),
                         ('blez a0', I_(6, A0, 0, 3), F_EQ), ('bgtz a0', I_(7, A0, 0, 3), F_EQ), ('bltz a0', I_(1, A0, 0, 3), F_EQ),
                         ('bgez a0', I_(1, A0, 1, 3), F_EQ), ('bltz rt=2 (decodes as bltz)', I_(1, A0, 2, 3), F_EQ),
                         ('bgez rt=3 (decodes as bgez)', I_(1, A0, 3, 3), F_EQ), ('b (beq zero,zero)', I_(4, 0, 0, 3), 0),
                         ('bltz rt=0x12 (no link: bits 17-20 are not 1000)', I_(1, A0, 0x12, 3), F_EQ),
                         ('bgez rt=0x13 (no link)', I_(1, A0, 0x13, 3), F_EQ)):
        b.func(nm, [w, I_(9, V0, V0, 1), I_(9, V1, V1, 1), I_(9, A2, A2, 1), I_(9, A3, A3, 1)], flags, eq=(A0, A1))
    # bltzal/bgezal link whether taken or not; their target is a function (helper) and they return to after the slot
    for nm, rt in (('bltzal a0', 0x10), ('bgezal a0', 0x11)):
        a = b.here
        off = (helper - (a + 4)) >> 2
        b.func(nm, [I_(1, A0, rt, off), I_(9, A1, A1, 1), I_(9, A2, A2, 1)], F_EQ, eq=(A0, 0))
    a = b.here
    b.func('jal helper', [J_(3, helper), I_(9, A1, A1, 1), I_(9, A2, A2, 1)])
    b.func('jalr helper', [I_(0xf, 0, T9, helper >> 16), I_(0xd, T9, T9, helper & 0xffff), R_(9, T9, 0, RA), I_(9, A1, A1, 1), I_(9, A2, A2, 1)])
    b.func('jalr: target loaded just before (load delay)', [I_(0xf, 0, T9, helper >> 16), I_(0xd, T9, T9, helper & 0xffff),
                                                           I_(0x23, A0, T9, 0), R_(9, T9, 0, RA), NOP, I_(9, A2, A2, 1)],
           F_MEM | F_ALIGN4, A0, 0)
    b.func('j to a function (tail call)', [J_(2, tailee), I_(9, A1, A1, 1)], end=False)
    b.func('jr through guest_fn', [I_(0xf, 0, T0, tailee >> 16), I_(0xd, T0, T0, tailee & 0xffff), R_(8, T0), I_(9, A1, A1, 1)], end=False)
    # fall into the next function
    b.func('fall into the next function', [I_(9, V0, V0, 11)], end=False)
    b.func(None, [I_(9, V1, V1, 13)])
    # a jump into the middle of another function (not an entry): the code is taken in as local
    mid_owner = b.here
    b.func(None, [I_(9, V0, V0, 17), I_(9, V1, V1, 19), I_(9, A2, A2, 23)])
    mid = mid_owner + 4
    b.func('j into the middle of another function', [J_(2, mid), I_(9, A1, A1, 1)], end=False)
    # branch into a delay slot (the AC3 pattern at 0x800a6330)
    b.func('branch into a delay slot', [I_(1, A0, 0, 3), NOP, I_(9, V0, V0, 1), I_(4, 0, 0, 3), I_(9, V1, A1, 24),
                                        R_(0x23, V1, A2, V1), I_(9, A3, A3, 2), I_(9, S0, S0, 3)], F_EQ, eq=(A0, 0))
    # a load in a branch delay slot (the branch's targets don't read it)
    b.func('load in a branch delay slot', [I_(5, A1, 0, 3), I_(0x23, A0, T0, 4), I_(9, V0, V0, 1), I_(9, V1, V1, 1),
                                           I_(9, A3, A3, 1), R_(0x21, T0, 0, S1), NOP], F_MEM | F_ALIGN4 | F_EQ, A0, 0, eq=(A1, 0))
    # backward loop: 5 rounds
    b.func('backward loop', [I_(9, 0, T0, 5), I_(9, V0, V0, 3), I_(9, T0, T0, 0xffff), I_(5, T0, 0, 0xfffd), NOP])
    # jump table: a0 & 3 picks one of 4 cases (a default path for nothing)
    a = b.here
    body = [I_(0xc, A0, A0, 3), I_(0xb, A0, AT, 4), I_(4, AT, 0, 0), R_(0, 0, A0, T0, 2),
            I_(0xf, 0, T1, 0), R_(0x21, T1, T0, T1), I_(0x23, T1, T0, 0), NOP, R_(8, T0), NOP]
    b.words += body
    b.entries.append(a)
    b.cases.append((a, 'jump table (switch)', 0, 0, 0, 0, 0))
    default = b.here
    b.words[(a - BASE) // 4 + 2] = I_(4, AT, 0, (default - (a + 12)) >> 2)
    b.words += [I_(9, 0, V0, 99), J_(2, SENT), NOP]
    cases = []
    for k in range(4):
        cases.append(b.here)
        b.words += [I_(9, 0, V0, 10 + k), I_(9, V1, V1, k), J_(2, SENT), NOP]
    tab = b.here
    b.words += cases
    hi, lo = (tab + 0x8000) >> 16, tab & 0xffff
    b.words[(a - BASE) // 4 + 4] = I_(0xf, 0, T1, hi)
    b.words[(a - BASE) // 4 + 6] = I_(0x23, T1, T0, lo)


def from_exe(b, path, per):
    """The program's own non-branch instruction words, up to `per` distinct ones per mnemonic."""
    im = psxc.Image(path)
    disc = psxc.Discovery(im, set()).run()
    by = {}
    for a in sorted(disc.code):
        w = im.w(a)
        if not w or psxc.kind(w) != 'none' or not psxc.supported(w):
            continue
        n = psxc.name(w, a)
        op, rs = w >> 26, (w >> 21) & 31
        if n in ('syscall', 'break'):
            continue
        if (op in psxc.LOADS or op in psxc.STORES or op in (0x32, 0x3a)) and rs == 0:
            continue                 # absolute addresses: hardware registers, not RAM
        by.setdefault(n, [])
        if w not in by[n]:
            by[n].append(w)
    total = 0
    for n in sorted(by):
        ws = by[n]
        pick = ws if len(ws) <= per else [ws[i * len(ws) // per] for i in range(per)]
        for w in pick:
            op = w >> 26
            label = 'game %s %08x' % (n, w)
            if op in psxc.LOADS or op in psxc.STORES or op in (0x32, 0x3a):
                b.mem_case(label, w)
            else:
                b.func(label, [w, NOP])
            total += 1
    return total, len(by)


def build(out, exe=None, per=12):
    os.makedirs(out, exist_ok=True)
    rnd = random.Random(1)
    b = Builder()
    synthetic(b, rnd)
    load_delay(b)
    control_flow(b)
    game = None
    if exe:
        game = from_exe(b, exe, per)
    img = b''.join(struct.pack('<I', w) for w in b.words)
    open(os.path.join(out, 'test.bin'), 'wb').write(img)
    with open(os.path.join(out, 'entries.txt'), 'w') as f:
        for e in b.entries:
            f.write('%08x\n' % e)
    with open(os.path.join(out, 'cases.h'), 'w') as f:
        f.write('/* generated by ps1/tools/insncheck.py%s: never commit */\n' % (' from ' + os.path.basename(exe) if exe else ''))
        f.write('#define TEST_BASE 0x%08xu\n#define TEST_SENT 0x%08xu\n#define TEST_WORDS %d\n' % (BASE, SENT, len(b.words)))
        f.write('static const u32 test_image[TEST_WORDS] = {\n')
        for i in range(0, len(b.words), 8):
            f.write(''.join('0x%08x,' % w for w in b.words[i:i + 8]) + '\n')
        f.write('};\n')
        f.write('static const TestCase test_cases[] = {\n')
        for a, n, fl, base, imm, ea, eb in b.cases:
            f.write('{0x%08x, "%s", %d, %d, %d, %d, %d},\n' % (a, n.replace('"', "'"), fl, base, imm, ea, eb))
        f.write('};\n')
    psxc.translate(os.path.join(out, 'test.bin'), os.path.join(out, 'gen'), None, BASE, os.path.join(out, 'entries.txt'), quiet=True)
    rep = open(os.path.join(out, 'gen', 'report.txt')).read()
    print('cases: %d, words: %d%s' % (len(b.cases), len(b.words),
                                      ', from %s: %d words over %d mnemonics' % (os.path.basename(exe), game[0], game[1]) if game else ''))
    print(''.join(l for l in rep.splitlines(True) if l.startswith(('functions', 'UNIMPL', 'load', 'delayed', 'jump', 'branches'))), end='')


def main():
    a = sys.argv[1:]
    if not a or a[0] != 'build' or len(a) < 2:
        raise SystemExit(__doc__)
    exe = a[a.index('--exe') + 1] if '--exe' in a else None
    per = int(a[a.index('--per-form') + 1]) if '--per-form' in a else 12
    build(a[1], exe, per)


if __name__ == '__main__':
    main()
