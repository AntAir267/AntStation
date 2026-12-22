#!/usr/bin/env python3
"""Function-level check against PPSSPP's interpreter; extends tools/insntest.py to whole leaf functions.

    fntest.py gen   EBOOT.elf OUT         pick leaf functions, write C (fn_*.c, fn_tab.*), states and memory
    fntest.py build OUT                   compile the native side (fn_native), -j4
    fntest.py probe OUT                   native only: which tests finish without faulting; writes OUT/probe.txt
    fntest.py elf   EBOOT.elf OUT [--only FILE] [--max-fns N]    PSP program for the safe tests
    fntest.py run   OUT [--secs N]        run it under the PPSSPP flatpak with an isolated config (OUT/pp)
    fntest.py native OUT                  the same tests natively, then tools/fn_compare.py compares
    fntest.py trace EBOOT.elf OUT2 LIST   lockstep build for tests that differ (lines: hexaddr state)
    fntest.py lockstep OUT2               after `run OUT2`: per instruction, OUT2/lockstep.txt
    fntest.py all EBOOT.elf OUT           every step above, reports in OUT/compare.txt and OUT/tr/classes.txt

Every test starts from a pristine image: data, bss and the state's scratch memory are restored before it,
and an MD5 of each is part of the result, so writes to globals can't leak into the next test.
"""
import glob, hashlib, os, random, re, shutil, struct, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mipsc
from insntest import R, I, J, lui, ori, lw, sw, lwc1, swc1, lvq, svq, JR_RA, nid

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BASE = 0x08804000
# Set from the program's own sections by layout() (these are MCLR's): DATA_START the page holding the start of .data, everything
# below it code and read-only data; DATA_END the end of bss, rounded up; BSS_START .sbss (or .bss); the scratch block right after.
DATA_START = 0x08bef000
DATA_END = 0x08cc4000
SCRATCH, SCRATCH_SIZE = 0x08cc4000, 0x20000
DRV_TEXT = 0x08d00000
DRV_DATA = 0x09000000
KBASE = DRV_DATA + 0x8000        # k1 throughout
STATES_AT = DRV_DATA + 0x10000
MASTER_DATA = 0x09100000          # NDATA copies of data + bss
MASTER_SCRATCH = 0x09400000
BSS_START = 0x08c2be84            # .sbss
NDATA = 3                         # 0 as loaded; 1, 2 with bss filled, since most globals are pointers and zero faults
MODINFO = DRV_DATA + 0x400
STATE_SIZE = 1024
FN_STATES = 10                   # states 0..9 for functions
PFX_STATES = 8                   # the rest for the prefix tests
NSTATES = FN_STATES + PFX_STATES
REC_WORDS = 4 + 196 + 8          # id + pad, registers (as insntest), md5 of scratch, md5 of data
# offsets from k1
REC = -0x4000
REC_G = REC + 16                 # registers; vfpu 0, fpu 512, gpr 640, hi lo fcr vcc 768
K_CONT, K_FD, K_SAVE_RA, K_SAVE_AT = 0x100, 0x104, 0x108, 0x10c
K_TAIL = 0x200
K_PATH, K_DONE = 0x300, 0x340
MAX_CYCLES = 3000000             # slower tests natively aren't run under the interpreter

V0, V1, A0, A1, A2, A3, AT, K1, RA = 2, 3, 4, 5, 6, 7, 1, 27, 31


def layout(elf):
    """The data, bss and scratch addresses from the program's sections, so any game's program works (MCLR's were fixed numbers)."""
    global DATA_START, DATA_END, SCRATCH, BSS_START
    im = mipsc.Image(elf, BASE)
    org = im.base if im.exec else 0
    sec = {n: (im.base + sh[3] - org, sh[5]) for sh, n in zip(im.e.sh, im.e.names) if sh[2] & 2}     # allocated sections
    DATA_START = sec['.data'][0] & ~0xfff
    DATA_END = (max(a + n for a, n in sec.values()) + 0xfff) & ~0xfff
    BSS_START = sec['.sbss'][0] if '.sbss' in sec else sec['.bss'][0]
    SCRATCH = DATA_END
    assert SCRATCH + SCRATCH_SIZE <= DRV_TEXT, 'the program reaches the test driver at %#x' % DRV_TEXT


def fl(f): return struct.unpack('<I', struct.pack('<f', f))[0]


# -------------------------------------------------------------------------------- function choice
def translator(elf):
    # the port's patches call into the runtime; what is under test here is the translation
    patched = set(mipsc.PATCH_ENTRY) | set(mipsc.PATCH_AFTER) | set(mipsc.PATCH_JUMP)
    mipsc.PATCH_ENTRY.clear(); mipsc.PATCH_AFTER.clear(); mipsc.PATCH_JUMP.clear()
    im = mipsc.Image(elf, BASE)
    tables, table_words = mipsc.jump_tables(im)
    hard, soft = mipsc.find_entries(im, table_words)
    tr = mipsc.Trans(im, hard, soft, tables)
    tr.entry_set = set(tr.entries)
    return im, tr, patched


def word_reason(tr, a, w):
    """Why an instruction rules a function out, or None."""
    k, op = tr.kind(w), w >> 26
    if k in ('call', 'jalr', 'bal'): return 'call'
    if k == 'jr' and (w >> 21) & 31 != 31: return 'jr via register'
    if op == 0 and w & 63 == 0xc: return 'syscall'
    if op == 0 and w & 63 == 0xd: return 'break'
    if op == 0x34 and w >> 24 == 0xd0 and (w >> 21) & 3 == 1 and (w >> 16) & 31 <= 3: return 'vrnd'
    if op == 0x12 and (w >> 21) & 31 in (3, 7) and w & 0x80 and w & 15 != 3: return 'vfpu control'
    if op == 0x34 and w >> 24 == 0xd0 and (w >> 21) & 3 == 2 and (w >> 16) & 31 in (16, 17): return 'vfpu control'
    if op in (0x10, 0x1c): return 'cop0 or special2'
    if op < 0x30 and op not in (0x11, 0x12, 0x18, 0x19, 0x1b) and ((w >> 21) & 31 == K1 or (w >> 16) & 31 == K1 or (op == 0 and (w >> 11) & 31 == K1)):
        return 'uses k1'
    return None


