#!/usr/bin/env python3
"""Compare the translator's function entries (gen/entries.txt) with Ghidra's function list
(work/ghidra/ghidra_funcs.txt, written by tools/ghidra/ExportFuncs.java).

    ghcheck.py [gen/entries.txt] [work/ghidra/ghidra_funcs.txt]

Lists Ghidra functions in the EE code range that we don't have as entries, and whether each one
is still translated as part of another function (reachable inside one of ours) or not at all.
"""
import sys

CODE = (0x100000, 0x25ca48)
ent_path = sys.argv[1] if len(sys.argv) > 1 else 'gen/entries.txt'
gh_path = sys.argv[2] if len(sys.argv) > 2 else 'work/ghidra/ghidra_funcs.txt'
ours = {int(l.split()[0], 16): l.split()[1] for l in open(ent_path)}
gh = {}
for l in open(gh_path):
    if l.startswith('#'):
        print(l.strip())
        continue
    a, size, name = l.split(None, 2)
    a = int(a, 16)
    if CODE[0] <= a < CODE[1]:
        gh[a] = (int(size), name.strip())
missing = sorted(set(gh) - set(ours))
extra = sorted(set(ours) - set(gh))
print('ours %d, ghidra %d (in code), both %d' % (len(ours), len(gh), len(set(ours) & set(gh))))
print('ghidra-only %d, ours-only %d' % (len(missing), len(extra)))
for a in missing:
    print('  ghidra-only %08x size %d %s' % (a, gh[a][0], gh[a][1]))
print('ours-only (first 40):')
for a in extra[:40]:
    print('  ours-only %08x %s' % (a, ours[a]))
