#!/usr/bin/env python3
"""ps2box: Emotion Engine (R5900) to C translator.

    eec.py GAME.ELF OUTDIR [CONFIG_DIR]
    eec.py --image KIND:FILE[@ADDR][,opt=v...] [--image ...] OUTDIR [CONFIG_DIR]

The second form translates several images as one program (python2/DESIGN.md "Overlays and ERX modules"):
elf:FILE (an executable at its own addresses; ,code_end=ADDR), raw:FILE@ADDR (bytes at ADDR; ,code_end=ADDR
where code stops, ,entry=ADDR, ,more_code=LO-HI[+LO-HI...] code after the data), erx:FILE@ADDR (a relocatable module placed at ADDR; ,name=NAME). The first image
is the main one. liberx import stubs are linked to the images' export tables (tools/liberx.py); calls between
images become direct C calls; dispatch.c gets a table per image (ee.h guest_ranges); erx_table.c records each
image's address, size and hash, and images/ holds each ERX image's final bytes (generated: never committed).

CONFIG_DIR (the game's config/) may hold patches.py (PATCH_ENTRY / PATCH_AFTER / PATCH_JUMP:
address -> C, HOOKS: C prototypes for them, CODE_END: where EE code stops when the ELF has no
section headers, PATCH_EXCLUDE: [(start, end), ...] code ranges never walked or translated, entered
only through a PATCH_ENTRY hook at the target: any other call, jump or fall-through into them fails
the build, naming the address, PATCH_TABLES: {jr address: (table address, entries)} for a switch
whose table the analysis can't find) and extra_entries.txt (one hex address per line).

Writes OUTDIR/f_NNN.c (one C function per guest function), funcs.h, dispatch.c (guest address to
C function), image.h and report.txt. Forked from the MCLR port's tools/mipsc.py (public domain): same
walk/emit structure, R5900 instruction set instead of Allegrex. Generated code uses runtime/ee.h.

The executable is static (no relocations), so functions are found from jal targets, the entry
point, code addresses in data and in lui/addiu pairs, and starts after returns; see find_entries.
config/extra_entries.txt adds entries found at run time (one hex address per line).
"""
import os, struct, sys, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rabbitizer as R
import liberx

R.config.pseudos_enablePseudos = False
FILE_FUNCS = 300

# Where the port changes the game (address -> C), as in the MCLR port: set per game from
# CONFIG_DIR/patches.py; each hook is documented where the game defines it.
PATCH_ENTRY, PATCH_AFTER, PATCH_JUMP, HOOKS, PATCH_EXCLUDE = {}, {}, {}, [], []
PATCH_TABLES = {}
CONFIG = {'dir': None, 'code_end': None}


def load_config(d):
    CONFIG['dir'] = d
    p = os.path.join(d, 'patches.py')
    if os.path.exists(p):
        ns = {}
        exec(open(p).read(), ns)
        PATCH_ENTRY.update(ns.get('PATCH_ENTRY', {}))
        PATCH_AFTER.update(ns.get('PATCH_AFTER', {}))
        PATCH_JUMP.update(ns.get('PATCH_JUMP', {}))
        PATCH_TABLES.update(ns.get('PATCH_TABLES', {}))
        HOOKS.extend(ns.get('HOOKS', []))
        PATCH_EXCLUDE.extend(ns.get('PATCH_EXCLUDE', []))
        CONFIG['code_end'] = ns.get('CODE_END')


def s16(x): return x - 0x10000 if x & 0x8000 else x


class Image:
    """The executable loaded at its addresses. The EE code range is the ELF's executable .text*
    sections, or base..CODE_END from the game's config when the ELF has no section headers
    (TXR0: 0x25ca48, VU micro code and data follow)."""

    def __init__(self, path, code_end=None):
        if path is None:
            return                                    # Program fills it in
        d = open(path, 'rb').read()
        assert d[:4] == b'\x7fELF'
        self.entry = struct.unpack_from('<I', d, 0x18)[0]
        phoff, phnum = struct.unpack_from('<I', d, 0x1c)[0], struct.unpack_from('<H', d, 0x2c)[0]
        segs = []
        for k in range(phnum):
            typ, off, va, pa, fsz, msz = struct.unpack_from('<6I', d, phoff + k * 32)
            if typ == 1 and msz:
                segs.append((off, va, fsz, msz))
        self.base = min(s[1] for s in segs)
        self.end = max(s[1] + s[3] for s in segs)
        self.m = bytearray(self.end - self.base)
        for off, va, fsz, msz in segs:
            self.m[va - self.base:va - self.base + fsz] = d[off:off + fsz]
        self.filesz = max(s[1] + s[2] for s in segs) - self.base
        if not code_end:
            code_end = self.text_sections_end(d)
        if not code_end:
            raise SystemExit('no section headers: set CODE_END in the game\'s config/patches.py')
        self.text = (self.base, code_end)
        self.segs = [(self.base, self.m)]
        self.texts = [self.text]                      # code ranges discovery scans (PATCH_EXCLUDE cuts holes)
        self.datas = [(self.text[1], self.base + self.filesz)]
        self.excluded = []

    @staticmethod
    def text_sections_end(d):
        """End of the last executable, allocated .text* section (F&F: .text then .textWriteDMA;
        .data is also flagged executable there but holds data and VU1 microcode)."""
        shoff = struct.unpack_from('<I', d, 0x20)[0]
        shes, shn, shstr = struct.unpack_from('<HHH', d, 0x2e)
        if not shoff or not shn:
            return None
        sh = [struct.unpack_from('<10I', d, shoff + i * shes) for i in range(shn)]
        strs = sh[shstr][4]
        end = None
        for s in sh:
            name = d[strs + s[0]:d.index(0, strs + s[0])].decode('latin1')
            if name.startswith('.text') and s[2] & 6 == 6 and s[3]:
                end = max(end or 0, s[3] + s[5])
        return end

    def w(self, a):
        if len(self.segs) == 1:
            return struct.unpack_from('<I', self.m, a - self.base)[0]
        for b, m in self.segs:
            if b <= a <= b + len(m) - 4:
                return struct.unpack_from('<I', m, a - b)[0]
        raise KeyError('no image holds %08x' % a)

    def in_text(self, a):
        if len(self.texts) == 1:
            return self.texts[0][0] <= a < self.texts[0][1]
        return any(lo <= a < hi for lo, hi in self.texts)

    def loaded(self, a):
        return any(b <= a < b + len(m) for b, m in self.segs)

    def text_range(self, a):
        """The code range holding a (the only one in a plain build)."""
        if len(self.texts) == 1:
            return self.texts[0]
        for r in self.texts:
            if r[0] <= a < r[1]:
                return r
        return (a, a)

    def is_excluded(self, a):
        return any(lo <= a < hi for lo, hi in self.excluded)

    def exclude(self, ranges):
        """PATCH_EXCLUDE: cut (start, end) ranges out of the code discovery scans and translates."""
        for lo, hi in ranges:
            self.excluded.append((lo, hi))
            out = []
            for a, b in self.texts:
                if hi <= a or lo >= b:
                    out.append((a, b))
                    continue
                if a < lo:
                    out.append((a, lo))
                if hi < b:
                    out.append((hi, b))
            self.texts = out


# -------------------------------------------------------------------------------- analysis