def pick(elf):
    im, tr, patched = translator(elf)
    ents = tr.entries
    bodies, reason, tails = {}, {}, {}
    for i, e in enumerate(ents):
        end = ents[i + 1] if i + 1 < len(ents) else im.text[1]
        seen, _ = tr.walk(e, end)
        why = None
        for a in sorted(seen):
            why = word_reason(tr, a, im.w(a))
            if why: break
        body = tr.function(e, end)
        if why is None:
            if 'UNIMPL' in body: why = 'unimplemented or branch in delay slot'
            elif 'FELL_OFF' in body: why = 'falls off'
            elif 'hle_' in body: why = 'import'
            elif 'guest_fn' in body: why = 'jr via register'
        bodies[e] = body
        if why:
            reason[e] = why
        else:
            tails[e] = {int(x, 16) for x in re.findall(r'\bf_([0-9a-f]{8})\(c\)', body)} - {e}
    # a tail jump keeps a function a leaf only if what it jumps to is one
    changed = True
    while changed:
        changed = False
        for e in list(tails):
            if any(t not in tails for t in tails[e]):
                reason[e] = 'tail jump to a non-leaf'
                del tails[e]
                changed = True
    return im, tr, sorted(tails), bodies, reason, patched


# -------------------------------------------------------------------------------- states and memory
def scratch_ptr(r, align=16):
    # in the middle half, so offsets either way from it stay in the buffer
    return SCRATCH + SCRATCH_SIZE // 4 + (r.randrange(SCRATCH_SIZE // 2) & -align)


def data_of_state(i):
    return {6: 1, 7: 1, 8: 2, 9: 1}.get(i, 0)


def data_fill(im, which):
    """Data and bss for a state. which 1: pointers into scratch and small numbers in bss, 2: mostly numbers."""
    m = bytearray((bytes(im.m) + bytes(DATA_END - BASE - len(im.m)))[DATA_START - BASE:DATA_END - BASE])
    if which:
        r = random.Random(0x4441 + which)
        for a in range(BSS_START, DATA_END, 4):
            x = r.random()
            if which == 1:
                v = scratch_ptr(r) if x < .55 else r.randrange(0, 32) if x < .8 else fl(r.uniform(-2, 2)) if x < .95 else 0
            else:
                v = fl(r.uniform(-100, 100)) if x < .4 else r.randrange(0, 256) if x < .8 else scratch_ptr(r)
            struct.pack_into('<I', m, a - DATA_START, v)
    return bytes(m)


def scratch_fill(i):
    r = random.Random(0x4632 + i)
    n = SCRATCH_SIZE // 4
    if i == 3:
        return bytes(SCRATCH_SIZE)
    out = []
    for k in range(n):
        x = r.random()
        if i in (0, 1, 5, 6, 9):      # a mix, like a struct: pointers, small ints, floats, zeros
            if x < .35: v = scratch_ptr(r, 16 if r.random() < .7 else 4)
            elif x < .6: v = r.randrange(0, 64)
            elif x < .85: v = fl(r.uniform(-2, 2))
            elif x < .95: v = 0
            else: v = r.getrandbits(32)
        elif i in (2, 8):             # numbers
            if x < .6: v = fl(r.uniform(-100, 100))
            elif x < .9: v = r.randrange(-16, 256) & 0xffffffff
            else: v = fl(r.choice([0.0, 1.0, -1.0, 0.5]))
        elif i in (4, 7):             # pointers only: chases always land somewhere
            v = scratch_ptr(r)
        else:                         # prefix states: not used by the instructions
            v = r.getrandbits(32)
        out.append(v)
    return struct.pack('<%dI' % n, *out)


def make_state(i, gp):
    r = random.Random(0x5354 + i)
    specials = [0.0, -0.0, 1.0, -1.0, 0.5, 2.0, float('inf'), float('-inf'), float('nan'), 1e-40, -1e-40, 1e30, -1e30, 3.0]
    v = []
    for k in range(128):
        if (i == 5 or i >= FN_STATES + 6) and r.random() < .3: v.append(fl(r.choice(specials)))
        elif r.random() < .1: v.append(fl(r.choice([0.0, 1.0, -1.0, 0.5, 2.0])))
        else: v.append(fl(r.uniform(-2, 2) if r.random() < .7 else r.uniform(-30000, 30000)))
    f = []
    for k in range(32):
        if i == 5 and r.random() < .3: f.append(fl(r.choice(specials)))
        else: f.append(fl(r.uniform(-1000, 1000) if r.random() < .8 else r.uniform(-1, 1)))
    small = lambda: r.randrange(0, 32)
    if i in (0, 3, 4, 6, 7):
        g = [scratch_ptr(r) if r.random() < .7 else small() for _ in range(32)]
        args = [scratch_ptr(r) for _ in range(4)]
    elif i == 1:
        g = [small() for _ in range(32)]
        args = [0, 1, 2, 3]
    elif i == 9:
        g = [small() for _ in range(32)]
        args = [small(), small(), scratch_ptr(r), small()]
    elif i in (2, 8):
        g = [small() if r.random() < .5 else scratch_ptr(r) for _ in range(32)]
        args = [scratch_ptr(r), 1, scratch_ptr(r), 16]
    elif i == 5:
        ext = [0, 1, 0xffffffff, 0x80000000, 0x7fffffff, 0xffff, 0x10000, 0xff]
        g = [r.choice(ext) if r.random() < .6 else r.getrandbits(32) for _ in range(32)]
        args = [scratch_ptr(r), scratch_ptr(r), 0xffffffff, 0]
    else:
        g = [r.getrandbits(32) for _ in range(32)]
        args = [g[4], g[5], g[6], g[7]]
    g[4:8] = args
    g[0] = 0
    g[26] = SCRATCH + SCRATCH_SIZE // 2 + 0x4000      # k0: a block, as at a thread's stack top
    g[28] = gp
    g[29] = SCRATCH + SCRATCH_SIZE // 2               # sp
    g[27] = 0; g[31] = 0
    hi, lo = r.getrandbits(32), r.getrandbits(32)
    fcr = (r.getrandbits(1) << 23) | 0x0e00
    vcc = r.getrandbits(6)
    master = MASTER_SCRATCH + i * SCRATCH_SIZE
    b = bytearray(STATE_SIZE)
    struct.pack_into('<128I', b, 0, *v)
    struct.pack_into('<32I', b, 512, *f)
    struct.pack_into('<32I', b, 640, *g)
    struct.pack_into('<6I', b, 768, hi, lo, fcr, vcc, master, MASTER_DATA + data_of_state(i) * (DATA_END - DATA_START))
    return bytes(b)


