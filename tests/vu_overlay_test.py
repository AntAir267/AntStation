#!/usr/bin/env python3
"""vu_overlay_test.py ELF CONFIG_DIR OUTDIR: a game's swapped-in VU1 routines (VU1_OVERLAYS), each run on its own.

A game's main program rarely ends on random data, so vu_prog_check hardly reaches its routines. Here a small program per
place takes the main one's part: it sets the return address, jumps to the routine and ends. Writes OUTDIR/vu_progs.c and
the dump vu_prog_check.c reads. Game data: keep OUTDIR in work/. Run by: make -f tests/vu.mk check-overlays ELF=... CONFIG=..."""
import os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import vuc

elf, config, out = sys.argv[1:4]
NOP, UNOP, E = 0x8000033c, 0x2ff, 0x40000000
iaddiu = lambda t, imm: 0x08 << 25 | t << 16 | (imm & 0x7800) << 10 | imm & 0x7ff
jr = lambda s: 0x24 << 25 | s << 11
game = vuc.Elf(elf)
progs, over, listed = [], {}, {}
for h, routines in vuc.overlays(game, config, vuc.programs(game, config)).items():
    back = {lo >> 11 & 15 for _, _, img in routines for lo, hi in struct.iter_unpack('<II', img) if not hi >> 31 and lo >> 25 == 0x24}
    if len(back) != 1:
        sys.exit('vu_overlay_test: the routines behind %#x return through registers %s; this test handles one' % (h, sorted(back)))
    link = back.pop()
    to = 5 if link != 5 else 6
    for place in sorted({a for a, _, _ in routines}):
        code = [(iaddiu(to, place // 8), UNOP), (iaddiu(link, 4), UNOP), (jr(to), UNOP), (NOP, UNOP), (NOP, UNOP | E), (NOP, UNOP)]
        img = b''.join(struct.pack('<II', *p) for p in code)
        progs.append(('at%x' % place, 0, img))
        over[vuc.fnv(img)] = [r for r in routines if r[0] == place]
        listed[vuc.fnv(img)] = [(16, place)]
if not progs:
    sys.exit('vu_overlay_test: no VU1_OVERLAYS in %s' % config)
vuc.programs, vuc.overlays, vuc.entries = (lambda *_: progs), (lambda *_: over), (lambda *_: listed)
sys.argv = ['vuc.py', elf, out, config, '--dump', out]
vuc.main()
# without a routine the jump lands in empty memory, and a run never ends
lines = [l for l in open(os.path.join(out, 'progs.txt')) if '@' in l]
open(os.path.join(out, 'progs.txt'), 'w').writelines(lines)
sys.argv = ['vuc.py', elf, out, config]
vuc.main()
