#!/usr/bin/env python3
"""Allegrex (PSP MIPS + VFPU) to C translator (AntStation Toolkit, PSP layer).

    mipsc.py EBOOT.elf OUTDIR [CONFIG_DIR] [--base 0x08804000]

Writes OUTDIR/image.bin (the relocated module), image.h, f_NNN.c (one C function per guest
function), dispatch.c (guest address -> C function) and report.txt. Guest memory is reached
through the GS segment, see runtime/cpu.h.

CONFIG_DIR (the game's config/) may hold patches.py (PATCH_ENTRY / PATCH_AFTER: address -> C,
PATCH_JUMP: address -> where to continue, HOOKS: C prototypes for the functions they call, which
go into funcs.h) and extra_entries.txt (function starts found at run time, one hex address a
line), as tools/eec.py takes them on the PS2 side. patches.py may also set LOOP_HOOK (off by default):
True or a count N puts a safe point on every backward branch, LOOP_POLL in runtime/cpu.h, which calls
k_loop_poll every N (default 4096) back edges to run due interrupts and let a higher-priority thread in.
"""
import os, struct, sys, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pspelf import Elf
import hashlib, re

FILE_FUNCS = 400

# Where the port adds to the game: C run right after the instruction at an address (with its delay
# slot), C run first in a function, and code left out (address -> where to continue). Set per game from
# CONFIG_DIR/patches.py; each hook is documented where the game defines it.
PATCH_AFTER, PATCH_ENTRY, PATCH_JUMP, HOOKS = {}, {}, {}, []
CONFIG = {'dir': None}
# LOOP_HOOK: 0 = off (the generated code is exactly as without it), else back edges between polls
LOOP = {'every': 0}


def load_config(d):
    CONFIG['dir'] = d
    p = os.path.join(d, 'patches.py')
    if os.path.exists(p):
        ns = {}
        exec(open(p).read(), ns)
        PATCH_ENTRY.update(ns.get('PATCH_ENTRY', {}))
        PATCH_AFTER.update(ns.get('PATCH_AFTER', {}))
        PATCH_JUMP.update(ns.get('PATCH_JUMP', {}))
        HOOKS.extend(ns.get('HOOKS', []))
        h = ns.get('LOOP_HOOK', False)
        LOOP['every'] = 0 if not h else 4096 if h is True else int(h)


def s16(x): return x - 0x10000 if x & 0x8000 else x


class Image:
    def __init__(self, path, base):
        self.e = e = Elf(path)
        # A fixed-address program (ELF EXEC, like Rock Band Unplugged's) has absolute addresses and no relocations:
        # pointers are found by scanning instead (scan_pointers). A PRX is relocated to `base`.
        self.exec = e.type == 2
        segs = [p for p in e.ph if p[0] == 1]
        if self.exec:
            base = min(p[2] for p in segs)
        self.base = base
        org = base if self.exec else 0          # subtract from an ELF address to get an image offset
        self.size = max(p[2] - org + p[5] for p in segs)
        self.m = bytearray(self.size)
        for p in segs:
            self.m[p[2] - org:p[2] - org + p[4]] = e.d[p[1]:p[1] + p[4]]
        self.orig = bytes(self.m)
        self.segva = [base + p[2] - org for p in segs]
        self.relocs = {}          # image offset -> type
        self.ptrs = {}            # image offset of a 32-bit pointer -> target address
        self.hilo_targets = set()
        self.apply()
        t = e.sh[e.names.index('.text')]
        lo, hi = t[3], t[3] + t[5]
        # .init and .fini sit either side of .text in a fixed-address program and are called (crt0 calls _init)
        for nm in ('.init', '.fini'):
            if nm in e.names:
                x = e.sh[e.names.index(nm)]
                lo, hi = min(lo, x[3]), max(hi, x[3] + x[5])
        self.text = (base + lo - org, base + hi - org)
        self.stubs = {}           # address -> (lib, nid)
        for i in e.imports():
            for k, n in enumerate(i['nids']):
                self.stubs[base + i['stub'] - org + k * 8] = (i['name'], n)
        self.gp = struct.unpack_from('<I', self.m, e.modinfo_va() - org + 32)[0]   # (relocated) module info
        self.entry = e.entry - org + base
        if self.exec:
            self.scan_pointers()

    def scan_pointers(self):
        """Without relocations: every aligned word in the data sections that holds a .text address counts as a pointer
        (vtables, callbacks, jump tables), and every lui/addiu or lui/ori pair in .text that builds one as a hi/lo target.
        A false find costs only a split function (a fall into an entry is a tail call), never wrong code."""
        e = self.e
        for s, n in zip(e.sh, e.names):
            if not (s[2] & 2) or (s[2] & 4) or s[1] == 8 or n == '.eh_frame':   # allocated, not code, not bss
                continue
            for a in range(s[3] & ~3, s[3] + s[5] - 3, 4):
                v = self.w(a)
                if self.in_text(v) and not v & 3:
                    self.ptrs[a - self.base] = v
        hi = {}                   # register -> (value, address set)
        clobber_after = False     # a call's clobbers take effect after its delay slot (pointers are often built there)
        for a in range(self.text[0], self.text[1], 4):
            w = self.w(a)
            if clobber_after:
                clobber_after = False
                pending_clobber = True
            else:
                pending_clobber = False
            op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
            if op == 0xf:
                hi[rt] = ((w & 0xffff) << 16, a)
                continue
            if op in (9, 0xd) and rs in hi and a - hi[rs][1] <= 4096:     # saved registers hold a lui for long stretches
                v = (hi[rs][0] + (s16(w & 0xffff) if op == 9 else w & 0xffff)) & 0xffffffff
                if self.in_text(v) and not v & 3:
                    self.hilo_targets.add(v)
            # a later write of the register ends what its lui said
            if op == 0:
                hi.pop((w >> 11) & 31, None)
            elif op in (8, 9, 0xa, 0xb, 0xc, 0xd, 0xe, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26):
                hi.pop(rt, None)
            elif op == 3:
                clobber_after = True
            if pending_clobber:
                for r in (2, 3, 4, 5, 6, 7, 31):
                    hi.pop(r, None)

    def apply(self):
        e = self.e
        rels = []
        for s, n in zip(e.sh, e.names):
            if s[1] == 0x700000a0:
                ent = [struct.unpack_from('<II', e.d, s[4] + k) for k in range(0, s[5], 8)]
                rels.append(ent)
        for ent in rels:
            for i, (off, info) in enumerate(ent):
                typ, oph, aph = info & 0xff, (info >> 8) & 0xff, (info >> 16) & 0xff
                at = self.segva[oph] + off - self.base
                to = self.segva[aph]
                w = struct.unpack_from('<I', self.orig, at)[0]
                self.relocs[at] = typ
                if typ == 2:
                    v = (w + to) & 0xffffffff
                    self.ptrs[at] = v
                elif typ == 4:
                    # jal/j: the 26-bit field holds a word address relative to the segment
                    v = (w & 0xfc000000) | ((((w & 0x3ffffff) << 2) + to) >> 2 & 0x3ffffff)
                elif typ == 5:
                    lo = None
                    for off2, info2 in ent[i + 1:]:
                        if info2 & 0xff == 6:
                            at2 = self.segva[(info2 >> 8) & 0xff] + off2 - self.base
                            lo = s16(struct.unpack_from('<I', self.orig, at2)[0] & 0xffff)
                            break
                    assert lo is not None
                    full = ((w & 0xffff) << 16) + lo + to
                    self.hilo_targets.add(full & 0xffffffff)
                    v = (w & 0xffff0000) | (((full + 0x8000) >> 16) & 0xffff)
                elif typ == 6:
                    v = (w & 0xffff0000) | ((w + to) & 0xffff)
                else:
                    raise SystemExit('reloc type %d' % typ)
                struct.pack_into('<I', self.m, at, v & 0xffffffff)

    def w(self, a):
        return struct.unpack_from('<I', self.m, a - self.base)[0]

    def in_text(self, a):
        return hasattr(self, 'text') and self.text[0] <= a < self.text[1]