# -------------------------------------------------------------------------------- the driver's fixed part
LIBS = [(b'IoFileMgrForUser', ['sceIoOpen', 'sceIoWrite', 'sceIoClose']),
        (b'Kernel_Library', ['sceKernelMemcpy']),
        (b'UtilsForUser', ['sceKernelUtilsMd5Digest']),
        (b'LoadExecForUser', ['sceKernelExitGame'])]


def la(r, v): return [lui(r, v), ori(r, r, v)]


def driver_common():
    """Stubs and routines, at fixed addresses whatever the tests are: returns code, addresses."""
    code = [0, 0]
    def here(): return DRV_TEXT + len(code) * 4
    stub = {}
    for name, fns in LIBS:
        for f in fns:
            stub[f] = here()
            code += [JR_RA, 0]
    a = dict(stub=stub)
    # setup: at = the state. Restores memory, then loads the state; at last.
    a['setup'] = here()
    code += [sw(RA, K1, K_SAVE_RA), sw(AT, K1, K_SAVE_AT)]
    code += la(A0, SCRATCH) + [lw(A1, AT, 784)] + la(A2, SCRATCH_SIZE) + [J(stub['sceKernelMemcpy']), 0]
    code += [lw(AT, K1, K_SAVE_AT)] + la(A0, DATA_START) + [lw(A1, AT, 788)] + la(A2, DATA_END - DATA_START) + [J(stub['sceKernelMemcpy']), 0]
    code += [lw(AT, K1, K_SAVE_AT), lw(RA, K1, K_SAVE_RA)]
    for m in range(8):
        for c_ in range(4):
            code.append(lvq(m * 4 + c_, AT, (m * 4 + c_) * 16))
    for i in range(32):
        code.append(lwc1(i, AT, 512 + i * 4))
    code += [lw(V0, AT, 768), R(0x11, rs=V0), lw(V0, AT, 772), R(0x13, rs=V0)]
    code += [lw(V0, AT, 776), 0x11 << 26 | 6 << 21 | V0 << 16 | 31 << 11]
    code += [lw(V0, AT, 780), 0x12 << 26 | 7 << 21 | V0 << 16 | 0x83]
    for i in range(32):
        if i not in (0, 1, 27, 31):
            code.append(lw(i, AT, 640 + i * 4))
    code += [JR_RA, lw(AT, AT, 640 + 4)]           # at in the delay slot
    # ret: guest functions come back here. Saves everything, adds the digests, writes the record, goes on.
    a['ret'] = here()
    code += [sw(AT, K1, REC_G + 640 + 4), sw(RA, K1, REC_G + 640 + 31 * 4)]
    for i in range(32):
        if i not in (0, 1, 27, 31):
            code.append(sw(i, K1, REC_G + 640 + i * 4))
    for m in range(8):
        for c_ in range(4):
            code.append(svq(m * 4 + c_, K1, REC_G + (m * 4 + c_) * 16))
    for i in range(32):
        code.append(swc1(i, K1, REC_G + 512 + i * 4))
    code += [R(0x10, rd=V0), sw(V0, K1, REC_G + 768), R(0x12, rd=V0), sw(V0, K1, REC_G + 772)]
    code += [0x11 << 26 | 2 << 21 | V0 << 16 | 31 << 11, sw(V0, K1, REC_G + 776)]
    code += [0x12 << 26 | 3 << 21 | V0 << 16 | 0x83, sw(V0, K1, REC_G + 780)]
    code += la(A0, SCRATCH) + la(A1, SCRATCH_SIZE) + la(A2, KBASE + REC_G + 784) + [J(stub['sceKernelUtilsMd5Digest']), 0]
    code += la(A0, DATA_START) + la(A1, DATA_END - DATA_START) + la(A2, KBASE + REC_G + 800) + [J(stub['sceKernelUtilsMd5Digest']), 0]
    code += [lw(A0, K1, K_FD)] + la(A1, KBASE + REC) + [ori(A2, 0, REC_WORDS * 4), J(stub['sceIoWrite']), 0]
    code += [lw(AT, K1, K_CONT), R(8, rs=AT), 0]
    return code, a


TR_BUF, TR_LIMIT = 0x09700000, 0x09f00000
K_TR_PTR, K_TR_V0, K_TR_AT, K_TR_RA, K_TR_HDR, K_CONT2 = 0x400, 0x404, 0x408, 0x40c, 0x410, 0x420


