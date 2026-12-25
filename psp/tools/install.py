#!/usr/bin/env python3
"""install.py CONFIG_DIR ISO USERDIR [--elf FILE]: sets up a player's own copy (AntStation Toolkit, PSP layer).

CONFIG_DIR is the game's config/; its game.py names the disc: TITLE ('Rock Band Unplugged, USA, ULUS10418, version 1.00'),
GAME_ID ('ULUS10418': PPSSPP names its dump after it), ISO_SHA256, ELF_SHA256, ELF_SIZE.

Checks the disc image, keeps it in USERDIR/disc, and gets the decrypted game program into USERDIR/elf.
The program on the disc is encrypted and this project holds no way to decrypt it: PPSSPP, the player's
own, does it when it boots the disc, with its "dump decrypted EBOOT" setting on (given in a private
config here, so the player's PPSSPP settings aren't touched). Or --elf names a dump they already have.

Exit codes: 0 done, 1 a file error, 2 not the supported disc, 3 no PPSSPP found, 4 PPSSPP gave no dump, 5 wrong dump.
"""
import filecmp, hashlib, os, shutil, subprocess, sys, tempfile, time

GAME = {}     # the game's config/game.py: TITLE, GAME_ID, ISO_SHA256, ELF_SHA256, ELF_SIZE


def sha256(path, limit=None):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        left = limit
        while True:
            b = f.read(1 << 20 if left is None else min(1 << 20, left))
            if not b:
                break
            h.update(b)
            if left is not None:
                left -= len(b)
    return h.hexdigest()


# What a player already has is never deleted or written over: a folder of ours that is a link becomes a real folder (what it
# led to stays), a new file is finished under a name of its own and then moved into place, and another disc image that
# was in its place is kept as NAME.old. (Until v0.15.0 the PSP set-up could delete the image it was given through a linked disc/.)
def own_dir(path):
    if os.path.islink(path):
        os.unlink(path)
    os.makedirs(path, exist_ok=True)


def put(path, write):
    tmp = tempfile.mkdtemp(prefix='.new-', dir=os.path.dirname(path))
    try:
        new = os.path.join(tmp, 'file')
        write(new)
        os.replace(new, path)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def write_bytes(data):
    def w(new):
        with open(new, 'wb') as o:
            o.write(data)
    return w


def link_or_copy(src):
    def w(new):
        try:
            os.link(src, new)
        except OSError:
            print('copying the disc image', flush=True)
            shutil.copyfile(src, new)
            if not filecmp.cmp(src, new, shallow=False):
                raise OSError('the copy of the disc image came out wrong')
    return w


def keep_image(iso, keep):
    """The image iso (a real path) as the file keep: a hard link, else a copy"""
    if os.path.isfile(keep) and not os.path.islink(keep):
        if os.path.samefile(iso, keep) or filecmp.cmp(iso, keep, shallow=False):
            return
        old, n = keep + '.old', 1
        while os.path.lexists(old):
            n += 1
            old = '%s.old%d' % (keep, n)
        os.rename(keep, old)
        print('Another disc image was there. It is kept as %s.' % old, flush=True)
    put(keep, link_or_copy(iso))


def check_dump(src, out):
    """A dump may have padding after the program: only its first ELF_SIZE bytes count."""
    if os.path.getsize(src) < GAME["ELF_SIZE"] or sha256(src, GAME["ELF_SIZE"]) != GAME["ELF_SHA256"]:
        return False
    with open(src, 'rb') as f:
        put(out, write_bytes(f.read(GAME["ELF_SIZE"])))
    return True