# -------------------------------------------------------------------------------- analysis

def gpr_dest(w):
    """The general register an instruction writes, or None (approximate: enough for following a base register)."""
    op = w >> 26
    if op == 0:
        f = w & 63
        if f in (8, 0x0c, 0x0d, 0x18, 0x19, 0x1a, 0x1b, 0x11, 0x13):     # jr, syscall, break, mult/div, mthi/mtlo
            return None
        return (w >> 11) & 31
    if op in (8, 9, 0xa, 0xb, 0xc, 0xd, 0xe, 0xf, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26):
        return (w >> 16) & 31
    if op == 3:
        return 31
    if op == 0x11 and (w >> 21) & 31 in (0, 2):                            # mfc1, cfc1
        return (w >> 16) & 31
    return None


def jump_tables(im):
    """For each `jr rX` (X != ra), find the table it indexes: the last lui+lo pair before it
    that points outside .text and starts a run of relocated words pointing into .text."""
    tables = {}
    table_words = set()
    for a in range(im.text[0], im.text[1], 4):
        w = im.w(a)
        if w >> 26 == 0 and w & 63 == 8 and (w >> 21) & 31 != 31:
            found = None
            hi = {}
            for b in range(a - 4, max(a - 80, im.text[0]) - 4, -4):
                x = im.w(b)
                if (x >> 26) in (9, 0x23):     # addiu/lw with a relocated low half
                    if im.exec or im.relocs.get(b - im.base) == 6:
                        rs = (x >> 21) & 31
                        lo = s16(x & 0xffff)
                        for c in range(b - 4, max(b - 64, im.text[0]) - 4, -4):
                            y = im.w(c)
                            if y >> 26 == 0xf and (y >> 16) & 31 == rs:
                                v = (((y & 0xffff) << 16) + lo) & 0xffffffff
                                if not im.in_text(v) and im.base <= v < im.base + im.size:
                                    found = v
                                break
                            if im.exec and gpr_dest(y) == rs:
                                # the base was rewritten after any lui: only `addu rs, rs, index` keeps the lui's value in it
                                if y >> 26 == 0 and y & 63 == 0x21 and rs in ((y >> 21) & 31, (y >> 16) & 31):
                                    continue
                                break
                        if found:
                            break
            if found is None:
                continue
            # Without relocations the run of text pointers can continue past the table into vtables and callback
            # arrays, so bound it by the switch's own range check (sltiu rX, rY, N) before the jump, else by distance.
            limit = None
            if im.exec:
                for b in range(a - 4, max(a - 128, im.text[0]) - 4, -4):
                    x = im.w(b)
                    if x >> 26 == 0xb:
                        limit = x & 0xffff
                        break
            t = []
            p = found
            while (p - im.base) in im.ptrs and im.in_text(im.ptrs[p - im.base]):
                if limit is not None and len(t) >= limit:
                    break
                if im.exec and limit is None and abs(im.ptrs[p - im.base] - a) > 0x8000:
                    break
                t.append(im.ptrs[p - im.base])
                table_words.add(p - im.base)
                p += 4
            if t:
                tables[a] = sorted(set(t))
    return tables, table_words


def find_entries(im, table_words):
    hard = {im.entry}
    for a in range(im.text[0], im.text[1], 4):
        w = im.w(a)
        if w >> 26 == 3:
            hard.add((a & 0xf0000000) | ((w & 0x3ffffff) << 2))
    soft = set()
    for off, v in im.ptrs.items():
        if off not in table_words and im.in_text(v):
            soft.add(v)
    for v in im.hilo_targets:
        if im.in_text(v):
            soft.add(v)
    # entries learnt from runs ("jump to unknown guest address"): code only reached by computed pointers
    extra = os.path.join(CONFIG['dir'] or '', 'extra_entries.txt')
    if CONFIG['dir'] and os.path.exists(extra):
        for line in open(extra):
            line = line.split('#')[0].strip()
            if line:
                hard.add(int(line, 16))
    hard = {x for x in hard if x not in im.stubs and im.in_text(x)}
    soft = {x & ~3 for x in soft if x not in im.stubs}
    return hard, soft


# -------------------------------------------------------------------------------- VFPU tables

def vec_regs(reg, n):
    mtx, col = (reg >> 2) & 7, reg & 3
    transpose = (reg >> 5) & 1
    if n == 1:
        row, transpose = (reg >> 5) & 3, 0
    elif n == 2:
        row = (reg >> 5) & 2
    elif n == 3:
        row = (reg >> 6) & 1
    else:
        row = (reg >> 5) & 2
    out = []
    for i in range(n):
        idx = mtx * 4
        if transpose:
            idx += ((row + i) & 3) + col * 32
        else:
            idx += col + ((row + i) & 3) * 32
        out.append(idx)
    return out


def mat_regs(reg, n):
    """Returns m[c][r]: c is the column (or the row of a transposed matrix) [verified against
    the naming of M000/E000: bit 5 swaps rows and columns]."""
    mtx, col = (reg >> 2) & 7, reg & 3
    transpose = (reg >> 5) & 1
    row = (reg >> 5) & 2 if n != 3 else (reg >> 6) & 1
    m = [[0] * n for _ in range(n)]
    for j in range(n):
        for i in range(n):
            idx = mtx * 4
            if transpose:
                idx += ((row + i) & 3) + ((col + j) & 3) * 32
            else:
                idx += ((col + j) & 3) + ((row + i) & 3) * 32
            m[j][i] = idx
    return m


CST = ['0.0f', '3.4028235e38f', '1.41421356237f', '0.70710678118f', '1.12837916709f', '0.63661977236f',
       '0.31830988618f', '0.78539816339f', '1.57079632679f', '3.14159265359f', '2.71828182846f',
       '1.44269504089f', '0.43429448190f', '0.69314718056f', '2.30258509299f', '6.28318530718f',
       '0.52359877560f', '0.30102999566f', '3.32192809489f', '0.86602540378f']


def F(i): return 'c->v[%d]' % i
def VI(i): return 'c->vi[%d]' % i