def trace_code(code, a, im, tr, fns):
    """Appends the snapshot routine and instrumented copies of the functions; returns entry -> copy address."""
    def here(): return DRV_TEXT + len(code) * 4
    # ---- snap: at = pc, ra = return; the inline code before it saved at and ra
    snap = here()
    code += [sw(V0, K1, K_TR_V0), lw(V0, K1, K_TR_PTR), sw(AT, V0, 0)]
    code += [lui(AT, TR_LIMIT), R(0x2b, rs=V0, rt=AT, rd=AT)]         # sltu at, v0, at
    full = len(code); code += [0, 0]
    for i in range(32):
        if i not in (0, 1, 2, 27, 31):
            code.append(sw(i, V0, 16 + 640 + i * 4))
    code += [lw(AT, K1, K_TR_AT), sw(AT, V0, 16 + 640 + 4), lw(AT, K1, K_TR_V0), sw(AT, V0, 16 + 640 + 8), lw(AT, K1, K_TR_RA), sw(AT, V0, 16 + 640 + 31 * 4)]
    for m in range(8):
        for c_ in range(4):
            code.append(svq(m * 4 + c_, V0, 16 + (m * 4 + c_) * 16))
    for i in range(32):
        code.append(swc1(i, V0, 16 + 512 + i * 4))
    code += [R(0x10, rd=AT), sw(AT, V0, 16 + 768), R(0x12, rd=AT), sw(AT, V0, 16 + 772)]
    code += [0x11 << 26 | 2 << 21 | AT << 16 | 31 << 11, sw(AT, V0, 16 + 776)]
    code += [0x12 << 26 | 3 << 21 | AT << 16 | 0x83, sw(AT, V0, 16 + 780)]
    code += [I(9, V0, V0, REC_WORDS * 4), sw(V0, K1, K_TR_PTR)]
    done = here()
    code[full] = I(4, AT, 0, (done - (DRV_TEXT + (full + 1) * 4)) >> 2)     # beq at, zero, done
    code[full + 1] = 0
    code += [lw(V0, K1, K_TR_V0), lw(AT, K1, K_TR_AT), R(8, rs=RA), lw(RA, K1, K_TR_RA)]
    # ---- the copies
    union = set()
    for e in fns:
        i = tr.entries.index(e)
        end = tr.entries[i + 1] if i + 1 < len(tr.entries) else im.text[1]
        union |= tr.walk(e, end)[0]
    addrs = sorted(union)
    is_br = lambda x: x in union and tr.kind(im.w(x)) not in ('none', 'bad')
    delay = {x for x in addrs if is_br(x - 4)}
    targets = set(fns)
    for x in addrs:
        if is_br(x) and x not in delay:
            t = tr.target(x, im.w(x))
            if t is not None: targets.add(t)
    SNAP = lambda pc: [sw(AT, K1, K_TR_AT), sw(RA, K1, K_TR_RA), lui(AT, pc), J(snap), ori(AT, AT, pc)]
    # two passes: sizes first, then the words with their targets
    def emit(out, pos_main, pos_extra):
        def dest(t): return pos_extra.get(t, pos_main.get(t))
        new_main, new_extra = {}, {}
        base = here()
        def h(): return base + len(out) * 4
        order = [x for x in addrs if x not in delay]
        for n, x in enumerate(order):
            new_main[x] = h()
            w = im.w(x)
            if not is_prefix(im.w(x - 4)):
                out += SNAP(x)
            k = tr.kind(w)
            if k == 'none':
                out.append(w)
                nx = x + 4
            elif k == 'jr':
                out += [w, im.w(x + 4)]
                nx = None
            else:
                t = dest(tr.target(x, w)) or 0
                if w >> 26 == 2:
                    out.append(2 << 26 | ((t >> 2) & 0x3ffffff))
                else:
                    off = (t - (h() + 4)) >> 2 if t else 0
                    if not -0x8000 <= off < 0x8000: raise SystemExit('branch too far at %08x' % x)
                    out.append((w & 0xffff0000) | (off & 0xffff))
                out.append(im.w(x + 4))
                nx = None if k == 'j' else x + 8
            if nx is not None and (n + 1 == len(order) or order[n + 1] != nx):
                out += [2 << 26 | (((dest(nx) or 0) >> 2) & 0x3ffffff), 0]
        for x in sorted(delay & targets):      # a delay slot that is also a target runs on its own
            new_extra[x] = h()
            out += SNAP(x) + [im.w(x)]
            out += [2 << 26 | (((dest(x + 4) or 0) >> 2) & 0x3ffffff), 0]
        return new_main, new_extra
    m1, e1 = emit([], {}, {})
    body = []
    m2, e2 = emit(body, m1, e1)
    assert m1 == m2 and e1 == e2
    code += body
    return {e: e1.get(e, m1[e]) for e in fns}


