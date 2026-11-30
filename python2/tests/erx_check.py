#!/usr/bin/env python3
"""The translator side of stage 4 (python2/DESIGN.md): builds the toy program (erx_make.py), translates it with
tools/eec.py --image three ways and checks the results; python2/tests/erx_test.c then runs the translated code
against python2/runtime/erx.c's placement. Run with the toolkit's Python (rabbitizer):

    erx_check.py OUTDIR      writes OUTDIR/toy, OUTDIR/gen_plain, OUTDIR/gen_excl; prints "erx check: N checks, 0 failed"
"""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
TOP = os.path.normpath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(TOP, 'tools'))
import liberx

checks = failed = 0
def check(ok, what, detail=''):
    global checks, failed
    checks += 1
    if not ok:
        failed += 1
        print('FAIL: %s %s' % (what, detail))

def eec(out, cfg=None, extra=()):
    args = [sys.executable, os.path.join(TOP, 'tools', 'eec.py'), '--image', 'elf:%s/toy/main.elf' % OUT,
            '--image', 'erx:%s/toy/mod.erx@0x207f80' % OUT] + list(extra) + [out] + ([cfg] if cfg else [])
    return subprocess.run(args, capture_output=True, text=True)

OUT = sys.argv[1]
subprocess.run([sys.executable, os.path.join(HERE, 'erx_make.py'), os.path.join(OUT, 'toy')], check=True, capture_output=True)

# 1. plain: two images, both stubs linked, a table for the module
r = eec(os.path.join(OUT, 'gen_plain'))
check(r.returncode == 0, 'eec.py --image (plain) runs', r.stderr[-800:])
rep = open(os.path.join(OUT, 'gen_plain', 'report.txt')).read() if r.returncode == 0 else ''
check('liberx stubs linked: 2, left: 0' in rep, 'both liberx stubs linked', rep[-400:])
disp = open(os.path.join(OUT, 'gen_plain', 'dispatch.c')).read() if r.returncode == 0 else ''
check('{ 0x00207f80, 0x00208000, table_1 }' in disp, 'the module has its own dispatch range', disp[-300:])
check('guest_text_start = 0x00100000, guest_text_end = 0x00100100' in disp, 'the main image keeps guest_table')
ents = open(os.path.join(OUT, 'gen_plain', 'entries.txt')).read() if r.returncode == 0 else ''
for a in ('00100000', '00100040', '00100080', '00207f80', '00207fc0', '00207fe0', '00207ff0'):
    check(a + ' hard' in ents or a + ' soft' in ents, 'entry %s found' % a, ents)
fc = ''.join(open(os.path.join(OUT, 'gen_plain', f)).read() for f in sorted(os.listdir(os.path.join(OUT, 'gen_plain'))) if f.startswith('f_') and f.endswith('.c'))
m = re.search(r'void f_00100080\(CPU \*c\) \{(.*?)\n\}', fc, re.S)
check(m and 'return f_00207f80(c);' in m.group(1), 'the main image\'s stub is a direct tail call into the module', m.group(1) if m else '')
m = re.search(r'void f_00207fe0\(CPU \*c\) \{(.*?)\n\}', fc, re.S)
check(m and 'return f_00100040(c);' in m.group(1), 'the module\'s stub calls straight back into the main image', m.group(1) if m else '')
d = open(os.path.join(OUT, 'toy', 'mod.erx'), 'rb').read()
m_, entry, code = liberx.place_erx(d, 0x207f80)
img = open(os.path.join(OUT, 'gen_plain', 'images', 'mod.bin'), 'rb').read() if r.returncode == 0 else b''
check(len(img) == 0x100 and img[0x60:0x68] != m_[0x60:0x68], 'the module image is written, its stub linked')
tab = open(os.path.join(OUT, 'gen_plain', 'erx_table.c')).read() if r.returncode == 0 else ''
check('{ "mod", 1, 0x00207f80, 0x100, 0x%016xull }' % liberx.fnv64(img) in tab, 'erx_table.c records the module and its hash', tab)

# 2. PATCH_EXCLUDE with a hook: host() (0x100040-0x100080) is never walked; the hook stands in
cfg = os.path.join(OUT, 'cfg_excl')
os.makedirs(cfg, exist_ok=True)
open(os.path.join(cfg, 'patches.py'), 'w').write(
    "PATCH_EXCLUDE = [(0x100040, 0x100080)]\n"
    "PATCH_ENTRY = {0x100040: 'c->r[2].d[0] = c->r[4].d[0] + 0x1000; return;'}\n")
r = eec(os.path.join(OUT, 'gen_excl'), cfg)
check(r.returncode == 0, 'eec.py with PATCH_EXCLUDE and a hook runs', r.stderr[-800:])
fc = ''.join(open(os.path.join(OUT, 'gen_excl', f)).read() for f in sorted(os.listdir(os.path.join(OUT, 'gen_excl'))) if f.startswith('f_') and f.endswith('.c')) if r.returncode == 0 else ''
m = re.search(r'void f_00100040\(CPU \*c\) \{(.*?)\n\}', fc, re.S)
check(m and '0x1000; return;' in m.group(1) and '/*' not in m.group(1), 'the hook is the whole function', m.group(1) if m else '')
tags = [int(t, 16) for t in re.findall(r'/\*([0-9a-f]{8})\*/', fc)]
check(tags and not any(0x100040 <= t < 0x100080 for t in tags), 'nothing in the excluded range is translated')
ents = open(os.path.join(OUT, 'gen_excl', 'entries.txt')).read() if r.returncode == 0 else ''
check('00100040 hook' in ents, 'entries.txt marks the hook', ents)

# 3. PATCH_EXCLUDE without the hook: the build fails and names the transfer
cfg2 = os.path.join(OUT, 'cfg_bad')
os.makedirs(cfg2, exist_ok=True)
open(os.path.join(cfg2, 'patches.py'), 'w').write("PATCH_EXCLUDE = [(0x100040, 0x100080)]\n")
r = eec(os.path.join(OUT, 'gen_bad'), cfg2)
check(r.returncode != 0, 'a jump into an excluded range with no hook fails the build')
check('00207fe0 jumps to 00100040 inside PATCH_EXCLUDE range 00100040-00100080' in r.stderr, 'the failure names both addresses', r.stderr[-500:])

# 4. erxinfo.py
r = subprocess.run([sys.executable, os.path.join(TOP, 'python2', 'tools', 'erxinfo.py'), os.path.join(OUT, 'toy', 'main.elf'),
                    os.path.join(OUT, 'toy', 'mod.erx')], capture_output=True, text=True)
check(re.search(r'export host\s+v1\.1\s+1 entries', r.stdout) is not None, 'erxinfo: main exports host', r.stdout)
check(re.search(r'import mod\s+v1\.1\s+1 stubs \(0\)', r.stdout) is not None, 'erxinfo: main imports mod #0', r.stdout)
check(re.search(r'ERX \(ELF type 0xff91\), 0x100 bytes', r.stdout) is not None, 'erxinfo: the module', r.stdout)
check(re.search(r'export mod\s+v1\.1\s+1 entries', r.stdout) is not None, 'erxinfo: the module exports mod', r.stdout)
check(re.search(r'import host\s+v1\.1\s+1 stubs \(0\)', r.stdout) is not None, 'erxinfo: the module imports host #0', r.stdout)

print('erx check: %d checks, %d failed' % (checks, failed))
sys.exit(1 if failed else 0)
