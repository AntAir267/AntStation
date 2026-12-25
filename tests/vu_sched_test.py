#!/usr/bin/env python3
"""vu_sched_test.py OUTDIR: small VU1 programs written here, translated by tools/vuc.py, for tests/vu_prog_check.c to run against the
interpreter. Writes OUTDIR/vu_progs.c and the dump it reads (progs.txt, *.bin).

    jumpjump    a branch whose delay slot is a computed jump: one pair runs at the branch's target, then the jump's.
                The schedule doesn't know the target, so this is also vu_leave's hand-over with a next pc
                that isn't the following pair
    wrap        the same from a program that fills micro memory: a branch in its last pair, whose delay
                slot is the first pair, itself a branch
    early       a computed jump in a run's second pair, with clip and MAC flags not visible yet
    swap        calls a routine at each of two places, with the link set by hand; three routines take turns there, two alike
                but for one pair, and leave flags and results under way for the caller. Also with one nobody listed
    beside      at another address, so it and any of the short ones are in micro memory together"""
import os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import vuc

NOP, UNOP, E = 0x8000033c, 0x2ff, 0x40000000
iaddiu = lambda t, s, imm: 0x08 << 25 | t << 16 | s << 11 | imm
b = lambda at, to: 0x20 << 25 | (to - at - 1) & 0x7ff
jr = lambda s: 0x24 << 25 | s << 11
JUMPJUMP = [(iaddiu(5, 0, 12), UNOP), (NOP, UNOP), (b(2, 6), UNOP), (jr(5), UNOP), (NOP, UNOP), (NOP, UNOP),
            (iaddiu(1, 1, 1), UNOP), (iaddiu(2, 2, 1), UNOP), (NOP, UNOP | E), (NOP, UNOP), (NOP, UNOP), (NOP, UNOP),
            (iaddiu(3, 3, 1), UNOP | E), (NOP, UNOP)]
# pair 11's jump goes to pair 20, which the schedule doesn't foresee; from there 20 -> 2047 -> 6 with pair 0 as the
# delay slot, whose own branch must win after pair 6: pair 16, not 7
WRAP = [(NOP, UNOP)] * 2048
WRAP[0] = (b(0, 16), UNOP)
WRAP[6:10] = [(iaddiu(1, 1, 1), UNOP), (iaddiu(2, 2, 1), UNOP), (NOP, UNOP | E), (NOP, UNOP)]
WRAP[10:12] = [(iaddiu(5, 0, 20), UNOP), (jr(5), UNOP)]
WRAP[16] = (iaddiu(3, 3, 1), UNOP | E)
WRAP[20] = (b(20, 2047), UNOP)
WRAP[2047] = (b(-1, 6), UNOP)
# flags still under way when the first pairs of a run leave through vu_leave, read at every distance after it
clip, add = (lambda fs, ft: 0xe << 21 | ft << 16 | fs << 11 | 0x1ff), (lambda fd, fs, ft: 0xf << 21 | ft << 16 | fs << 11 | fd << 6 | 0x28)
fcget, fmand = (lambda t: 0x1c << 25 | t << 16), (lambda t, s: 0x1a << 25 | t << 16 | s << 11)
EARLY = [(iaddiu(5, 0, 8), add(9, 1, 2)), (jr(5), clip(1, 2)), (NOP, clip(3, 4)), (NOP, UNOP), (NOP, UNOP | E), (NOP, UNOP), (NOP, UNOP), (NOP, UNOP),
         (fmand(2, 8), add(10, 3, 4)), (fcget(1), UNOP), (fcget(3), clip(5, 6)), (fmand(4, 8), UNOP), (fcget(6), UNOP), (fmand(7, 8), UNOP),
         (fcget(9), UNOP | E), (fcget(10), UNOP)]
SWAP = [(iaddiu(5, 0, 32), UNOP), (jr(5), UNOP), (iaddiu(15, 0, 3), clip(7, 8)),
        (fcget(1), add(11, 9, 10)), (iaddiu(5, 0, 48), UNOP), (jr(5), clip(1, 2)), (iaddiu(15, 0, 7), UNOP),
        (fmand(2, 8), add(12, 9, 11)), (fcget(3), UNOP), (fcget(4), UNOP | E), (fcget(6), UNOP)]
OVER = [[(iaddiu(7, 7, 1), add(9, 1, 2)), (jr(15), clip(3, 4)), (fcget(9), add(10, 9, 3))],
        [(iaddiu(7, 7, 1), add(9, 1, 2)), (jr(15), clip(4, 3)), (fcget(9), add(10, 9, 3))],
        [(NOP, UNOP), (iaddiu(10, 0, 1), add(9, 4, 5)), (b(2, 4), clip(5, 6)), (NOP, UNOP), (fmand(11, 8), add(10, 1, 9)), (jr(15), UNOP), (NOP, clip(1, 9))]]
pack = lambda code: b''.join(struct.pack('<II', *p) for p in code)
progs = [(n, 0, pack(code)) for n, code in (('jumpjump', JUMPJUMP), ('wrap', WRAP), ('early', EARLY), ('swap', SWAP))]
progs.append(('beside', 0x1000, pack([(iaddiu(1, 1, 5), UNOP | E), (NOP, UNOP)])))
swap = vuc.fnv(progs[-2][2])
vuc.overlays = lambda *_: {swap: [(a * 8, 8 * len(o), pack(o)) for o in OVER for a in (32, 48)]}
vuc.entries = lambda *_: {swap: [(j * 8, a * 8) for j in (1, 5) for a in (32, 48)]}
vuc.Elf = lambda path: None
vuc.programs = lambda *_: progs
out = sys.argv[1]
sys.argv = ['vuc.py', '-', out, '--dump', out]
vuc.main()
# without a routine the jumps land in empty memory, and a run never ends
lines = [l for l in open(os.path.join(out, 'progs.txt')) if l.split()[1] != 'swap']
open(os.path.join(out, 'progs.txt'), 'w').writelines(lines)
sys.argv = ['vuc.py', '-', out]
vuc.main()
