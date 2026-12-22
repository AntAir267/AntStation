#!/usr/bin/env python3
"""PS1 (R3000A: MIPS I + COP0 + GTE) to C translator (AntStation Toolkit, PS1 layer).

    psxc.py PROGRAM OUTDIR [CONFIG_DIR] [--raw BASE] [--entries FILE] [--name NAME]

--name NAME (with --raw and --entries) translates an overlay: see OVL below and ps1/DESIGN.md "Stage 6".

PROGRAM is a PS-X EXE (header "PS-X EXE": entry, gp, load address, size; code and data follow at 0x800),
or with --raw BASE a plain code image loaded at BASE (an overlay, or the instruction check's test image).
Writes OUTDIR/f_NNN.c (one C function per guest function), funcs.h, dispatch.c (guest address -> C function),
image.h and report.txt. Generated code uses ps1/runtime/cpu.h. ps1/DESIGN.md is the plan.

Same approach as the PS2 translator (tools/eec.py) and the PSP one (psp/tools/mipsc.py): one C function per
guest function, jal = a C call, jr ra = return, a jump into another function = musttail, jump tables as switch,
anything else through guest_fn(address); IRQ_CHECK safe points on backward branches. What is PS1's own:

- Load delay slots, exactly. A load's (lb/lbu/lh/lhu/lw/lwl/lwr, mfc0, mfc2, cfc2) result is not visible to the
  next instruction. Where the next instruction would notice (reads the register, or is another load to it), the
  load goes into a temporary and the write is emitted after the next instruction, under the R3000's rules:
  a write by the next instruction to the same register cancels the delayed one; a second load to it cancels the
  first (its value is never seen); lwl/lwr merge with the pending value of the same register. Everywhere else
  the write is emitted at once, which is the same thing. See DESIGN.md "Load delays".
- No FPU, no likely branches, no MIPS II. ADD/ADDI/SUB never trap (ADDO/SUBO in cpu.h; see DESIGN.md).
- COP0 (mfc0/mtc0/rfe) and COP2 = the GTE (mfc2/mtc2/cfc2/ctc2/lwc2/swc2, commands) call the runtime.
- Discovery from a PS-X EXE has no sections: code and data share one image, so code is found by following it
  (recursive descent from the entry and every jal target), then pointers in what isn't code, lui/addiu pairs,
  jump tables, and gaps that start like functions, repeated until nothing new turns up.

CONFIG_DIR (the game's config/) may hold patches.py (PATCH_ENTRY / PATCH_AFTER: address -> C, PATCH_JUMP:
address -> where to continue, HOOKS: C prototypes for funcs.h) and extra_entries.txt (function
starts found at run time, one hex address a line), as on the PS2 and PSP sides.
"""
import os, struct, sys, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    import rabbitizer as R
    R.config.pseudos_enablePseudos = False
except ImportError:          # names only (report and the instruction check); translation doesn't need it
    R = None

FILE_FUNCS = 300
LOAD_CYCLES = 4           # extra cycles a memory load costs (see Trans.goto)
PATCH_ENTRY, PATCH_AFTER, PATCH_JUMP, HOOKS = {}, {}, {}, []
CONFIG = {'dir': None}
# overlay mode (--name NAME with --raw): functions are f_NAME_<address>, found from the given entries and the same
# pointer/lui/gap passes as a program's (the image is an overlay file's bytes), every call or jump to another function goes
# through guest_fn (the runtime checks that function's words in RAM are still the translated ones), and ovl.c holds
# the image's words and a table of (function, its words) for ps1/runtime/ovl.c. ps1/DESIGN.md "Stage 6".
OVL = {'name': None}
FN = 'f_'


def fname(a):
    return '%s%08x' % (FN, a)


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


def s16(x): return x - 0x10000 if x & 0x8000 else x


def name(w, a=0):
    """rabbitizer's mnemonic for an R3000 + GTE word, or None when it isn't a valid instruction."""
    if R is None:
        return None
    i = R.Instruction(w, a, R.InstrCategory.R3000GTE)
    return i.getOpcodeName() if i.isValid() else None


class Image:
    def __init__(self, path, raw_base=None):
        d = open(path, 'rb').read()
        if raw_base is None:
            if d[:8] != b'PS-X EXE':
                raise SystemExit('%s: not a PS-X EXE (use --raw BASE for a plain image)' % path)
            (self.entry, self.gp, self.base, size) = struct.unpack_from('<4I', d, 0x10)
            self.bss, self.bss_size = struct.unpack_from('<2I', d, 0x28)
            self.sp = struct.unpack_from('<I', d, 0x30)[0] + struct.unpack_from('<I', d, 0x34)[0]
            self.m = d[0x800:0x800 + size]
            self.exe = True
            # a header may name its addresses in KUSEG; the runtime looks them up in KSEG0
            self.base, self.entry = (x & 0x1fffffff | 0x80000000 for x in (self.base, self.entry))
        else:
            self.base, self.m = raw_base, d
            self.entry, self.gp, self.bss, self.bss_size, self.sp = raw_base, 0, 0, 0, 0
            self.exe = False
        self.m = self.m + b'\0' * (-len(self.m) & 3)
        self.end = self.base + len(self.m)

    def w(self, a):
        return struct.unpack_from('<I', self.m, a - self.base)[0] if self.base <= a < self.end - 3 else 0

    def inside(self, a):
        return self.base <= a < self.end

    # the translator's walk asks in_text; code and data share the image
    in_text = inside


# ------------------------------------------------------------------------------- instruction facts

LOADS = (0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26)       # lb lh lwl lw lbu lhu lwr
STORES = (0x28, 0x29, 0x2a, 0x2b, 0x2e)


