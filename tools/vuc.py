#!/usr/bin/env python3
"""AntStation: VU micro programs to C.

    vuc.py GAME.ELF OUTDIR [CONFIG_DIR]
    vuc.py --find GAME.ELF

Writes OUTDIR/vu_progs.c: one C function per VU1 program found in the player's ELF, and the
table runtime/vu1.c looks programs up in (by an FNV-1a hash of the program's bytes in micro
memory, checked when an MPG upload changes it). Programs come from the ELF's .DVP overlay table
(GCC/SN builds, e.g. F&F) or, for other builds, from the VIF1 packets the game uploads them with:
VU1_MPG in CONFIG_DIR/patches.py lists the address of each program's first MPG code (--find prints the
likely ones). Neither: an empty table, and the interpreter runs everything.
VU1_ENTRIES there lists addresses the schedule should also cover (entries()); VU1_OVERLAYS lists routines the game swaps
in behind a program (overlays()).

Every pair calls vu_pair() from runtime/vu_ops.h with its two instruction words as constants and
the small up_/lw_ functions made for those words (the decoders, folded per word),
so the semantics are the interpreter's exactly and the compiler folds the decoding away. Every
pair gets a label; after a pair whose predecessor can't branch, the next pc is known and the
code goes straight on; otherwise a switch on pc picks the label. A pc outside the program
continues in the interpreter (vu_interp_from).
"""
import os, re, runpy, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ps2elf import Elf

GEN_MARK = "/* Generated from the user's game files by tools/vuc.py; never commit (the publishing audit checks). */\n"
BRANCH_OPS = {0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2c, 0x2d, 0x2e, 0x2f}


def fnv(b):
    h = 1469598103934665603
    for x in b:
        h ^= x
        h = (h * 1099511628211) & 0xffffffffffffffff
    return h


def mpg_chain(elf, addr):
    """The MPG codes from addr on that load one stretch of micro memory: (VU1 address, bytes, end address)"""
    word = lambda a: struct.unpack_from('<I', elf.d, elf.off(a))[0]
    a, start, img = addr, None, b''
    while True:
        try:
            w = word(a)
        except (ValueError, KeyError, struct.error):
            break
        if w == 0 and start is not None:            # VIF NOP: alignment between packets
            a += 4
            if a - end > 12:
                break
            continue
        if (w >> 24) & 0x7f != 0x4a:
            break
        n, vu = (((w >> 16) & 255) or 256) * 8, (w & 0xffff) * 8
        if (a + 4) % 8 or vu + n > 0x4000 or (start is not None and vu != start + len(img)):
            break
        if start is None:
            start = vu
        o = elf.off(a + 4)
        data = elf.d[o:o + n]
        if len(data) != n:
            break
        img += data
        a = end = a + 4 + n
    return (start, img, end) if start is not None else None


