"""Check a tree (a public export) for anything that must not be published.

    audit_public.py <tree> [--history]

AntStation publishes only hand-written code. This fails (exit 1) if the tree holds:
  game programs      files that look like a PS2/PSP program, module or disc image (ELF, PBP,
                     ~PSP/~SCE encrypted headers, ISO 9660, CSO), whatever their name, and the
                     usual program/disc extensions
  generated C        translator output: many functions named f_XXXXXXXX, or a guest_table; it is
                     the game's code in another form and is never shared
  game assets        the usual PS2/PSP sound, movie and archive extensions
  key material       anything about console decryption: key names (KIRK, amctrl, NPDRM, PRX/EBOOT
                     decryption, key tables), a braced table of exactly 16 byte values or a
                     32-hex-digit string (the shape of an AES-128 key). Our ports take an
                     already-decrypted program from the player's own copy and never decrypt.
                     A table that is really something else is passed only with the words
                     "audit: not a key" on its line, after a person has read it.
                     (A hand-written stub shaped like generated C says "audit: not generated"
                     in its first lines, likewise.)
  private paths      home folders, private repo names, session ids
  private names      the maintainer's first name as a word in prose (case-sensitive)
and it lists for a look (exit 0): images outside art/, and any file over 2 MB.

Reviewed data files: a file AUDIT-ALLOW at the tree's top may name a path whose only finding is its
name (a program or asset extension: .bin, .dat, ...), one per line:
    path | what it is | who approved it, when
e.g.  game/citylight.bin | MC3/MC2 per-vertex colours, numbers only, zlib-packed | the maintainer, 2026-11-30
Such a file is printed "allowed:" instead of failing. Only the extension findings can be allowed:
contents that look like a program or disc image, generated C, key material, private paths or names
always fail. A line naming a path that isn't in the tree, or with an empty field, fails.
With --history it also checks every file in every commit of the tree's own git history, since
a public repository shows all of it.

Shape taken from AntiStatic's tools/audit_public.py (whose idea came from pcrecomp's
tools/audit_repo.py, MIT). This file is AntStation's own (Unlicense). The patterns are written
with escapes so this file passes its own check.
"""
import os, re, subprocess, sys

PROGRAM_EXT = {'.elf', '.irx', '.prx', '.pbp', '.bin', '.iso', '.cso', '.chd', '.cue', '.img',
               '.mdf', '.nrg', '.7z', '.erx'}
ASSET_EXT = {'.pss', '.pmf', '.at3', '.vag', '.vab', '.hd', '.bd', '.sq', '.smc', '.smh', '.dat',
             '.pak', '.afs', '.wav', '.mp3', '.ogg', '.zip', '.tm2', '.gim', '.ps2', '.mcd'}
IMAGE_EXT = {'.png', '.jpg', '.jpeg', '.gif', '.webp'}
TEXT_EXT = {'.c', '.h', '.cc', '.cpp', '.hpp', '.inc', '.py', '.sh', '.mk', '.md', '.txt', '.s',
            '.json', '.toml', '.cmake', '.glsl', '.vert', '.frag', '.comp', ''}
GEN_FN = re.compile(rb'^\S[^\n]*\bf_[0-9a-f]{8}\s*\(', re.M)
GEN_TABLE = re.compile(rb'\bguest_table\s*\[[^\]]*\]\s*=\s*\{')
KEY_WORDS = re.compile(rb'\bk\x69rk\w*|\bamctrl\b|\bnp\x64rm\b|\bkeys\.c\b|psp_\x6beys|'
                       rb'\bprx_?decrypt|\beboot_?decrypt|\bdecrypt_?(?:prx|eboot|module)|'
                       rb'\bkey_?(?:table|vault|bank)\b|\baes_?key\b', re.I)
BYTE = rb'(?:0x[0-9a-fA-F]{1,2}|\d{1,3})'
KEY16 = re.compile(rb'\{\s*(?:' + BYTE + rb'\s*,\s*){15}' + BYTE + rb'\s*,?\s*\}')
HEX32 = re.compile(rb'["\'][0-9a-fA-F]{32}["\']')
PASS = b'audit: not a key'
NOT_GEN = b'audit: not generated'   # in a file's first 400 bytes, after a person has read it
GEN_MARKERS = (b"Generated from the user's game files",)
PRIVATE = re.compile(rb'/home/[a-z]|DevWork|-internal\b|local_[0-9a-f]{8}-|antair(?!do|267)', re.I)
PRIVATE_NAME = re.compile(rb'\bA\x6et\b')
SELF = ('audit_public.py',)
BIG = 2 << 20
EXT_FINDING = 'a program or game-asset file type (by its name)'
ALLOW_FILE = 'AUDIT-ALLOW'


def read_allow(root):
    """{path: (what, approved)} from root/AUDIT-ALLOW, and the problems in the file itself"""
    allow, bad = {}, []
    p = os.path.join(root, ALLOW_FILE)
    if not os.path.exists(p):
        return allow, bad
    for n, line in enumerate(open(p, encoding='utf-8'), 1):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        f = [x.strip() for x in line.split('|')]
        if len(f) != 3 or not all(f):
            bad.append('%s line %d: needs "path | what it is | who approved it, when"' % (ALLOW_FILE, n)); continue
        if not os.path.isfile(os.path.join(root, f[0])):
            bad.append('%s line %d: %s is not in the tree' % (ALLOW_FILE, n, f[0])); continue
        allow[f[0]] = (f[1], f[2])
    return allow, bad