def kind(w):
    op = w >> 26
    if op == 0:
        f = w & 63
        if f == 8: return 'jr'
        if f == 9: return 'jalr'
        return 'none'
    if op == 1:
        # the R3000 decodes bit 16 (ge/lt) and links when bits 17-20 are 0b1000, whatever rt's other bits are
        return 'bal' if ((w >> 16) & 0x1e) == 0x10 else 'br'
    if op == 2: return 'j'
    if op == 3: return 'call'
    if op in (4, 5, 6, 7):
        return 'j' if (op == 4 and (w >> 16) & 31 == 0 and (w >> 21) & 31 == 0) else 'br'
    if op in (0x10, 0x11, 0x12, 0x13) and (w >> 21) & 31 == 8:
        return 'bad'           # BCzF/BCzT: no coprocessor condition on the PS1 that games use
    return 'none'


def target(a, w):
    op = w >> 26
    if op in (2, 3):
        return ((a + 4) & 0xf0000000) | ((w & 0x3ffffff) << 2)
    k = kind(w)
    if k in ('br', 'bal') or (k == 'j' and op == 4):
        return (a + 4 + (s16(w & 0xffff) << 2)) & 0xffffffff
    return None


def delayed_dest(w):
    """The general register a load-delayed instruction writes (0 = none)."""
    op = w >> 26
    if op in LOADS:
        return (w >> 16) & 31
    if op in (0x10, 0x12) and (w >> 21) & 31 in (0, 2) and not (op == 0x10 and (w >> 21) & 31 == 2):
        return (w >> 16) & 31        # mfc0; mfc2, cfc2
    return 0


def now_dest(w):
    """The general register an instruction writes at once (0 = none): ALU results and links."""
    op = w >> 26
    if op == 0:
        f = w & 63
        if f in (8, 0x0c, 0x0d, 0x11, 0x13, 0x18, 0x19, 0x1a, 0x1b):
            return 0
        if f == 9:
            return (w >> 11) & 31
        return (w >> 11) & 31
    if op == 1:
        return 31 if ((w >> 16) & 0x1e) == 0x10 else 0
    if op == 3:
        return 31
    if 8 <= op <= 0xf:
        return (w >> 16) & 31
    return 0


def reads(w):
    """General registers an instruction reads, apart from lwl/lwr's merge with their own target."""
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if op == 0:
        f = w & 63
        if f in (0, 2, 3): return {rt}
        if f in (8, 9, 0x11, 0x13): return {rs}
        if f in (0x0c, 0x0d, 0x10, 0x12): return set()
        return {rs, rt}
    if op == 1: return {rs}
    if op in (2, 3): return set()
    if op in (4, 5): return {rs, rt}
    if op in (6, 7): return {rs}
    if op == 0xf: return set()
    if 8 <= op <= 0xe: return {rs}
    if op in LOADS or op in (0x32, 0x3a): return {rs}
    if op in STORES: return {rs, rt}
    if op in (0x10, 0x12):
        sub = rs
        if sub in (4, 6): return {rt}          # mtc0, mtc2, ctc2
        return set()
    return set()


def is_lwlr(w): return (w >> 26) in (0x22, 0x26)


# ------------------------------------------------------------------------------------- discovery

def leaves(w):
    """jr (any register), j, or b (beq zero, zero): control doesn't fall through past its delay slot."""
    return (w & 0xfc00003f) == 8 or w >> 26 == 2 or w >> 16 == 0x1000


OPS = set(range(0, 0x10)) | {0x10, 0x12} | set(LOADS) | set(STORES) | {0x32, 0x3a}


def supported(w):
    """An instruction this translator handles (rabbitizer's R3000 set also takes words a PS1 never runs, such as
    the COP1/COP3 and lwc3 forms, which in practice are data)."""
    if w >> 26 not in OPS:
        return False
    return name(w) is not None if R is not None else True


def is_jr(w): return (w & 0xfc00003f) == 8


def is_prologue(w): return w >> 16 == 0x27bd and w & 0x8000           # addiu sp, sp, -N


