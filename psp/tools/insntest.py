#!/usr/bin/env python3
"""Instruction check against PPSSPP's interpreter.

    insntest.py EBOOT.elf OUTDIR

Takes each distinct instruction form the game uses and writes:
  OUTDIR/test.elf   a PSP program that runs them all and writes every register to ms0:/insn.bin
  OUTDIR/native.c   the same tests through this project's translator
Then compare.py diffs the two result files. Tests that would overwrite k1 are skipped: k1 is the
test's base register.
"""
import hashlib, os, random, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mipsc
from pspelf import Elf

TEXT, DATA, BUF = 0x08804000, 0x08f00000, 0x09000000
BUFSIZE = 0x20000
NSTATES = 16
REC_WORDS = 128 + 32 + 32 + 4           # vfpu, fpu, gpr, hi lo fcr31 vcc
PER_WRITE = 256


def collect(path):
    im = mipsc.Image(path, TEXT)
    tr = mipsc.Trans(im, set(), set(), {})
    seen, per_class = [], {}
    uniq = set()
    for a in range(im.text[0], im.text[1], 4):
        w = im.w(a)
        if w in uniq or w == 0:
            continue
        uniq.add(w)
        if tr.kind(w) != 'none':
            continue
        op = w >> 26
        if op in (0x10, 0x1c, 0x2f, 0x33, 0x30, 0x38):         # cop0, special2, cache, pref, ll, sc
            continue
        if op == 0 and w & 63 in (0xc, 0xd, 0xf):              # syscall, break, sync
            continue
        if w >> 24 in (0xdc, 0xdd, 0xde) or op == 0x3f:        # prefixes alone, vnop/vsync/vflush
            continue
        if op == 0x34 and w >> 24 == 0xd0 and (w >> 21) & 3 == 1 and (w >> 16) & 31 <= 3:  # vrnd
            continue
        is_vfpu = op in (0x12, 0x18, 0x19, 0x1b, 0x34, 0x37, 0x3c, 0x32, 0x35, 0x36, 0x3a, 0x3d, 0x3e)
        if not is_vfpu:
            # integer and FPU forms: a sample of each is plenty
            key = (op, w & 63 if op in (0, 0x1f, 0x11) else 0, (w >> 21) & 31 if op == 0x11 else 0)
            per_class[key] = per_class.get(key, 0) + 1
            if per_class[key] > 40:
                continue
        # destination must not be k1
        rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        if (0x20 <= op <= 0x2e or op in (0x31, 0x39, 0x32, 0x35, 0x36, 0x3a, 0x3d, 0x3e)) and rs == 0:
            continue
        dest = None
        if op == 0: dest = rd
        elif op in (8, 9, 0xa, 0xb, 0xc, 0xd, 0xe, 0xf, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26): dest = rt
        elif op == 0x1f: dest = rt if w & 63 in (0, 4) else rd
        elif op == 0x11 and rs in (0, 2): dest = rt
        elif op == 0x12 and rs == 3: dest = rt
        if dest == 27:
            continue
        # writes to vfpu control other than VCC would change later prefixes
        if op == 0x12 and rs == 7 and (w & 0x80) and (w & 15) != 3:
            continue
        seen.append(w)
    return im, tr, seen