def apply_allow(rel, bad, allow):
    """(remaining problems, allowed note or None)"""
    if rel in allow and EXT_FINDING in bad:
        rest = [x for x in bad if x != EXT_FINDING]
        return rest, 'allowed: %s (%s; %s)' % (rel, allow[rel][0], allow[rel][1])
    return bad, None


def line_of(data, pos):
    return data.count(b'\n', 0, pos) + 1


def line_text(data, pos):
    a = data.rfind(b'\n', 0, pos) + 1
    b = data.find(b'\n', pos)
    return data[a:b if b >= 0 else len(data)]


def check(name, data):
    """(problems, notes) for one file"""
    bad, look = [], []
    ext = os.path.splitext(name)[1].lower()
    base = os.path.basename(name)
    if ext in PROGRAM_EXT and not (data[:4] in (b'\x7fELF', b'\0PBP', b'~PSP', b'~SCE') or data[:4] == b'CISO'
                                   or data[0x8001:0x8006] == b'CD001'):
        bad.append(EXT_FINDING)
    elif (data[:4] in (b'\x7fELF', b'\0PBP', b'~PSP', b'~SCE') or data[:4] == b'CISO'
            or data[0x8001:0x8006] == b'CD001'):
        bad.append('a program, module or disc image')
    if ext in ASSET_EXT:
        bad.append(EXT_FINDING)
    text = b'\0' not in data[:8192]
    if any(m in data[:400] for m in GEN_MARKERS) and not os.path.basename(name) in SELF + ('eec.py', 'vuc.py'):
        bad.append('generated C (marker)')
    elif text and ext in ('.c', '.h', '.cpp', '.inc') and NOT_GEN not in data[:400] and (len(GEN_FN.findall(data)) > 200 or GEN_TABLE.search(data)):
        bad.append('generated C')
    if PRIVATE.search(data) and not base in SELF:
        bad.append('a private path or name')
    if text and base not in SELF:
        for m in KEY_WORDS.finditer(data):
            if PASS not in line_text(data, m.start()):
                bad.append('key material: %r (line %d)' % (m.group().decode(errors='replace'), line_of(data, m.start())))
        for rx in (KEY16, HEX32):
            for m in rx.finditer(data):
                if PASS not in line_text(data, m.start()):
                    bad.append('a key-shaped value, 16 bytes (line %d)' % line_of(data, m.start()))
        m = PRIVATE_NAME.search(data)
        if m:
            bad.append("the maintainer's first name (line %d)" % line_of(data, m.start()))
    if base == 'keys.c' or 'kirk' in name.lower():
        bad.append('a file named like decryption code')
    if ext in IMAGE_EXT and not name.startswith('art/'):
        look.append('an image outside art/: is it ours?')
    if len(data) > BIG:
        look.append('%.1f MB' % (len(data) / 1048576))
    return bad, look


def audit_tree(root, allow):
    bad = look = 0
    for dirpath, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if d != '.git']
        for f in files:
            p = os.path.join(dirpath, f)
            if os.path.islink(p):
                continue
            rel = os.path.relpath(p, root)
            b, l = check(rel, open(p, 'rb').read())
            b, note = apply_allow(rel, b, allow)
            if note:
                print(note)
            for x in b:
                print('NOT PUBLISHABLE  %s: %s' % (rel, x)); bad += 1
            for x in l:
                print('look             %s: %s' % (rel, x)); look += 1
    return bad, look


def audit_history(root, allow):
    bad = 0
    try:
        revs = subprocess.run(['git', '-C', root, 'rev-list', '--all'], capture_output=True, text=True,
                              check=True).stdout.split()
    except (subprocess.CalledProcessError, FileNotFoundError):
        return 0
    seen = set()
    for rev in revs:
        ls = subprocess.run(['git', '-C', root, 'ls-tree', '-r', rev], capture_output=True, text=True).stdout
        for line in ls.splitlines():
            meta, path = line.split('\t', 1)
            kind, blob = meta.split()[1:3]
            if kind != 'blob' or blob in seen:
                continue
            seen.add(blob)
            data = subprocess.run(['git', '-C', root, 'cat-file', 'blob', blob], capture_output=True).stdout
            for x in apply_allow(path, check(path, data)[0], allow)[0]:
                print('NOT PUBLISHABLE  %s (in commit %s): %s' % (path, rev[:10], x)); bad += 1
    return bad


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    root = sys.argv[1]
    allow, abad = read_allow(root)
    for x in abad:
        print('NOT PUBLISHABLE  %s' % x)
    bad, look = audit_tree(root, allow)
    bad += len(abad)
    if '--history' in sys.argv[2:]:
        bad += audit_history(root, allow)
    print('%d problems, %d to look at' % (bad, look))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