class Discovery:
    """Code is what the walk reaches: from the entry, every jal target (a function), every branch and j (local
    code), jump table cases; then each pass adds function starts from pointers in non-code words, lui/addiu and
    lui/ori pairs in code, and gaps after a function's end that open like a function. Repeats to a fixpoint."""

    def __init__(self, im, extra):
        self.im = im
        self.hard = {im.entry} | {x for x in extra if im.inside(x)}
        self.soft = set()
        self.code = set()
        self.tables = {}           # jr address -> (table address, [targets])
        self.table_words = set()
        self.ext_calls = collections.Counter()   # jal targets outside the image (overlays, BIOS)
        self.invalid = {}          # reached word that isn't an instruction -> first function reaching it

    def run(self):
        todo = list(self.hard)
        for rnd in range(400):
            while todo:
                self.reach(todo.pop(), todo)
            new = (self.pointer_entries() | self.hilo_entries() | self.gap_entries()) - self.hard - self.soft
            if not new:
                break
            self.soft |= new
            todo = list(new)
        return self

    def reach(self, start, todo):
        im, work = self.im, [start]
        while work:
            a = work.pop()
            while im.inside(a) and a not in self.code:
                self.code.add(a)
                w = im.w(a)
                if w and not supported(w):
                    self.invalid.setdefault(a, start)
                    break
                k = kind(w)
                if k == 'none':
                    a += 4
                    continue
                if k == 'bad':
                    break
                self.code.add(a + 4)
                t = target(a, w)
                if k == 'call':
                    if im.inside(t):
                        if t not in self.hard:
                            self.hard.add(t)
                            todo.append(t)
                    else:
                        self.ext_calls[t] += 1
                    a += 8
                    continue
                if k in ('jalr', 'bal'):
                    # bltzal/bgezal: a call (it links), so its target is a function
                    if k == 'bal' and t is not None and im.inside(t) and t not in self.hard:
                        self.hard.add(t)
                        todo.append(t)
                    a += 8
                    continue
                if k == 'jr':
                    if (w >> 21) & 31 != 31:
                        tab = self.jump_table(a)
                        if tab:
                            self.tables[a] = tab
                            for x in range(tab[0], tab[0] + 4 * len(tab[1]), 4):
                                self.table_words.add(x)
                            work.extend(tab[1])
                    break
                if t is not None and im.inside(t):
                    work.append(t)
                if k == 'j':
                    break
                a += 8

    def jump_table(self, a):
        """GCC/Psy-Q switch: sltiu rC, rI, N; beq rC, zero, default; sll rI, rI, 2; lui rB, hi; addu rB, rB, rI;
        lw rX, lo(rB); jr rX, with addiu rB, rB, lo in place of the lw's offset at times, and the base kept in a
        saved register set up long before (a loop over a switch). Follows rX back to its lw, then the base back
        through addu/add/addiu to its lui (as far back as the previous jr ra). Bounded by an sltiu just before."""
        im = self.im
        rx = (im.w(a) >> 21) & 31
        off = track = hi = n = None
        for b in range(a - 4, max(a - 4 * 32, im.base) - 4, -4):
            x = im.w(b)
            if x >> 26 == 0xb:
                n = x & 0xffff
                break
        for b in range(a - 4, max(a - 4 * 4096, im.base) - 4, -4):
            x = im.w(b)
            op, rs, rt, rd = x >> 26, (x >> 21) & 31, (x >> 16) & 31, (x >> 11) & 31
            if x == 0x03e00008:
                return None
            if off is None:
                if b < a - 4 * 32:
                    return None
                if op == 0x23 and rt == rx:
                    off, track = s16(x & 0xffff), rs
                elif now_dest(x) == rx or delayed_dest(x) == rx:
                    return None
                continue
            if op == 0 and x & 63 in (0x20, 0x21) and rd == track:
                # addu base, x, y: one side is the shifted index, the other came from the lui
                cands = [r for r in (rs, rt) if r and self._is_hi_chain(b, r)]
                if not cands:
                    return None
                track = cands[0]
                continue
            if op == 9 and rt == track:
                off += s16(x & 0xffff)
                track = rs
                continue
            if op == 0xf and rt == track:
                hi = (x & 0xffff) << 16
                break
            if now_dest(x) == track or delayed_dest(x) == track:
                return None
        if hi is None:
            return None
        tab = (hi + off) & 0xffffffff
        out = []
        for k in range(n if n else 1024):
            v = im.w(tab + 4 * k)
            if not im.inside(tab + 4 * k) or not im.inside(v) or v & 3:
                break
            if n is None and abs(v - a) > 0x2000:
                break
            out.append(v)
        return (tab, out) if out else None

    def _is_hi_chain(self, b, r):
        """Whether register r got its value from a lui (through addiu/ori, possibly from another register) before b,
        looking back as far as the previous jr ra."""
        im = self.im
        for c in range(b - 4, max(b - 4 * 4096, im.base) - 4, -4):
            x = im.w(c)
            if x == 0x03e00008:
                return False
            if x >> 26 == 0xf and (x >> 16) & 31 == r:
                return True
            if x >> 26 in (9, 0xd) and (x >> 16) & 31 == r:
                r = (x >> 21) & 31
                if r == 0:
                    return False
                continue
            if now_dest(x) == r or delayed_dest(x) == r:
                return False
        return False

    def is_start(self, v):
        im = self.im
        if not im.inside(v) or v & 3 or v in self.table_targets():
            return False
        if v in self.hard or v in self.soft:
            return False
        w = im.w(v)
        if is_prologue(w):
            return True
        # right after a return (with its delay slot and padding), reached or not
        if self.after_return(v):
            return self.valid_run(v, 4096)
        return False

    def after_return(self, v):
        """v follows a jr (a return, or a BIOS call stub's jr t2) and its delay slot (and any zero padding), never
        the delay slot itself. (After a j or b too would cut functions at every mid-function jump.)"""
        im = self.im
        b = v - 4
        while b >= im.base and im.w(b) == 0:
            b -= 4
        if b >= im.base and is_jr(im.w(b)):
            return v >= b + 8              # the jump; nop (the zero) before v
        return b - 4 >= im.base and is_jr(im.w(b - 4))

    def valid_run(self, v, n=64):
        """The words from v decode as instructions up to a jr ra (a leaf function), within n words."""
        im = self.im
        for k in range(n):
            w = im.w(v + 4 * k)
            if w and not supported(w):
                return False
            if k and kind(w) != 'none' and kind(self.im.w(v + 4 * k - 4)) != 'none':
                return False                   # a branch in a delay slot: data
            if leaves(w):
                return R is None or name(self.im.w(v + 4 * k + 4)) is not None
        return False

    def table_targets(self):
        if not hasattr(self, '_tt') or self._tt_n != len(self.tables):
            self._tt = {t for _, ts in self.tables.values() for t in ts}
            self._tt_n = len(self.tables)
        return self._tt

    def pointer_entries(self):
        im, out = self.im, set()
        for a in range(im.base, im.end - 3, 4):
            if a in self.code or a in self.table_words:
                continue
            v = im.w(a)
            if self.is_start(v):
                out.add(v)
        return out

    def hilo_entries(self):
        im, out = self.im, set()
        hi = {}
        clear_at = None
        for a in sorted(self.code):
            w = im.w(a)
            op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
            if op == 0xf:
                hi[rt] = ((w & 0xffff) << 16, a)
            elif op in (9, 0xd) and rs in hi and a - hi[rs][1] <= 4096:
                v = (hi[rs][0] + (s16(w & 0xffff) if op == 9 else w & 0xffff)) & 0xffffffff
                if self.is_start(v):
                    out.add(v)
            if clear_at == a:
                hi = {}
            if w == 0x03e00008 or w >> 26 in (2, 3):
                clear_at = a + 4
        return out

    def gap_entries(self):
        """Code the walk didn't reach, below the last reached word (past it is data): functions reached only in ways
        the scans can't see. An unreached word counts as a start when it opens like a function (addiu sp, sp, -N)
        or follows a return or a leaving jump (and padding), and decodes up to a jr ra. Each round adds starts;
        run() repeats until nothing new turns up."""
        im, out = self.im, set()
        if not self.code:
            return out
        last = max(self.code)
        for b in range(im.base, last, 4):
            if b in self.code or b in self.table_words or b in self.hard or b in self.soft:
                continue
            w = im.w(b)
            if w == 0:
                continue
            if (is_prologue(w) and (b - 4 in self.code or im.w(b - 4) == 0 or self.after_return(b))) or self.after_return(b):
                if self.valid_run(b, 4096):
                    out.add(b)
        return out