def make_states():
    r = random.Random(0x4d43)
    fl = lambda f: struct.unpack('<I', struct.pack('<f', f))[0]
    states = []
    for i in range(NSTATES):
        v = []
        for k in range(128):
            kind = r.randrange(12)
            if kind < 6: x = fl(r.uniform(-2, 2))
            elif kind < 8: x = fl(r.uniform(-1, 1))
            elif kind == 8: x = fl(r.uniform(-30000, 30000))
            elif kind == 9: x = r.getrandbits(32) & 0x3fffffff           # integers for vi2f and friends
            elif kind == 10: x = fl(r.choice([0.0, 1.0, -1.0, 0.5, 2.0]))
            else: x = r.getrandbits(32) | 0x3f000000 & 0x7fffffff
            v.append(x)
        f = [fl(r.uniform(-1000, 1000)) if r.random() < .8 else r.getrandbits(31) for _ in range(32)]
        if i & 1:   # pointers, for instructions that touch memory
            g = [BUF + BUFSIZE // 2 + (r.randrange(-0x1000, 0x1000) & ~15) for _ in range(32)]
        else:       # any values, for arithmetic
            g = [r.getrandbits(32) if r.random() < .7 else r.randrange(-64, 64) & 0xffffffff for _ in range(32)]
        g[0] = 0
        hi, lo = r.getrandbits(32), r.getrandbits(32)
        fcr = (r.getrandbits(1) << 23) | 0x0e00
        vcc = r.getrandbits(6)
        states.append((v, f, g, hi, lo, fcr, vcc))
    return states


def nid(name):
    return struct.unpack('<I', hashlib.sha1(name.encode()).digest()[:4])[0]


# ---- a very small assembler
def R(f, rs=0, rt=0, rd=0, sa=0): return rs << 21 | rt << 16 | rd << 11 | sa << 6 | f
def I(op, rs, rt, imm): return op << 26 | rs << 21 | rt << 16 | (imm & 0xffff)
def J(t): return 3 << 26 | ((t >> 2) & 0x3ffffff)
def lui(rt, v): return I(0xf, 0, rt, v >> 16)
def ori(rt, rs, v): return I(0xd, rs, rt, v & 0xffff)
def lw(rt, rs, o): return I(0x23, rs, rt, o)
def sw(rt, rs, o): return I(0x2b, rs, rt, o)
def lwc1(ft, rs, o): return I(0x31, rs, ft, o)
def swc1(ft, rs, o): return I(0x39, rs, ft, o)
def lvq(mc, rs, o): return 0x36 << 26 | rs << 21 | (mc & 31) << 16 | (o & 0xfffc) | (mc >> 5)
def svq(mc, rs, o): return 0x3e << 26 | rs << 21 | (mc & 31) << 16 | (o & 0xfffc) | (mc >> 5)
JR_RA = R(8, rs=31)
K1 = 27

# state layout in DATA, offsets from k1 (k1 = DATA + 0x4000)
OFF_V, OFF_F, OFF_G, OFF_HILO = -0x4000, -0x4000 + 512, -0x4000 + 640, -0x4000 + 768     # state 0's slots
STATE_SIZE = 1024
OUT_V, OUT_F, OUT_G, OUT_HI, OUT_LO, OUT_FCR, OUT_VCC = 0x2000, 0x2200, 0x2280, 0x2300, 0x2304, 0x2308, 0x230c


def main():
    elf, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    im, tr, tests = collect(elf)
    states = make_states()
    state_of = []
    for i, w in enumerate(tests):
        op = w >> 26
        mem = 0x20 <= op <= 0x2e or op in (0x31, 0x39, 0x32, 0x35, 0x36, 0x3a, 0x3d, 0x3e)
        s = (i * 2) % NSTATES
        state_of.append(s + 1 if mem else s)
    print(len(tests), 'tests')

    # data blob
    data = bytearray(0x10000)
    for i, (v, f, g, hi, lo, fcr, vcc) in enumerate(states):
        o = i * STATE_SIZE
        struct.pack_into('<128I', data, o, *v)
        struct.pack_into('<32I', data, o + 512, *f)
        struct.pack_into('<32I', data, o + 640, *g)
        struct.pack_into('<4I', data, o + 768, hi, lo, fcr, vcc)
    path = b'ms0:/insn.bin\0'
    PATH_OFF, FD_OFF, PTR_OFF, COUNT_OFF, STUBNAME = 0x8000, 0x8100, 0x8104, 0x8108, 0x8200
    data[PATH_OFF:PATH_OFF + len(path)] = path
    # module info and imports live in the data segment
    MOD = 0x9000
    libs = [(b'IoFileMgrForUser', ['sceIoOpen', 'sceIoWrite', 'sceIoClose']), (b'LoadExecForUser', ['sceKernelExitGame'])]
    # text: stubs first, then the routines, then the tests
    code = []
    def here(): return TEXT + len(code) * 4
    code += [0, 0]             # room so the first address is not the module start
    stub_addr = {}
    STUB_TOP = here()
    for name, fns in libs:
        for f in fns:
            stub_addr[f] = here()
            code += [JR_RA, 0]
    # load_state: at holds the state's address
    load_state = here()
    for m in range(8):
        for c_ in range(4):
            code.append(lvq(m * 4 + c_, 1, (m * 4 + c_) * 16 - (m * 4 + c_) * 16 + _vorder(m, c_)))
    for i in range(32):
        code.append(lwc1(i, 1, 512 + i * 4))
    code.append(lw(2, 1, 768)); code.append(R(0x11, rs=2))        # hi
    code.append(lw(2, 1, 772)); code.append(R(0x13, rs=2))        # lo
    code.append(lw(2, 1, 776)); code.append(0x11 << 26 | 6 << 21 | 2 << 16 | 31 << 11)      # ctc1
    code.append(lw(2, 1, 780)); code.append(0x12 << 26 | 7 << 21 | 2 << 16 | 0x83)          # mtvc vcc
    for i in range(32):
        if i in (0, 1, 27, 31):
            continue
        code.append(lw(i, 1, 640 + i * 4))
    code += [JR_RA, 0]
    # save: everything except at, ra, which the caller stored
    save = here()
    for i in range(32):
        if i not in (0, 1, 27, 31):
            code.append(sw(i, K1, OUT_G + i * 4))
    for m in range(8):
        for c_ in range(4):
            code.append(svq(m * 4 + c_, K1, OUT_V + (m * 4 + c_) * 16))
    for i in range(32):
        code.append(swc1(i, K1, OUT_F + i * 4))
    code.append(R(0x10, rd=2)); code.append(sw(2, K1, OUT_HI))    # mfhi
    code.append(R(0x12, rd=2)); code.append(sw(2, K1, OUT_LO))    # mflo
    code.append(0x11 << 26 | 2 << 21 | 2 << 16 | 31 << 11); code.append(sw(2, K1, OUT_FCR))  # cfc1
    code.append(0x12 << 26 | 3 << 21 | 2 << 16 | 0x83); code.append(sw(2, K1, OUT_VCC))      # mfvc
    # one write per test
    code.append(lw(4, K1, FD_OFF - 0x4000))
    code.append(9 << 26 | K1 << 21 | 5 << 16 | OUT_V)            # addiu a1, k1, OUT_V
    code.append(ori(6, 0, REC_WORDS * 4))
    code.append(sw(31, K1, 0x3004))
    code.append(J(stub_addr['sceIoWrite']))
    code.append(0)
    code.append(lw(31, K1, 0x3004))
    code += [JR_RA, 0]
    # main
    entry = here()
    code += [lui(K1, DATA + 0x4000), ori(K1, K1, (DATA + 0x4000) & 0xffff)]
    # open with create and truncate
    code += [lui(4, DATA + PATH_OFF), ori(4, 4, (DATA + PATH_OFF) & 0xffff), ori(5, 0, 0x602), ori(6, 0, 0o777)]
    code += [J(stub_addr['sceIoOpen']), 0, sw(2, K1, FD_OFF - 0x4000)]
    native = []
    for i, w in enumerate(tests):
        s = state_of[i]
        addr = DATA + s * STATE_SIZE
        code += [lui(1, addr), J(load_state), ori(1, 1, addr & 0xffff)]
        # at and ra last. v0 was used by load_state's tail? it reloads v0 itself
        code += [lw(31, K1, -0x4000 + s * STATE_SIZE + 640 + 31 * 4), lw(1, K1, -0x4000 + s * STATE_SIZE + 640 + 4)]
        code.append(w)
        code.append(0)
        code += [sw(1, K1, OUT_G + 4), sw(31, K1, OUT_G + 31 * 4), J(save), 0]
    code += [lw(4, K1, FD_OFF - 0x4000), J(stub_addr['sceIoClose']), 0]
    code += [J(stub_addr['sceKernelExitGame']), 0]
    spin = here()
    code += [2 << 26 | ((spin >> 2) & 0x3ffffff), 0]

    # ---- write the ELF: one RX text segment, one RW data segment, one buffer segment
    pat = random.Random(77)
    buf = bytes(pat.getrandbits(8) for _ in range(BUFSIZE))
    # imports
    mo = MOD
    nids_off = mo + 0x200
    names_off = mo + 0x400
    stubs_off = mo + 0x100
    ent = bytearray()
    so, no, ni = stubs_off, names_off, nids_off
    k = 0
    for name, fns in libs:
        data[no:no + len(name) + 1] = name + b'\0'
        for j, f in enumerate(fns):
            struct.pack_into('<I', data, ni + j * 4, nid(f))
        struct.pack_into('<IHHBBHII', data, so, DATA + no, 0x4001 if False else 0x0011, 0x4001, 5, 0, len(fns), DATA + ni, stub_addr[fns[0]])
        so += 20; no += len(name) + 1; ni += len(fns) * 4
    # module info: attr, version, name, gp, ent, entend, stub, stubend
    struct.pack_into('<HH28sIIIII', data, mo, 0, 0x0101, b'insntest', DATA + 0x7ff0, DATA + mo + 0x80, DATA + mo + 0x80,
                     DATA + stubs_off, DATA + so)
    text = b''.join(struct.pack('<I', w & 0xffffffff) for w in code)
    shnames = b'\0.text\0.rodata.sceModuleInfo\0.shstrtab\0'
    phoff = 52
    off_text = 0x1000
    off_data = (off_text + len(text) + 0xfff) & ~0xfff
    off_buf = off_data + len(data)
    off_str = off_buf + len(buf)
    shoff = (off_str + len(shnames) + 3) & ~3
    eh = b'\x7fELF\x01\x01\x01' + bytes(9)
    eh += struct.pack('<HHIIIIIHHHHHH', 2, 8, 1, entry, phoff, shoff, 0x10a23001, 52, 32, 3, 40, 4, 3)
    ph = struct.pack('<8I', 1, off_text, TEXT, TEXT, len(text), len(text), 5, 16)
    ph += struct.pack('<8I', 1, off_data, DATA, DATA, len(data), len(data), 6, 16)
    ph += struct.pack('<8I', 1, off_buf, BUF, BUF, len(buf), len(buf), 6, 16)
    sh = bytes(40)
    sh += struct.pack('<10I', 1, 1, 6, TEXT, off_text, len(text), 0, 0, 16, 0)
    sh += struct.pack('<10I', 7, 1, 2, DATA + mo, off_data + mo, 52, 0, 0, 4, 0)
    sh += struct.pack('<10I', 29, 3, 0, 0, off_str, len(shnames), 0, 0, 1, 0)
    blob = bytearray(shoff + len(sh))
    blob[0:len(eh)] = eh
    blob[phoff:phoff + len(ph)] = ph
    blob[off_text:off_text + len(text)] = text
    blob[off_data:off_data + len(data)] = data
    blob[off_buf:off_buf + len(buf)] = buf
    blob[off_str:off_str + len(shnames)] = shnames
    blob[shoff:shoff + len(sh)] = sh
    open(os.path.join(out, 'test.elf'), 'wb').write(blob)
    open(os.path.join(out, 'data.bin'), 'wb').write(data)
    open(os.path.join(out, 'buf.bin'), 'wb').write(buf)

    # ---- the native side
    tr.prefixes = lambda a: {}
    with open(os.path.join(out, 'native.c'), 'w') as f:
        f.write('#include "cpu.h"\n#define hle_unused\n')
        f.write('const u32 NTESTS = %d;\n' % len(tests))
        f.write('const u32 test_words[] = {%s};\n' % ','.join('0x%08x' % w for w in tests))
        f.write('const unsigned char test_state[] = {%s};\n' % ','.join(str(s) for s in state_of))
        for i, w in enumerate(tests):
            f.write('static void t%d(CPU *c) { %s }\n' % (i, tr.simple(0x08900000, w)))
        f.write('typedef void (*tf)(CPU *);\nconst tf test_fn[] = {%s};\n' % ','.join('t%d' % i for i in range(len(tests))))
    print('unimplemented in translator:', dict(tr.unimpl))


def _vorder(m, c_):
    return (m * 4 + c_) * 16


if __name__ == '__main__':
    main()