def build_elf(im, out, tests, pfx_snips, fn_addr, trace=None):
    """tests: (fi, st, dump). pfx_snips: fi -> words of a test's code, placed in the driver."""
    code, a = driver_common()
    def here(): return DRV_TEXT + len(code) * 4
    stub = a['stub']
    trace_tail = None
    if trace:
        # after ret has written the record: the trace, then the next test (trace mode's K_CONT stays here)
        trace_tail = here()
        code += [lw(V0, K1, K_TR_PTR)] + la(V1, TR_BUF) + [R(0x23, rs=V0, rt=V1, rd=A2), sw(A2, K1, K_TR_HDR)]
        code += [lw(A0, K1, K_FD)] + la(A1, KBASE + K_TR_HDR) + [ori(A2, 0, 16), J(stub['sceIoWrite']), 0]
        code += [lw(A2, K1, K_TR_HDR), lw(A0, K1, K_FD)] + la(A1, TR_BUF) + [J(stub['sceIoWrite']), 0]
        code += la(V1, TR_BUF) + [sw(V1, K1, K_TR_PTR)]
        code += [lw(AT, K1, K_CONT2), R(8, rs=AT), 0]
        copies = trace_code(code, a, *trace)
    snip_at = {}
    for fi, words in pfx_snips.items():
        snip_at[fi] = here()
        code += words
    entry = here()
    code += la(K1, KBASE)
    code += la(V1, TR_BUF) + [sw(V1, K1, K_TR_PTR)]
    if trace:
        code += la(V1, trace_tail) + [sw(V1, K1, K_CONT)]
    code += la(A0, KBASE + K_PATH) + [ori(A1, 0, 0x602), ori(A2, 0, 0o777), J(stub['sceIoOpen']), 0, sw(V0, K1, K_FD)]
    for i, (fi, st, dump) in enumerate(tests):
        t0 = len(code)
        next_addr = here() + 14 * 4
        code += la(V0, fi << 8 | st) + [sw(V0, K1, REC)]
        code += la(V0, next_addr) + [sw(V0, K1, K_CONT2 if trace else K_CONT)]
        code += la(AT, STATES_AT + st * STATE_SIZE) + [J(a['setup']), 0]
        target = snip_at[fi] if fi in snip_at else fn_addr[fi]
        retaddr = a['ret']
        if trace:
            target = copies[fn_addr[fi]]
        code += la(RA, retaddr) + [2 << 26 | ((target >> 2) & 0x3ffffff), 0]
        assert len(code) - t0 == 14
    # final check: code and read-only data as loaded, so PPSSPP didn't patch anything into them
    code += la(A0, BASE) + la(A1, DATA_START - BASE) + la(A2, KBASE + K_TAIL) + [J(stub['sceKernelUtilsMd5Digest']), 0]
    code += [lw(A0, K1, K_FD)] + la(A1, KBASE + K_TAIL) + [ori(A2, 0, 16), J(stub['sceIoWrite']), 0]
    code += [lw(A0, K1, K_FD), J(stub['sceIoClose']), 0]
    code += la(A0, KBASE + K_DONE) + [ori(A1, 0, 0x602), ori(A2, 0, 0o777), J(stub['sceIoOpen']), 0]
    code += [ori(A0, V0, 0), J(stub['sceIoClose']), 0]
    code += [J(stub['sceKernelExitGame']), 0]
    spin = here()
    code += [2 << 26 | ((spin >> 2) & 0x3ffffff), 0]
    if here() > DRV_DATA:
        raise SystemExit('driver too large: %#x' % here())

    # data
    data = bytearray(0x10000 + NSTATES * STATE_SIZE)
    kb = KBASE - DRV_DATA
    p = b'ms0:/fn.bin\0'; data[kb + K_PATH:kb + K_PATH + len(p)] = p
    p = b'ms0:/fn_done\0'; data[kb + K_DONE:kb + K_DONE + len(p)] = p
    states = open(os.path.join(out, 'states.bin'), 'rb').read()
    data[STATES_AT - DRV_DATA:STATES_AT - DRV_DATA + len(states)] = states
    # module info and imports
    mo = MODINFO - DRV_DATA
    stubs_off, names_off, nids_off = mo + 0x100, mo + 0x200, mo + 0x300
    so, no, ni = stubs_off, names_off, nids_off
    for name, fns in LIBS:
        data[no:no + len(name) + 1] = name + b'\0'
        for j, f in enumerate(fns):
            struct.pack_into('<I', data, ni + j * 4, nid(f))
        struct.pack_into('<IHHBBHII', data, so, DRV_DATA + no, 0x0011, 0x4001, 5, 0, len(fns), DRV_DATA + ni, stub[fns[0]])
        so += 20; no += len(name) + 1; ni += len(fns) * 4
    struct.pack_into('<HH28sIIIII', data, mo, 0, 0x0101, b'fntest', im.gp, DRV_DATA + mo + 0x80, DRV_DATA + mo + 0x80,
                     DRV_DATA + stubs_off, DRV_DATA + so)
    # masters
    image = open(os.path.join(out, 'image.bin'), 'rb').read()
    master = bytearray()
    for i in range(NDATA):
        master += open(os.path.join(out, 'data%d.bin' % i), 'rb').read()
    scr = bytearray()
    for i in range(NSTATES):
        scr += open(os.path.join(out, 'scratch%d.bin' % i), 'rb').read()
    text = struct.pack('<%dI' % len(code), *[w & 0xffffffff for w in code])
    assert MASTER_DATA + len(master) <= MASTER_SCRATCH
    segs = [(BASE, image, SCRATCH + SCRATCH_SIZE - BASE, 7), (DRV_TEXT, text, len(text), 5), (DRV_DATA, bytes(data), len(data), 6),
            (MASTER_DATA, bytes(master), len(master), 6), (MASTER_SCRATCH, bytes(scr), len(scr), 6)]
    shnames = b'\0.text\0.rodata.sceModuleInfo\0.shstrtab\0'
    phoff = 52
    off = 0x1000
    ph = b''
    offs = []
    for va, b, memsz, fl_ in segs:
        offs.append(off)
        ph += struct.pack('<8I', 1, off, va, va, len(b), memsz, fl_, 16)
        off = (off + len(b) + 0xfff) & ~0xfff
    off_str = off
    shoff = (off_str + len(shnames) + 3) & ~3
    eh = b'\x7fELF\x01\x01\x01' + bytes(9)
    eh += struct.pack('<HHIIIIIHHHHHH', 2, 8, 1, entry, phoff, shoff, 0x10a23001, 52, 32, len(segs), 40, 4, 3)
    sh = bytes(40)
    sh += struct.pack('<10I', 1, 1, 6, DRV_TEXT, offs[1], len(text), 0, 0, 16, 0)
    sh += struct.pack('<10I', 7, 1, 2, MODINFO, offs[2] + mo, 52, 0, 0, 4, 0)
    sh += struct.pack('<10I', 29, 3, 0, 0, off_str, len(shnames), 0, 0, 1, 0)
    blob = bytearray(shoff + len(sh))
    blob[0:len(eh)] = eh
    blob[phoff:phoff + len(ph)] = ph
    for (va, b, memsz, fl_), o in zip(segs, offs):
        blob[o:o + len(b)] = b
    blob[off_str:off_str + len(shnames)] = shnames
    blob[shoff:shoff + len(sh)] = sh
    with open(os.path.join(out, 'test.elf'), 'wb') as f:
        f.write(blob)
    return len(code) * 4


# -------------------------------------------------------------------------------- prefix tests
def vmov_q(vd, vs): return 0xd0008080 | vs << 8 | vd
MFVC_V0 = 0x12 << 26 | 3 << 21 | V0 << 16 | 0x83