def jump_tables(im):
    """Metrowerks switch: sltiu at, rI, N; ...; lui rB, hi; addiu rB, rB, lo; sll; addu; lw rX, o(rY);
    jr rX [verified: pattern at 0x100b78 and others]. Returns {jr address: [targets]}."""
    tables, unresolved = {}, []
    for a in (a for lo, hi in im.texts for a in range(lo, hi, 4)):
        w = im.w(a)
        if not (w >> 26 == 0 and w & 63 == 8 and (w >> 21) & 31 != 31):
            continue
        rx = (w >> 21) & 31
        lw_off = n = base = None
        his, los = {}, {}
        for b in range(a - 4, max(a - 4 * 24, im.text_range(a)[0]) - 4, -4):
            x = im.w(b)
            op = x >> 26
            rs, rt = (x >> 21) & 31, (x >> 16) & 31
            if lw_off is None and op == 0x23 and rt == rx:
                lw_off = s16(x & 0xffff)
            elif op == 9 and base is None and rs not in los:
                los[rs] = s16(x & 0xffff)       # addiu rT, rS, lo (rT may differ from rS)
            elif op == 0xf and rt in los and base is None:
                base = ((x & 0xffff) << 16) + los[rt] & 0xffffffff
            elif op == 0xb and n is None:
                n = x & 0xffff
        if lw_off is None or base is None:
            unresolved.append(a)
            continue
        tab = base + lw_off
        t = []
        for k in range(n if n else 4096):
            if not im.loaded(tab + 4 * k):
                break
            v = im.w(tab + 4 * k)
            if not im.in_text(v) or v & 3:
                break
            t.append(v)
        if t:
            tables[a] = (tab, t)
        else:
            unresolved.append(a)
    return tables, unresolved


BRANCHES = (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17)
LIKELY = (0x14, 0x15, 0x16, 0x17)


def sets(x):
    """The register an instruction of the kinds met before a switch's jump sets (0: none that matters)."""
    op = x >> 26
    if op == 0:
        return (x >> 11) & 31
    if op in BRANCHES or op in (1, 2, 3, 0x1f, 0x31, 0x39, 0x3f) or 0x28 <= op <= 0x2f:
        return 0
    return (x >> 16) & 31


def one_register_table(im, a):
    """GCC's switch with one address register (from Thrill Drive 3's port, 43 there):
        sltiu c, rI, N; beq(l) c, zero, default; ...; sll rS, rI, 2; lui rB, hi; addu rX, rB, rS; lw rX, lo(rX); jr rX
    [verified: TD3 0x11b054, printf's flags, table 0x1a9f00; 0x10a878, 0x18389c, 0x321e9c]. Taken only when every one of
    those instructions is there, in that dataflow, and each of the N entries is a code address."""
    lo = max(a - 4 * 24, im.text_range(a)[0])

    def setter(reg, before):
        for b in range(before - 4, lo - 4, -4):
            if sets(im.w(b)) == reg:
                return b, im.w(b)
        return None, 0
    b, x = setter((im.w(a) >> 21) & 31, a)                          # lw rX, lo(rY)
    if b is None or x >> 26 != 0x23:
        return None
    off = s16(x & 0xffff)
    b, x = setter((x >> 21) & 31, b)                                # addu rY, rB, rS, in either order
    if b is None or x >> 26 or x & 0x7ff != 0x21:
        return None
    base = shift = None
    for r in ((x >> 21) & 31, (x >> 16) & 31):
        c, y = setter(r, b)
        if c is not None and y >> 26 == 0xf:
            base = (y & 0xffff) << 16
        elif c is not None and y >> 26 == 0 and y & 0x7ff == 0x80 and y:
            shift = (c, (y >> 16) & 31)
    if base is None or shift is None:
        return None
    n = None                                                        # the bound: after the shift [TD3 0x180d2bc] or before it
    for c in range(shift[0] + 4, a, 4):
        y = im.w(c)
        if y >> 26 == 0xb and (y >> 21) & 31 == shift[1]:
            n = y & 0xffff
        if sets(y) == shift[1]:
            break
    for c in range(shift[0] - 4, lo - 4, -4) if n is None else ():
        y = im.w(c)
        if y >> 26 == 0xb and (y >> 21) & 31 == shift[1]:
            n = y & 0xffff
            break
        if c - 4 >= lo and im.w(c - 4) >> 26 in LIKELY:
            continue                                                # its delay slot runs only when it leaves [TD3 0x128f4c]
        if sets(y) == shift[1]:
            # the index comes back from the stack [TD3 0x189018]: the nearest bound above
            if y >> 26 != 0x23 or (y >> 21) & 31 != 29:
                return None
            n = next((im.w(e) & 0xffff for e in range(c - 4, lo - 4, -4) if im.w(e) >> 26 == 0xb), None)
            break
    return checked_table(im, (base + off) & 0xffffffff, n) if n else None


def checked_table(im, tab, n):
    """(tab, its n entries) when all of them are code addresses, else None."""
    t = [im.w(tab + 4 * k) if im.loaded(tab + 4 * k) and im.loaded(tab + 4 * k + 3) else 1 for k in range(n)]
    return (tab, t) if t and all(im.in_text(v) and not v & 3 for v in t) else None


def more_tables(im, tables, unresolved):
    """The switches jump_tables leaves: PATCH_TABLES ({jr address: (table, entries)}, a table whose address is set far from
    its jump), then the one-register form. Returns how many it found."""
    left = []
    for a in unresolved:
        t = checked_table(im, *PATCH_TABLES[a]) if a in PATCH_TABLES else one_register_table(im, a)
        if a in PATCH_TABLES and not t:
            raise SystemExit('PATCH_TABLES %#x: not %d code addresses at %#x' % (a, PATCH_TABLES[a][1], PATCH_TABLES[a][0]))
        if t:
            tables[a] = t
        else:
            left.append(a)
    n = len(unresolved) - len(left)
    unresolved[:] = left
    return n


def is_start(im, a):
    """Looks like a function's first instruction: addiu sp, sp, -N, or right after a return/tail
    jump (with its delay slot and nop padding)."""
    w = im.w(a)
    if w >> 16 == 0x27bd and w & 0x8000:
        return True
    lo = im.text_range(a)[0]
    b = a - 4
    while b >= lo and im.w(b) == 0:
        b -= 4
    # b is now the last non-nop word: the return itself (its delay slot was a nop) or its delay slot
    # [verified: 0x24b8d0, an empty function after `jr ra; nop; nop; nop`, was missed]
    for q in (b, b - 4):
        if q >= lo:
            p = im.w(q)
            if p == 0x03e00008 or p >> 26 == 2:
                return True
    return False


def find_entries(im, tables):
    hard = {im.entry} | getattr(im, 'more_entries', set())
    for a in (a for lo, hi in im.texts for a in range(lo, hi, 4)):
        w = im.w(a)
        if w >> 26 == 3:
            hard.add((a & 0xf0000000) | ((w & 0x3ffffff) << 2))
    table_targets = {t for _, ts in tables.values() for t in ts}
    soft = set()
    # code addresses stored in data (function pointer tables, callbacks)
    for a in (a for lo, hi in im.datas for a in range(lo, hi, 4)):
        v = im.w(a)
        if im.in_text(v) and not v & 3 and v not in table_targets and is_start(im, v):
            soft.add(v)
    # lui/addiu pairs that make a code address (callbacks passed in registers)
    hi, clear_at = {}, None
    for a in (a for lo, hi_ in im.texts for a in range(lo, hi_, 4)):
        w = im.w(a)
        op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op == 0xf:
            hi[rt] = (w & 0xffff) << 16
        elif op in (9, 0xd) and rs in hi:
            v = (hi[rs] + (s16(w & 0xffff) if op == 9 else w & 0xffff)) & 0xffffffff
            if im.in_text(v) and not v & 3 and v not in table_targets and is_start(im, v):
                soft.add(v)
        # forget after the delay slot: `lui a0; jal f; addiu a0, a0, lo` passes a function
        # address [verified 2026-11-06, F&F: vblank handler 0x33d3a0 built at 0x33d448]
        if clear_at == a:
            hi = {}
        if w == 0x03e00008 or w >> 26 in (2, 3):
            clear_at = a + 4
    soft |= vtable_entries(im, hard | soft, table_targets)
    # starts after returns (functions reached only through pointers we can't see)
    for lo, hi_ in im.texts:
        for a in range(lo, hi_ - 8, 4):
            w = im.w(a)
            if w == 0x03e00008 or w >> 26 == 2:
                b = a + 8
                while b < hi_ and im.w(b) == 0:
                    b += 4
                if b < hi_ and im.w(b) >> 16 == 0x27bd and im.w(b) & 0x8000:
                    soft.add(b)
            elif w == 0x03200008 and a not in tables:
                # `lw t9, n(t9); jr t9`, a virtual call passed on, ends a function too [verified: TD3 0x3d4940 after
                # 0x3d4938, called through a vtable]
                b = a + 8
                while b < hi_ and im.w(b) == 0:
                    b += 4
                if b < hi_ and b not in table_targets:
                    soft.add(b)
    extra = set()
    p = os.path.join(CONFIG['dir'] or '', 'extra_entries.txt')
    if CONFIG['dir'] and os.path.exists(p):
        for line in open(p):
            line = line.split('#')[0].strip()
            if line:
                extra.add(int(line, 16))
    hard = {x for x in hard | extra if im.in_text(x)}
    soft |= gap_entries(im, hard | soft, tables, table_targets)
    return hard, soft - hard


