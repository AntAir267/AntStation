#!/usr/bin/env python3
"""tools/install.py and psp/tools/install.py on small made-up disc images (no game files): a good one, each way one can be
wrong, and that nothing a player already has is lost. PSP=FILE tests another copy of the PSP one."""
import contextlib, hashlib, importlib.util, io, os, struct, sys, tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import install as I

spec = importlib.util.spec_from_file_location('psp_install', os.environ.get('PSP') or os.path.join(sys.path[0], '..', 'psp', 'tools', 'install.py'))
P = importlib.util.module_from_spec(spec)
spec.loader.exec_module(P)

fails = n = 0


def check(what, ok):
    global fails, n
    n += 1
    if not ok:
        fails += 1
        print('FAIL %s' % what)


def record(name, lba, size, flags=0):
    r = bytearray(33 + len(name) + (len(name) + 1) % 2)
    r[0] = len(r)
    struct.pack_into('<I', r, 2, lba)
    struct.pack_into('<I', r, 10, size)
    r[25], r[32] = flags, len(name)
    r[33:33 + len(name)] = name
    return bytes(r)


def image(files, sector_end=False):
    """root folder at sector 20 (two sectors long), files from 30"""
    root, data, lba = record(b'\0', 20, 4096, 2) + record(b'\1', 20, 4096, 2) + record(b'SLUS_999.99', 25, 2048, 2), b'', 30
    if sector_end:                          # the files' records start in the folder's second sector
        root = root.ljust(2048, b'\0')
    for name, body in files:
        root += record(name, lba, len(body))
        data += body.ljust((len(body) + 2047) // 2048 * 2048, b'\0')
        lba += (len(body) + 2047) // 2048
    pvd = bytearray(2048)
    pvd[:6] = b'\x01CD001'
    struct.pack_into('<I', pvd, 158, 20)
    struct.pack_into('<I', pvd, 166, 4096)
    return b'\0' * (16 * 2048) + bytes(pvd) + b'\0' * (3 * 2048) + root.ljust(10 * 2048, b'\0') + data


PROG = bytes(range(256)) * 20 + b'end'
GAME = dict(TITLE='Test Game', ISO_NAME='Test Game (USA).iso', BOOT='SLUS_999.99', BOOT_SHA256=hashlib.sha256(PROG).hexdigest())


def run(img, game=GAME, before=None):
    d = tempfile.mkdtemp(dir=TOP)
    iso, user, cfg = os.path.join(d, 'mine.iso'), os.path.join(d, 'user'), os.path.join(d, 'config')
    os.mkdir(cfg)
    with open(os.path.join(cfg, 'game.py'), 'w') as f:
        f.write(''.join('%s = %r\n' % kv for kv in game.items()))
    with open(iso, 'wb') as f:
        f.write(img)
    if before:
        before(user)
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = I.main([cfg, iso, user])
    left = [x for _, _, fs in os.walk(user) for x in fs if x.startswith('.new-') or x == 'file']
    check('no half-written file is left', not left)
    got = lambda *p: open(os.path.join(user, *p), 'rb').read() if os.path.exists(os.path.join(user, *p)) else None
    return code, out.getvalue(), got, iso, user, cfg


with tempfile.TemporaryDirectory() as TOP:
    good = image([(b'SYSTEM.CNF;1', b'x' * 10), (b'SLUS_999.99;1', PROG)])
    code, out, got, iso, user, cfg = run(good)
    check('a good disc', code == 0 and got('disc', 'SLUS_999.99') == PROG and got('Test Game (USA).iso') == good)
    with contextlib.redirect_stdout(io.StringIO()):
        again = I.main([cfg, os.path.join(user, 'Test Game (USA).iso'), user])
    check('again, from the image it kept', again == 0 and got('Test Game (USA).iso') == good)
    check("the player's own file is untouched", open(iso, 'rb').read() == good)
    check('a record in the second sector of the folder', run(image([(b'SLUS_999.99;1', PROG)], True))[0] == 0)
    link, I.os.link = I.os.link, lambda *a: (_ for _ in ()).throw(OSError('no links here'))
    code, out, got = run(good)[:3]
    I.os.link = link
    check('where no link can be made it copies', code == 0 and got('Test Game (USA).iso') == good)

    def old(user):
        os.makedirs(user)
        with open(os.path.join(user, 'Test Game (USA).iso'), 'wb') as f:
            f.write(b'keep me')
    code, out, got = run(image([(b'SLUS_999.99;1', PROG + b'!')]), before=old)[:3]
    check('another version of the program is refused, and what was there stays', code == 2 and 'Test Game' in out and got('Test Game (USA).iso') == b'keep me' and got('Test Game (USA).iso.old') is None and got('disc', 'SLUS_999.99') is None)
    check('another game', run(image([(b'SLUS_111.11;1', PROG)]))[0] == 2)
    check('not a disc image', run(b'PK\3\4' * 30000)[0] == 2)
    check('an empty file', run(b'')[0] == 2)
    check('a 2352-byte image', run(b''.join(b'\0' * 24 + good[i:i + 2048] + b'\0' * 280 for i in range(0, len(good), 2048)))[0] == 2)
    code, out = run(good[:-2048])[:2]
    check('cut short', code == 2 and 'cut short' in out)
    bad = bytearray(good)
    bad[20 * 2048] = 5
    check('a damaged folder', run(bytes(bad))[0] == 2)
    h = hashlib.sha256(good).hexdigest()
    check('a known image says nothing', 'not one we know' not in run(good, dict(GAME, ISO_SHA256=[h]))[1])
    code, out = run(good, dict(GAME, ISO_SHA256='0' * 64))[:2]
    check('an unknown image of the right game warns and works', code == 0 and 'not one we know' in out)

    # nothing a player has is lost: PS2
    def put(path, data):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)

    def get(*p):
        return open(os.path.join(*p), 'rb').read() if os.path.isfile(os.path.join(*p)) else None

    code, out, got = run(good, before=lambda u: put(os.path.join(u, 'Test Game (USA).iso'), b'another image'))[:3]
    check('another image in its place is kept', code == 0 and got('Test Game (USA).iso') == good and got('Test Game (USA).iso.old') == b'another image')
    code, out, got = run(good, before=lambda u: put(os.path.join(u, 'Test Game (USA).iso'), good))[:3]
    check('the same image there already: no second one', code == 0 and got('Test Game (USA).iso.old') is None)
    mine = tempfile.mkdtemp(dir=TOP)
    put(os.path.join(mine, 'SLUS_999.99'), b'my own file')

    def linked(user):
        os.makedirs(user)
        os.symlink(mine, os.path.join(user, 'disc'))
    code, out, got = run(good, before=linked)[:3]
    check("a linked disc folder: the player's file stays, ours is made", code == 0 and get(mine, 'SLUS_999.99') == b'my own file' and got('disc', 'SLUS_999.99') == PROG)

    # and PSP
    IMG, OTHER, DUMP = b'disc' * 5000, b'other image', b'\x7fELF' + PROG
    PGAME = dict(TITLE='Test PSP Game', GAME_ID='ULUS00000', ISO_SHA256=hashlib.sha256(IMG).hexdigest(), ELF_SHA256=hashlib.sha256(DUMP).hexdigest(), ELF_SIZE=len(DUMP))

    def psp(iso, elf, user):
        cfg = tempfile.mkdtemp(dir=TOP)
        put(os.path.join(cfg, 'game.py'), ''.join('%s = %r\n' % kv for kv in PGAME.items()).encode())
        old_argv, sys.argv, out = sys.argv, ['install.py', cfg, iso, user, '--elf', elf], io.StringIO()
        try:
            with contextlib.redirect_stdout(out):
                code = P.main()
        except OSError as e:
            code = 'OSError %s' % e
        finally:
            sys.argv = old_argv
        return code

    def place():
        d = tempfile.mkdtemp(dir=TOP)
        user, own = os.path.join(d, 'user'), os.path.join(d, 'own')
        os.mkdir(user)
        put(os.path.join(d, 'dump.bin'), DUMP + b'\0' * 100)
        return d, user, own

    d, user, own = place()
    put(os.path.join(d, 'my.iso'), IMG)
    code = psp(os.path.join(d, 'my.iso'), os.path.join(d, 'dump.bin'), user)
    check('PSP: a good disc', code == 0 and get(user, 'disc', 'game.iso') == IMG and get(user, 'elf', 'EBOOT.elf') == DUMP and get(d, 'my.iso') == IMG)
    check('PSP: again, from the image it kept', psp(os.path.join(user, 'disc', 'game.iso'), os.path.join(d, 'dump.bin'), user) == 0 and get(user, 'disc', 'game.iso') == IMG)
    for how in ('by its own path', 'through the link'):
        d, user, own = place()
        put(os.path.join(own, 'game.iso'), IMG)
        os.symlink(own, os.path.join(user, 'disc'))
        code = psp(os.path.join(own if how[0] == 'b' else os.path.join(user, 'disc'), 'game.iso'), os.path.join(d, 'dump.bin'), user)
        check('PSP: disc/ is a link to the folder of the image, chosen ' + how, code == 0 and get(own, 'game.iso') == IMG and get(user, 'disc', 'game.iso') == IMG)
    d, user, own = place()
    put(os.path.join(own, 'game.iso'), OTHER)
    put(os.path.join(d, 'my.iso'), IMG)
    os.symlink(own, os.path.join(user, 'disc'))
    code = psp(os.path.join(d, 'my.iso'), os.path.join(d, 'dump.bin'), user)
    check("PSP: disc/ is a link to a folder with another game.iso", code == 0 and get(own, 'game.iso') == OTHER and get(user, 'disc', 'game.iso') == IMG)
    d, user, own = place()
    put(os.path.join(user, 'disc', 'game.iso'), OTHER)
    put(os.path.join(d, 'my.iso'), IMG)
    code = psp(os.path.join(d, 'my.iso'), os.path.join(d, 'dump.bin'), user)
    check('PSP: another image in its place is kept', code == 0 and get(user, 'disc', 'game.iso') == IMG and get(user, 'disc', 'game.iso.old') == OTHER)
    for what in ('elf/', 'elf/EBOOT.elf'):
        d, user, own = place()
        put(os.path.join(d, 'my.iso'), IMG)
        put(os.path.join(own, 'EBOOT.elf'), DUMP + b'\0' * 100)
        os.makedirs(os.path.join(user, 'elf')) if what != 'elf/' else None
        os.symlink(own if what == 'elf/' else os.path.join(own, 'EBOOT.elf'), os.path.join(user, what.rstrip('/')))
        code = psp(os.path.join(d, 'my.iso'), os.path.join(user, 'elf', 'EBOOT.elf'), user)
        check('PSP: %s is a link to the dump that was chosen' % what, code == 0 and get(own, 'EBOOT.elf') == DUMP + b'\0' * 100 and get(user, 'elf', 'EBOOT.elf') == DUMP)

print('install_test: %d checks, %d failed' % (n, fails))
sys.exit(fails != 0)