def prefix_tests(im, tr):
    """(name, prefix word(s), instruction, real address or None, follow-up words)"""
    sites = [a for a in range(im.text[0], im.text[1], 4) if im.w(a) >> 24 in (0xdc, 0xdd, 0xde)]
    out = []
    for a in sites:
        i = im.w(a + 4)
        if i >> 26 == 0x34:     # vmov: then a plain vmov, which must not see the prefix
            follow = [vmov_q(0x10, i >> 8 & 0x7f)]
        else:                   # vcmp: VCC to v0, then the same compare with no prefix
            follow = [MFVC_V0, i]
        out.append(('site %08x' % a, [im.w(a)], i, a + 4, follow))
    # other forms, which the game doesn't use: how src() and dst() apply them
    r = random.Random(0x5046)
    ops = {'vadd.q': 0x60008080 | 0x04 << 16 | 0x08 << 8 | 0x10, 'vmul.q': 0x64008080 | 0x04 << 16 | 0x08 << 8 | 0x10,
           'vadd.t': 0x60008000 | 0x04 << 16 | 0x08 << 8 | 0x10, 'vadd.p': 0x60000080 | 0x04 << 16 | 0x08 << 8 | 0x10,
           'vadd.s': 0x60000000 | 0x04 << 16 | 0x08 << 8 | 0x10}
    n_of = {'q': 4, 't': 3, 'p': 2, 's': 1}
    for k in range(60):
        name = r.choice(list(ops))
        n = n_of[name[-1]]
        kind = r.choice('stdst')
        if kind in 'st':
            sw_, ab, cs, ng = 0, 0, 0, 0
            for i in range(4):
                sw_ |= (r.randrange(n) if r.random() < .8 else r.randrange(4)) << i * 2 if i < n else i << i * 2
                if i < n:
                    ab |= (r.random() < .3) << i; cs |= (r.random() < .3) << i; ng |= (r.random() < .3) << i
            p = sw_ | ab << 8 | cs << 12 | ng << 16
            pw = (0xdc if kind == 's' else 0xdd) << 24 | p
            d = {kind: p}
        else:
            sat, mask = 0, 0
            for i in range(n):
                sat |= r.choice([0, 1, 3]) << i * 2
                mask |= (r.random() < .25) << i
            p = sat | mask << 8
            pw = 0xde << 24 | p
            d = {'d': p}
        out.append(('form %s %08x' % (name, pw), [pw], ops[name], None, [], d))
    return out


# -------------------------------------------------------------------------------- generation
def closure(leafs, bodies, want):
    work, done = list(want), set()
    while work:
        e = work.pop()
        if e in done: continue
        done.add(e)
        work += [int(x, 16) for x in re.findall(r'\bf_([0-9a-f]{8})\(c\)', bodies[e])]
    return sorted(done)


def is_prefix(w): return w >> 24 in (0xdc, 0xdd, 0xde)


def gen(elf, out, only=None):
    os.makedirs(out, exist_ok=True)
    im, tr, leafs, bodies, reason, patched = pick(elf)
    pts = prefix_tests(im, tr)
    if only is not None:          # trace build: only these functions, with TR() before each instruction
        leafs = closure(leafs, bodies, only)
        pts = []
        for e in leafs:
            def tag(m):
                a = int(m.group(1), 16)
                return m.group(0) if is_prefix(im.w(a - 4)) else m.group(0) + 'TR(c, 0x%08x); ' % a
            bodies[e] = re.sub(r'/\*([0-9a-f]{8})\*/ ', tag, bodies[e])
    # image, padded to the end of bss
    img = bytes(im.m) + bytes(DATA_END - BASE - len(im.m))
    open(os.path.join(out, 'image.bin'), 'wb').write(img)
    with open(os.path.join(out, 'states.bin'), 'wb') as f:
        for i in range(NSTATES):
            f.write(make_state(i, im.gp))
    for i in range(NSTATES):
        open(os.path.join(out, 'scratch%d.bin' % i), 'wb').write(scratch_fill(i))
    for i in range(NDATA):
        open(os.path.join(out, 'data%d.bin' % i), 'wb').write(data_fill(im, i))
    # the fixed routines' addresses go in the native header
    _, a = driver_common()
    decl = ''.join('void f_%08x(CPU *c);\n' % e for e in leafs)
    per = 400
    for old in os.listdir(out):
        if re.match(r'fn_\d+\.c$', old): os.remove(os.path.join(out, old))
    nfiles = 0
    for i in range(0, len(leafs), per):
        with open(os.path.join(out, 'fn_%03d.c' % nfiles), 'w') as f:
            f.write('#include "cpu.h"\n#include "fn_decl.h"\n\n')
            f.write('\n\n'.join(bodies[e] for e in leafs[i:i + per]) + '\n')
        nfiles += 1
    table = []
    with open(os.path.join(out, 'fn_pfx.c'), 'w') as f:
        f.write('#include "cpu.h"\n#include "fn_decl.h"\n')
        for k, pt in enumerate(pts):
            name, pwords, insn, real, follow = pt[:5]
            if real is not None:
                s = tr.simple(real, insn)
            else:
                # a form the game doesn't use: give the translator the prefix as if it had read it
                saved = tr.prefixes
                tr.prefixes = lambda a: pt[5]
                s = tr.simple(0x08900000, insn)
                tr.prefixes = saved
            s2 = ' '.join(tr.simple(DRV_TEXT, w) for w in follow)
            f.write('/* %s */\nvoid pfx_%d(CPU *c) { %s %s }\n' % (name, k, s, s2))
    with open(os.path.join(out, 'fn_decl.h'), 'w') as f:
        f.write(decl)
        f.write('void TR(CPU *c, u32 pc);\n')
        f.write(''.join('void pfx_%d(CPU *c);\n' % k for k in range(len(pts))))
    with open(os.path.join(out, 'fn_tab.h'), 'w') as f:
        f.write('#define NSTATES %d\n#define STATE_SIZE %d\n#define REC_WORDS %d\n#define NDATA %d\n' % (NSTATES, STATE_SIZE, REC_WORDS, NDATA))
        for n, v in (('TEXT_START', BASE), ('DATA_START', DATA_START), ('DATA_END', DATA_END), ('SCRATCH', SCRATCH), ('SCRATCH_SIZE', SCRATCH_SIZE),
                     ('KBASE', KBASE), ('MASTER_DATA', MASTER_DATA), ('RET_ADDR', a['ret']), ('TEXT_CHECK_END', DATA_START)):
            f.write('#define %s 0x%08xu\n' % (n, v))
        f.write('struct fnent { void (*fn)(CPU *); u32 addr; int first_state, end_state; };\nextern const struct fnent FN[];\nextern const int NFN;\n')
    with open(os.path.join(out, 'fn_tab.c'), 'w') as f:
        f.write('#include "cpu.h"\n#include "fn_decl.h"\n#include "fn_tab.h"\nconst struct fnent FN[] = {\n')
        for e in leafs:
            f.write('{f_%08x, 0x%08x, 0, %d},\n' % (e, e, FN_STATES))
        for k in range(len(pts)):
            f.write('{pfx_%d, 0, %d, %d},\n' % (k, FN_STATES, NSTATES))
        f.write('};\nconst int NFN = %d;\n' % (len(leafs) + len(pts)))
    # what the rest of the steps need
    with open(os.path.join(out, 'funcs.txt'), 'w') as f:
        for i, e in enumerate(leafs):
            f.write('%d %08x\n' % (i, e))
    with open(os.path.join(out, 'pfx.txt'), 'w') as f:
        for k, pt in enumerate(pts):
            f.write('%d %s | %s\n' % (len(leafs) + k, pt[0], ' '.join('%08x' % w for w in pt[1] + [pt[2]] + pt[4])))
    c = {}
    for e, why in reason.items():
        c[why] = c.get(why, 0) + 1
    with open(os.path.join(out, 'pick.txt'), 'w') as f:
        f.write('entries %d, leaf %d, patched in the real build and leaf: %s\n' % (len(tr.entries), len(leafs), ['%08x' % x for x in sorted(patched) if x in set(leafs)]))
        for why, n in sorted(c.items(), key=lambda x: -x[1]):
            f.write('%6d %s\n' % (n, why))
        hard = sum(1 for e in leafs if e in tr.hard)
        f.write('leaf: %d jal targets, %d pointers only\n' % (hard, len(leafs) - hard))
    print(open(os.path.join(out, 'pick.txt')).read())