def vtable_entries(im, known, table_targets):
    """Code pointers in data among known function starts: GCC 2.9x C++ virtual tables are
    ({s16 this-delta, s16 index}, function) pairs, and a virtual function may follow unreachable
    leftover bytes, so is_start can reject it [verified 2026-11-06, F&F: 0x3951f8 at 0x592e4c, 175
    such]. Needs the word before to be such a pair (index 0, delta a small multiple of 4: 0 in a
    primary table, -4 etc. in a secondary base's [verified 2026-11-23, F&F: 0x40cd18 at 0x5aaf34,
    delta 0xfffc, missed and called at 0x41070c]; index -1 marks a non-virtual function in a
    pointer-to-member table [verified 2026-11-23, F&F: 0x293fe8 at 0x56aeec, word 0xffff0000, called
    at 0x290f44 while loading]) and >= 2 known functions 8 or 16 bytes away."""
    words = {a: im.w(a) for lo, hi in im.datas for a in range(lo + (-lo & 3), hi - 3, 4)}
    found = set()
    while True:
        added = 0
        for a, x in words.items():
            if x in known or x in found or x in table_targets or not im.in_text(x) or x & 3:
                continue
            pw = words.get(a - 4)
            if pw is None or (pw >> 16) not in (0, 0xffff) or (pw & 3) or not ((pw & 0xffff) <= 0x1000 or (pw & 0xffff) >= 0xf000):
                continue
            near = sum(1 for d in (-16, -8, 8, 16) if words.get(a + d) in known or words.get(a + d) in found)
            if near >= 2:
                found.add(x); added += 1
        if not added:
            return found


def natural_end(im, start, limit, tables):
    """End of the code reachable straight from start (before limit): the first return or
    leaving jump after which no branch or switch case inside lands."""
    far, p = start, start
    while p < limit:
        w = im.w(p)
        op = w >> 26
        t = None
        if op in (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17) or (op == 1 and (w >> 16) & 31 in (0, 1, 2, 3, 16, 17, 18, 19)) \
                or (op in (0x10, 0x11, 0x12) and (w >> 21) & 31 == 8):
            t = (p + 4 + (s16(w & 0xffff) << 2)) & 0xffffffff
        elif op == 2:
            t = (p & 0xf0000000) | ((w & 0x3ffffff) << 2)
        if t is not None and start <= t < limit:
            far = max(far, t)
        if p in tables:
            far = max([far] + [x for x in tables[p][1] if start <= x < limit])
        leaves = w == 0x03e00008 or w == 0x42000018 or (op == 2 and not (start <= t < limit))
        if leaves and p >= far:
            return p + (4 if w == 0x42000018 else 8)
        p += 4
    return limit


def gap_entries(im, known, tables, table_targets):
    """Code after a function's last return, before the next known function, that isn't padding:
    a function reached only in ways we can't see (F&F: 1,710). Repeats until nothing new."""
    found = set()
    while True:
        order = sorted(known | found)
        added = 0
        for i, s in enumerate(order):
            lim = min(order[i + 1], im.text_range(s)[1]) if i + 1 < len(order) else im.text_range(s)[1]
            p = natural_end(im, s, lim, tables)
            while p < lim and im.w(p) == 0:
                p += 4
            if p < lim and p not in found and p not in known and p not in table_targets:
                found.add(p); added += 1
        if not added:
            return found


# -------------------------------------------------------------------------------- translation

def G(n): return '0ull' if n == 0 else 'c->r[%d].d[0]' % n
def G32(n): return '0u' if n == 0 else '(u32)c->r[%d].d[0]' % n
def GS64(n): return '0ll' if n == 0 else '(s64)c->r[%d].d[0]' % n
def FR(n): return 'c->f[%d]' % n
def FI(n): return 'c->fi[%d]' % n


