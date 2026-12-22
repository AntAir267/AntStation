#!/usr/bin/env python3
"""AntStation: VU micro programs to C.

    vuc.py GAME.ELF OUTDIR [CONFIG_DIR]

Writes OUTDIR/vu_progs.c: one C function per VU1 program found in the player's ELF, and the
table runtime/vu1.c looks programs up in (by an FNV-1a hash of the program's bytes in micro
memory, checked when an MPG upload changes it). Programs come from the ELF's .DVP overlay table
(GCC/SN builds, e.g. F&F); other ELFs give an empty table and the interpreter runs everything.

Every pair calls vu_pair() from runtime/vu_ops.h with its two instruction words as constants and
the small up_/lw_ functions made for those words (the decoders, folded per word),
so the semantics are the interpreter's exactly and the compiler folds the decoding away. Every
pair gets a label; after a pair whose predecessor can't branch, the next pc is known and the
code goes straight on; otherwise a switch on pc picks the label. A pc outside the program
continues in the interpreter (vu_interp_from).
"""
import os, struct, sys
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


def programs(elf):
    """(name, start, bytes) per VU1 program: the .DVP overlay groups laid out at their VU1
    addresses [verified 2026-11-06: F&F's 5 groups, each from VU1 address 0]."""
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


def program_c(name, start, img, mmask):
    n = len(img) // 8
    pairs = [struct.unpack_from('<II', img, k * 8) for k in range(n)]
    addr = lambda k: start + k * 8
    out = ['static int vup_%s(Run *r, u32 pc) {' % name,
           '    u32 npc = (pc + 8) & 0x%xu; int ending = 0;' % mmask,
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
        out.append('P%04x: if (vu_pair(r, 0x%08xu, 0x%08xu, &pc, &npc, &ending, mmask, up_%08x, %s)) return 1;' % (a, lo, hi, hi, lw))
        out.append('    if (++r->steps > 4000000) { LOG("VU1: program %s ran 4M pairs without ending"); return 1; }' % name)
        prev_can_branch = k > 0 and is_branch(*pairs[k - 1])
        if not prev_can_branch and k + 1 < n:
            out.append('    goto P%04x;' % addr(k + 1))       # next pc is pc + 8 (vu_pair set it)
        else:
            out.append('    goto D;')
    out.append('}')
    return '\n'.join(out)


def dump(progs, d):
    """--dump DIR: program images and their entries (pc after each E-bit pair's delay slot, and
    0) for tests/vu_prog_check.c. Game data: keep it in work/, never commit."""
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'progs.txt'), 'w') as f:
        for k, (name, start, img) in enumerate(progs):
            open(os.path.join(d, '%s.bin' % name), 'wb').write(img)
            ents = {start}
            for i in range(0, len(img) - 8, 8):
                lo, hi = struct.unpack_from('<II', img, i)
                if hi & 0x40000000 and start + i + 16 < start + len(img):
                    ents.add(start + i + 16)
            f.write('%d %s %#x %s\n' % (k, name, start, ' '.join('%#x' % e for e in sorted(ents))))


def main():
    if '--dump' in sys.argv:
        i = sys.argv.index('--dump')
        d = sys.argv[i + 1]
        del sys.argv[i:i + 2]
        dump(programs(Elf(sys.argv[1])), d)
        return
    elf = Elf(sys.argv[1])
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    progs = programs(elf)
    path = os.path.join(out, 'vu_progs.c')
    if not progs:
        if os.path.exists(path):
            os.remove(path)
        print('vuc: no VU programs found in the ELF; the interpreter runs everything')
        return
    parts = [GEN_MARK, '#include "vu_ops.h"\n']
    # one small function per distinct instruction word: the decoders with the word a constant
    ups, lws = set(), set()
    for name, start, img in progs:
        for k in range(len(img) // 8):
            lo, hi = struct.unpack_from('<II', img, k * 8)
            ups.add(hi)
            if not hi & 0x80000000:
                lws.add(lo)
    parts.append('\n'.join('static void up_%08x(Run *r, Upper *u) { upper_body(r, 0x%08xu, u); }' % (w, w) for w in sorted(ups)))
    parts.append('\n'.join('static int lw_%08x(Run *r, u32 *to) { return lower_body(r, 0x%08xu, to); }' % (w, w) for w in sorted(lws)) + '\n')
    rows = []
    for name, start, img in progs:
        parts.append(program_c(name, start, img, 0x3fff) + '\n')
        rows.append('    {0x%x, 0x%x, 0x%016xull, vup_%s},' % (start, len(img), fnv(img), name))
        print('vuc: program %s at %#x, %d pairs, hash %016x' % (name, start, len(img) // 8, fnv(img)))
    parts.append('const VuProg vu_progs[] = {\n%s\n};\nconst int vu_nprogs = %d;\n' % ('\n'.join(rows), len(rows)))
    data = '\n'.join(parts)
    if not (os.path.exists(path) and open(path).read() == data):
        open(path, 'w').write(data)


if __name__ == '__main__':
    main()
