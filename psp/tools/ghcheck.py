#!/usr/bin/env python3
"""ghcheck.py EBOOT.elf funcs.txt: compare Ghidra's function starts with the translator's discovery."""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mipsc
im = mipsc.Image(sys.argv[1], 0x08804000)
tables, tw = mipsc.jump_tables(im)
hard, soft = mipsc.find_entries(im, tw)
tr = mipsc.Trans(im, hard, soft, tables); tr.entry_set = set(tr.entries)
ents = tr.entries
cover = set()
for i, e in enumerate(ents):
    end = ents[i + 1] if i + 1 < len(ents) else im.text[1]
    seen, _ = tr.walk(e, end); cover |= seen
gh = []
for l in open(sys.argv[2]):
    a = int(l.split()[0], 16)
    if im.text[0] <= a < im.text[1]: gh.append(a)
gs = set(gh)
miss = [a for a in gh if a not in tr.entry_set]
unc = [a for a in miss if a not in cover]
print('ghidra functions in text', len(gs), 'ours', len(ents), 'covered words', len(cover), 'of', (im.text[1] - im.text[0]) // 4)
print('ghidra starts not our entries', len(miss), 'of which not reached by our code', len(unc))
# gaps: text words we never translate, split into runs
words = sorted(cover); runs = []; a = im.text[0]
for b in words + [im.text[1]]:
    if b > a: runs.append((a, b - a))
    a = max(a, b + 4)
runs.sort(key=lambda r: -r[1])
nz = lambda r: sum(1 for x in range(r[0], r[0] + r[1], 4) if im.w(x))
print('uncovered bytes', sum(r[1] for r in runs), 'runs', len(runs))
for r in runs[:14]: print(' gap %#x len %#x nonzero words %d first %08x' % (r[0], r[1], nz(r), im.w(r[0])))
print('uncovered ghidra starts:', ' '.join('%#x' % a for a in unc[:40]))