def find_ppsspp():
    for name in ('PPSSPPSDL', 'ppsspp', 'PPSSPPQt', 'PPSSPP'):
        p = shutil.which(name)
        if p:
            return ['native', p]
    fp = shutil.which('flatpak')
    if fp and subprocess.run([fp, 'info', 'org.ppsspp.PPSSPP'], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
        return ['flatpak', fp]
    return None


def dump_with_ppsspp(iso, out, work):
    how = find_ppsspp()
    if not how:
        return 3
    cfg = os.path.join(work, 'ppsspp-config')
    system = os.path.join(cfg, 'ppsspp', 'PSP', 'SYSTEM')
    os.makedirs(system, exist_ok=True)
    with open(os.path.join(system, 'ppsspp.ini'), 'w') as f:
        f.write('[General]\nFirstRun = False\nDumpFileTypes = 3\n[Sound]\nEnable = False\n')
    dump = os.path.join(system, 'DUMP', GAME['GAME_ID'] + '_EBOOT.BIN')
    # PPSSPP runs under a small shell that closes it when told to or after a minute, from the inside: a Flatpak
    # app is out of reach of signals sent to the "flatpak run" process, and would stay on the player's screen.
    stop = os.path.join(work, 'stop')
    inner = ('XDG_CONFIG_HOME="$1" SDL_AUDIODRIVER=dummy "$4" --windowed "$2" >/dev/null 2>&1 & P=$!; n=0; '
             'while [ ! -e "$3" ] && [ $n -lt 300 ] && kill -0 $P 2>/dev/null; do sleep 0.2; n=$((n+1)); done; '
             'kill $P 2>/dev/null; sleep 1; kill -9 $P 2>/dev/null; exit 0')
    if how[0] == 'native':
        cmd = ['sh', '-c', inner, 'sh', cfg, iso, stop, how[1]]
    else:
        cmd = [how[1], 'run', '--command=sh', '--filesystem=%s:rw' % work, '--filesystem=%s:ro' % os.path.dirname(iso),
               'org.ppsspp.PPSSPP', '-c', inner, 'sh', cfg, iso, stop, 'PPSSPPSDL']
    print('running', how[0], 'PPSSPP for a few seconds to decrypt the program', flush=True)
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(240):
            if os.path.exists(dump) and os.path.getsize(dump) >= GAME["ELF_SIZE"]:
                time.sleep(1)
                break
            if p.poll() is not None:
                break
            time.sleep(0.25)
    finally:
        open(stop, 'w').close()
        try:
            p.wait(10)
        except subprocess.TimeoutExpired:
            p.kill()
    if not os.path.exists(dump):
        return 4
    return 0 if check_dump(dump, out) else 5


def main():
    a = sys.argv[1:]
    exec(open(os.path.join(a.pop(0), 'game.py')).read(), GAME)
    elf_arg = None
    if '--elf' in a:
        i = a.index('--elf')
        elf_arg = a[i + 1]
        del a[i:i + 2]
    iso, user = os.path.realpath(a[0]), a[1]      # (real paths: they may be reached through a link that goes away below)
    if elf_arg:
        elf_arg = os.path.realpath(elf_arg)
    print('checking the disc image', flush=True)
    if sha256(iso) != GAME["ISO_SHA256"]:
        print('This disc image is not the supported one: %s.' % GAME['TITLE'])
        return 2
    disc = os.path.join(user, 'disc')
    own_dir(disc)
    keep = os.path.join(disc, 'game.iso')
    keep_image(iso, keep)
    elfdir = os.path.join(user, 'elf')
    own_dir(elfdir)
    out = os.path.join(elfdir, 'EBOOT.elf')
    if os.path.exists(out) and sha256(out) == GAME["ELF_SHA256"]:
        return 0
    if elf_arg:
        if check_dump(elf_arg, out):
            return 0
        print('That file is not the decrypted program of this disc.')
        return 5
    work = tempfile.mkdtemp(prefix='ppsspp-', dir=user)
    try:
        code = dump_with_ppsspp(os.path.abspath(keep), out, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if code == 3:
        print('PPSSPP was not found.')
    elif code == 4:
        print('PPSSPP did not produce the decrypted program.')
    elif code == 5:
        print('PPSSPP produced a program that does not match this disc.')
    return code


if __name__ == '__main__':
    try:
        sys.exit(main())
    except OSError as e:
        print('Could not set up the game: %s' % e)
        sys.exit(1)
