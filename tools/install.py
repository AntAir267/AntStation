#!/usr/bin/env python3
"""install.py CONFIG_DIR ISO USERDIR: sets up a player's own copy of a PS2 game (AntStation Toolkit).

CONFIG_DIR is the game's config/; its game.py names the disc: TITLE ('Tokyo Xtreme Racer Zero, USA, SLUS-20189'),
ISO_NAME (the file name the game's g_game.iso opens in USERDIR), BOOT ('SLUS_201.89'), BOOT_SHA256, and
ISO_SHA256 (one or a list) when a whole image is known good.

Checks the disc image, takes the game's program out of it into USERDIR/disc/BOOT (what eec.py and vuc.py translate),
and keeps the image as USERDIR/ISO_NAME: a hard link where it can be one, else a copy. The program decides whether the
disc is supported; an image whose own hash isn't a known one is used with a warning. Python's own library only, so a
player needs no 7-Zip. The image must have 2048-byte sectors (an .iso; not .bin, .chd or .cso).

Exit codes, as psp/tools/install.py: 0 done, 1 a file error, 2 not the supported disc or not a disc image.
"""
import filecmp, hashlib, os, shutil, struct, sys, tempfile

SECTOR = 2048


class NotADisc(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def read_at(f, lba, size):
    f.seek(lba * SECTOR)
    d = f.read(size)
    if len(d) != size:
        raise NotADisc('The disc image is cut short.')
    return d


def root_file(f, name):
    """The bytes of a file in the image's root folder (ISO 9660), or None"""
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    if len(pvd) != SECTOR or pvd[:6] != b'\x01CD001':
        raise NotADisc('This is not a disc image with 2048-byte sectors (an .iso file).')
    lba, size = struct.unpack_from('<I', pvd, 156 + 2)[0], struct.unpack_from('<I', pvd, 156 + 10)[0]
    if size > 1 << 20:
        raise NotADisc('The disc image is damaged: its root folder makes no sense.')
    d = read_at(f, lba, size)
    want, p = name.upper().encode('ascii'), 0
    while p < len(d):
        n = d[p]
        if n == 0:                          # a record never crosses a sector: the rest of this one is empty
            p = (p // SECTOR + 1) * SECTOR
            continue
        if n < 34 or p + n > len(d) or 33 + d[p + 32] > n:
            raise NotADisc('The disc image is damaged: its root folder makes no sense.')
        if not d[p + 25] & 2 and d[p + 33:p + 33 + d[p + 32]].split(b';')[0].upper() == want:
            at, size = struct.unpack_from('<I', d, p + 2)[0], struct.unpack_from('<I', d, p + 10)[0]
            if size > 64 << 20:
                raise NotADisc('The disc image is damaged: the size of %s makes no sense.' % name)
            return read_at(f, at, size)
        p += n
    return None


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


def install(game, iso, user):
    iso = os.path.realpath(iso)             # it may be reached through a link that goes away below
    print('checking the disc image', flush=True)
    with open(iso, 'rb') as f:
        boot = root_file(f, game['BOOT'])
    if boot is None or hashlib.sha256(boot).hexdigest() != game['BOOT_SHA256']:
        print('This disc image is not the supported one: %s.' % game['TITLE'])
        return 2
    known = game.get('ISO_SHA256') or []
    known = [known] if isinstance(known, str) else known
    if known and sha256(iso) not in known:
        print("The game's program is the right one, but the disc image as a whole is not one we know. "
              'If the game misbehaves, make the image again.', flush=True)
    os.makedirs(user, exist_ok=True)
    keep_image(iso, os.path.join(user, game['ISO_NAME']))
    own_dir(os.path.join(user, 'disc'))
    put(os.path.join(user, 'disc', game['BOOT']), write_bytes(boot))
    return 0


def main(argv):
    if len(argv) != 3:
        sys.exit(__doc__)
    game = {}
    with open(os.path.join(argv[0], 'game.py')) as f:
        exec(f.read(), game)
    try:
        return install(game, argv[1], argv[2])
    except NotADisc as e:
        print(e)
        return 2
    except OSError as e:
        print('Could not set up the game: %s' % e)
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
