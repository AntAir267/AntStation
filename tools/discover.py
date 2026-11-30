#!/usr/bin/env python3
"""Find the game's functions in the stripped EE code.

  discover.py SLUS_214.49 OUT.tsv      writes: address, size, how it was found

Seeds, strongest first:
  entry   the ELF entry point
  jal     targets of jal
  tail    targets of j that leave the function they sit in (tail calls)
  hi/lo   lui+addiu/ori pairs in code that build a code address (callbacks, thread entries)
  ptr     words in data sections that point at a code address that looks like a function start
  gap     code after a function's last return, before the next known function

A function runs from its seed to the next seed. Its "natural end" is the first return
(jr ra, or a j leaving it) after which no branch inside it lands; anything between that end
and the next seed that isn't padding becomes a gap seed and the pass repeats.
"""
import struct, sys
sys.path.insert(0, __file__.rsplit("/", 1)[0])
from ps2elf import Elf

NOP = 0


def op(w): return w >> 26
def rs(w): return (w >> 21) & 31
def rt(w): return (w >> 16) & 31
def funct(w): return w & 0x3F
def simm(w): return ((w & 0xFFFF) ^ 0x8000) - 0x8000


def branch_target(a, w):
    """Target of a conditional/PC-relative branch, or None."""
    o = op(w)
    if o in (4, 5, 6, 7, 0x14, 0x15, 0x16, 0x17):
        return a + 4 + (simm(w) << 2)
    if o == 1 and rt(w) in (0, 1, 2, 3, 0x10, 0x11, 0x12, 0x13):
        return a + 4 + (simm(w) << 2)
    if o in (0x10, 0x11, 0x12) and rs(w) == 8:  # BC0/BC1/BC2
        return a + 4 + (simm(w) << 2)
    return None