def build(out, trace=False):
    flags = '-O2 -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off -fno-stack-protector -fomit-frame-pointer -fno-exceptions -march=x86-64-v2 -w -g1'.split()
    inc = ['-I' + os.path.join(ROOT, 'runtime'), '-I' + out]
    srcs = sorted(x for x in os.listdir(out) if re.match(r'fn_\d+\.c$|fn_pfx\.c$|fn_tab\.c$', x))
    extra = os.environ.get('FN_CFLAGS', '').split()
    if trace: flags = flags + ['-DFN_TRACE']
    procs, objs = [], []
    logf = open(os.path.join(out, 'build.log'), 'w')
    for s in srcs + ['fn_main']:
        src = os.path.join(HERE, 'fn_main.c') if s == 'fn_main' else os.path.join(out, s)
        obj = os.path.join(out, s.replace('.c', '') + '.o')
        objs.append(obj)
        if os.path.exists(obj) and os.path.getmtime(obj) > os.path.getmtime(src) and not extra:
            continue
        while len(procs) >= 4:
            for p in procs:
                if p.poll() is not None:
                    if p.returncode: raise SystemExit('compile failed, see build.log')
                    procs.remove(p); break
            else:
                time.sleep(.05)
        procs.append(subprocess.Popen(['gcc'] + flags + extra + inc + ['-c', src, '-o', obj], stdout=logf, stderr=logf))
    for p in procs:
        if p.wait(): raise SystemExit('compile failed, see build.log')
    subprocess.check_call(['gcc'] + extra + objs + ['-lm', '-o', os.path.join(out, 'fn_native')], stdout=logf, stderr=logf)


def read_probe(out):
    rows = []
    for line in open(os.path.join(out, 'probe.txt')):
        fi, st, status, cyc, dd, ds = [int(x) for x in line.split()]
        rows.append((fi, st, status, cyc, dd, ds))
    return rows