class Trans:
    def __init__(self, im, hard, soft, tables):
        self.im = im
        self.hard, self.soft, self.tables = hard, soft, tables
        # PATCH_EXCLUDE: a PATCH_ENTRY inside an excluded range is a hook, the only way into that range
        self.hooks = {a for a in PATCH_ENTRY if im.is_excluded(a)}
        self.excl_errors = []
        self.entries = sorted(hard | soft | self.hooks)
        self.entry_set = set(self.entries)
        self.unimpl = collections.Counter()
        self.dyn_jr = 0
        self.pre_entry = 0                      # functions whose code starts below their entry
        self.slot_targets = set()               # (function, address): branches into a delay slot
        self.need = set()
        self.ops = collections.Counter()
        self.mac_sites = self.find_mac_sites()

    def find_mac_sites(self):
        """VU0 ops whose MAC flags are read: for each cfc2 $vi17 (MAC) or $vi16 (status), the
        nearest earlier flag-setting FMAC op (add/sub/mul/madd/msub/opm forms, not vdiv/vsqrt/
        vrsqrt/vmove/vabs/vmax/vmini/vftoi/vitof). Flags are computed only there [verified
        2026-11-06, F&F: 34 of 39 reads are vmaddz; vrsqrt; cfc2 $vi17; andi 8, a zero-length
        check before normalising]."""
        sites = set()
        im = self.im
        for a in (a for lo, hi in im.texts for a in range(lo, hi, 4)):
            w = im.w(a)
            if w >> 26 == 0x12 and (w >> 21) & 31 == 2 and (w >> 11) & 31 in (16, 17):
                for k in range(1, 40):
                    p = a - 4 * k
                    if p < im.text_range(a)[0] or self.kind(im.w(p)) != 'none' or p in self.entry_set:
                        self.unimpl['MAC flags read past a branch or entry'] += 1
                        break
                    n = (self.name(p, im.w(p)) or '').split('.')[0]
                    if n.startswith(('vadd', 'vsub', 'vmul', 'vmadd', 'vmsub', 'vopm')):
                        sites.add(p)
                        break
        return sites

    def name(self, a, w):
        if w & 0xfc0007ff == 0x19:
            return 'multu'                  # rabbitizer refuses its third operand (rd = LO) [verified: TD3 has it]
        i = R.Instruction(w, a, R.InstrCategory.R5900)
        return i.getOpcodeName() if i.isValid() else None

    # ---- CFG walk (as in mipsc.py)
    def walk(self, entry, end):
        seen, labels, work = set(), set(), [entry]
        walked = set()      # walked as an instruction; seen also holds delay slots taken with their branch
        while work:
            a = work.pop()
            while True:
                if a in walked:
                    labels.add(a)
                    break
                if a in seen:
                    # a branch into another branch's delay slot: the slot runs on its own and execution
                    # goes on after it, so the walk must too (it stopped here before, losing the code
                    # after the slot when nothing else reached it; PS1 psxc.py found it, AC3 0x800a6340)
                    labels.add(a)
                    self.slot_targets.add((entry, a))
                if not self.im.in_text(a):
                    break
                seen.add(a)
                walked.add(a)
                w = self.im.w(a)
                k = self.kind(w)
                if k == 'none':
                    a += 4
                    if a in self.entry_set and a != entry and not (entry <= a < end):
                        break
                    if a >= end and a in self.entry_set:
                        break
                    continue
                if k == 'eret':
                    break
                tgt = self.target(a, w)
                seen.add(a + 4)
                if k == 'jr':
                    for t in self.tables.get(a, (0, []))[1]:
                        if self.local(t, entry, end):
                            labels.add(t)
                            work.append(t)
                    break
                if k in ('jalr', 'call', 'bal'):
                    a += 8
                    if a >= end and a in self.entry_set:
                        break
                    continue
                if tgt is not None and self.local(tgt, entry, end):
                    labels.add(tgt)
                    work.append(tgt)
                if k == 'j':
                    break
                a += 8
                if a >= end and a in self.entry_set:
                    break
        return seen, labels

    def local(self, t, entry, end):
        if t == entry or entry <= t < end:
            return True
        return t not in self.entry_set and self.im.in_text(t)

    def kind(self, w):
        op = w >> 26
        if op == 0:
            f = w & 63
            if f == 8: return 'jr'
            if f == 9: return 'jalr'
            return 'none'
        if op == 1:
            rt = (w >> 16) & 31
            if rt in (0, 1, 2, 3): return 'br'
            if rt in (16, 17, 18, 19): return 'bal'
            return 'none'
        if op == 2: return 'j'
        if op == 3: return 'call'
        if op in (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17):
            return 'j' if (op == 4 and (w >> 16) & 31 == 0 and (w >> 21) & 31 == 0) else 'br'
        if op in (0x10, 0x11, 0x12) and (w >> 21) & 31 == 8: return 'br'
        if w == 0x42000018: return 'eret'
        return 'none'

    def target(self, a, w):
        op = w >> 26
        if op in (2, 3):
            return (a & 0xf0000000) | ((w & 0x3ffffff) << 2)
        k = self.kind(w)
        if k in ('br', 'bal') or (k == 'j' and op == 4):
            return (a + 4 + (s16(w & 0xffff) << 2)) & 0xffffffff
        return None

    # ---- one function
    def into_excluded(self, a, t, how):
        """A transfer from a into an excluded range with no hook at t: a build error (never untranslated code)."""
        r = next((x for x in self.im.excluded if x[0] <= t < x[1]), None)
        self.excl_errors.append('%08x %s %08x inside PATCH_EXCLUDE range %08x-%08x, which has no PATCH_ENTRY hook there'
                                % (a, how, t, r[0], r[1]))
        return 'FELL_OFF(0x%08x);' % t

    def function(self, entry, end):
        if entry in self.hooks:                 # excluded code: only the hook's C
            return 'void f_%08x(CPU *c) {\n%s\n}' % (entry, PATCH_ENTRY[entry])
        seen, labels = self.walk(entry, end)
        addrs = sorted(seen)
        delay = set()
        for a in addrs:
            if self.kind(self.im.w(a)) not in ('none', 'eret'):
                delay.add(a + 4)
        out = ['void f_%08x(CPU *c) {' % entry]
        if entry in PATCH_ENTRY:
            out.append(PATCH_ENTRY[entry])
        # A loop body below the entry (pulled in by a backward branch) is emitted first in address
        # order: start at the entry, not at the body [verified 2026-11-24: TXR0's f_001b8120 began at
        # 0x1b80fc and stored through a stale a2 (0x26291e7), a crash in Quick Race; on earlier
        # runs a stray byte write]
        if addrs and addrs[0] != entry:
            out.append('goto L%08x;' % entry)
            self.need.add(entry)
            self.pre_entry += 1
        for idx, a in enumerate(addrs):
            if a in delay and a not in labels:
                continue
            if a in labels:
                out.append('L%08x:;' % a)
            if a in PATCH_JUMP:
                out.append('goto L%08x;' % PATCH_JUMP[a])
                self.need.add(PATCH_JUMP[a])
            w = self.im.w(a)
            s, nxt = self.emit(a, w, entry, end)
            out.append(s)
            if a in PATCH_AFTER:
                out.append(PATCH_AFTER[a])
            if nxt is not None:
                following = None
                for b in addrs[idx + 1:]:
                    if b not in delay or b in labels:
                        following = b
                        break
                if following != nxt:
                    if nxt in self.entry_set and nxt != entry:
                        out.append(self.tail(nxt))
                    elif nxt in seen:
                        out.append('goto L%08x;' % nxt)
                        self.need.add(nxt)
                    elif self.im.excluded and self.im.is_excluded(nxt):
                        out.append(self.into_excluded(a, nxt, 'runs on into'))
                    else:
                        out.append('FELL_OFF(0x%08x);' % nxt)
        out.append('}')
        text = '\n'.join(x for x in out if x)
        for n in sorted(self.need):
            if ('L%08x:;' % n) not in text:
                text = text.replace('/*%08x*/' % n, 'L%08x:; /*%08x*/' % (n, n), 1)
        self.need.clear()
        return text

    def tail(self, t):
        return '__attribute__((musttail)) return f_%08x(c);' % t

    def goto(self, t, entry, end, a=None):
        if self.local(t, entry, end):
            # backward branches deliver due interrupts: games spin on memory the VBLANK handler
            # changes [verified: loop at 0x14a3b0 waits on 0x609b6c]
            if a is not None and t <= a:
                return 'IRQ_CHECK(c); goto L%08x;' % t
            return 'goto L%08x;' % t
        if t in self.entry_set:
            return self.tail(t)
        if self.im.excluded and self.im.is_excluded(t):
            return self.into_excluded(a if a is not None else entry, t, 'jumps to')
        return '__attribute__((musttail)) return guest_fn(0x%08xu)(c);' % t

    def emit(self, a, w, entry, end):
        k = self.kind(w)
        tag = '/*%08x*/ ' % a
        if k == 'none':
            return tag + self.simple(a, w), a + 4
        if k == 'eret':
            return tag + 'cop0_eret(c); return;', None
        op = w >> 26
        dw = self.im.w(a + 4)
        ds = self.simple(a + 4, dw)
        if self.kind(dw) != 'none':
            self.unimpl['branch in delay slot'] += 1
            ds = 'UNIMPL(0x%08x, 0x%08x);' % (a + 4, dw)
        t = self.target(a, w)
        if op == 0 and w & 63 == 8:      # jr
            rs = (w >> 21) & 31
            if rs == 31:
                return tag + ds + ' return;', None
            tgts = [x for x in self.tables.get(a, (0, []))[1] if self.local(x, entry, end)]
            out = 'u32 jt = %s; %s ' % (G32(rs), ds)
            if tgts:
                out += 'switch (jt) { ' + ' '.join('case 0x%08x: goto L%08x;' % (x, x) for x in sorted(set(tgts))) + ' } '
            else:
                self.dyn_jr += 1
            out += '__attribute__((musttail)) return guest_fn(jt)(c);'
            return tag + '{ ' + out + ' }', None
        if op == 0 and w & 63 == 9:      # jalr
            rs, rd = (w >> 21) & 31, (w >> 11) & 31
            s = 'u32 jt = %s; %s %s guest_fn(jt)(c);' % (G32(rs), self.setG(rd, '0x%08xull' % (a + 8)), ds)
            return tag + '{ ' + s + ' }', a + 8
        if op == 3:                      # jal
            s = 'c->r[31].d[0] = 0x%08xull; %s ' % (a + 8, ds)
            if self.im.in_text(t) or t in self.hooks:
                s += 'f_%08x(c);' % t
            elif self.im.excluded and self.im.is_excluded(t):
                s += self.into_excluded(a, t, 'calls')
            else:
                s += 'UNIMPL(0x%08x, 0x%08x);' % (a, w)
            return tag + s, a + 8
        if op == 2 or k == 'j':
            return tag + ds + ' ' + self.goto(t, entry, end, a), None
        cond, likely, link = self.cond(w)
        go = self.goto(t, entry, end, a)
        s = '{ int t = %s; ' % cond
        if link:
            s += 'c->r[31].d[0] = 0x%08xull; ' % (a + 8)
            self.unimpl['bal'] += 1
        if likely:
            s += 'if (t) { %s %s } }' % (ds, go)
        else:
            s += '%s if (t) { %s } }' % (ds, go)
        return tag + s, a + 8

    def cond(self, w):
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        S, T, SS = G(rs), G(rt), GS64(rs)
        if op == 1:
            base = '(%s < 0)' % SS if rt & 1 == 0 else '(%s >= 0)' % SS
            return base, rt in (2, 3, 18, 19), rt >= 16
        if op in (4, 0x14): return '(%s == %s)' % (S, T), op == 0x14, False
        if op in (5, 0x15): return '(%s != %s)' % (S, T), op == 0x15, False
        if op in (6, 0x16): return '(%s <= 0)' % SS, op == 0x16, False
        if op in (7, 0x17): return '(%s > 0)' % SS, op == 0x17, False
        tf, lk = (w >> 16) & 1, bool((w >> 17) & 1)
        if op == 0x11: return ('c->fcc' if tf else '!c->fcc'), lk, False
        if op == 0x10: return ('cop0_cond(c)' if tf else '!cop0_cond(c)'), lk, False
        if op == 0x12: return ('vu0_busy(c)' if tf else '!vu0_busy(c)'), lk, False
        raise AssertionError

    def setG(self, n, e):
        return '' if n == 0 else 'c->r[%d].d[0] = %s;' % (n, e)

    def set32(self, n, e):
        """32-bit result, sign-extended into the 64-bit register (MIPS III rule)."""
        return '' if n == 0 else 'c->r[%d].d[0] = SX32(%s);' % (n, e)

    def bad(self, a, w, what):
        self.unimpl[what] += 1
        return 'UNIMPL(0x%08x, 0x%08x);' % (a, w)

    # ---- non-branch instructions
    def simple(self, a, w):
        if w == 0:
            return ''
        name = self.name(a, w)
        if name is None:
            # 0x00ff00ff at 0x105f80: a constant inside hand-written code, run as dsra32 $zero (a no-op)
            # [verified: the routine at 0x105f40 falls through it to jr ra at 0x105f90]
            if w >> 26 == 0 and (w >> 11) & 31 == 0 and w & 63 in (0, 2, 3, 0x38, 0x3a, 0x3b, 0x3c, 0x3e, 0x3f):
                return ''
            return self.bad(a, w, 'invalid %08x' % w)
        self.ops[name] += 1
        op = w >> 26
        rs, rt, rd, sa = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        imm, si = w & 0xffff, s16(w & 0xffff)
        S, T, S32, T32 = G(rs), G(rt), G32(rs), G32(rt)
        A = '(u32)(%s + %d)' % (G32(rs), si) if rs else '0x%08xu' % (si & 0xffffffff)
        # stack- and gp-relative accesses can never reach hardware registers [guess: the game
        # keeps its stack in RAM or scratchpad; checked at run time by the fast macros in debug]
        fast = rs in (28, 29)
        RDm = (lambda n: 'RDF%s' % n) if fast else (lambda n: 'RD%s' % n)
        WRm = (lambda n: 'WRF%s' % n) if fast else (lambda n: 'WR%s' % n)
        sg, s3 = self.setG, self.set32
        e = {
            # --- shifts (32-bit, sign-extended)
            'sll': lambda: s3(rd, '%s << %d' % (T32, sa)),
            'srl': lambda: s3(rd, '%s >> %d' % (T32, sa)),
            'sra': lambda: s3(rd, '(u32)((s32)%s >> %d)' % (T32, sa)),
            'sllv': lambda: s3(rd, '%s << (%s & 31)' % (T32, S32)),
            'srlv': lambda: s3(rd, '%s >> (%s & 31)' % (T32, S32)),
            'srav': lambda: s3(rd, '(u32)((s32)%s >> (%s & 31))' % (T32, S32)),
            'dsll': lambda: sg(rd, '%s << %d' % (T, sa)),
            'dsrl': lambda: sg(rd, '%s >> %d' % (T, sa)),
            'dsra': lambda: sg(rd, '(u64)((s64)%s >> %d)' % (T, sa)),
            'dsll32': lambda: sg(rd, '%s << %d' % (T, sa + 32)),
            'dsrl32': lambda: sg(rd, '%s >> %d' % (T, sa + 32)),
            'dsra32': lambda: sg(rd, '(u64)((s64)%s >> %d)' % (T, sa + 32)),
            'dsllv': lambda: sg(rd, '%s << (%s & 63)' % (T, S32)),
            'dsrlv': lambda: sg(rd, '%s >> (%s & 63)' % (T, S32)),
            'dsrav': lambda: sg(rd, '(u64)((s64)%s >> (%s & 63))' % (T, S32)),
            # --- arithmetic and logic
            'add': lambda: s3(rd, '%s + %s' % (S32, T32)),
            'addu': lambda: s3(rd, '%s + %s' % (S32, T32)),
            'sub': lambda: s3(rd, '%s - %s' % (S32, T32)),
            'subu': lambda: s3(rd, '%s - %s' % (S32, T32)),
            'dadd': lambda: sg(rd, '%s + %s' % (S, T)),
            'daddu': lambda: sg(rd, '%s + %s' % (S, T)),
            'dsub': lambda: sg(rd, '%s - %s' % (S, T)),
            'dsubu': lambda: sg(rd, '%s - %s' % (S, T)),
            'and': lambda: sg(rd, '%s & %s' % (S, T)),
            'or': lambda: sg(rd, '%s | %s' % (S, T)),
            'xor': lambda: sg(rd, '%s ^ %s' % (S, T)),
            'nor': lambda: sg(rd, '~(%s | %s)' % (S, T)),
            'slt': lambda: sg(rd, '(u64)(%s < %s)' % (GS64(rs), GS64(rt))),
            'sltu': lambda: sg(rd, '(u64)(%s < %s)' % (S, T)),
            'movz': lambda: 'if (%s == 0) %s' % (T, sg(rd, S) or ';'),
            'movn': lambda: 'if (%s != 0) %s' % (T, sg(rd, S) or ';'),
            'addi': lambda: s3(rt, '%s + %du' % (S32, si & 0xffffffff)),
            'addiu': lambda: s3(rt, '%s + %du' % (S32, si & 0xffffffff)),
            'daddi': lambda: sg(rt, '%s + %dll' % (S, si)),
            'daddiu': lambda: sg(rt, '%s + %dll' % (S, si)),
            'slti': lambda: sg(rt, '(u64)(%s < %dll)' % (GS64(rs), si)),
            'sltiu': lambda: sg(rt, '(u64)(%s < 0x%xull)' % (S, si & 0xffffffffffffffff)),
            'andi': lambda: sg(rt, '%s & 0x%xull' % (S, imm)),
            'ori': lambda: sg(rt, '%s | 0x%xull' % (S, imm)),
            'xori': lambda: sg(rt, '%s ^ 0x%xull' % (S, imm)),
            'lui': lambda: sg(rt, '0x%xull' % ((si << 16) & 0xffffffffffffffff)),
            # --- multiply and divide (pipeline 0 in lo/hi.d[0], pipeline 1 in d[1])
            'mult': lambda: 'MULT(c, 0, (s64)(s32)%s * (s32)%s, %d);' % (S32, T32, rd),
            'multu': lambda: 'MULT(c, 0, (u64)%s * %s, %d);' % (S32, T32, rd),
            'mult1': lambda: 'MULT(c, 1, (s64)(s32)%s * (s32)%s, %d);' % (S32, T32, rd),
            'multu1': lambda: 'MULT(c, 1, (u64)%s * %s, %d);' % (S32, T32, rd),
            'madd': lambda: 'MADD(c, 0, (s64)(s32)%s * (s32)%s, %d);' % (S32, T32, rd),
            'maddu': lambda: 'MADD(c, 0, (u64)%s * %s, %d);' % (S32, T32, rd),
            'madd1': lambda: 'MADD(c, 1, (s64)(s32)%s * (s32)%s, %d);' % (S32, T32, rd),
            'maddu1': lambda: 'MADD(c, 1, (u64)%s * %s, %d);' % (S32, T32, rd),
            'div': lambda: 'DIV(c, 0, %s, %s);' % (S32, T32),
            'divu': lambda: 'DIVU(c, 0, %s, %s);' % (S32, T32),
            'div1': lambda: 'DIV(c, 1, %s, %s);' % (S32, T32),
            'divu1': lambda: 'DIVU(c, 1, %s, %s);' % (S32, T32),
            'mfhi': lambda: sg(rd, 'c->hi.d[0]'),
            'mflo': lambda: sg(rd, 'c->lo.d[0]'),
            'mthi': lambda: 'c->hi.d[0] = %s;' % S,
            'mtlo': lambda: 'c->lo.d[0] = %s;' % S,
            'mfhi1': lambda: sg(rd, 'c->hi.d[1]'),
            'mflo1': lambda: sg(rd, 'c->lo.d[1]'),
            'mthi1': lambda: 'c->hi.d[1] = %s;' % S,
            'mtlo1': lambda: 'c->lo.d[1] = %s;' % S,
            'mfsa': lambda: sg(rd, '(u64)c->sa'),
            'mtsa': lambda: 'c->sa = %s & 15;' % S32,
            'mtsab': lambda: 'c->sa = (%s ^ %d) & 15;' % (S32, imm & 15),
            'mtsah': lambda: 'c->sa = ((%s ^ %d) & 7) << 1;' % (S32, imm & 7),
            # --- loads and stores
            'lb': lambda: sg(rt, '(u64)(s64)(s8)%s(%s)' % (RDm(8), A)),
            'lbu': lambda: sg(rt, '(u64)%s(%s)' % (RDm(8), A)),
            'lh': lambda: sg(rt, '(u64)(s64)(s16)%s(%s)' % (RDm(16), A)),
            'lhu': lambda: sg(rt, '(u64)%s(%s)' % (RDm(16), A)),
            'lw': lambda: s3(rt, '%s(%s)' % (RDm(32), A)),
            'lwu': lambda: sg(rt, '(u64)%s(%s)' % (RDm(32), A)),
            'ld': lambda: sg(rt, '%s(%s)' % (RDm(64), A)),
            'lq': lambda: ('%s(%s, &c->r[%d]);' % (RDm(128), A, rt)) if rt else '',
            'lwl': lambda: s3(rt, 'LWL(%s, %s)' % (A, T32)),
            'lwr': lambda: sg(rt, 'LWR64(%s, %s)' % (A, T)),
            'ldl': lambda: sg(rt, 'LDL(%s, %s)' % (A, T)),
            'ldr': lambda: sg(rt, 'LDR(%s, %s)' % (A, T)),
            'sb': lambda: '%s(%s, %s);' % (WRm(8), A, T32),
            'sh': lambda: '%s(%s, %s);' % (WRm(16), A, T32),
            'sw': lambda: '%s(%s, %s);' % (WRm(32), A, T32),
            'sd': lambda: '%s(%s, %s);' % (WRm(64), A, T),
            'sq': lambda: '%s(%s, &c->r[%d]);' % (WRm(128), A, rt),
            'swl': lambda: 'SWL(%s, %s);' % (A, T32),
            'swr': lambda: 'SWR(%s, %s);' % (A, T32),
            'sdl': lambda: 'SDL(%s, %s);' % (A, T),
            'sdr': lambda: 'SDR(%s, %s);' % (A, T),
            'lwc1': lambda: '%s = %s(%s);' % (FI(rt), RDm(32), A),
            'swc1': lambda: '%s(%s, %s);' % (WRm(32), A, FI(rt)),
            'lqc2': lambda: '%s(%s, &c->vf[%d]);' % (RDm(128), A, rt) if rt else '',
            'sqc2': lambda: '%s(%s, &c->vf[%d]);' % (WRm(128), A, rt),
            'cache': lambda: '', 'pref': lambda: '',
            # --- system
            'syscall': lambda: 'guest_syscall(c, 0x%08x);' % a,
            'break': lambda: 'guest_break(c, 0x%08x, %d);' % (a, (w >> 6) & 0xfffff),
            'sync': lambda: '', 'sync.l': lambda: '', 'sync.p': lambda: '',
            'mfc0': lambda: s3(rt, 'cop0_read(c, %d)' % rd),
            'mtc0': lambda: 'cop0_write(c, %d, %s);' % (rd, T32),
            'ei': lambda: 'guest_ei(c);', 'di': lambda: 'guest_di(c);',
            # --- FPU (COP1)
            'mfc1': lambda: s3(rt, FI(rd)),
            'mtc1': lambda: '%s = %s;' % (FI(rd), T32),
            'cfc1': lambda: s3(rt, 'CFC1(c, %d)' % rd),
            'ctc1': lambda: 'CTC1(c, %d, %s);' % (rd, T32),
        }.get(name)
        if e:
            return e()
        if op == 0x11:
            if name == 'c1' and (w >> 21) & 31 == 0x10 and w & 63 == 4:
                name = 'sqrt.s'   # R5900 sqrt.s with fs != 0 [verified 2026-11-18: F&F 0x46010084, 249 sites]
            return self.fpu(a, w, name)
        if op == 0x1c:
            return self.mmi(a, w, name, rs, rt, rd, sa)
        if op == 0x12:
            return self.cop2(a, w, name)
        return self.bad(a, w, name)

    def fpu(self, a, w, name):
        ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        D, S, T = FR(fd), FR(fs), FR(ft)
        e = {
            'add.s': '%s = FADD(%s, %s);' % (D, S, T),
            'sub.s': '%s = FADD(%s, -%s);' % (D, S, T),
            'mul.s': '%s = FPU(%s * %s);' % (D, S, T),
            'div.s': '%s = FDIV(c, %s, %s);' % (D, S, T),
            'sqrt.s': '%s = FSQRT(c, %s);' % (D, T),
            'rsqrt.s': '%s = FDIV(c, %s, sqrtf(fabsf(%s)));' % (D, S, T),
            'abs.s': '%s = %s & 0x7fffffffu;' % (FI(fd), FI(fs)),
            'neg.s': '%s = %s ^ 0x80000000u;' % (FI(fd), FI(fs)),
            'mov.s': '%s = %s;' % (FI(fd), FI(fs)),
            'adda.s': 'c->facc = FADD(%s, %s);' % (S, T),
            'suba.s': 'c->facc = FADD(%s, -%s);' % (S, T),
            'mula.s': 'c->facc = FPU(%s * %s);' % (S, T),
            'madd.s': '%s = FADD(c->facc, FPU(%s * %s));' % (D, S, T),
            'msub.s': '%s = FADD(c->facc, -FPU(%s * %s));' % (D, S, T),
            'madda.s': 'c->facc = FADD(c->facc, FPU(%s * %s));' % (S, T),
            'msuba.s': 'c->facc = FADD(c->facc, -FPU(%s * %s));' % (S, T),
            'max.s': '%s = FMAX(%s, %s);' % (D, S, T),
            'min.s': '%s = FMIN(%s, %s);' % (D, S, T),
            'cvt.w.s': '%s = CVT_W_S(%s);' % (FI(fd), S),
            'cvt.s.w': '%s = (float)(s32)%s;' % (D, FI(fs)),
            'c.f.s': 'c->fcc = 0;',
            'c.eq.s': 'c->fcc = %s == %s;' % (S, T),
            'c.lt.s': 'c->fcc = %s < %s;' % (S, T),
            'c.le.s': 'c->fcc = %s <= %s;' % (S, T),
        }.get(name)
        return e if e else self.bad(a, w, name)

    def mmi(self, a, w, name, rs, rt, rd, sa):
        """Parallel ops go to helpers in runtime/ee.h: MMI_<NAME>(c, rd, rs, rt[, sa])."""
        if name == 'paddub' and rt == 0:      # Metrowerks' 128-bit register move [verified: 0x1000ec]
            return ('c->r[%d] = %s;' % (rd, 'c->r[%d]' % rs if rs else '(Q){{0, 0}}')) if rd else ''
        if name in ('psllh', 'psrlh', 'psrah', 'psllw', 'psrlw', 'psraw'):
            return 'MMI_%s(c, %d, %d, %d);' % (name.upper(), rd, rt, sa)
        if name in ('pmfhl.lw', 'pmfhl.uw', 'pmfhl.slw', 'pmfhl.lh', 'pmfhl.sh', 'pmthl.lw'):
            return 'MMI_%s(c, %d, %d);' % (name.upper().replace('.', '_'), rd, rs)
        return 'MMI_%s(c, %d, %d, %d);' % (name.upper(), rd, rs, rt)

    def cop2(self, a, w, name):
        """VU0 macro mode, helpers in runtime/vu0.h. dest = xyzw mask (x = bit 3)."""
        rt, rd = (w >> 16) & 31, (w >> 11) & 31
        ft, fs, fd, dest = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, (w >> 21) & 15
        base = name.split('.')[0]
        if base == 'qmfc2': return 'if (%d) c->r[%d] = c->vf[%d];' % (rt, rt, rd)
        if base == 'qmtc2': return 'c->vf[%d] = c->r[%d]; VF0_FIX(c);' % (rd, rt)
        if base == 'cfc2': return self.set32(rt, 'CFC2(c, %d)' % rd)
        if base == 'ctc2': return 'CTC2(c, %d, %s);' % (rd, G32(rt))
        if base in ('vnop', 'vwaitq'): return ''
        if base in VU0_MACRO:      # integer ops, VU0 memory, the random register, micro calls: runtime/vu0_macro.c decodes the word
            return 'VU0_MACRO(c, 0x%08xu);' % w
        if base in ('vdiv', 'vsqrt', 'vrsqrt'):
            fsf, ftf = (w >> 21) & 3, (w >> 23) & 3
            return 'VU_%s(c, %d, %d, %d, %d);' % (base.upper(), fs, fsf, ft, ftf)
        if base in ('vmove', 'vmr32', 'vftoi0', 'vftoi4', 'vftoi12', 'vftoi15', 'vitof0', 'vitof4', 'vitof12', 'vitof15', 'vabs'):
            return 'VU_%s(c, %d, %d, %d);' % (base.upper(), dest, ft, fs)
        if base == 'vclipw':
            return 'VU_CLIPW(c, %d, %d);' % (fs, ft)
        if base in ('vopmula', 'vopmsub'):
            s = 'VU_%s(c, %d, %d, %d);' % (base.upper(), fd, fs, ft)
            if a in self.mac_sites:
                s += ' VU_MACF(c, 14, %s);' % ('ACC' if base == 'vopmula' else str(fd))
            return s
        # broadcast forms vaddx/vmuly/vmaddaz/vmaxx/vminix...: last letter is the lane
        for stem in ('vmadda', 'vmsuba', 'vmula', 'vadda', 'vsuba', 'vmadd', 'vmsub', 'vmul', 'vadd', 'vsub', 'vmax', 'vmini'):
            if base.startswith(stem):
                rest = base[len(stem):]
                acc = stem.endswith('a') and stem != 'vmula' or stem == 'vmula'
                acc = stem in ('vmadda', 'vmsuba', 'vmula', 'vadda', 'vsuba')
                if rest == '':
                    src = 'VF(c, %d)' % ft
                elif rest in ('x', 'y', 'z', 'w'):
                    src = 'BC(c, %d, %d)' % (ft, 'xyzw'.index(rest))
                elif rest == 'q':
                    src = 'BCQ(c)'
                elif rest == 'i':
                    src = 'BCI(c)'
                else:
                    break
                s = 'VU_%s(c, %d, %s, %d, %s);' % (stem[1:].upper(), dest, 'ACC' if acc else str(fd), fs, src)
                if a in self.mac_sites and stem not in ('vmax', 'vmini'):
                    s += ' VU_MACF(c, %d, %s);' % (dest, 'ACC' if acc else str(fd))
                return s
        return self.bad(a, w, name)