class Trans:
    def __init__(self, im, hard, soft, tables):
        self.im = im
        self.hard, self.soft, self.tables = hard, soft, tables
        self.entries = sorted(hard | soft)
        self.unimpl = collections.Counter()
        self.used_stubs = set()
        self.dyn_jr = 0

    def hle(self, a):
        lib, nid = self.im.stubs[a]
        self.used_stubs.add(a)
        return 'hle_%08x' % nid

    # ---- CFG walk
    def walk(self, entry, end):
        """Addresses reachable in the function at entry. Branches to other function entries
        become tail calls, everything else is local."""
        seen, labels, work = set(), set(), [entry]
        walked = set()             # walked as an instruction; seen also holds delay slots taken with their branch
        while work:
            a = work.pop()
            while True:
                if a in walked:
                    labels.add(a)
                    break
                if a in seen:
                    # a branch into another branch's delay slot: the slot runs on its own and execution goes on after
                    # it, so the walk must too (found by the PS1 translator in Ace Combat 3; no PSP game seen with one)
                    labels.add(a)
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
                if k == 'bad':
                    break
                tgt = self.target(a, w)
                seen.add(a + 4)
                if k == 'jr':
                    for t in self.tables.get(a, []):
                        if self.local(t, entry, end):
                            labels.add(t)
                            work.append(t)
                    break
                if k == 'jalr' or k == 'call' or k == 'bal':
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
        if op in (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17): return 'br' if not (op == 4 and (w >> 16) & 31 == 0 and (w >> 21) & 31 == 0) else 'j'
        if op == 0x11 and (w >> 21) & 31 == 8: return 'br'
        if op == 0x12 and (w >> 21) & 31 == 8: return 'br'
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
    def function(self, entry, end):
        seen, labels = self.walk(entry, end)
        addrs = sorted(seen)
        delay = set()
        for a in addrs:
            if self.kind(self.im.w(a)) not in ('none', 'bad'):
                delay.add(a + 4)
        out = ['void f_%08x(CPU *c) {' % entry]
        if entry in PATCH_ENTRY:
            out.append(PATCH_ENTRY[entry])
        # code below the entry (reached by a branch back past it, when the entry is a guessed start inside a bigger
        # function) is emitted first, so execution must jump to the entry
        if addrs and addrs[0] != entry:
            out.append('goto L%08x;' % entry)
            labels.add(entry)
        prev_end = None
        for idx, a in enumerate(addrs):
            if a in delay and a not in labels:
                continue
            if prev_end is not None and a != prev_end:
                out.append('goto L%08x;' % a if False else '')
            if a in labels:
                out.append('L%08x:;' % a)
                # a delay slot reached by a branch runs on its own and falls through
            if a in PATCH_JUMP:
                out.append('goto L%08x;' % PATCH_JUMP[a])
                self.need.add(PATCH_JUMP[a])
            w = self.im.w(a)
            s, nxt = self.emit(a, w, entry, end, seen)
            out.append(s)
            if a in PATCH_AFTER:
                out.append(PATCH_AFTER[a])
            prev_end = nxt
            # falling out of the walked range: continue where the code continues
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
                        labels_needed = nxt
                        out.append('goto L%08x;' % nxt)
                        self.need.add(nxt)
                    else:
                        out.append('FELL_OFF(0x%08x);' % nxt)
        out.append('}')
        text = '\n'.join(x for x in out if x)
        # labels used by a fall-through goto but not emitted as branch targets
        for n in sorted(self.need):
            if ('L%08x:;' % n) not in text:
                text = text.replace('/*%08x*/' % n, 'L%08x:; /*%08x*/' % (n, n), 1)
        self.need.clear()
        return text

    need = set()

    def tail(self, t):
        if t in self.im.stubs:
            return '%s(c); return;' % self.hle(t)
        return '__attribute__((musttail)) return f_%08x(c);' % t

    def goto(self, t, entry, end, a=None):
        if self.local(t, entry, end):
            # LOOP_HOOK: a safe point on each backward branch, as eec.py's IRQ_CHECK on the PS2 side
            if LOOP['every'] and a is not None and t <= a:
                return 'LOOP_POLL(c); goto L%08x;' % t
            return 'goto L%08x;' % t
        return self.tail(t)

    def R(self, n):
        return '0u' if n == 0 else 'c->r[%d]' % n

    def setR(self, n, e):
        if n == 0:
            return ''
        return 'c->r[%d] = %s;' % (n, e)

    def emit(self, a, w, entry, end, seen):
        """Returns C for the instruction at a (with its delay slot) and the next address, or
        None if control does not continue."""
        k = self.kind(w)
        tag = '/*%08x*/ ' % a
        if k == 'none':
            return tag + self.simple(a, w), a + 4
        if k == 'bad':
            return tag + 'UNIMPL(0x%08x, 0x%08x);' % (a, w), None
        op = w >> 26
        ds = self.simple(a + 4, self.im.w(a + 4))
        if self.kind(self.im.w(a + 4)) != 'none':
            self.unimpl['branch in delay slot'] += 1
            ds = 'UNIMPL(0x%08x, 0x%08x);' % (a + 4, self.im.w(a + 4))
        t = self.target(a, w)
        if op == 0 and w & 63 == 8:      # jr
            rs = (w >> 21) & 31
            if rs == 31:
                return tag + ds + ' return;', None
            tgts = [x for x in self.tables.get(a, []) if self.local(x, entry, end)]
            out = 'u32 jt = %s; %s ' % (self.R(rs), ds)
            if tgts:
                out += 'switch (jt) { ' + ' '.join('case 0x%08x: goto L%08x;' % (x, x) for x in tgts) + ' } '
            else:
                self.dyn_jr += 1
            out += '__attribute__((musttail)) return guest_fn(jt)(c);'
            return tag + '{ ' + out + ' }', None
        if op == 0 and w & 63 == 9:      # jalr
            rs, rd = (w >> 21) & 31, (w >> 11) & 31
            s = 'u32 jt = %s; %s %s guest_fn(jt)(c);' % (self.R(rs), self.setR(rd, '0x%08xu' % (a + 8)), ds)
            return tag + '{ ' + s + ' }', a + 8
        if op == 3:                      # jal
            s = 'c->r[31] = 0x%08xu; %s ' % (a + 8, ds)
            if t in self.im.stubs:
                s += '%s(c);' % self.hle(t)
            elif self.im.in_text(t):
                s += 'f_%08x(c);' % t
            else:
                s += 'UNIMPL(0x%08x, 0x%08x);' % (a, w)
            return tag + s, a + 8
        if op == 2 or k == 'j':
            return tag + ds + ' ' + self.goto(t, entry, end, a), None
        cond, likely, link = self.cond(w)
        go = self.goto(t, entry, end, a)
        s = '{ int t = %s; ' % cond
        if link:
            s += 'c->r[31] = 0x%08xu; ' % (a + 8)
        if link and t in self.entry_set:     # bal to a function: a call
            s += 'if (t) { %s f_%08x(c); %s} else { %s }' % (ds, t, 'goto L%08x; ' % (a + 8), ds)
            self.need.add(a + 8)
            s += ' }'
            return tag + s, a + 8
        if likely:
            s += 'if (t) { %s %s } }' % (ds, go)
        else:
            s += '%s if (t) { %s } }' % (ds, go)
        return tag + s, a + 8

    def cond(self, w):
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        S, T = self.R(rs), self.R(rt)
        SS = '(s32)%s' % S
        if op == 1:
            base = '(%s < 0)' % SS if rt & 1 == 0 else '(%s >= 0)' % SS
            return base, rt in (2, 3, 18, 19), rt >= 16
        if op in (4, 0x14): return '(%s == %s)' % (S, T), op == 0x14, False
        if op in (5, 0x15): return '(%s != %s)' % (S, T), op == 0x15, False
        if op in (6, 0x16): return '(%s <= 0)' % SS, op == 0x16, False
        if op in (7, 0x17): return '(%s > 0)' % SS, op == 0x17, False
        if op == 0x11:
            tf, lk = (w >> 16) & 1, (w >> 17) & 1
            return ('c->fcc' if tf else '!c->fcc'), bool(lk), False
        if op == 0x12:
            tf, lk, cc = (w >> 16) & 1, (w >> 17) & 1, (w >> 18) & 7
            e = '((c->vc[3] >> %d) & 1)' % cc
            return (e if tf else '!' + e), bool(lk), False
        raise AssertionError

    # ---- non-branch instructions
    def simple(self, a, w):
        op = w >> 26
        rs, rt, rd, sa = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        f = w & 63
        imm = w & 0xffff
        si = s16(imm)
        S, T = self.R(rs), self.R(rt)
        SS, ST = '(s32)' + S, '(s32)' + T
        sr = self.setR
        if op == 0:
            if f == 0:
                if w == 0: return ''
                return sr(rd, '%s << %d' % (T, sa))
            if f == 2:
                if rs == 1: return sr(rd, 'ROR(%s, %d)' % (T, sa))
                return sr(rd, '%s >> %d' % (T, sa))
            if f == 3: return sr(rd, '(u32)(%s >> %d)' % (ST, sa))
            if f == 4: return sr(rd, '%s << (%s & 31)' % (T, S))
            if f == 6:
                if sa == 1: return sr(rd, 'ROR(%s, %s & 31)' % (T, S))
                return sr(rd, '%s >> (%s & 31)' % (T, S))
            if f == 7: return sr(rd, '(u32)(%s >> (%s & 31))' % (ST, S))
            if f == 0xa: return 'if (%s == 0) %s' % (T, sr(rd, S) or ';')
            if f == 0xb: return 'if (%s != 0) %s' % (T, sr(rd, S) or ';')
            if f == 0xc: return 'guest_syscall(c, 0x%08x);' % a
            if f == 0xd: return 'guest_break(c, 0x%08x, %d);' % (a, (w >> 6) & 0xfffff)
            if f == 0xf: return ''
            if f == 0x10: return sr(rd, 'c->hi')
            if f == 0x11: return 'c->hi = %s;' % S
            if f == 0x12: return sr(rd, 'c->lo')
            if f == 0x13: return 'c->lo = %s;' % S
            if f == 0x16: return sr(rd, 'CLZ(%s)' % S)
            if f == 0x17: return sr(rd, 'CLZ(~%s)' % S)
            if f == 0x18: return 'MULT(c, (s64)%s * %s);' % (SS, ST)
            if f == 0x19: return 'MULT(c, (u64)%s * %s);' % (S, T)
            if f == 0x1a: return 'DIV(c, %s, %s);' % (S, T)
            if f == 0x1b: return 'DIVU(c, %s, %s);' % (S, T)
            if f == 0x1c: return 'MADD(c, (s64)%s * %s);' % (SS, ST)
            if f == 0x1d: return 'MADD(c, (u64)%s * %s);' % (S, T)
            if f in (0x20, 0x21): return sr(rd, '%s + %s' % (S, T))
            if f in (0x22, 0x23): return sr(rd, '%s - %s' % (S, T))
            if f == 0x24: return sr(rd, '%s & %s' % (S, T))
            if f == 0x25: return sr(rd, '%s | %s' % (S, T))
            if f == 0x26: return sr(rd, '%s ^ %s' % (S, T))
            if f == 0x27: return sr(rd, '~(%s | %s)' % (S, T))
            if f == 0x2a: return sr(rd, '%s < %s' % (SS, ST))
            if f == 0x2b: return sr(rd, '%s < %s' % (S, T))
            if f == 0x2c: return sr(rd, '%s > %s ? %s : %s' % (SS, ST, S, T))
            if f == 0x2d: return sr(rd, '%s < %s ? %s : %s' % (SS, ST, S, T))
            if f == 0x2e: return 'MSUB(c, (s64)%s * %s);' % (SS, ST)
            if f == 0x2f: return 'MSUB(c, (u64)%s * %s);' % (S, T)
            return self.bad(a, w, 'special %02x' % f)
        if op == 8 or op == 9: return sr(rt, '%s + %d' % (S, si))
        if op == 0xa: return sr(rt, '%s < %d' % (SS, si))
        if op == 0xb: return sr(rt, '%s < 0x%xu' % (S, si & 0xffffffff))
        if op == 0xc: return sr(rt, '%s & 0x%x' % (S, imm))
        if op == 0xd: return sr(rt, '%s | 0x%x' % (S, imm))
        if op == 0xe: return sr(rt, '%s ^ 0x%x' % (S, imm))
        if op == 0xf: return sr(rt, '0x%08xu' % (imm << 16))
        A = '%s + %d' % (S, si)
        if op == 0x20: return sr(rt, '(u32)(s32)RD8S(%s)' % A)
        if op == 0x21: return sr(rt, '(u32)(s32)RD16S(%s)' % A)
        if op == 0x22: return sr(rt, 'LWL(%s, %s)' % (A, T)) if rt else ''
        if op == 0x23: return sr(rt, 'RD32(%s)' % A)
        if op == 0x24: return sr(rt, 'RD8(%s)' % A)
        if op == 0x25: return sr(rt, 'RD16(%s)' % A)
        if op == 0x26: return sr(rt, 'LWR(%s, %s)' % (A, T)) if rt else ''
        if op == 0x28: return 'WR8(%s, %s);' % (A, T)
        if op == 0x29: return 'WR16(%s, %s);' % (A, T)
        if op == 0x2a: return 'SWL(%s, %s);' % (A, T)
        if op == 0x2b: return 'WR32(%s, %s);' % (A, T)
        if op == 0x2e: return 'SWR(%s, %s);' % (A, T)
        if op == 0x2f or op == 0x33: return ''     # cache, pref
        if op == 0x30: return sr(rt, 'RD32(%s)' % A)   # ll
        if op == 0x38: return 'WR32(%s, %s); %s' % (A, T, sr(rt, '1'))   # sc
        if op == 0x31: return 'c->fi[%d] = RD32(%s);' % (rt, A)
        if op == 0x39: return 'WR32(%s, c->fi[%d]);' % (A, rt)
        if op == 0x10: return self.bad(a, w, 'cop0')
        if op == 0x11: return self.fpu(a, w)
        if op == 0x1c: return self.bad(a, w, 'special2 %02x' % f) if f not in (0x24, 0x26) else ''
        if op == 0x1f: return self.special3(a, w)
        if op == 0x12 or op in (0x18, 0x19, 0x1b, 0x34, 0x37, 0x3c, 0x32, 0x35, 0x36, 0x3a, 0x3d, 0x3e, 0x3f):
            return self.vfpu(a, w)
        return self.bad(a, w, 'op %02x' % op)

    def bad(self, a, w, what):
        self.unimpl[what] += 1
        return 'UNIMPL(0x%08x, 0x%08x);' % (a, w)

    def special3(self, a, w):
        rs, rt, rd, sa, f = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
        S, T = self.R(rs), self.R(rt)
        if f == 0:                       # ext
            size = rd + 1
            mask = 0xffffffff if size == 32 else (1 << size) - 1
            return self.setR(rt, '(%s >> %d) & 0x%xu' % (S, sa, mask))
        if f == 4:                       # ins
            size = rd + 1 - sa
            mask = (0xffffffff if size == 32 else (1 << size) - 1) << sa & 0xffffffff
            return self.setR(rt, '(%s & 0x%xu) | ((%s << %d) & 0x%xu)' % (T, ~mask & 0xffffffff, S, sa, mask))
        if f == 0x20:
            if sa == 0x10: return self.setR(rd, '(u32)(s32)(s8)%s' % T)
            if sa == 0x18: return self.setR(rd, '(u32)(s32)(s16)%s' % T)
            if sa == 2: return self.setR(rd, 'WSBH(%s)' % T)
            if sa == 3: return self.setR(rd, '__builtin_bswap32(%s)' % T)
            if sa == 0x14: return self.setR(rd, 'BITREV(%s)' % T)
        return self.bad(a, w, 'special3 %02x/%02x' % (f, sa))

    def fpu(self, a, w):
        fmt, ft, fs, fd, f = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
        rt = ft
        if fmt == 0: return self.setR(rt, 'c->fi[%d]' % fs)
        if fmt == 2: return self.setR(rt, 'CFC1(c, %d)' % fs)
        if fmt == 4: return 'c->fi[%d] = %s;' % (fs, self.R(rt))
        if fmt == 6: return 'CTC1(c, %d, %s);' % (fs, self.R(rt))
        S, T, D = 'c->f[%d]' % fs, 'c->f[%d]' % ft, 'c->f[%d]' % fd
        if fmt == 0x10:
            if f == 0: return '%s = %s + %s;' % (D, S, T)
            if f == 1: return '%s = %s - %s;' % (D, S, T)
            if f == 2: return '%s = %s * %s;' % (D, S, T)
            if f == 3: return '%s = %s / %s;' % (D, S, T)
            if f == 4: return '%s = sqrtf(%s);' % (D, S)
            if f == 5: return 'c->fi[%d] = c->fi[%d] & 0x7fffffff;' % (fd, fs)
            if f == 6: return 'c->fi[%d] = c->fi[%d];' % (fd, fs)
            if f == 7: return 'c->fi[%d] = c->fi[%d] ^ 0x80000000;' % (fd, fs)
            if f == 0xc: return 'c->fi[%d] = F2I_ROUND(%s);' % (fd, S)
            if f == 0xd: return 'c->fi[%d] = F2I_TRUNC(%s);' % (fd, S)
            if f == 0xe: return 'c->fi[%d] = F2I_CEIL(%s);' % (fd, S)
            if f == 0xf: return 'c->fi[%d] = F2I_FLOOR(%s);' % (fd, S)
            if f == 0x24: return 'c->fi[%d] = F2I_CVT(c, %s);' % (fd, S)
            if f >= 0x30:
                c = f & 15
                un = '(isnan(%s) || isnan(%s))' % (S, T)
                base = {0: '0', 1: un, 2: '%s == %s' % (S, T), 3: '(%s || %s == %s)' % (un, S, T),
                        4: '%s < %s' % (S, T), 5: '(%s || %s < %s)' % (un, S, T),
                        6: '%s <= %s' % (S, T), 7: '(%s || %s <= %s)' % (un, S, T)}[c & 7]
                return 'c->fcc = %s;' % base
        if fmt == 0x14 and f == 0x20: return '%s = (float)(s32)c->fi[%d];' % (D, fs)
        return self.bad(a, w, 'fpu %02x/%02x' % (fmt, f))

    # ---- VFPU
    def prefixes(self, a):
        """Statically known prefixes in the words just before a."""
        p = {}
        b = a - 4
        for _ in range(3):
            if not self.im.in_text(b):
                break
            x = self.im.w(b)
            if x >> 24 == 0xdc: p['s'] = x & 0xfffff
            elif x >> 24 == 0xdd: p['t'] = x & 0xfffff
            elif x >> 24 == 0xde: p['d'] = x & 0xfff
            else: break
            b -= 4
        return p

    def src(self, regs, pfx):
        """C expressions for source lanes with the prefix applied."""
        if pfx is None:
            return [F(r) for r in regs]
        out = []
        n = len(regs)
        for i in range(n):
            sw, ab, cs, ng = (pfx >> (i * 2)) & 3, (pfx >> (8 + i)) & 1, (pfx >> (12 + i)) & 1, (pfx >> (16 + i)) & 1
            if cs:
                e = (['3.0f', '(1.0f/3.0f)', '0.25f', '(1.0f/6.0f)'] if ab else ['0.0f', '1.0f', '2.0f', '0.5f'])[sw]
            else:
                e = F(regs[sw]) if sw < n else '0.0f'
                if ab:
                    e = 'fabsf(%s)' % e
            out.append('(-%s)' % e if ng else e)
        return out

    def dst(self, regs, vals, pfx):
        out = []
        for i, r in enumerate(regs):
            v = vals[i]
            if pfx is not None:
                sat, mask = (pfx >> (i * 2)) & 3, (pfx >> (8 + i)) & 1
                if mask:
                    continue
                if sat == 1: v = 'SAT0(%s)' % v
                elif sat == 3: v = 'SAT1(%s)' % v
            out.append('%s = %s;' % (F(r), v))
        return ' '.join(out)

    def vec_op(self, n, sregs, tregs, dregs, fn, pfx, dn=None):
        """Temps make overlapping source and destination registers safe."""
        s = self.src(sregs, pfx.get('s')) if sregs else []
        t = self.src(tregs, pfx.get('t')) if tregs else []
        decl = []
        sn, tn = [], []
        for i, e in enumerate(s):
            decl.append('float s%d = %s;' % (i, e)); sn.append('s%d' % i)
        for i, e in enumerate(t):
            decl.append('float t%d = %s;' % (i, e)); tn.append('t%d' % i)
        vals = fn(sn, tn)
        body = []
        for i, v in enumerate(vals):
            body.append('float d%d = %s;' % (i, v))
        names = ['d%d' % i for i in range(len(vals))]
        return '{ ' + ' '.join(decl + body) + ' ' + self.dst(dregs, names, pfx.get('d')) + ' }'

    def vfpu(self, a, w):
        op = w >> 26
        vd, vs, vt = w & 0x7f, (w >> 8) & 0x7f, (w >> 16) & 0x7f
        n = 1 + ((w >> 7) & 1) + ((w >> 15) & 1) * 2
        pfx = self.prefixes(a)
        rs = (w >> 21) & 31
        imm = s16(w & 0xfffc)
        S = self.R(rs)
        A = '%s + %d' % (S, imm)
        if op == 0x12:
            sub = rs
            rt = (w >> 16) & 31
            if sub == 3:
                if w & 0x80:
                    return self.setR(rt, 'c->vc[%d]' % (w & 15))
                return self.setR(rt, VI(vec_regs(w & 0x7f, 1)[0]))
            if sub == 7:
                if w & 0x80:
                    return 'c->vc[%d] = %s;' % (w & 15, self.R(rt))
                return '%s = %s;' % (VI(vec_regs(w & 0x7f, 1)[0]), self.R(rt))
            return self.bad(a, w, 'cop2 %02x' % sub)
        if op == 0x32:                   # lv.s
            r = vec_regs(((w >> 16) & 31) | ((w & 3) << 5), 1)[0]
            return '%s = RD32(%s);' % (VI(r), A)
        if op == 0x3a:
            r = vec_regs(((w >> 16) & 31) | ((w & 3) << 5), 1)[0]
            return 'WR32(%s, %s);' % (A, VI(r))
        if op in (0x36, 0x3e, 0x35, 0x3d):
            regs = vec_regs(((w >> 16) & 31) | ((w & 1) << 5), 4)
            if op == 0x36:
                return '{ u32 ea = %s; %s }' % (A, ' '.join('%s = RD32(ea + %d);' % (VI(r), i * 4) for i, r in enumerate(regs)))
            if op == 0x3e:
                return '{ u32 ea = %s; %s }' % (A, ' '.join('WR32(ea + %d, %s);' % (i * 4, VI(r)) for i, r in enumerate(regs)))
            right = w & 2
            arr = '{' + ','.join(str(r) for r in regs) + '}'
            if op == 0x35:
                return ('LVR_Q(c, %s, %s);' if right else 'LVL_Q(c, %s, %s);') % (A, arr).replace('{', '((const int[])'+'{').replace('}', '})') if False else \
                    ('{ static const int rr[4] = %s; %s(c, %s, rr); }' % (arr, 'LVR_Q' if right else 'LVL_Q', A))
            return '{ static const int rr[4] = %s; %s(c, %s, rr); }' % (arr, 'SVR_Q' if right else 'SVL_Q', A)
        if op == 0x3f:
            return ''                 # vnop, vsync, vflush
        if op == 0x37:
            top = w >> 24
            if top in (0xdc, 0xdd, 0xde):
                return ''             # consumed statically by the next instruction
            if top == 0xdf:
                r = vec_regs(vt, 1)[0]
                if w & 0x800000:     # vfim: half float
                    return '%s = HALF2F(0x%04x);' % (F(r), w & 0xffff)
                return '%s = %d.0f;' % (F(r), s16(w & 0xffff))
        D, Sr, Tr = vec_regs(vd, n), vec_regs(vs, n), vec_regs(vt, n)
        D1 = vec_regs(vd, 1)      # a scalar destination is encoded as a single, not a lane of D
        if op == 0x18:
            sub = (w >> 23) & 7
            fn = {0: lambda s, t: ['%s + %s' % x for x in zip(s, t)],
                  1: lambda s, t: ['%s - %s' % x for x in zip(s, t)],
                  2: lambda s, t: ['scalbnf(%s, (int)%s)' % x for x in zip(s, t)],
                  7: lambda s, t: ['%s / %s' % x for x in zip(s, t)]}.get(sub)
            if fn: return self.vec_op(n, Sr, Tr, D, fn, pfx)
            return self.bad(a, w, 'vfpu0 %d' % sub)
        if op == 0x19:
            sub = (w >> 23) & 7
            if sub == 0: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['%s * %s' % x for x in zip(s, t)], pfx)
            if sub == 1: return self.vec_op(n, Sr, Tr, D1, lambda s, t: [' + '.join('%s * %s' % x for x in zip(s, t))], pfx)
            if sub == 2: return self.vec_op(n, Sr, vec_regs(vt, 1), D, lambda s, t: ['%s * t0' % x for x in s], pfx)
            if sub == 4: return self.vec_op(n, Sr, Tr, D1, lambda s, t: [' + '.join(['%s * %s' % x for x in zip(s[:-1], t[:-1])] + [t[-1]])], pfx)
            if sub == 5: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['s1 * t2', 's2 * t0', 's0 * t1'][:n], pfx)
            if sub == 6: return self.vec_op(n, Sr, Tr, D1, lambda s, t: ['s0 * t1 - s1 * t0'], pfx)
            return self.bad(a, w, 'vfpu1 %d' % sub)
        if op == 0x1b:
            sub = (w >> 23) & 7
            if sub == 0:
                cond = w & 15
                s, t = self.src(Sr, pfx.get('s')), self.src(Tr, pfx.get('t'))
                exprs = []
                for i in range(n):
                    x, y = s[i], t[i]
                    e = {0: '0', 1: f'{x} == {y}', 2: f'{x} < {y}', 3: f'{x} <= {y}', 4: '1', 5: f'{x} != {y}',
                         6: f'{x} >= {y}', 7: f'{x} > {y}', 8: f'{x} == 0.0f', 9: f'isnan({x})', 10: f'isinf({x})',
                         11: f'(isnan({x}) || isinf({x}))', 12: f'{x} != 0.0f', 13: f'!isnan({x})', 14: f'!isinf({x})',
                         15: f'!(isnan({x}) || isinf({x}))'}[cond]
                    exprs.append(e)
                mask = (1 << n) - 1
                body = ' '.join('cc |= (u32)(%s) << %d;' % (e, i) for i, e in enumerate(exprs))
                return ('{ u32 cc = 0; %s u32 any = (cc != 0), all = (cc == 0x%x); '
                        'c->vc[3] = (c->vc[3] & ~0x%xu) | cc | (any << 4) | (all << 5); }') % (body, mask, mask | 0x30)
            if sub == 2: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['VMIN(%s, %s)' % x for x in zip(s, t)], pfx)
            if sub == 3: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['VMAX(%s, %s)' % x for x in zip(s, t)], pfx)
            if sub == 5: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['VSCMP(%s, %s)' % x for x in zip(s, t)], pfx)
            if sub == 6: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['(%s >= %s) ? 1.0f : 0.0f' % x for x in zip(s, t)], pfx)
            if sub == 7: return self.vec_op(n, Sr, Tr, D, lambda s, t: ['(%s < %s) ? 1.0f : 0.0f' % x for x in zip(s, t)], pfx)
            return self.bad(a, w, 'vfpu3 %d' % sub)
        if op == 0x34:
            return self.vfpu4(a, w, n, vd, vs, vt, D, Sr, pfx)
        if op == 0x3c:
            return self.vfpu6(a, w, n, vd, vs, vt, D, Sr, Tr, pfx)
        return self.bad(a, w, 'vfpu op %02x' % op)

    def vfpu4(self, a, w, n, vd, vs, vt, D, Sr, pfx):
        top = w >> 24
        sub = (w >> 16) & 31
        if top == 0xd0:
            grp = (w >> 21) & 3
            if grp == 0:
                unary = {0: '%s', 1: 'fabsf(%s)', 2: '-%s', 4: 'SAT0(%s)', 5: 'SAT1(%s)', 16: '1.0f / %s',
                         17: '1.0f / sqrtf(%s)', 18: 'V_SIN(%s)', 19: 'V_COS(%s)', 20: 'exp2f(%s)', 21: 'log2f(%s)',
                         22: 'sqrtf(%s)', 23: 'V_ASIN(%s)', 24: '-1.0f / %s', 26: '-V_SIN(%s)', 28: '1.0f / exp2f(%s)'}.get(sub)
                if unary:
                    return self.vec_op(n, Sr, None, D, lambda s, t: [unary % x for x in s], pfx)
                if sub == 3:   # vidt
                    return self.vec_op(n, None, None, D, lambda s, t: ['1.0f' if i == (vd & (n - 1)) else '0.0f' for i in range(n)], pfx)
                if sub == 6: return self.vec_op(n, None, None, D, lambda s, t: ['0.0f'] * n, pfx)
                if sub == 7: return self.vec_op(n, None, None, D, lambda s, t: ['1.0f'] * n, pfx)
                return self.bad(a, w, 'vfpu4 d0/%d' % sub)
            if grp == 1:
                if sub <= 3:
                    return self.vec_op(n, None, None, D, lambda s, t: ['V_RND(c, %d)' % sub] * n, pfx)
                if sub == 0x12: return self.bad(a, w, 'vf2h')
                if sub == 0x13: return self.bad(a, w, 'vh2f')
                if sub in (24, 25):   # vuc2i, vc2i: one word to 4 lanes
                    # always one word in, a quad out, even when encoded .s (as PPSSPP's Int_Vx2i reads it)
                    r = vec_regs(vs, 1)[0]
                    D4 = vec_regs(vd, 4)
                    ex = {24: '((b * 0x01010101u) >> 1)', 25: '(b << 24)'}[sub]
                    return '{ u32 x = %s; %s }' % (VI(r), ' '.join('{ u32 b = (x >> %d) & 255; %s = %s; }' % (i * 8, VI(D4[i]), ex) for i in range(4)))
                if sub in (26, 27):   # vus2i, vs2i
                    m = 1 if n == 1 else 2
                    sr = vec_regs(vs, m)
                    dr = vec_regs(vd, 2 * m)
                    ex = {26: '(h << 16) >> 1', 27: 'h << 16'}[sub]
                    parts = []
                    for i in range(m):
                        for j in range(2):
                            parts.append('{ u32 h = (%s >> %d) & 0xffff; t%d = %s; }' % (VI(sr[i]), j * 16, i * 2 + j, ex))
                    decl = ' '.join('u32 t%d;' % i for i in range(2 * m))
                    return '{ %s %s %s }' % (decl, ' '.join(parts), ' '.join('%s = t%d;' % (VI(dr[i]), i) for i in range(2 * m)))
                if sub in (28, 29):   # vi2uc, vi2c
                    sr = vec_regs(vs, 4)
                    r = vec_regs(vd, 1)[0]
                    ex = {28: '(%s < 0 ? 0u : ((u32)%s >> 23))', 29: '((u32)%s >> 24)'}[sub]
                    terms = []
                    for i in range(4):
                        v = '(s32)' + VI(sr[i])
                        terms.append('((%s & 255) << %d)' % (ex % ((v, v) if sub == 28 else (v,)), i * 8))
                    return '%s = %s;' % (VI(r), ' | '.join(terms))
                if sub in (30, 31):   # vi2us, vi2s
                    m = 2 if n == 2 else 4
                    sr = vec_regs(vs, m)
                    dr = vec_regs(vd, m // 2)
                    out = []
                    for i in range(m // 2):
                        def one(x):
                            v = '(s32)' + VI(x)
                            return ('(%s < 0 ? 0u : ((u32)%s >> 15))' % (v, v)) if sub == 30 else ('((u32)%s >> 16)' % v)
                        out.append('u32 d%d = (%s & 0xffff) | (%s << 16);' % (i, one(sr[i * 2]), one(sr[i * 2 + 1])))
                    return '{ %s %s }' % (' '.join(out), ' '.join('%s = d%d;' % (VI(dr[i]), i) for i in range(m // 2)))
                return self.bad(a, w, 'vfpu7 %d' % sub)
            if grp == 2:
                fn = {0: lambda s, t: ['VMIN(s0,s1)', 'VMAX(s0,s1)', 'VMIN(s2,s3)', 'VMAX(s2,s3)'],
                      1: lambda s, t: ['VMIN(s0,s3)', 'VMIN(s1,s2)', 'VMAX(s1,s2)', 'VMAX(s0,s3)'],
                      2: lambda s, t: ['s0 + s1', 's0 - s1', 's2 + s3', 's2 - s3'] if n == 4 else ['s0 + s1', 's0 - s1'],
                      3: lambda s, t: ['s0 + s2', 's1 + s3', 's0 - s2', 's1 - s3'],
                      4: lambda s, t: ['1.0f - %s' % x for x in s],
                      8: lambda s, t: ['VMAX(s0,s1)', 'VMIN(s0,s1)', 'VMAX(s2,s3)', 'VMIN(s2,s3)'],
                      9: lambda s, t: ['VMAX(s0,s3)', 'VMAX(s1,s2)', 'VMIN(s1,s2)', 'VMIN(s0,s3)'],
                      10: lambda s, t: ['VSGN(%s)' % x for x in s]}.get(sub)
                if fn: return self.vec_op(n, Sr, None, D, fn, pfx)
                if sub == 5:      # vsocp
                    regs = vec_regs(vd, n * 2)
                    return self.vec_op(n, Sr, None, regs, lambda s, t: sum((['SAT0(1.0f - %s)' % x, 'SAT0(%s)' % x] for x in s), []), pfx)
                if sub == 6:      # vfad
                    return self.vec_op(n, Sr, None, vec_regs(vd, 1), lambda s, t: [' + '.join(s)], pfx)
                if sub == 7:      # vavg
                    return self.vec_op(n, Sr, None, vec_regs(vd, 1), lambda s, t: ['(%s) / %d.0f' % (' + '.join(s), n)], pfx)
                if sub == 16:     # vmfvc
                    return '%s = c->vc[%d];' % (VI(D[0]), (vs & 15))
                if sub == 17:     # vmtvc
                    return 'c->vc[%d] = %s;' % (vd & 15, VI(Sr[0]))
                return self.bad(a, w, 'vfpu9 %d' % sub)
            # vcst
            return self.vec_op(n, None, None, D, lambda s, t: [CST[sub] if sub < len(CST) else '0.0f'] * n, pfx)
        if top == 0xd2:
            grp = (w >> 21) & 7
            imm = sub
            if grp <= 3:
                fn = ['F2I_ROUND', 'F2I_TRUNC', 'F2I_CEIL', 'F2I_FLOOR'][grp]
                s = self.src(Sr, pfx.get('s'))
                return '{ %s %s }' % (' '.join('float s%d = %s;' % (i, s[i]) for i in range(n)),
                                      ' '.join('%s = %s((double)s%d * %d.0);' % (VI(D[i]), fn + '_D', i, 1 << imm) for i in range(n)))
            if grp == 4:
                return '{ %s %s }' % (' '.join('s32 s%d = (s32)%s;' % (i, VI(Sr[i])) for i in range(n)),
                                      ' '.join('%s = (float)((double)s%d / %d.0);' % (F(D[i]), i, 1 << imm) for i in range(n)))
            if grp == 5:      # vcmov
                tf = (w >> 19) & 1
                imm3 = (w >> 16) & 7
                s = self.src(Sr, pfx.get('s'))
                parts = []
                for i in range(n):
                    bit = i if imm3 == 6 else imm3
                    test = '((c->vc[3] >> %d) & 1)' % bit
                    if imm3 == 7:
                        test = '1'
                    if tf:
                        test = '!' + test
                    parts.append('if (%s) %s = s%d;' % (test, F(D[i]), i))
                return '{ %s %s }' % (' '.join('float s%d = %s;' % (i, s[i]) for i in range(n)), ' '.join(parts))
            return self.bad(a, w, 'vfpu d2 %d' % grp)
        return self.bad(a, w, 'vfpu4 %02x' % top)

    def vfpu6(self, a, w, n, vd, vs, vt, D, Sr, Tr, pfx):
        sub = (w >> 23) & 7
        if sub == 0:     # vmmul: d[a][b] = sum s[b][c] * t[a][c] [verified: tools/insntest.py]
            Ms, Mt, Md = mat_regs(vs, n), mat_regs(vt, n), mat_regs(vd, n)
            decl = []
            for j in range(n):
                for i in range(n):
                    terms = ['%s * %s' % (F(Ms[i][k]), F(Mt[j][k])) for k in range(n)]
                    decl.append('float d%d%d = %s;' % (j, i, ' + '.join(terms)))
            sets = ['%s = d%d%d;' % (F(Md[j][i]), j, i) for j in range(n) for i in range(n)]
            return '{ ' + ' '.join(decl + sets) + ' }'
        if sub in (1, 2, 3):   # vtfm2..4 and the homogeneous forms
            side = sub + 1
            Ms = mat_regs(vs, side)
            homo = n == sub
            Tv = vec_regs(vt, n)
            Dv = vec_regs(vd, side if not homo else n + 0)
            Dv = vec_regs(vd, side)
            decl = []
            for r in range(side):
                terms = ['%s * %s' % (F(Ms[r][k]), F(Tv[k])) for k in range(n)]      # [verified: tools/insntest.py]
                if homo:
                    terms.append(F(Ms[r][side - 1]))
                decl.append('float d%d = %s;' % (r, ' + '.join(terms)))
            return '{ ' + ' '.join(decl) + ' ' + ' '.join('%s = d%d;' % (F(Dv[r]), r) for r in range(side)) + ' }'
        if sub == 4:     # vmscl
            Ms, Md = mat_regs(vs, n), mat_regs(vd, n)
            t = F(vec_regs(vt, 1)[0])
            return '{ float k = %s; %s }' % (t, ' '.join('%s = %s * k;' % (F(Md[j][i]), F(Ms[j][i])) for j in range(n) for i in range(n)))
        if sub == 5:     # vcrsp.t, vqmul.q
            if n == 3:
                return self.vec_op(n, Sr, Tr, D, lambda s, t: ['s1 * t2 - s2 * t1', 's2 * t0 - s0 * t2', 's0 * t1 - s1 * t0'], pfx)
            return self.vec_op(n, Sr, Tr, D, lambda s, t: ['s0 * t3 + s1 * t2 - s2 * t1 + s3 * t0',
                                                           '-s0 * t2 + s1 * t3 + s2 * t0 + s3 * t1',
                                                           's0 * t1 - s1 * t0 + s2 * t3 + s3 * t2',
                                                           '-s0 * t0 - s1 * t1 - s2 * t2 + s3 * t3'], pfx)
        if sub == 7:
            top = w >> 16
            if (w >> 21) & 7 == 5:    # vrot: 0xf3a00000
                imm = (w >> 16) & 31
                sl, cl, neg = (imm >> 2) & 3, imm & 3, imm & 16
                Dv = vec_regs(vd, n)
                vals = ['0.0f'] * 4
                sv = '-sn' if neg else 'sn'
                if sl == cl:
                    vals = [sv] * 4
                    vals[cl] = 'cs'
                else:
                    vals[sl] = sv
                    vals[cl] = 'cs'
                return '{ float x = %s; float sn = V_SIN(x), cs = V_COS(x); %s }' % (F(vec_regs(vs, 1)[0]), ' '.join('%s = %s;' % (F(Dv[i]), vals[i]) for i in range(n)))
            mop = (w >> 16) & 15
            Md = mat_regs(vd, n)
            if mop == 0:   # vmmov
                Ms = mat_regs(vs, n)
                return '{ ' + ' '.join('float t%d%d = %s;' % (j, i, F(Ms[j][i])) for j in range(n) for i in range(n)) + ' ' + ' '.join('%s = t%d%d;' % (F(Md[j][i]), j, i) for j in range(n) for i in range(n)) + ' }'
            if mop == 3:   # vmidt
                return ' '.join('%s = %s;' % (F(Md[j][i]), '1.0f' if i == j else '0.0f') for j in range(n) for i in range(n))
            if mop == 6:   # vmzero
                return ' '.join('%s = 0.0f;' % F(Md[j][i]) for j in range(n) for i in range(n))
            if mop == 7:   # vmone
                return ' '.join('%s = 1.0f;' % F(Md[j][i]) for j in range(n) for i in range(n))
            return self.bad(a, w, 'vfpu mtx %d' % mop)
        return self.bad(a, w, 'vfpu6 %d' % sub)


# -------------------------------------------------------------------------------- output

def nid_of(name):
    return struct.unpack('<I', hashlib.sha1(name.encode()).digest()[:4])[0]


def write_hle(im, out):
    """hle.h names the imports; hle_weak.c reports any import the runtime doesn't implement."""
    here = os.path.dirname(os.path.abspath(__file__))
    names = {}
    for line in open(os.path.join(here, 'nid_names.txt')):
        n = line.strip()
        if n:
            names[nid_of(n)] = n
    names.update({0x8f2df740: 'sceKernelStopUnloadSelfModuleWithStatus', 0xebd5c3e6: 'SysMem_ebd5c3e6',
                  0xebd177d6: 'scePowerSetClockFrequencyAlt'})
    with changed_only(os.path.join(out, 'hle.h')) as f, changed_only(os.path.join(out, 'hle_weak.c')) as w:
        w.write('#include "funcs.h"\n')
        done = set()
        for a in sorted(im.stubs):
            lib, nid = im.stubs[a]
            if nid in done:
                continue
            done.add(nid)
            n = names.get(nid, 'nid_%08x' % nid)
            f.write('#define hle_%s hle_%08x\n' % (n, nid))
            w.write('__attribute__((weak)) void hle_%08x(CPU *c) { hle_unimpl(c, "%s", "%s"); }\n' % (nid, lib, n))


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


def main():
    path, out = sys.argv[1], sys.argv[2]
    if len(sys.argv) > 3 and not sys.argv[3].startswith('--'):
        load_config(sys.argv[3])
    base = int(sys.argv[sys.argv.index('--base') + 1], 16) if '--base' in sys.argv else 0x08804000
    os.makedirs(out, exist_ok=True)
    im = Image(path, base)
    tables, table_words = jump_tables(im)
    hard, soft = find_entries(im, table_words)
    tr = Trans(im, hard, soft, tables)
    tr.entry_set = set(tr.entries)
    if im.exec:
        # Code no walk reaches is only reached through pointers the scans missed: each such stretch that starts with a
        # prologue becomes an entry, repeated until nothing new is reached, so every function start that ends up in a
        # pointer at run time has its C function. Unreached stretches inside a function only add entries; falling into
        # one is a tail call, so this never changes what the code does.
        for _ in range(8):
            seen = set()
            for i, e in enumerate(tr.entries):
                end = tr.entries[i + 1] if i + 1 < len(tr.entries) else im.text[1]
                seen |= tr.walk(e, end)[0]
            new_ents = set()
            prev_reached = True
            for a in range(im.text[0], im.text[1], 4):
                w = im.w(a)
                reached = a in seen
                # only stretches that open like a function (addiu sp, sp, -N): the rest is mostly data kept in .text
                if not reached and w >> 16 == 0x27bd and w & 0x8000 and prev_reached and a not in im.stubs:
                    new_ents.add(a)
                prev_reached = reached or w == 0
            new_ents -= tr.entry_set
            if not new_ents:
                break
            tr.soft |= new_ents
            tr.entries = sorted(tr.hard | tr.soft)
            tr.entry_set = set(tr.entries)
        soft = tr.soft
    ents = tr.entries
    with open(os.path.join(out, 'image.bin'), 'wb') as f:
        f.write(im.m)
    bodies = []
    for i, e in enumerate(ents):
        end = ents[i + 1] if i + 1 < len(ents) else im.text[1]
        bodies.append(tr.function(e, end))
    # stubs get a dispatchable C function too (function pointers to imports)
    decl = ''.join('void f_%08x(CPU *c);\n' % e for e in ents)
    hles = sorted({im.stubs[a][1] for a in im.stubs})
    decl += ''.join('void hle_%08x(CPU *c);\n' % n for n in hles)
    with changed_only(os.path.join(out, 'funcs.h')) as f:
        f.write('#include "cpu.h"\n' + ''.join(h + '\n' for h in HOOKS) + decl)
    n = 0
    for i in range(0, len(bodies), FILE_FUNCS):
        with changed_only(os.path.join(out, 'f_%03d.c' % n)) as f:
            f.write('#include "funcs.h"\n\n')
            f.write('\n\n'.join(bodies[i:i + FILE_FUNCS]) + '\n')
        n += 1
    with changed_only(os.path.join(out, 'dispatch.c')) as f:
        f.write('#include "funcs.h"\n')
        f.write('const u32 guest_text_start = 0x%08x, guest_text_end = 0x%08x;\n' % im.text)
        f.write('const guest_fn_t guest_table[0x%x] = {\n' % ((im.text[1] - im.text[0]) // 4))
        for e in ents:
            f.write('[0x%x] = f_%08x,\n' % ((e - im.text[0]) // 4, e))
        f.write('};\n')
        f.write('const struct guest_stub guest_stubs[] = {\n')
        for a in sorted(im.stubs):
            f.write('{0x%08x, hle_%08x},\n' % (a, im.stubs[a][1]))
        f.write('{0, 0}};\n')
        if LOOP['every']:
            f.write('const u32 guest_loop_every = %d;\n' % LOOP['every'])
    write_hle(im, out)
    with changed_only(os.path.join(out, 'image.h')) as f:
        f.write('#define GUEST_BASE 0x%08xu\n#define GUEST_SIZE 0x%xu\n#define GUEST_ENTRY 0x%08xu\n#define GUEST_GP 0x%08xu\n'
                % (base, im.size, im.entry, im.gp))
        f.write('#define GUEST_FILE_SIZE %du\n' % len(im.m))
    with open(os.path.join(out, 'report.txt'), 'w') as f:
        f.write('entries: %d (hard %d, soft %d)\n' % (len(ents), len(hard), len(soft)))
        f.write('jump tables: %d, unresolved jr: %d\n' % (len(tables), tr.dyn_jr))
        f.write('text %#x-%#x  size %#x  gp %#x  entry %#x\n' % (im.text[0], im.text[1], im.size, im.gp, im.entry))
        for k, v in tr.unimpl.most_common():
            f.write('UNIMPL %s: %d\n' % (k, v))
    print(open(os.path.join(out, 'report.txt')).read())


if __name__ == '__main__':
    main()