def find(elf):
    """Likely programs: MPG chains whose upper words have the two always-zero bits clear and that end (E bit)"""
    for lo, hi in ((v, v + fs) for v, o, fs, ms in elf.segments()):
        a = lo
        while a < hi:
            c = mpg_chain(elf, a)
            if c:
                ups = struct.unpack('<%dI' % (len(c[1]) // 4), c[1])[1::2]
                if not any(u & 0x06000000 for u in ups) and any(u & 0x40000000 for u in ups):
                    print('%#x: %d pairs at VU1 %#x' % (a, len(ups), c[0]))
                    a = c[2]
                    continue
            a += 4


def entries(config, progs):
    """VU1_ENTRIES in CONFIG_DIR/patches.py: {program hash: [address or (jump, target)]} beyond what entries_of() and
    schedule() work out. An address is where runs start or any computed jump may land; a (jump, target) is one computed
    jump's target, which costs fewer states. PS2_GS_STATS=1 prints the ones a game still misses, ready to paste."""
    path = os.path.join(config, 'patches.py') if config else ''
    listed = runpy.run_path(path).get('VU1_ENTRIES', {}) if os.path.exists(path) else {}
    size = {fnv(img): (start, len(img)) for name, start, img in progs}
    over = overlays(None, config, progs)
    for h, at in listed.items():
        if h not in size:
            sys.exit('vuc: VU1_ENTRIES in %s: no program with hash %#018x' % (path, h))
        main = lambda a: size[h][0] <= a < size[h][0] + size[h][1] - 8
        for e in at:
            for a in e if isinstance(e, tuple) else (e,):
                if a & 7 or not (main(a) or isinstance(e, tuple) and any(o <= a < o + n - 8 for o, n, _ in over.get(h, ()))):
                    sys.exit('vuc: VU1_ENTRIES in %s: %#x is not a pair of program %#018x' % (path, a, h))
    return listed


def overlays(elf, config, progs):
    """VU1_OVERLAYS in CONFIG_DIR/patches.py: {program hash: [(address in the ELF, bytes, [VU1 addresses])]}, routines the
    game uploads behind that program while it stays loaded, several to one place in turn [F&F: 13 routines, two places].
    Returns {program hash: [(VU1 address, size, bytes)]}, one entry per routine and address (bytes None without an ELF)."""
    path = os.path.join(config, 'patches.py') if config else ''
    listed = runpy.run_path(path).get('VU1_OVERLAYS', {}) if os.path.exists(path) else {}
    size, out = {fnv(img): (start, start + len(img)) for name, start, img in progs}, {}
    for h, routines in listed.items():
        if h not in size:
            sys.exit('vuc: VU1_OVERLAYS in %s: no program with hash %#018x' % (path, h))
        for ea, n, places in routines:
            img = None
            if elf:
                try:
                    o = elf.off(ea)
                except (ValueError, KeyError):
                    sys.exit('vuc: VU1_OVERLAYS in %s: %#x is not in the ELF' % (path, ea))
                img = bytes(elf.d[o:o + n])
            for a in places:
                if a & 7 or n & 7 or n < 16 or a + n > 0x4000 or (a < size[h][1] and a + n > size[h][0]) or (elf and len(img) != n):
                    sys.exit('vuc: VU1_OVERLAYS in %s: %#x bytes of %#x don\'t fit at VU1 %#x' % (path, n, ea, a))
                out.setdefault(h, []).append((a, n, img))
    return out


def programs(elf, config=None):
    """(name, start, bytes) per VU1 program: the .DVP overlay groups laid out at their VU1
    addresses [verified 2026-11-06: F&F's 5 groups, each from VU1 address 0]."""
    path = os.path.join(config, 'patches.py') if config else ''
    listed = runpy.run_path(path).get('VU1_MPG', []) if os.path.exists(path) else []
    if listed:
        out = []
        for a in listed:
            c = mpg_chain(elf, a)
            if not c:
                sys.exit('vuc: no MPG code at %#x (VU1_MPG in %s)' % (a, path))
            out.append(('m%x' % a, c[0], c[1]))
        return out
    try:
        groups = elf.vu1_programs()
    except (ValueError, KeyError):
        return []
    out = []
    for g, chunks in groups.items():
        start = min(c['vma'] for c in chunks)
        end = max(c['vma'] + c['size'] for c in chunks)
        img = bytearray(end - start)
        for c in chunks:
            o = elf.off(c['lma'])
            img[c['vma'] - start:c['vma'] - start + c['size']] = elf.d[o:o + c['size']]
        out.append(('g%u' % g, start, bytes(img)))
    return out


def is_branch(lo, hi):
    return not (hi & 0x80000000) and (lo >> 25) in BRANCH_OPS


def vf_use(lo, hi):
    """runtime/vu_ops.h vf_use, for constants in the generated code (tests/vu_prog_check compares the two on
    every pair): vector lanes read and written (reg * 4 + lane), integer registers read, waits and latencies"""
    rd, wr, vi, load = [], [], 0, 0

    def lanes(to, r, m):
        if r:
            to.extend(r * 4 + l for l in range(4) if m & (8 >> l))
    dest, ft, fs, fd, bc, fn = hi >> 21 & 15, hi >> 16 & 31, hi >> 11 & 31, hi >> 6 & 31, 8 >> (hi & 3), hi & 63
    if fn < 0x3c:
        if fn < 0x1c:
            lanes(rd, fs, dest); lanes(rd, ft, bc)
        elif fn < 0x28:
            lanes(rd, fs, dest)
        else:
            m = 0xe if fn == 0x2e else dest
            lanes(rd, fs, m); lanes(rd, ft, m)
        lanes(wr, fd, 0xe if fn == 0x2e else dest)
    else:
        ix = (hi >> 6 & 31) * 4 + (fn & 3)
        if ix < 0x10 or 0x18 <= ix < 0x1c:
            lanes(rd, fs, dest); lanes(rd, ft, bc)
        elif ix < 0x18 or ix == 0x1d:
            lanes(rd, fs, dest); lanes(wr, ft, dest)
        elif ix == 0x1f:
            lanes(rd, fs, 0xe); lanes(rd, ft, 1)
        elif ix < 0x28:
            lanes(rd, fs, dest)
        elif ix == 0x2e:
            lanes(rd, fs, 0xe); lanes(rd, ft, 0xe)
        elif ix < 0x2f:
            lanes(rd, fs, dest); lanes(rd, ft, dest)
    q_set = p_set = q_wait = p_wait = 0
    if not hi & 0x80000000:
        ld, lft, lfs, fsf, ftf = lo >> 21 & 15, lo >> 16 & 31, lo >> 11 & 31, 8 >> (lo >> 21 & 3), 8 >> (lo >> 23 & 3)
        it, is_, maj, ix = lo >> 16 & 15, lo >> 11 & 15, lo >> 25, (lo >> 6 & 31) * 4 + (lo & 3)
        special = maj == 0x40 and lo & 0x3c == 0x3c
        if maj in (0x00, 0x04, 0x05, 0x08, 0x09, 0x18, 0x1a, 0x1b, 0x24, 0x25, 0x28, 0x29, 0x2c, 0x2d, 0x2e, 0x2f):
            vi |= 1 << is_
        if maj in (0x01, 0x05, 0x28, 0x29):
            vi |= 1 << it
        if maj == 0x04:
            load = it
        if maj == 0x40 and not special:
            f = lo & 0x3f
            if f in (0x30, 0x31, 0x32, 0x34, 0x35):
                vi |= 1 << is_
            if f in (0x30, 0x31, 0x34, 0x35):
                vi |= 1 << it
        if special:
            if ix in (0x34, 0x36, 0x3d, 0x3e, 0x3f, 0x6c):
                vi |= 1 << is_
            if ix in (0x35, 0x37, 0x3f):
                vi |= 1 << it
            if ix == 0x3e:
                load = it
        if maj == 0x00:
            lanes(wr, lft, ld)
        elif maj == 0x01:
            lanes(rd, lfs, ld)
        elif special:
            if ix == 0x30:
                lanes(rd, lfs, ld); lanes(wr, lft, ld)
            elif ix == 0x31:
                lanes(rd, lfs, (ld >> 1 | ld << 3) & 15); lanes(wr, lft, ld)
            elif ix in (0x34, 0x36, 0x3d, 0x40, 0x41, 0x64):
                lanes(wr, lft, ld)
            elif ix in (0x35, 0x37):
                lanes(rd, lfs, ld)
            elif ix in (0x38, 0x3a):
                lanes(rd, lfs, fsf); lanes(rd, lft, ftf)
            elif ix == 0x39:
                lanes(rd, lft, ftf)
            elif ix in (0x3c, 0x42, 0x43):
                lanes(rd, lfs, fsf)
            elif ix >= 0x70:
                lanes(rd, lfs, 0xf)
            q_set = {0x38: 7, 0x39: 7, 0x3a: 13}.get(ix, 0)
            lat = {0x70: 11, 0x71: 18, 0x72: 18, 0x73: 24, 0x74: 54, 0x75: 54, 0x76: 12, 0x78: 12, 0x79: 18,
                   0x7a: 12, 0x7c: 29, 0x7d: 54, 0x7e: 44}.get(ix, 0)
            p_set = lat - 1 if lat else 0
        wait = maj == 0x40 and lo & 0x3f == 0x3f
        q_wait = int(bool(q_set) or (wait and lo >> 6 & 31 == 0x0e))
        p_wait = int(bool(p_set) or (wait and lo >> 6 & 31 == 0x1e))
    return rd, wr, load, q_wait, q_set, p_wait, p_set, vi & 0xfffe


def use_c(lo, hi):
    rd, wr, load, qw, qs, pw, ps, vi = vf_use(lo, hi)
    return '{{%s}, {%s}, %d, %d, %d, %d, %d, %d, %d, 0x%x}' % (
        ', '.join(map(str, rd)) or '0', ', '.join(map(str, wr)) or '0', len(rd), len(wr), load, qw, qs, pw, ps, vi)


# ---- scheduling: code per (pair, pipeline state)
SPECIAL = lambda lo: lo >> 25 == 0x40 and lo & 0x3c == 0x3c
LIX = lambda lo: (lo >> 6 & 31) * 4 + (lo & 3)
NOP_LO, COND, FLAG_READ = 0x8000033c, {0x28, 0x29, 0x2c, 0x2d, 0x2e, 0x2f}, \
    {0x10: 'c', 0x12: 'c', 0x13: 'c', 0x1c: 'c', 0x14: 's', 0x16: 's', 0x17: 's', 0x18: 'm', 0x1a: 'm', 0x1b: 'm'}


def sets_mac(hi):
    """upper_body calls set_flags for this word"""
    f = hi & 63
    if f < 0x3c:
        return f >> 2 not in (4, 5) if f < 0x1c else f < 0x2f and f not in (0x1d, 0x1f, 0x2b)
    x = (hi >> 6 & 31) * 4 + (f & 3)
    return x < 0x10 or 0x18 <= x < 0x1d or x == 0x1e or 0x20 <= x <= 0x2a or x in (0x2c, 0x2d, 0x2e)


def is_clip(hi):
    return hi & 63 >= 0x3c and (hi >> 6 & 31) * 4 + (hi & 3) == 0x1f


def upper_nop(hi):
    x = (hi >> 6 & 31) * 4 + (hi & 3)
    return hi & 63 >= 0x3c and (x == 0x2f or x == 0x2b or x > 0x2f)


def vi_written(lo):
    """(integer register the lower op writes last, whether a branch right after sees the new value)"""
    op, it, is_, id_ = lo >> 25, lo >> 16 & 15, lo >> 11 & 15, lo >> 6 & 15
    if op == 0x40:
        if not SPECIAL(lo):
            return {0x30: id_, 0x31: id_, 0x32: it, 0x34: id_, 0x35: id_}.get(lo & 63, 0), 0
        x = LIX(lo)
        return {0x34: is_, 0x36: is_, 0x35: it, 0x37: it, 0x3c: it, 0x3e: it, 0x68: it, 0x69: it}.get(x, 0), int(x in (0x3e, 0x68, 0x69))
    if op == 0x04:
        return (it if lo >> 21 & 15 else 0), 1
    if op in (0x08, 0x09):
        return it, 0
    if op in (0x10, 0x12, 0x13):
        return 1, 1
    if op in (0x14, 0x16, 0x17, 0x18, 0x1a, 0x1b, 0x1c, 0x21, 0x25):
        return it, 1
    return 0, 0


class TooMany(Exception):
    pass


# A state, as the pair that comes next finds it: lanes and integer registers not ready yet and Q / P in flight,
# in cycles from the last pair's issue; ages of the MAC/status and clip writes, newest first, up to the first
# one every later read sees (3: 4 or more by then); the integer register the last pairs wrote and how many of them
# in a row; whether the last pair was an XGKICK.
CLEAN = ((), (), 0, 0, 0, 0, (3,), (3,), 0, 0, 0)


def step(p, u, S):
    """One pair from state S: (cycles to its issue, Q commits, P commits, ages at its flag reads, state after)"""
    lo, hi = p
    rd, wr, load, qw, qs, pw, ps, vi = u
    vf, vir, qr, qd, pr, pd, fa, ca, reg, cnt, kick = S
    vf, vir = dict(vf), dict(vir)
    d = max([1] + [vf.get(l, 0) for l in rd] + [vir.get(r, 0) for r in range(1, 16) if vi >> r & 1] + [pr if pw else 0, qr if qw else 0])
    vf = {l: c - d for l, c in vf.items() if c - d > 1}
    vir = {r: c - d for r, c in vir.items() if c - d > 1}
    for l in wr:
        vf[l] = 4
    if load:
        vir[load] = 4
    qc, pc = 0 < qd <= d, 0 < pd <= d
    qr, qd, pr, pd = (max(0, x - d) for x in (qr, qd, pr, pd))
    lower = not hi & 0x80000000
    if lower and SPECIAL(lo):
        x = LIX(lo)
        if qs:
            qr = qd = qs
        if ps:
            pr, pd = ps, ps + 1
        if x == 0x3b:
            qd = 0
        if x == 0x7b:
            pd = 0
    fa, ca = tuple(a + d for a in fa), tuple(a + d for a in ca)

    def after(t, new):
        out = []
        for a in ((0,) + t if new else t):
            out.append(min(a, 3))
            if a >= 3:
                break
        return tuple(out)
    op = lo >> 25 if lower else None
    f2 = after(fa, sets_mac(hi) or op == 0x15)
    c2 = (3,) if op == 0x11 else after(ca, is_clip(hi))
    w, ex = vi_written(lo) if lower else (0, 0)
    if op in COND and cnt > 4 and reg in (lo >> 16 & 15, lo >> 11 & 15):
        raise TooMany('a branch on an integer register written 5 times running')      # it sees the value 4 writes back
    reg2, cnt2 = (0, 0) if not w or ex else (w, min(cnt + 1, 5) if reg == w else 1)
    k2 = int(lower and SPECIAL(lo) and LIX(lo) == 0x6c)
    S2 = (tuple(sorted(vf.items())), tuple(sorted(vir.items())), qr if qr > 1 else 0, qd, pr if pr > 1 else 0, pd, f2, c2, reg2, cnt2, k2)
    return d, qc, pc, fa, ca, S2


def visible(ages):
    return next(i for i, a in enumerate(ages) if a >= 4)


def entries_of(start, pairs):
    """Where a run may start with code ready for it: the program's start, after each end, and a leading table of B's
    (anything else goes to the pair-by-pair code)"""
    n, jump = len(pairs), lambda k: k < n and not pairs[k][1] >> 31 and pairs[k][0] >> 25 == 0x20
    out = {start} | {start + 8 * k + 16 for k, (lo, hi) in enumerate(pairs) if hi >> 30 & 1 and k + 2 < n}
    k = 0
    while k < min(n, 64) and (jump(k) or jump(k + 1)):
        out.add(start + 8 * k)
        k += 1
    return sorted(out)


def hand_links(pairs, start):
    """{integer register: addresses} a routine may return to where the link is set by hand: IADDIU reg, vi0, address / 8
    right before or after a B or a computed jump"""
    op, out = [None if hi >> 31 else lo >> 25 for lo, hi in pairs], {}
    for k, (lo, hi) in enumerate(pairs):
        if op[k] == 0x08 and not lo >> 11 & 15 and {0x20, 0x24} & set(op[max(k - 1, 0):k + 2]):
            a = ((lo >> 10 & 0x7800) | (lo & 0x7ff)) * 8
            if start <= a < start + 8 * len(pairs):
                out.setdefault(lo >> 16 & 15, set()).add(a)
    return out


def all_pairs(start, pairs, over):
    """{virtual pc: (lower, upper)}. An overlay's pairs are at address | v << 16, v being its number from 1: the same
    address holds different code from one run to the next, never within one (nothing uploads while a program runs)."""
    code = {start + 8 * k: p for k, p in enumerate(pairs)}
    for v, (a, n, img) in enumerate(over, 1):
        code.update((a + o | v << 16, struct.unpack_from('<II', img, o)) for o in range(0, n, 8))
    return code


def schedule(start, pairs, mmask, cap, listed=(), over=()):
    """Every (pair, next pc, ending, state) a run can reach: {node: (step result, [successor nodes], computed jump?)}
    Both pcs are virtual (all_pairs)."""
    n, code = len(pairs), all_pairs(start, pairs, over)
    uses, links = {p: vf_use(*p) for p in set(code.values())}, hand_links(pairs, start)
    one = {}
    for e in listed:
        if isinstance(e, tuple):
            one.setdefault(e[0], set()).add(e[1])
    listed = {e for e in listed if not isinstance(e, tuple)}
    covers = lambda v, a: over[v - 1][0] <= a < over[v - 1][0] + over[v - 1][1]
    same = lambda pc, a: a | pc >> 16 << 16 if pc >> 16 and covers(pc >> 16, a) else a       # address a as the code at pc sees it

    def targets(pc):
        """where the computed jump at pc may go: from an overlay to the places listed for it or a hand-set link; one
        that lands on overlays may find any of them, but for those that would replace the code at pc"""
        a, v, out = pc & 0xffff, pc >> 16, []
        to = one.get(a, set()) | (links.get(code[pc][0] >> 11 & 15, set()) if v else likely)
        for t in sorted(to):
            if start <= t < start + 8 * n:
                out.append(t)
            out += [t | w << 16 for w in range(1, len(over) + 1) if covers(w, t) and
                    (not v or w == v or over[w - 1][0] >= over[v - 1][0] + over[v - 1][1] or over[v - 1][0] >= over[w - 1][0] + over[w - 1][1])]
        return out
    jump = {k for k, (lo, hi) in enumerate(pairs) if not hi >> 31 and lo >> 25 == 0x20}
    # a computed jump's likely targets: returns, and tables of B's
    likely = {start + 8 * k + 16 for k, (lo, hi) in enumerate(pairs) if not hi >> 31 and lo >> 25 in (0x21, 0x25)} | \
        {start + 8 * k for k in jump if {k - 2, k - 1, k + 1, k + 2} & jump} | set(listed)
    ents = [(e, e + 8 & mmask, 0, CLEAN) for e in sorted(set(entries_of(start, pairs)) | set(listed))]
    nodes, todo = {}, list(reversed(ents))
    while todo:
        node = todo.pop()
        if node in nodes:
            continue
        if len(nodes) >= cap:
            raise TooMany('more than %d states' % cap)
        pc, npc, ending, S = node
        lo, hi = code[pc]
        res = step(code[pc], uses[code[pc]], S)
        succ, computed, op = [], False, None if hi >> 31 else lo >> 25
        if not ending:
            to = same(pc, (pc & 0xffff) + 8 + (((lo & 0x7ff) ^ 0x400) - 0x400) * 8 & mmask)
            nxt = [same(npc, (npc & 0xffff) + 8 & mmask)]
            if op in (0x20, 0x21):
                nxt = [to]
            elif op in COND:
                nxt.append(to)
            elif op in (0x24, 0x25):
                nxt, computed = targets(pc), True
            if npc not in code:
                raise TooMany('runs out of its code at %#x' % npc)
            succ = [(npc, t, hi >> 30 & 1, res[5]) for t in nxt]
            todo.extend(reversed(succ))
        nodes[node] = (res, succ, computed)
    return ents, nodes


def scheduled_c(name, start, img, mmask, cap, listed=(), over=()):
    pairs = [struct.unpack_from('<II', img, 8 * k) for k in range(len(img) // 8)]
    ents, nodes = schedule(start, pairs, mmask, cap, listed, over)
    code, real = all_pairs(start, pairs, over), lambda pc: pc & 0xffff
    h = '0x%016xull' % fnv(img)
    # how many older flag values each node must be left with (0: only the current one), per kind
    writes = {'m': lambda lo, hi: sets_mac(hi) or (not hi >> 31 and lo >> 25 == 0x15),
              'c': lambda lo, hi: is_clip(hi) or (not hi >> 31 and lo >> 25 == 0x11)}
    writes['s'] = writes['m']
    info, order, preds = {}, list(nodes), {n: [] for n in nodes}
    for node, (res, succ, computed) in nodes.items():
        lo, hi = code[node[0]]
        kind = None if hi >> 31 else FLAG_READ.get(lo >> 25)
        read = visible(res[4] if kind == 'c' else res[3]) if kind else 0
        info[node] = (lo, hi, kind, read)
        for t in succ:
            preds[t].append(node)
    before, depth = {}, {}
    todo = list(reversed(order))
    queued = set(todo)
    while todo:
        node = todo.pop(0)
        queued.discard(node)
        res, succ, computed = nodes[node]
        lo, hi, kind, read = info[node]
        new, dep = [], []
        for x in 'msc':
            aft = max([before.get(t, (0, 0, 0))['msc'.index(x)] for t in succ] + [0])
            if computed:
                aft = max(aft, len(res[5][7 if x == 'c' else 6]) - 1)
            rd, w = (read if kind == x else 0), bool(writes[x](lo, hi))
            dep.append(max(aft, rd + 1 if kind == x else 0) if w else 0)
            new.append(max(aft - 1 if w else aft, rd))
        depth[node] = dep
        if before.get(node) != tuple(new):
            before[node] = tuple(new)
            for q in preds[node]:
                if q not in queued:
                    queued.add(q)
                    todo.append(q)
    num = {node: k for k, node in enumerate(order)}
    out = ['static int vus_%s(Run *r, u32 pc) {' % name, '    VU *v = r->v; u32 T = r->t, k = 0; long steps = 0; u32 m[5], s[5], c[5]; u16 vo = 0;',
           '    (void)m; (void)s; (void)c; (void)vo; (void)k;',
           '    switch (pc) { %s default: vu_miss(%s, pc, pc); return vup_%s(r, pc, (pc + 8) & 0x%xu, 0); }' % (' '.join('case 0x%x: goto N%d;' % (e[0], num[e]) for e in ents), h, name, mmask)]
    done, consts = set(), []
    stack = [e for e in reversed(ents)]

    def go(t, frm):
        """a jump to node t; loops are watched for runaways"""
        if t in done:
            return 'if (steps > 4000000) { LOG("VU1: program %s ran 4M pairs without ending"); r->t = T; return 1; } goto N%d;' % (name, num[t])
        return 'goto N%d;' % num[t]
    while stack:
        node = stack.pop()
        while node is not None and node not in done:
            done.add(node)
            (d, qc, pcm, fa, ca, S2), succ, computed = nodes[node]
            lo, hi, kind, read = info[node]
            pc, npc, ending, S = node
            L = ['N%d: T += %d; steps++;' % (num[node], d)]
            if qc:
                L.append('v->q = r->q_next; r->q_busy = 0;')
            if pcm:
                L.append('v->p = r->p_next; r->p_busy = 0;')
            if S[10]:
                L.append('{ const u32 ka = r->kick_at; r->kick = 0;')
            for x, cur, dep in zip('msc', ('cur_mac', 'cur_stat', 'cur_clip'), depth[node]):
                L.extend('%s[%d] = %s[%d];' % (x, i, x, i - 1) for i in range(dep, 1, -1))
                if dep:
                    L.append('%s[1] = r->%s;' % (x, cur))
            lower = not hi >> 31
            w, ex = vi_written(lo) if lower else (0, 0)
            if w and not ex and S2[9] == 1:
                L.append('vo = v->vi[%d];' % w)
            use_u, use_l = vf_use(0, hi | 0x80000000), (vf_use(lo, 0x000002ff) if lower else ([], []))
            clash = set(use_u[1]) & (set(use_l[0]) | set(use_l[1]))
            split = clash and not upper_nop(hi)
            if split:
                L.append('{ Upper u; up_%08x(r, &u);' % hi)
            elif not upper_nop(hi):
                L.append('ud_%08x(r);' % hi)
            op = lo >> 25 if lower else None
            it, is_, i12 = lo >> 16 & 15, lo >> 11 & 15, (lo >> 10 & 0x800) | (lo & 0x7ff)
            cond = None
            vi = lambda q: ('vo' if q and S[8] == q else 'v->vi[%d]' % q)
            if not lower:
                L.append('v->i = bitsf(0x%08xu);' % lo)
            elif kind:
                val = read + (1 if writes[kind](lo, hi) else 0)
                val = '%s[%d]' % (kind, val) if val else 'r->%s' % {'m': 'cur_mac', 's': 'cur_stat', 'c': 'cur_clip'}[kind]
                w24 = lo & 0xffffff
                to, e = {0x10: (1, '(%s & 0xffffff) == 0x%xu' % (val, w24)), 0x12: (1, '(%s & 0x%xu) != 0' % (val, w24)),
                         0x13: (1, '((%s | 0x%xu) & 0xffffff) == 0xffffff' % (val, w24)), 0x1c: (it, '%s & 0xfff' % val),
                         0x14: (it, '(%s & 0xfff) == 0x%xu' % (val, i12)), 0x16: (it, '%s & 0x%xu' % (val, i12)),
                         0x17: (it, '((%s & 0xfff) | 0x%xu) == 0xfff' % (val, i12)), 0x18: (it, '(%s & 0xffff) == v->vi[%d]' % (val, is_)),
                         0x1a: (it, '%s & v->vi[%d]' % (val, is_)), 0x1b: (it, '((%s | v->vi[%d]) & 0xffff) == 0xffff' % (val, is_))}[op]
                if to:
                    L.append('v->vi[%d] = (u16)(%s);' % (to, e))
            elif op in COND:
                a, b = vi(it), vi(is_)
                cond = {0x28: '%s == %s' % (a, b), 0x29: '%s != %s' % (a, b), 0x2c: '(s16)%s < 0' % b, 0x2d: '(s16)%s > 0' % b,
                        0x2e: '(s16)%s <= 0' % b, 0x2f: '(s16)%s >= 0' % b}[op]
                L.append('k = %s;' % cond)
            elif op == 0x20:
                pass
            elif op in (0x21, 0x24, 0x25):
                if op != 0x21:
                    L.append('k = ((u32)v->vi[%d] * 8) & 0x%xu;' % (is_, mmask))
                if op != 0x24 and it:
                    L.append('v->vi[%d] = 0x%x;' % (it, (real(pc) + 16) // 8))
            elif lo != NOP_LO:
                L.append('lx_%08x(r);' % lo)
            if split:
                L.append('vu_put(v, &u); }')
            if S[10]:
                L.append('vu_kick(v, ka); }')
            nxt = None
            if ending:
                L.append('v->tpc = 0x%x; r->t = T; return 1;' % real(npc))
            elif computed:
                sw = ' '.join('case 0x%x: %s' % (t[1], go(t, node)) for t in succ)
                S_ = S2
                if S_[9] > 1:
                    raise TooMany('a computed jump after a run of integer writes')
                consts.append('static const VuSt st_%s_%d = {%d, %d, %d, %d, %d, %d, %d, %d, %d, {%s}, {%s}, {%s}, {%s}};' % (
                    name, num[node], len(S_[0]), len(S_[1]), S_[2], S_[3], S_[4], S_[5], len(S_[6]), len(S_[7]), S_[8],
                    ', '.join('{%d, %d}' % q for q in S_[0]) or '{0, 0}', ', '.join('{%d, %d}' % q for q in S_[1]) or '{0, 0}',
                    ', '.join(map(str, S_[6])), ', '.join(map(str, S_[7]))))
                # the pair-by-pair code has the program's own pairs only
                rest = 'vu_interp_from(r, 0x%x, k, %d); return 1;' if npc >> 16 else 'return vup_%s(r, 0x%%x, k, %%d);' % name
                L.append('switch (%s) { %s default: vu_miss(%s, 0x%x, k); vu_leave(r, &st_%s_%d, T, steps, m, s, c, vo); %s }' % (
                    'k | vu_over(k) << 16' if over else 'k', sw, h, real(pc), name, num[node], rest % (real(npc), hi >> 30 & 1)))
                stack.extend(reversed(succ))
            else:
                if len(succ) == 2:
                    L.append('if (k) { %s }' % go(succ[1], node))
                    stack.append(succ[1])
                if succ[0] in done:
                    L.append(go(succ[0], node))
                else:
                    nxt = succ[0]
            out.append('    ' + ' '.join(L))
            node = nxt
        # a block that ran into code already written jumped there itself
    out.append('}')
    used = set(re.findall(r'goto (N\d+);', '\n'.join(out)))
    out = [re.sub(r'^    (N\d+): ', lambda m: m[0] if m[1] in used else '    ', l) for l in out]
    return '\n'.join(consts + out), len(nodes)


def program_c(name, start, img, mmask):
    n = len(img) // 8
    pairs = [struct.unpack_from('<II', img, k * 8) for k in range(n)]
    addr = lambda k: start + k * 8
    # pairs[-1] before pairs[0]: a program filling micro memory wraps there
    chained = any(is_branch(*pairs[k - 1]) and is_branch(*pairs[k]) for k in range(n))
    out = ['static int vup_%s(Run *r, u32 pc, u32 npc, int ending) {' % name,
           '    const u32 mmask = 0x%xu;' % mmask,
           '    if (pc < 0x%x || pc >= 0x%x || (pc & 7)) { r->pc = pc; return 0; }' % (start, start + len(img)),
           '    goto D;',
           # one dispatch per program: pairs whose next pc isn't known statically jump here
           # (a switch per such pair made clang take over 10 minutes per program)
           'D:  switch (pc) { %s default: vu_interp_from(r, pc, npc, ending); return 1; }' % ' '.join(
               'case 0x%x: goto P%04x;' % (addr(k), addr(k)) for k in range(n))]
    for k, (lo, hi) in enumerate(pairs):
        a = addr(k)
        lw = 'NULL' if hi & 0x80000000 else 'lw_%08x' % lo
        out.append('P%04x: if (vu_pair(r, 0x%08xu, 0x%08xu, &pc, &npc, &ending, mmask, up_%08x, %s, &us_%08x_%08x)) return 1;' % (a, lo, hi, hi, lw, hi, lo))
        out.append('    if (++r->steps > 4000000) { LOG("VU1: program %s ran 4M pairs without ending"); return 1; }' % name)
        prev_can_branch = is_branch(*pairs[k - 1])
        if not prev_can_branch and k + 1 < n:
            # next pc is pc + 8 (vu_pair set it), unless this pair ran as the delay slot of a jump that was itself in one
            out.append(('    if (pc != 0x%x) goto D;' % addr(k + 1) if chained else '   ') + ' goto P%04x;' % addr(k + 1))
        else:
            out.append('    goto D;')
    out.append('}')
    return '\n'.join(out)


def dump(progs, d, listed, over):
    """--dump DIR: program images and their entries (pc after each E-bit pair's delay slot, and
    0) for tests/vu_prog_check.c. A program with overlays also gets an image per routine, each place holding a different
    one, and an image with a routine nobody listed. Their lines end in "@" and values / 8 that lead into and
    out of the routines, for the test to put in registers and memory. Game data: keep it in work/, never commit."""
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'progs.txt'), 'w') as f:
        for k, (name, start, img) in enumerate(progs):
            open(os.path.join(d, '%s.bin' % name), 'wb').write(img)
            ents = {start} | {e for e in listed.get(fnv(img), ()) if not isinstance(e, tuple)}
            for i in range(0, len(img) - 8, 8):
                lo, hi = struct.unpack_from('<II', img, i)
                if hi & 0x40000000 and start + i + 16 < start + len(img):
                    ents.add(start + i + 16)
            line = ' '.join('%#x' % e for e in sorted(ents))
            f.write('%d %s %#x %s\n' % (k, name, start, line))
            mine = over.get(fnv(img), ())
            places = sorted({a for a, n, _ in mine})
            pairs = [struct.unpack_from('<II', img, i) for i in range(0, len(img), 8)]
            leads = [a // 8 for a in places] + sorted(a // 8 for s in hand_links(pairs, start).values() for a in s)
            at = {a: [r for b, n, r in mine if b == a] for a in places}
            count = max([len(r) for r in at.values()] + [0])
            for j in range(count + 1 if mine else 0):
                whole = bytearray(0x4000 - start)
                whole[:len(img)] = img
                for p, a in enumerate(places):
                    r = bytearray(at[a][(j + p) % len(at[a])])
                    if j == count:                      # not a listed one: its first pair does nothing
                        r[:8] = struct.pack('<II', NOP_LO, 0x2ff)
                    whole[a - start:a - start + len(r)] = r
                sub = '%s_%s' % (name, 'unlisted' if j == count else 'over%d' % j)
                open(os.path.join(d, '%s.bin' % sub), 'wb').write(whole)
                f.write('%d %s %#x %s @ %s\n' % (k, sub, start, line, ' '.join('%#x' % x for x in leads)))


def main():
    if sys.argv[1:2] == ['--find']:
        find(Elf(sys.argv[2]))
        return
    if '--dump' in sys.argv:
        i = sys.argv.index('--dump')
        d = sys.argv[i + 1]
        del sys.argv[i:i + 2]
        config = sys.argv[3] if len(sys.argv) > 3 else None
        elf = Elf(sys.argv[1])
        progs = programs(elf, config)
        dump(progs, d, entries(config, progs), overlays(elf, config, progs))
        return
    elf = Elf(sys.argv[1])
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    progs = programs(elf, sys.argv[3] if len(sys.argv) > 3 else None)
    config = sys.argv[3] if len(sys.argv) > 3 else None
    listed, over = entries(config, progs), overlays(elf, config, progs)
    path = os.path.join(out, 'vu_progs.c')
    if not progs:
        if os.path.exists(path):
            os.remove(path)
        print('vuc: no VU programs found in the ELF; the interpreter runs everything')
        return
    parts = [GEN_MARK, '#include "vu_ops.h"\n']
    # one small function per distinct instruction word: the decoders with the word a constant
    ups, lws, uses = set(), set(), set()
    for name, start, img in progs:
        for k in range(len(img) // 8):
            lo, hi = struct.unpack_from('<II', img, k * 8)
            ups.add(hi)
            uses.add((hi, lo))
            if not hi & 0x80000000:
                lws.add(lo)
        for a, n, code in over.get(fnv(img), ()):
            for lo, hi in struct.iter_unpack('<II', code):
                ups.add(hi)
                if not hi & 0x80000000:
                    lws.add(lo)
    parts.append('\n'.join('static void up_%08x(Run *r, Upper *u) { upper_body(r, 0x%08xu, u); }' % (w, w) for w in sorted(ups)))
    parts.append('\n'.join('static int lw_%08x(Run *r, u32 *to) { return lower_body(r, 0x%08xu, to); }' % (w, w) for w in sorted(lws)) + '\n')
    parts.append('\n'.join('static void ud_%08x(Run *r) { Upper u; upper_body(r, 0x%08xu, &u); vu_put(r->v, &u); }' % (w, w) for w in sorted(ups)))
    parts.append('\n'.join('static void lx_%08x(Run *r) { u32 to; lower_body_h(r, 0x%08xu, &to, 0); }' % (w, w) for w in sorted(lws)) + '\n')
    parts.append('\n'.join('static const VfUse us_%08x_%08x = %s;' % (hi, lo, use_c(lo, hi)) for hi, lo in sorted(uses)) + '\n')
    rows = []
    for name, start, img in progs:
        parts.append(program_c(name, start, img, 0x3fff) + '\n')
        mine, table = over.get(fnv(img), ()), '0, 0'
        try:
            cap = 12 * ((len(img) + sum(n for a, n, _ in mine)) // 8) + 2000
            code, states = scheduled_c(name, start, img, 0x3fff, cap, listed.get(fnv(img), ()), mine)
            how = 'scheduled, %d states' % states
            if mine:
                how += ' with %d overlays' % len(mine)
                table = 'over_%s, %d' % (name, len(mine))
                images = sorted({c for a, n, c in mine})
                for j, c in enumerate(images):
                    parts.append('static const u32 oc_%s_%d[] = {%s};' % (name, j, ', '.join('0x%xu' % w for w, in struct.iter_unpack('<I', c))))
                parts.append('static const VuOver over_%s[] = {\n%s\n};\n' % (name, '\n'.join(
                    '    {0x%x, 0x%x, oc_%s_%d},' % (a, n, name, images.index(c)) for a, n, c in mine)))
        except TooMany as e:
            code, how = 'static int vus_%s(Run *r, u32 pc) { return vup_%s(r, pc, (pc + 8) & 0x3fffu, 0); }' % (name, name), 'not scheduled: %s' % e
        parts.append(code + '\n')
        rows.append('    {0x%x, 0x%x, 0x%016xull, vus_%s, %s},' % (start, len(img), fnv(img), name, table))
        print('vuc: program %s at %#x, %d pairs, hash %016x, %s, %d KB of C' % (name, start, len(img) // 8, fnv(img), how, len(code) >> 10))
    parts.append('const VuProg vu_progs[] = {\n%s\n};\nconst int vu_nprogs = %d;\n' % ('\n'.join(rows), len(rows)))
    data = '\n'.join(parts)
    if not (os.path.exists(path) and open(path).read() == data):
        open(path, 'w').write(data)


if __name__ == '__main__':
    main()