# -------------------------------------------------------------------------------- output

VU0_MACRO = {'viadd', 'visub', 'viaddi', 'viand', 'vior', 'vlqi', 'vsqi', 'vlqd', 'vsqd', 'vmtir', 'vmfir', 'vilwr', 'viswr',
             'vrnext', 'vrget', 'vrinit', 'vrxor', 'vcallms', 'vcallmsr'}


class changed_only:
    """Open for writing, but keep the old file (and its date) when nothing changed."""
    def __init__(self, path): self.path, self.parts = path, []
    def __enter__(self): return self
    def write(self, s): self.parts.append(s)
    def __exit__(self, *a):
        data = ''.join(self.parts)
        if os.path.exists(self.path) and open(self.path).read() == data:
            return
        with open(self.path, 'w') as f:
            f.write(data)


GEN_MARK = '/* Generated from the user\'s game files by tools/eec.py; never commit (the publishing audit checks). */\n'


class Program(Image):
    """Several images translated as one program (eec.py --image ...): the first is the main image (its code
    range is guest_table's, image.h describes it); each other image gets its own dispatch table in the range
    list (ee.h guest_ranges). ERX images are relocated to their address and every liberx import stub in any
    image is linked to the export tables the images provide (tools/liberx.py), before discovery."""

    def __init__(self, specs, config_code_end=None):
        Image.__init__(self, None)
        self.images = []                     # dicts: kind, path, name, base, data (bytearray), texts, entry
        self.more_entries = set()
        for k, spec in enumerate(specs):
            kind, _, rest = spec.partition(':')
            parts = rest.split(',')
            path, _, at = parts[0].partition('@')
            opts = dict(p.split('=', 1) for p in parts[1:] if '=' in p)
            d = open(path, 'rb').read()
            name = opts.get('name', os.path.splitext(os.path.basename(path))[0])
            if kind == 'elf':
                code_end = int(opts['code_end'], 0) if 'code_end' in opts else (config_code_end if k == 0 else None)
                im = Image(path, code_end)
                img = dict(kind='elf', path=path, name=name, base=im.base, data=im.m, texts=[im.text],
                           filesz=im.filesz, entry=im.entry)
            elif kind == 'raw':
                base = int(at, 0)
                end = int(opts['code_end'], 0) if 'code_end' in opts else base + len(d)
                img = dict(kind='raw', path=path, name=name, base=base, data=bytearray(d), texts=[(base, end)],
                           filesz=len(d), entry=int(opts['entry'], 0) if 'entry' in opts else None)
                # more_code=LO-HI[+LO-HI...]: code after the data too (TD3's C++ static constructors, 0x49e800-0x49ebb0)
                for r in filter(None, opts.get('more_code', '').split('+')):
                    img['texts'].append(tuple(int(v, 0) for v in r.split('-')))
            elif kind == 'erx':
                base = int(at, 0)
                m, entry, code = liberx.place_erx(d, base)
                img = dict(kind='erx', path=path, name=name, base=base, data=bytearray(m), texts=code or [(base, base)],
                           filesz=len(m), entry=entry)
            else:
                raise SystemExit('--image %s: the kind is elf, raw or erx' % spec)
            self.images.append(img)
        self.mem = liberx.Mem()
        for img in self.images:
            self.mem.add(img['base'], img['data'])
        self.linked, self.unlinked = liberx.link(self.mem)
        main = self.images[0]
        self.base, self.m, self.filesz = main['base'], main['data'], main['filesz']
        self.end = main['base'] + len(main['data'])
        self.entry = main['entry'] if main['entry'] is not None else main['texts'][0][0]
        self.text = (main['texts'][0][0], main['texts'][-1][1])
        self.segs = [(img['base'], img['data']) for img in self.images]
        self.texts = sorted(r for img in self.images for r in img['texts'] if r[1] > r[0])
        self.datas = []
        for img in self.images:
            lo, hi = img['base'], img['base'] + img['filesz']
            for a, b in sorted(img['texts']):
                if a > lo:
                    self.datas.append((lo, a))
                lo = max(lo, b)
            if hi > lo:
                self.datas.append((lo, hi))
            if img['entry'] is not None:
                self.more_entries.add(img['entry'])
        for lib in liberx.exports(self.mem).values():
            self.more_entries |= {e for e in lib['entries'] if self.in_text(e)}
        self.excluded = []

    def image_of(self, a):
        for img in self.images:
            if img['base'] <= a < img['base'] + len(img['data']):
                return img
        return None


