"""psxc.py's own rules on small hand-made programs: a KUSEG header, a return through a copy of ra, --recheck. Our own code.
   python psxc_test.py WORKDIR (make -f ps1/tests/ps1.mk check runs it)"""
import os, struct, subprocess, sys
work = sys.argv[1]
psxc = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools', 'psxc.py')
os.makedirs(work, exist_ok=True)
MOVE_T0_RA, JR_T0, JR_RA, NOP = 0x03e04021, 0x01000008, 0x03e00008, 0
JAL_F = 0x0c000000 | (0x10020 >> 2)
fails = 0
def check(ok, what):
    global fails
    if not ok: fails += 1; print('FAIL', what)
def run(tag, words, *opts):
    text = b''.join(struct.pack('<I', w) for w in words).ljust(0x800, b'\0')
    head = bytearray(0x800); head[:8] = b'PS-X EXE'
    struct.pack_into('<4I', head, 0x10, 0x10000, 0, 0x10000, len(text))           # entry and base in KUSEG
    struct.pack_into('<2I', head, 0x30, 0x801ffff0, 0)
    exe, out = os.path.join(work, tag + '.exe'), os.path.join(work, tag)
    open(exe, 'wb').write(bytes(head) + text)
    subprocess.run([sys.executable, psxc, exe, out, *opts], check=True, stdout=subprocess.DEVNULL)
    return ''.join(open(os.path.join(out, f)).read() for f in sorted(os.listdir(out)) if f.endswith('.c'))
def body(src, fn): return src.split('void %s(CPU *c) {' % fn)[1].split('\n}')[0] if 'void %s(CPU *c) {' % fn in src else ''
main = [0x27bdfff8, 0xafbf0004, JAL_F, NOP, 0x8fbf0004, 0x27bd0008, JR_RA, NOP]   # at 10000: calls 10020
s = run('leaf', main + [MOVE_T0_RA, 0x24420001, JR_T0, NOP])
check('guest_text_start = 0x80010000u' in s and 'guest_entry = 0x80010000u' in s, 'a KUSEG header is looked up in KSEG0')
f = body(s, 'f_80010020')
check(f and 'return; }' in f and 'guest_fn' not in f, 'jr through a copy of ra returns: ' + f)
f = body(run('twice', main + [MOVE_T0_RA, 0x25080004, JR_T0, NOP]), 'f_80010020')
check(f and 'guest_fn(jt)' in f, 'a changed copy is a jump: ' + f)
f = body(s, 'f_80010000')
check('f_80010020(c);' in f and 'RD32(0x80010020u)' not in f, 'a direct call')
f = body(run('recheck', main + [MOVE_T0_RA, 0x24420001, JR_T0, NOP], '--recheck'), 'f_80010000')
check('RD32(0x80010020u) == 0x03e04021u ? f_80010020 : guest_fn_slow(0x80010020u)' in f, '--recheck looks at the target: ' + f)
f = body(run('skipped', main + [0x10800002, NOP, MOVE_T0_RA, NOP, JR_T0, NOP]), 'f_80010020')          # beqz a0 over the move
check(f and 'guest_fn(jt)' in f, 'a copy that a branch may skip is a jump: ' + f)
print('psxc test: 7 checks, %d failed' % fails)
sys.exit(fails != 0)