# ------------------------------------------------------------------------------------- translation

class Trans:
    def __init__(self, im, disc):
        self.im = im
        self.tables = disc.tables
        self.entries = sorted(disc.hard | disc.soft)
        self.entry_set = set(self.entries)
        self.code = disc.code
        self.unimpl = collections.Counter()
        self.stats = collections.Counter()
        self.notes = collections.defaultdict(list)
        self.need = set()
        self.tmp = 0
        self.ranges = {}            # entry -> (first word, words): what the function's translation covers
        self.ext = set()            # constant call/jump targets outside the image (the cross-image pass)
        self.cur = None

    # ---- CFG walk (as in eec.py / mipsc.py)
    def walk(self, entry, end):
        seen, labels, work = set(), set(), [entry]
        walked = set()             # walked as an instruction; seen also holds delay slots taken with their branch
        im = self.im
        while work:
            a = work.pop()
            while True:
                if a in walked:
                    labels.add(a)
                    break
                if a in seen:
                    # a branch into another branch's delay slot: the slot runs on its own and execution goes on
                    # after it, so the walk must too (eec.py and mipsc.py stop here, which loses the code after it)
                    labels.add(a)
                if not im.inside(a):
                    break
                seen.add(a)
                walked.add(a)
                w = im.w(a)
                k = kind(w)
                if k == 'none':
                    if R is not None and w and name(w, a) is None:
                        break
                    a += 4
                    if a in self.entry_set and a != entry and not (entry <= a < end):
                        break
                    if a >= end and a in self.entry_set:
                        break
                    continue
                if k == 'bad':
                    break
                tgt = target(a, w)
                seen.add(a + 4)
                if k == 'jr':
                    for t in self.tables.get(a, (0, []))[1]:
                        if self.local(t, entry, end):
                            labels.add(t)
                            work.append(t)
                    break
                if k in ('jalr', 'call'):
                    a += 8
                    if a >= end and a in self.entry_set:
                        break
                    continue
                if k == 'bal' and tgt in self.entry_set:
                    a += 8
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
        return t not in self.entry_set and self.im.inside(t)

    # ---- one function
    def function(self, entry, end):
        seen, labels = self.walk(entry, end)
        addrs = sorted(seen)
        delay = set()
        for a in addrs:
            if kind(self.im.w(a)) not in ('none', 'bad'):
                delay.add(a + 4)
        self.seen, self.labels = seen, labels
        self.cur = entry
        lo = min(addrs + [entry])
        hi = max(addrs + [entry]) + 4
        self.ranges[entry] = (lo, (min(hi, self.im.end) - lo) // 4)
        out = ['void %s(CPU *c) {' % fname(entry)]
        if entry in PATCH_ENTRY:
            out.append(PATCH_ENTRY[entry])
        if addrs and addrs[0] != entry:
            out.append('goto L%08x;' % entry)
            self.need.add(entry)
            self.stats['functions starting below their entry'] += 1
        self.stats['branches into a delay slot'] += len(labels & delay)
        consumed = set()
        for idx, a in enumerate(addrs):
            if (a in delay or a in consumed) and a not in labels:
                continue
            if a in labels:
                out.append('L%08x:;' % a)
            if a in PATCH_JUMP:
                out.append('goto L%08x;' % PATCH_JUMP[a])
                self.need.add(PATCH_JUMP[a])
            s, nxt, used = self.emit_run(a, entry, end)
            consumed |= used
            out.append(s)
            if a in PATCH_AFTER:
                out.append(PATCH_AFTER[a])
            if nxt is not None:
                following = None
                for b in addrs[idx + 1:]:
                    if (b not in delay and b not in consumed) or b in labels:
                        following = b
                        break
                if following != nxt:
                    if nxt in self.entry_set and nxt != entry:
                        out.append(self.tail(nxt))
                    elif nxt in seen:
                        out.append('goto L%08x;' % nxt)
                        self.need.add(nxt)
                    else:
                        out.append('FELL_OFF(c, 0x%08x);' % nxt)
        out.append('}')
        text = '\n'.join(x for x in out if x)
        for n in sorted(self.need):
            if ('L%08x:;' % n) not in text:
                text = text.replace('/*%08x*/' % n, 'L%08x:; /*%08x*/' % (n, n), 1)
        self.need.clear()
        return text

    def direct(self, t):
        """t has a C function this translation may call directly (overlay mode: only the function itself)"""
        return t in self.entry_set and (not OVL['name'] or t == self.cur)

    def gfn(self, t):
        if not self.im.inside(t):
            self.ext.add(t)
        return 'guest_fn(0x%08xu)' % t

    def fn(self, t):
        """the C function for t. With RECHECK (a program that writes over its own text) a direct call first looks whether t's first
        word is still the one translated, as guest_fn does for indirect calls"""
        if not self.direct(t):
            return self.gfn(t)
        return '(RD32(0x%08xu) == 0x%08xu ? %s : guest_fn_slow(0x%08xu))' % (t, self.im.w(t), fname(t), t) if RECHECK else fname(t)

    def tail(self, t):
        return '__attribute__((musttail)) return %s(c);' % self.fn(t)

    def ra_copy(self, a, rs, entry, end):
        """rs holds the return address at the jr at a: the function writes it once, before a, as a move from ra, and before that
        ra is untouched; no call anywhere in the function when rs is a register calls may change"""
        ws = [x for x in range(entry, end, 4) if x in self.code and rs in (now_dest(self.im.w(x)), delayed_dest(self.im.w(x)))]
        if len(ws) != 1 or ws[0] >= a:
            return False
        m = self.im.w(ws[0])
        if m >> 26 or m & 63 not in (0x21, 0x25) or {(m >> 21) & 31, (m >> 16) & 31} != {0, 31}:
            return False
        # straight down from the entry to the move, so that every way to the jr passes it
        if any(31 in (now_dest(self.im.w(x)), delayed_dest(self.im.w(x))) or 1 <= self.im.w(x) >> 26 <= 7 or is_jr(self.im.w(x))
               for x in range(entry, ws[0], 4)):
            return False
        calls = any(self.im.w(x) >> 26 == 3 or now_dest(self.im.w(x)) == 31 for x in range(entry, end, 4) if x in self.code)
        return not calls or 16 <= rs <= 23

    def goto(self, t, entry, end, a=None):
        if self.local(t, entry, end):
            # backward branches deliver due interrupts and timer events (games spin on memory a VBLANK
            # handler changes); n = the loop's time in cycles: one per instruction plus LOAD_CYCLES per load
            # (ps1-tests' cpu/access-time: a RAM read takes about 5 cycles), so counted timeout loops last
            # about as long as on the console
            if a is not None and t <= a:
                n = (a - t) // 4 + 2
                loads = sum(1 for x in range(t, a + 8, 4) if (self.im.w(x) >> 26) in LOADS)
                return 'IRQ_CHECK(c, %d); goto L%08x;' % (n + LOAD_CYCLES * loads, t)
            return 'goto L%08x;' % t
        if t in self.entry_set:
            return self.tail(t)
        return '__attribute__((musttail)) return %s(c);' % self.gfn(t)

    # ---- load delays
    def hazard(self, a, w):
        """Whether the load at a must be delayed: the next instruction (a+4, reached straight from a) reads its
        target, or loads into it. Elsewhere an immediate write is the same."""
        T = delayed_dest(w)
        if not T:
            return False
        n = self.im.w(a + 4)
        if T in reads(n) or delayed_dest(n) == T:
            if a + 4 not in self.seen:
                self.notes['load delay into code outside this function'].append(a)
                return False
            return True
        return False

    def emit_run(self, a, entry, end):
        """C for the instruction at a, plus the instructions that run inside its load delay when the delay can be
        seen. Returns (code, next address or None, addresses emitted here besides a)."""
        parts, used, pend = [], set(), None
        cur = a
        while True:
            w = self.im.w(cur)
            k = kind(w)
            if k not in ('none',):
                if pend:
                    self.stats['load delays seen by a branch'] += 1
                s, nxt = self.emit(cur, w, entry, end, pend)
                parts.append(s)
                break
            T = delayed_dest(w)
            haz = self.hazard(cur, w)
            base = pend[1] if pend and T and pend[0] == T and is_lwlr(w) else None
            tmp = None
            if haz:
                self.tmp += 1
                tmp = 'ld%d' % self.tmp
            code = '/*%08x*/ ' % cur + self.simple(cur, w, tmp, base)
            if pend:
                if now_dest(w) == pend[0]:
                    self.stats['delayed loads overwritten by the next instruction'] += 1
                elif T == pend[0]:
                    self.stats['delayed loads replaced by a second load (lwl/lwr pairs, double loads)'] += 1
                else:
                    code += ' c->r[%d] = %s;' % pend
            parts.append(code)
            if not haz:
                nxt = cur + 4
                break
            self.stats['load delays emitted'] += 1
            pend = (T, tmp)
            cur += 4
            used.add(cur)
        if len(parts) == 1:
            return parts[0], nxt, used
        return '{ ' + '\n'.join(parts) + ' }', nxt, used

    # ---- control flow
    def emit(self, a, w, entry, end, pend=None):
        k = kind(w)
        tag = '/*%08x*/ ' % a
        if k == 'bad':
            return tag + self.bad(a, w, 'coprocessor branch'), None
        op = w >> 26
        dw = self.im.w(a + 4)
        if kind(dw) != 'none':
            self.unimpl['branch in delay slot'] += 1
            ds = 'UNIMPL(c, 0x%08x, 0x%08x);' % (a + 4, dw)
        else:
            ds = self.simple(a + 4, dw)
            self.check_slot_load(a, w, dw)
        t = target(a, w)

        def commit(link):
            if not pend or link == pend[0]:
                return ''
            return 'c->r[%d] = %s; ' % pend

        if op == 0 and w & 63 == 8:      # jr
            rs = (w >> 21) & 31
            if rs == 31:
                return tag + '{ %s%s return; }' % (commit(0), ds), None
            tgts = [x for x in self.tables.get(a, (0, []))[1] if self.local(x, entry, end)]
            if not tgts and self.ra_copy(a, rs, entry, end):      # a return through a copy of ra (RecompOne f4f8a79, NOTICE)
                self.stats['jr through a copy of ra (returns)'] += 1
                return tag + '{ %s%s return; }' % (commit(0), ds), None
            out = 'u32 jt = %s; %s%s ' % (self.R(rs), commit(0), ds)
            if tgts:
                out += 'switch (jt) { ' + ' '.join('case 0x%08x: goto L%08x;' % (x, x) for x in sorted(set(tgts))) + ' } '
            else:
                p = self.im.w(a - 4)
                if p >> 26 == 9 and (p >> 21) & 31 == 0 and (p >> 16) & 31 == rs and p & 0xffff in (0xa0, 0xb0, 0xc0):
                    self.stats['BIOS calls (jr to 0xa0/0xb0/0xc0)'] += 1
                else:
                    self.stats['jr through guest_fn (no table)'] += 1
            out += '__attribute__((musttail)) return guest_fn(jt)(c);'
            return tag + '{ ' + out + ' }', None
        if op == 0 and w & 63 == 9:      # jalr
            rs, rd = (w >> 21) & 31, (w >> 11) & 31
            self.stats['jalr (indirect calls)'] += 1
            s = 'u32 jt = %s; %s %s%s guest_fn(jt)(c);' % (self.R(rs), self.setR(rd, '0x%08xu' % (a + 8)), commit(rd), ds)
            return tag + '{ ' + s + ' }', a + 8
        if op == 3:                      # jal
            s = 'c->r[31] = 0x%08xu; %s%s ' % (a + 8, commit(31), ds)
            if not self.direct(t) and t not in self.entry_set:
                self.stats['jal outside the program (overlays)'] += 1
            s += '%s(c);' % self.fn(t)
            return tag + s, a + 8
        if op == 2 or k == 'j':
            if t in self.entry_set and not self.local(t, entry, end):
                self.stats['tail calls (j to a function)'] += 1
            return tag + '{ ' + commit(0) + ds + ' ' + self.goto(t, entry, end, a) + ' }', None
        cond = self.cond(w)
        link = k == 'bal'
        s = '{ int t = %s; ' % cond
        if link:
            s += 'c->r[31] = 0x%08xu; ' % (a + 8)       # the R3000 links whether or not the branch is taken
        s += commit(31 if link else 0)
        if link and t in self.entry_set:
            s += '%s if (t) { %s(c); goto L%08x; } }' % (ds, self.fn(t), a + 8)
            self.need.add(a + 8)
            return tag + s, a + 8
        s += '%s if (t) { %s } }' % (ds, self.goto(t, entry, end, a))
        return tag + s, a + 8

    def check_slot_load(self, a, w, dw):
        """A load in a branch delay slot: its delay runs into the branch's targets, which this translation can't
        follow. Each case where a known successor would notice is listed in the report."""
        T = delayed_dest(dw)
        if not T:
            return
        k = kind(w)
        t = target(a, w)
        succ = []
        if k == 'jr' and (w >> 21) & 31 == 31:
            self.stats['loads in a jr ra delay slot'] += 1
            return
        if k in ('br', 'bal'):
            succ = [t, a + 8]
        elif k == 'j':
            succ = [t]
        elif k == 'call':
            succ = [t, a + 8]
        elif k == 'jalr':
            succ = [a + 8]
        elif k == 'jr':
            succ = self.tables.get(a, (0, []))[1]
        for s in succ:
            if s is not None and self.im.inside(s):
                n = self.im.w(s)
                if T in reads(n) or delayed_dest(n) == T:
                    self.notes['load delay crossing a branch (successor reads the register)'].append(a + 4)

    def cond(self, w):
        op = w >> 26
        rs, rt = (w >> 21) & 31, (w >> 16) & 31
        S, T = self.R(rs), self.R(rt)
        SS = '(s32)%s' % S
        if op == 1:
            return '(%s >= 0)' % SS if rt & 1 else '(%s < 0)' % SS
        if op == 4: return '(%s == %s)' % (S, T)
        if op == 5: return '(%s != %s)' % (S, T)
        if op == 6: return '(%s <= 0)' % SS
        if op == 7: return '(%s > 0)' % SS
        raise AssertionError

    def R(self, n):
        return '0u' if n == 0 else 'c->r[%d]' % n

    def setR(self, n, e):
        return '' if n == 0 else 'c->r[%d] = %s;' % (n, e)

    def bad(self, a, w, what):
        self.unimpl[what] += 1
        return 'UNIMPL(c, 0x%08x, 0x%08x);' % (a, w)

    # ---- everything else
    def simple(self, a, w, ld=None, base=None):
        """C for a non-branch instruction. ld: a load's result goes into a new temporary of that name instead of
        its register (the delayed write); base: lwl/lwr merge with this value (the pending load) instead."""
        if w == 0:
            return ''
        op = w >> 26
        rs, rt, rd, sa = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
        f = w & 63
        imm = w & 0xffff
        si = s16(imm)
        S, T = self.R(rs), self.R(rt)
        SS, ST = '(s32)' + S, '(s32)' + T
        sr = self.setR

        def load(e):
            if ld:
                return 'u32 %s = %s;' % (ld, e)
            if rt == 0:
                return '(void)(%s);' % e      # the access still happens (hardware registers)
            return sr(rt, e)

        if op == 0:
            if f == 0: return sr(rd, '%s << %d' % (T, sa))
            if f == 2: return sr(rd, '%s >> %d' % (T, sa))
            if f == 3: return sr(rd, '(u32)(%s >> %d)' % (ST, sa))
            if f == 4: return sr(rd, '%s << (%s & 31)' % (T, S))
            if f == 6: return sr(rd, '%s >> (%s & 31)' % (T, S))
            if f == 7: return sr(rd, '(u32)(%s >> (%s & 31))' % (ST, S))
            if f == 0xc: return 'guest_syscall(c, 0x%08x);' % a
            if f == 0xd: return 'guest_break(c, 0x%08x, %d);' % (a, (w >> 6) & 0xfffff)
            if f == 0x10: return sr(rd, 'c->hi')
            if f == 0x11: return 'c->hi = %s;' % S
            if f == 0x12: return sr(rd, 'c->lo')
            if f == 0x13: return 'c->lo = %s;' % S
            if f == 0x18: return 'MULT(c, (s64)%s * %s);' % (SS, ST)
            if f == 0x19: return 'MULT(c, (u64)%s * %s);' % (S, T)
            if f == 0x1a: return 'DIV(c, %s, %s);' % (S, T)
            if f == 0x1b: return 'DIVU(c, %s, %s);' % (S, T)
            if f == 0x20:
                self.stats['add (trapping form, does not trap)'] += 1
                return sr(rd, 'ADDO(c, 0x%08x, %s, %s)' % (a, S, T)) or 'ADDO(c, 0x%08x, %s, %s);' % (a, S, T)
            if f == 0x21: return sr(rd, '%s + %s' % (S, T))
            if f == 0x22:
                self.stats['sub (trapping form, does not trap)'] += 1
                return sr(rd, 'SUBO(c, 0x%08x, %s, %s)' % (a, S, T)) or 'SUBO(c, 0x%08x, %s, %s);' % (a, S, T)
            if f == 0x23: return sr(rd, '%s - %s' % (S, T))
            if f == 0x24: return sr(rd, '%s & %s' % (S, T))
            if f == 0x25: return sr(rd, '%s | %s' % (S, T))
            if f == 0x26: return sr(rd, '%s ^ %s' % (S, T))
            if f == 0x27: return sr(rd, '~(%s | %s)' % (S, T))
            if f == 0x2a: return sr(rd, '%s < %s' % (SS, ST))
            if f == 0x2b: return sr(rd, '%s < %s' % (S, T))
            return self.bad(a, w, 'special %02x' % f)
        if op == 8:
            self.stats['addi (trapping form, does not trap)'] += 1
            return sr(rt, 'ADDO(c, 0x%08x, %s, 0x%08xu)' % (a, S, si & 0xffffffff)) or \
                'ADDO(c, 0x%08x, %s, 0x%08xu);' % (a, S, si & 0xffffffff)
        if op == 9: return sr(rt, '%s + %d' % (S, si) if si >= 0 else '%s - %du' % (S, -si))
        if op == 0xa: return sr(rt, '%s < %d' % (SS, si))
        if op == 0xb: return sr(rt, '%s < 0x%xu' % (S, si & 0xffffffff))
        if op == 0xc: return sr(rt, '%s & 0x%x' % (S, imm))
        if op == 0xd: return sr(rt, '%s | 0x%x' % (S, imm))
        if op == 0xe: return sr(rt, '%s ^ 0x%x' % (S, imm))
        if op == 0xf: return sr(rt, '0x%08xu' % (imm << 16))
        A = '%s + %d' % (S, si) if si >= 0 else '%s - %du' % (S, -si)
        B = base if base else T
        if op == 0x20: return load('(u32)(s32)RD8S(%s)' % A)
        if op == 0x21: return load('(u32)(s32)RD16S(%s)' % A)
        if op == 0x22: return load('LWL(%s, %s)' % (A, B))
        if op == 0x23: return load('RD32(%s)' % A)
        if op == 0x24: return load('RD8(%s)' % A)
        if op == 0x25: return load('RD16(%s)' % A)
        if op == 0x26: return load('LWR(%s, %s)' % (A, B))
        if op == 0x28: return 'WR8(%s, %s);' % (A, T)
        if op == 0x29: return 'WR16(%s, %s);' % (A, T)
        if op == 0x2a: return 'SWL(%s, %s);' % (A, T)
        if op == 0x2b: return 'WR32(%s, %s);' % (A, T)
        if op == 0x2e: return 'SWR(%s, %s);' % (A, T)
        if op == 0x10: return self.cop0(a, w, load)
        if op == 0x12: return self.cop2(a, w, load)
        if op == 0x32: return 'GTE_WD(c, %d, RD32(%s));' % (rt, A)            # lwc2
        if op == 0x3a: return 'WR32(%s, GTE_RD(c, %d));' % (A, rt)            # swc2
        return self.bad(a, w, 'op %02x' % op)

    def cop0(self, a, w, load):
        sub, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        if sub == 0: return load('COP0_READ(c, %d)' % rd)
        if sub == 4: return 'COP0_WRITE(c, %d, %s);' % (rd, self.R(rt))
        if sub == 0x10 and w & 63 == 0x10: return 'COP0_RFE(c);'
        return self.bad(a, w, 'cop0 %02x' % sub)

    def cop2(self, a, w, load):
        sub, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        if sub == 0: return load('GTE_RD(c, %d)' % rd)          # mfc2
        if sub == 2: return load('GTE_RC(c, %d)' % rd)          # cfc2
        if sub == 4: return 'GTE_WD(c, %d, %s);' % (rd, self.R(rt))   # mtc2
        if sub == 6: return 'GTE_WC(c, %d, %s);' % (rd, self.R(rt))   # ctc2
        if sub & 0x10:
            self.stats['GTE commands'] += 1
            return 'GTE_CMD(c, 0x%07xu);' % (w & 0x1ffffff)
        return self.bad(a, w, 'cop2 %02x' % sub)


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


def fnv1a64(b):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
    return h


def read_entries(path):
    out = set()
    if path and os.path.exists(path):
        for line in open(path):
            line = line.split('#')[0].strip()
            if line:
                out.add(int(line, 16))
    return out


RECHECK = False                 # --recheck: direct calls check their target's first word in RAM


def translate(path, out, config=None, raw_base=None, entries_file=None, quiet=False):
    if config:
        load_config(config)
    im = Image(path, raw_base)
    extra = read_entries(os.path.join(config, 'extra_entries.txt') if config else None) | read_entries(entries_file)
    if OVL['name']:
        inside = sorted(x for x in extra if im.inside(x))
        if not inside:
            raise SystemExit('%s: --name needs --entries inside the image' % path)
        im.entry = inside[0]
    disc = Discovery(im, extra).run()
    tr = Trans(im, disc)
    ents = tr.entries
    bodies = []
    for i, e in enumerate(ents):
        end = ents[i + 1] if i + 1 < len(ents) else im.end
        bodies.append(tr.function(e, end))
    os.makedirs(out, exist_ok=True)
    gen_note = '/* generated by ps1/tools/psxc.py from the game\'s own program: never commit */\n'
    with changed_only(os.path.join(out, 'funcs.h')) as f:
        f.write(gen_note + '#pragma once\n#include "cpu.h"\n' + ''.join(h + '\n' for h in HOOKS))
        f.write(''.join('void %s(CPU *c);\n' % fname(e) for e in ents))
    n = 0
    for i in range(0, len(bodies), FILE_FUNCS):
        with changed_only(os.path.join(out, 'f_%03d.c' % n)) as f:
            f.write(gen_note + '#include "funcs.h"\n\n' + '\n\n'.join(bodies[i:i + FILE_FUNCS]) + '\n')
        n += 1
    if OVL['name']:
        nm = OVL['name']
        words = struct.unpack_from('<%dI' % (len(im.m) // 4), im.m)
        with changed_only(os.path.join(out, 'ovl.c')) as f:
            f.write(gen_note + '#include "funcs.h"\n')
            f.write('static const u32 code[0x%x] = {\n' % len(words))
            for i in range(0, len(words), 8):
                f.write(','.join('0x%08x' % x for x in words[i:i + 8]) + ',\n')
            f.write('};\nstatic const Ps1OvlFn fns[%d] = {\n' % len(ents))
            for e in ents:
                lo, n = tr.ranges[e]
                f.write('{ 0x%08xu, 0x%08xu, %d, %s },\n' % (e, lo, n, fname(e)))
            f.write('};\nconst Ps1Ovl ps1_ovl_%s = { "%s", 0x%08xu, 0x%08xu, 0x%016xull, code, fns, %d };\n'
                    % (nm, nm, im.base, im.end, fnv1a64(im.m), len(ents)))
        with open(os.path.join(out, 'external.txt'), 'w') as f:
            f.write(''.join('%08x\n' % t for t in sorted(tr.ext)))
    else:
      with changed_only(os.path.join(out, 'dispatch.c')) as f:
        f.write(gen_note + '#include "funcs.h"\n')
        f.write('const u32 guest_text_start = 0x%08xu, guest_text_end = 0x%08xu;\n' % (im.base, im.end))
        f.write('const u64 guest_image_hash = 0x%016xull;  /* FNV-1a 64 of the image: the runtime arms the table when RAM matches */\n'
                % fnv1a64(im.m))
        f.write('const u32 guest_entry = 0x%08xu;\n' % im.entry)
        f.write('const guest_fn_t guest_table[0x%x] = {\n' % ((im.end - im.base) // 4))
        for e in ents:
            f.write('[0x%x] = f_%08x,\n' % ((e - im.base) // 4, e))
        f.write('};\n')
    with changed_only(os.path.join(out, 'image.h')) as f:
        f.write(gen_note + '#define GUEST_BASE 0x%08xu\n#define GUEST_SIZE 0x%xu\n#define GUEST_ENTRY 0x%08xu\n'
                '#define GUEST_GP 0x%08xu\n#define GUEST_BSS 0x%08xu\n#define GUEST_BSS_SIZE 0x%xu\n#define GUEST_SP 0x%08xu\n'
                % (im.base, len(im.m), im.entry, im.gp, im.bss, im.bss_size, im.sp))
    ops = collections.Counter()
    for a in disc.code:
        nm = name(im.w(a), a)
        if nm:
            ops[nm] += 1
    with open(os.path.join(out, 'report.txt'), 'w') as f:
        f.write('program %s: base %#x size %#x entry %#x gp %#x\n' % (os.path.basename(path), im.base, len(im.m), im.entry, im.gp))
        f.write('functions: %d (hard %d: entry, jal targets, extra; soft %d: pointers, lui pairs, gaps)\n'
                % (len(ents), len(disc.hard), len(disc.soft - disc.hard)))
        f.write('code words reached: %d of %d\n' % (len(disc.code), len(im.m) // 4))
        f.write('jump tables: %d\n' % len(disc.tables))
        f.write('invalid words reached: %d%s\n' % (len(disc.invalid), ''.join(' %#x' % x for x in sorted(disc.invalid)[:20])))
        for k, v in sorted(tr.stats.items()):
            f.write('%s: %d\n' % (k, v))
        for k, v in disc.ext_calls.most_common():
            f.write('jal outside the program: %#010x x%d\n' % (k, v))
        for k, v in tr.notes.items():
            f.write('%s: %d%s\n' % (k, len(v), ''.join(' %#x' % x for x in v[:20])))
        for k, v in tr.unimpl.most_common():
            f.write('UNIMPL %s: %d\n' % (k, v))
        f.write('mnemonics used: %d\n' % len(ops))
        for k, v in sorted(ops.items()):
            f.write('  %s %d\n' % (k, v))
    if not quiet:
        print(''.join(open(os.path.join(out, 'report.txt')).readlines()[:40]), end='')
    return im, disc, tr


def main():
    args = sys.argv[1:]
    raw = entries = None
    if '--raw' in args:
        i = args.index('--raw'); raw = int(args[i + 1], 16); del args[i:i + 2]
    if '--entries' in args:
        i = args.index('--entries'); entries = args[i + 1]; del args[i:i + 2]
    global FN, RECHECK
    if '--recheck' in args:
        RECHECK = True; args.remove('--recheck')
    if '--name' in args:
        i = args.index('--name'); OVL['name'] = args[i + 1]; del args[i:i + 2]
        FN = 'f_%s_' % OVL['name']
    if len(args) < 2:
        raise SystemExit(__doc__)
    translate(args[0], args[1], args[2] if len(args) > 2 else None, raw, entries)


if __name__ == '__main__':
    main()