def main():
    args = sys.argv[1:]
    specs = []
    while args and args[0] == '--image':
        specs.append(args[1])
        args = args[2:]
    path, out = (None, args[0]) if specs else (args[0], args[1])
    cfg = args[1] if specs and len(args) > 1 else (args[2] if not specs and len(args) > 2 else None)
    if cfg:
        load_config(cfg)
    os.makedirs(out, exist_ok=True)
    im = Program(specs, CONFIG['code_end']) if specs else Image(path, CONFIG['code_end'])
    if PATCH_EXCLUDE:
        im.exclude(PATCH_EXCLUDE)
    tables, unresolved = jump_tables(im)
    one_reg = more_tables(im, tables, unresolved)
    hard, soft = find_entries(im, tables)
    tr = Trans(im, hard, soft, tables)
    ents = tr.entries
    bodies = []
    for i, e in enumerate(ents):
        end = min(ents[i + 1], im.text_range(e)[1]) if i + 1 < len(ents) else im.text_range(e)[1]
        if e in tr.hooks:
            end = e
        bodies.append(tr.function(e, end))
    if tr.excl_errors:
        raise SystemExit('eec.py: code reaches excluded ranges with no hook:\n  ' + '\n  '.join(sorted(set(tr.excl_errors))))
    with changed_only(os.path.join(out, 'funcs.h')) as f:
        f.write(GEN_MARK + '#include "ee.h"\n' + ''.join(h + '\n' for h in HOOKS) + ''.join('void f_%08x(CPU *c);\n' % e for e in ents))
    n = 0
    for i in range(0, len(bodies), FILE_FUNCS):
        with changed_only(os.path.join(out, 'f_%03d.c' % n)) as f:
            f.write(GEN_MARK + '#include "funcs.h"\n\n' + '\n\n'.join(bodies[i:i + FILE_FUNCS]) + '\n')
        n += 1
    with changed_only(os.path.join(out, 'dispatch.c')) as f:
        f.write(GEN_MARK + '#include "funcs.h"\n')
        f.write('const u32 guest_text_start = 0x%08x, guest_text_end = 0x%08x;\n' % im.text)
        f.write('const guest_fn_t guest_table[0x%x] = {\n' % ((im.text[1] - im.text[0]) // 4))
        for e in ents:
            if im.text[0] <= e < im.text[1]:
                f.write('[0x%x] = f_%08x,\n' % ((e - im.text[0]) // 4, e))
        f.write('};\n')
        if specs:                                    # the other images: one table each, found by guest_fn_slow
            ranges = []
            for k, img in enumerate(im.images[1:], 1):
                lo = min(r[0] for r in img['texts']); hi = max(r[1] for r in img['texts'])
                if hi <= lo:
                    continue
                f.write('static const guest_fn_t table_%d[0x%x] = {\n' % (k, (hi - lo) // 4))
                for e in ents:
                    if lo <= e < hi:
                        f.write('[0x%x] = f_%08x,\n' % ((e - lo) // 4, e))
                f.write('};\n')
                ranges.append('{ 0x%08x, 0x%08x, table_%d }' % (lo, hi, k))
            f.write('const GuestRange guest_ranges[] = { %s };\nconst u32 guest_n_ranges = %d;\n'
                    % (', '.join(ranges) or '{ 0, 0, 0 }', len(ranges)))
    with changed_only(os.path.join(out, 'image.h')) as f:
        f.write(GEN_MARK + '#define GUEST_BASE 0x%08xu\n#define GUEST_END 0x%08xu\n#define GUEST_FILE_END 0x%08xu\n#define GUEST_ENTRY 0x%08xu\n'
                % (im.base, im.end, im.base + im.filesz, im.entry))
    if specs:
        # every image's address, size and final bytes' hash (python2/runtime/erx.c places ERX images and checks
        # them against this); the final bytes of each ERX image in images/ (game material: gen/ only)
        os.makedirs(os.path.join(out, 'images'), exist_ok=True)
        with changed_only(os.path.join(out, 'erx_table.c')) as f:
            f.write(GEN_MARK + '#include "ee.h"\n#include "erx.h"\nconst ErxImage erx_images[] = {\n')
            for img in im.images:
                f.write('    { "%s", %d, 0x%08x, 0x%x, 0x%016xull },\n' % (img['name'], img['kind'] == 'erx', img['base'],
                                                                         len(img['data']), liberx.fnv64(img['data'])))
            f.write('};\nconst u32 erx_n_images = %d;\n' % len(im.images))
        for img in im.images:
            if img['kind'] == 'erx':
                with open(os.path.join(out, 'images', img['name'] + '.bin'), 'wb') as g:
                    g.write(img['data'])
    with open(os.path.join(out, 'report.txt'), 'w') as f:
        f.write('entries: %d (hard %d, soft %d)\n' % (len(ents), len(hard), len(soft)))
        f.write('jump tables: %d, unresolved jr sites: %d, dynamic jr emitted: %d\n' % (len(tables), len(unresolved), tr.dyn_jr))
        if one_reg:
            f.write('jump tables with one address register or from PATCH_TABLES: %d\n' % one_reg)
        f.write('functions entered past code below them: %d\n' % tr.pre_entry)
        f.write('branches into a delay slot: %d%s\n' % (len(tr.slot_targets), ''.join(' %08x@%08x' % (b, e) for e, b in sorted(tr.slot_targets)[:20])))
        for u in unresolved:
            f.write('  unresolved jr %08x\n' % u)
        f.write('code %#x-%#x  image end %#x  entry %#x\n' % (im.text[0], im.text[1], im.end, im.entry))
        if specs:
            for img in im.images:
                f.write('image %s %s at %#x, %#x bytes, code %s\n' % (img['kind'], img['name'], img['base'], len(img['data']),
                                                                    ' '.join('%#x-%#x' % r for r in img['texts'])))
            f.write('liberx stubs linked: %d, left: %d\n' % (im.linked, len(im.unlinked)))
            for a, lib, idx, why in im.unlinked:
                f.write('  stub %08x %s #%d: %s\n' % (a, lib, idx, why))
        if PATCH_EXCLUDE:
            f.write('excluded: %s; hooks: %s\n' % (' '.join('%#x-%#x' % r for r in im.excluded), ' '.join('%#x' % h for h in sorted(tr.hooks))))
        for k, v in tr.unimpl.most_common():
            f.write('UNIMPL %s: %d\n' % (k, v))
        f.write('mnemonics: %s\n' % ' '.join(sorted(tr.ops)))
    with open(os.path.join(out, 'entries.txt'), 'w') as f:
        for e in ents:
            f.write('%08x %s\n' % (e, 'hard' if e in hard else 'hook' if e in tr.hooks else 'soft'))
    print(open(os.path.join(out, 'report.txt')).read())


if __name__ == '__main__':
    main()