def elf_cmd(elfpath, out, only=None, max_fns=None):
    im = mipsc.Image(elfpath, BASE)
    fns = {}
    for line in open(os.path.join(out, 'funcs.txt')):
        i, e = line.split()
        fns[int(i)] = int(e, 16)
    # prefix snippets
    tr = None
    pfx = {}
    pfx_raw = {}
    for line in open(os.path.join(out, 'pfx.txt')):
        head, words = line.rsplit('|', 1)
        pfx_raw[int(head.split()[0])] = [int(x, 16) for x in words.split()]
    for fi, words in pfx_raw.items():
        pfx[fi] = words + [JR_RA, 0]
    rows = read_probe(out)
    wanted = None
    if only:
        wanted = set()
        for line in open(only):
            p = line.split()
            wanted.add((int(p[0]), int(p[1])) if len(p) > 1 else int(p[0]))
    keep = []
    for fi, st, status, cyc, dd, ds in rows:
        if status != 0 or cyc > MAX_CYCLES:
            continue
        if wanted is not None and fi not in wanted and (fi, st) not in wanted:
            continue
        keep.append((fi, st, 0))
    if max_fns:
        names = sorted({k[0] for k in keep if k[0] in fns})
        step = max(1, len(names) // max_fns)
        chosen = set(names[::step][:max_fns]) | set(pfx)
        keep = [k for k in keep if k[0] in chosen]
    size = build_elf(im, out, keep, {k: v for k, v in pfx.items() if any(t[0] == k for t in keep)}, fns)
    with open(os.path.join(out, 'keep.txt'), 'w') as f:
        for k in keep:
            f.write('%d %d %d\n' % k)
    print('tests', len(keep), 'functions', len({k[0] for k in keep if k[0] in fns}), 'driver bytes', size)


def trace_cmd(elfpath, out, tests):
    """Lockstep for tests [(address, state)] taken from an earlier compare: out is its own directory."""
    only = sorted({a for a, _ in tests})
    gen(elfpath, out, only=only)
    build(out, trace=True)
    im, tr, leafs, bodies, reason, patched = pick(elfpath)
    fns = {}
    for line in open(os.path.join(out, 'funcs.txt')):
        i, e = line.split()
        fns[int(e, 16)] = int(i)
    keep = [(fns[a], st, 0) for a, st in tests]
    with open(os.path.join(out, 'keep.txt'), 'w') as f:
        for k in keep:
            f.write('%d %d %d\n' % k)
    fn_addr = {i: a for a, i in fns.items()}
    build_elf(im, out, keep, {}, fn_addr, trace=(im, tr, sorted(fns)))
    print('trace tests', len(keep), 'functions', len(fns))


def run_cmd(out, secs):
    out = os.path.abspath(out)
    cfg = os.path.join(out, 'pp')
    sysdir = os.path.join(cfg, 'ppsspp', 'PSP', 'SYSTEM')
    os.makedirs(sysdir, exist_ok=True)
    ini = os.path.join(sysdir, 'ppsspp.ini')
    if not os.path.exists(ini):
        # a PPSSPP config to start from (set CPUCore = 0 in it), outside the user's own: FN_PPSSPP_INI, else one a port beside this one made
        src = os.environ.get('FN_PPSSPP_INI') or next(iter(sorted(glob.glob(os.path.join(os.path.dirname(ROOT), '*/work/insnpp/ppsspp/PSP/SYSTEM/ppsspp.ini')))), None)
        if not src: sys.exit('fntest: set FN_PPSSPP_INI to a ppsspp.ini to start from')
        text = open(src).read()
        text = text.replace('FunctionReplacements = True', 'FunctionReplacements = False')
        text = text.replace('CheckForNewVersion = True', 'CheckForNewVersion = False')
        assert 'CPUCore = 0' in text and 'FunctionReplacements = False' in text
        open(ini, 'w').write(text)
    ms = os.path.join(cfg, 'ppsspp')
    for n in ('fn.bin', 'fn_done'):
        if os.path.exists(os.path.join(ms, n)): os.remove(os.path.join(ms, n))
    video = os.environ.get('FN_SDL_VIDEO', 'offscreen')     # no window: SDL's offscreen driver runs PPSSPP's OpenGL fine
    inner = ('%s XDG_CONFIG_HOME="$1" SDL_AUDIODRIVER=dummy PPSSPPSDL --windowed "$2" >"$3/pp.log" 2>&1 & P=$!; n=0; '
             'while [ ! -e "$4" ] && [ $n -lt "$5" ] && kill -0 $P 2>/dev/null; do sleep 0.2; n=$((n+1)); done; '
             'if [ -e "$4" ]; then echo finished; elif kill -0 $P 2>/dev/null; then echo timeout; else echo died; fi; '
             'kill $P 2>/dev/null; sleep 1; kill -9 $P 2>/dev/null; exit 0') % ('SDL_VIDEODRIVER=%s' % video if video else '')
    cmd = ['flatpak', 'run', '--command=sh', '--filesystem=%s:rw' % out, 'org.ppsspp.PPSSPP', '-c', inner, 'sh', cfg,
           os.path.join(out, 'test.elf'), out, os.path.join(ms, 'fn_done'), str(secs * 5)]
    t = time.time()
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=secs + 60)
    print(r.stdout.strip()[-400:], 'after %.1f s' % (time.time() - t))
    shutil.copyfile(os.path.join(ms, 'fn.bin'), os.path.join(out, 'psp.bin')) if os.path.exists(os.path.join(ms, 'fn.bin')) else print('no fn.bin')


def main():
    c = sys.argv[1]
    if c in ('gen', 'elf', 'trace', 'all'):
        layout(sys.argv[2])
    if c == 'gen': gen(sys.argv[2], sys.argv[3])
    elif c == 'build': build(sys.argv[2])
    elif c == 'probe':
        subprocess.check_call([os.path.join(sys.argv[2], 'fn_native'), sys.argv[2], 'probe', os.path.join(sys.argv[2], 'probe.txt')])
    elif c == 'elf':
        a = sys.argv
        only = a[a.index('--only') + 1] if '--only' in a else None
        mx = int(a[a.index('--max-fns') + 1]) if '--max-fns' in a else None
        elf_cmd(a[2], a[3], only, mx)
    elif c == 'run':
        a = sys.argv
        run_cmd(a[2], int(a[a.index('--secs') + 1]) if '--secs' in a else 300)
    elif c == 'trace':     # trace EBOOT.elf OUT LIST (lines: hexaddr state)
        tests = [(int(l.split()[0], 16), int(l.split()[1])) for l in open(sys.argv[4])]
        trace_cmd(sys.argv[2], sys.argv[3], tests)
    elif c == 'lockstep':
        d = sys.argv[2]
        subprocess.check_call([os.path.join(d, 'fn_native'), d, 'lockstep', os.path.join(d, 'keep.txt'), os.path.join(d, 'psp.bin'), os.path.join(d, 'lockstep.txt')])
    elif c == 'all':
        elfp, d = sys.argv[2], sys.argv[3]
        me = [sys.executable, os.path.abspath(__file__)]
        gen(elfp, d); build(d)
        subprocess.check_call(me + ['probe', d])
        elf_cmd(elfp, d)
        run_cmd(d, 900)
        subprocess.check_call(me + ['native', d])
        cmpy = os.path.join(HERE, 'fn_compare.py')
        with open(os.path.join(d, 'compare.txt'), 'w') as f:
            subprocess.check_call([sys.executable, cmpy, d, '--diffs', os.path.join(d, 'diffs.txt')], stdout=f)
        t = os.path.join(d, 'tr')
        if os.path.getsize(os.path.join(d, 'diffs.txt')):
            trace_cmd(elfp, t, [(int(l.split()[0], 16), int(l.split()[1])) for l in open(os.path.join(d, 'diffs.txt'))])
            run_cmd(t, 300)
            subprocess.check_call(me + ['lockstep', t])
            with open(os.path.join(t, 'classes.txt'), 'w') as f:
                subprocess.check_call([sys.executable, cmpy, '--lockstep', elfp, os.path.join(t, 'lockstep.txt')], stdout=f)
    elif c == 'native':
        d = sys.argv[2]
        subprocess.check_call([os.path.join(d, 'fn_native'), d, 'run', os.path.join(d, 'keep.txt'), os.path.join(d, 'native.bin')])
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