def jump_target(a, w):
    return ((a + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)


def is_jr_ra(w): return op(w) == 0 and funct(w) == 8 and rs(w) == 31
def is_jr(w): return op(w) == 0 and funct(w) == 8
def is_eret(w): return w == 0x42000018
def is_prologue(w): return op(w) == 9 and rs(w) == 29 and rt(w) == 29 and simm(w) < 0  # addiu sp,sp,-N
def is_prologue64(w): return op(w) == 0x19 and rs(w) == 29 and rt(w) == 29 and simm(w) < 0  # daddiu


class Code:
    def __init__(self, elf):
        self.ranges = [(a, b) for n, a, b in elf.code_ranges()]
        self.w = {}
        for a, b in self.ranges:
            for i, x in enumerate(elf.words(a, b)):
                self.w[a + i * 4] = x

    def has(self, a): return a in self.w


def seeds_from_code(code, elf):
    seeds = {elf.entry: "entry"}
    jal_t, j_sites = set(), []
    lui = {}  # reg -> (addr, hi) of the latest lui in a straight line
    hilo = set()
    for a, b in code.ranges:
        clear_after = None
        for p in range(a, b, 4):
            w = code.w[p]
            o = op(w)
            if clear_after is not None and p > clear_after:
                lui.clear(); clear_after = None
            if o == 3:
                jal_t.add(jump_target(p, w))
            elif o == 2:
                j_sites.append((p, jump_target(p, w)))
            if o == 0xF:
                lui[rt(w)] = (p, (w & 0xFFFF) << 16)
            elif o in (9, 0xD) and rs(w) in lui and p - lui[rs(w)][0] <= 32:
                hi = lui[rs(w)][1]
                t = hi + (simm(w) if o == 9 else (w & 0xFFFF))
                if code.has(t) and t % 4 == 0:
                    hilo.add(t)
            if is_jr(w) or o in (2, 3):
                # forget after the delay slot: "lui a0; jal f; addiu a0, a0, lo" passes a
                # function address [verified 2026-11-06: vblank handler 0x33d3a0 at 0x33d448]
                clear_after = p + 4
    for t in jal_t:
        if code.has(t):
            seeds.setdefault(t, "jal")
    return seeds, j_sites, hilo


def looks_like_start(code, t):
    """A code address plausibly starting a function: after a return/padding, or a prologue."""
    w = code.w.get(t)
    if w is None:
        return False
    if is_prologue(w) or is_prologue64(w):
        return True
    # Back over alignment nops to the previous function's last word (its delay slot, or the
    # return itself when the delay slot is a nop); a function ends with jr ra, j or eret.
    # [verified 2026-11-06: functions here are padded to 8 bytes with nops after jr ra + slot]
    q, pads = t - 4, 0
    while code.w.get(q) == NOP and pads < 4:
        q -= 4; pads += 1
    ends = lambda x: x is not None and (is_jr_ra(x) or op(x) == 2 or is_eret(x))
    if ends(code.w.get(q)) or ends(code.w.get(q - 4)):
        return True
    return pads >= 2  # a run of padding


def seeds_from_data(elf, code):
    out = set()
    for n, va, off, size, typ, flags in elf.sections():
        if n in (".data", ".rodata", ".sdata", ".gcc_except_table") and typ == 1 and va:
            for i in range(size // 4):
                x = struct.unpack_from("<I", elf.d, off + i * 4)[0]
                if code.has(x) and looks_like_start(code, x):
                    out.add(x)
    return out


def jump_tables(elf, code):
    """GCC switch tables: {jr site: [case targets]}.

    Pattern: sltiu rC, rI, N (bounds check) ... lui rX, %hi(T) ... addiu/lw ... %lo(T)(rX)
    ... jr rY. N gives the table length; without it, entries are read while they point at
    code within 32 KB of the jr. [verified 2026-11-06: before this, 53 table entries had
    become 'ptr' function starts, e.g. 0x11a8a8 inside the switch at 0x11a890]
    """
    out = {}
    for a, b in code.ranges:
        lui, bound = {}, None
        for p in range(a, b, 4):
            w = code.w[p]
            o = op(w)
            if o == 0xB:  # sltiu
                bound = (p, w & 0xFFFF)
            if o == 0xF:
                lui[rt(w)] = (p, (w & 0xFFFF) << 16)
            elif o in (9, 0x23) and rs(w) in lui and p - lui[rs(w)][0] <= 40:
                t = lui[rs(w)][1] + simm(w)
                for q in range(p + 4, p + 36, 4):
                    x = code.w.get(q, 0)
                    if is_jr(x) and not is_jr_ra(x):
                        n = bound[1] if bound and q - bound[0] <= 64 else None
                        cases, i = [], 0
                        while n is None or i < n:
                            if not elf.in_image(t + 4 * i):
                                break
                            c = elf.u32(t + 4 * i)
                            if not code.has(c) or abs(c - q) > 0x8000:
                                break
                            cases.append(c)
                            i += 1
                        if cases:
                            out[q] = cases
                        break
                    if is_jr_ra(x) or op(x) in (2, 3):
                        break
            if is_jr(w) or o in (2, 3):
                lui.clear()
    return out


def seeds_from_vtables(elf, code, known, cases):
    """Code pointers in data that sit among known function starts (C++ virtual tables, GCC
    2.9x layout: (0, function) pairs). They may follow unreachable leftover bytes, so the
    start test can reject them. [verified 2026-11-06: 0x3951f8 at 0x592e4c, called through
    a vtable at run time, between four known functions]"""
    words = {}
    for n, va, off, size, typ, flags in elf.sections():
        if n in (".data", ".rodata", ".sdata") and typ == 1 and va:
            for i in range(size // 4):
                words[va + i * 4] = struct.unpack_from("<I", elf.d, off + i * 4)[0]
    found = set()
    while True:
        added = 0
        for a, x in words.items():
            if x in known or x in found or x in cases or not code.has(x) or x & 3:
                continue
            # the (0, function) pair layout: the word before is the zero offset and the
            # neighbouring entries 8 bytes away are functions
            if words.get(a - 4) != 0:
                continue
            near = sum(1 for d in (-16, -8, 8, 16) if words.get(a + d) in known or words.get(a + d) in found)
            if near >= 2:
                found.add(x); added += 1
        if not added:
            return found


def natural_end(code, start, limit, tables=None):
    """End (exclusive) of the code reachable straight from start, before limit."""
    far = start
    p = start
    while p < limit and code.has(p):
        w = code.w[p]
        t = branch_target(p, w)
        if t is not None and start <= t < limit:
            far = max(far, t)
        if tables and p in tables:
            far = max([far] + [c for c in tables[p] if start <= c < limit])
        if op(w) == 2:
            t = jump_target(p, w)
            if start <= t < limit:
                far = max(far, t)
        ends = is_jr_ra(w) or is_eret(w) or (op(w) == 2 and not (start <= jump_target(p, w) < limit))
        if is_jr(w) and not is_jr_ra(w):
            ends = False  # switch: the table targets are inside; keep going
        if ends and p >= far:
            return p + 8  # include the delay slot
        p += 4
    return min(p, limit)


def discover(elf):
    code = Code(elf)
    tables = jump_tables(elf, code)
    cases = {c for cs in tables.values() for c in cs}
    seeds, j_sites, hilo = seeds_from_code(code, elf)
    for t in sorted(hilo):
        if looks_like_start(code, t) and t not in cases:
            seeds.setdefault(t, "hi/lo")
    for t in seeds_from_data(elf, code):
        if t not in cases:
            seeds.setdefault(t, "ptr")
    for t in seeds_from_vtables(elf, code, set(seeds), cases):
        seeds.setdefault(t, "vtbl")
    for a, b in code.ranges:
        seeds.setdefault(a, "section")
    while True:
        order = sorted(seeds)
        # tail calls: j to another known function's start, or out of its own function
        added = 0
        nxt = {s: (order[i + 1] if i + 1 < len(order) else None) for i, s in enumerate(order)}
        owner = []
        for p, t in j_sites:
            if code.has(t) and t not in seeds and t not in cases and looks_like_start(code, t):
                # find the function containing p
                import bisect
                i = bisect.bisect_right(order, p) - 1
                s = order[i]
                e = nxt[s] or max(b for a, b in code.ranges if a <= s < b)
                if not (s <= t < e):
                    seeds[t] = "tail"; added += 1
        # gaps after natural ends
        order = sorted(seeds)
        for i, s in enumerate(order):
            sec_end = next(b for a, b in code.ranges if a <= s < b)
            lim = min(order[i + 1] if i + 1 < len(order) else sec_end, sec_end)
            e = natural_end(code, s, lim, tables)
            p = e
            while p < lim and code.w[p] == NOP:
                p += 4
            if p < lim and p not in seeds and p not in cases:
                seeds[p] = "gap"; added += 1
        if not added:
            break
    order = sorted(seeds)
    out = []
    for i, s in enumerate(order):
        sec_end = next(b for a, b in code.ranges if a <= s < b)
        e = min(order[i + 1] if i + 1 < len(order) else sec_end, sec_end)
        out.append((s, e - s, seeds[s]))
    return out


def main():
    elf = Elf(sys.argv[1])
    funcs = discover(elf)
    with open(sys.argv[2], "w") as f:
        f.write("addr\tsize\tfound_by\n")
        for s, size, how in funcs:
            f.write(f"{s:08x}\t{size}\t{how}\n")
    from collections import Counter
    print(len(funcs), "functions", dict(Counter(h for _, _, h in funcs)))


if __name__ == "__main__":
    main()
