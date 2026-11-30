/* iofs: the IOP's file device registry and fd table (see iofs.h). Ours (Unlicense). cdrom0: lives here: the
   files of the disc image found by cd.c's ISO9660 lookup, read only, as the ioman HLE served them before
   (open/close/read/lseek, unchanged answers), plus getstat. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include "kernel.h"
#include "iop.h"
#include "iofs.h"

#define MAX_DEVS 16
#define MAX_FDS 64                       /* fds 3..63 (0-2 are the IOP's stdio) */

static const IofsDevice *devs[MAX_DEVS];
static int n_devs;
typedef struct Fd { const IofsDevice *dev; void *h; int dir; } Fd;
static Fd fds[MAX_FDS];

/* ------------------------------------------------------------------------------- cdrom0: */
typedef struct CdFile { u32 lsn, size; u64 pos; } CdFile;
static int cd_open_(int unit, const char *path, int flags, int mode, void **h) {
    (void)unit; (void)flags; (void)mode;
    u32 lsn, size;
    if (cd_find(path, &lsn, &size) != 0) return IOFS_ENOENT;
    CdFile *f = calloc(1, sizeof *f);
    f->lsn = lsn; f->size = size;
    *h = f;
    return 0;
}
static int cd_close_(void *h) { free(h); return 0; }
static int cd_read_(void *h, void *buf, u32 n) {
    CdFile *f = h;
    if (f->pos >= f->size) n = 0;
    else if (f->pos + n > f->size) n = (u32)(f->size - f->pos);
    u8 sector[2048];
    u32 done = 0;
    while (done < n) {
        const u64 at = f->pos + done;
        const u32 off = (u32)(at % 2048), take = (n - done < 2048 - off) ? n - done : 2048 - off;
        if (cd_read(f->lsn + (u32)(at / 2048), 1, sector) != 0) break;
        memcpy((u8 *)buf + done, sector + off, take);
        done += take;
    }
    f->pos += done;
    return (int)done;
}
static s64 cd_lseek_(void *h, s64 off, int whence) {
    CdFile *f = h;
    const s64 base = whence == 0 ? 0 : whence == 1 ? (s64)f->pos : (s64)f->size;
    const s64 np = base + off;
    if (np < 0) return IOFS_EINVAL;
    f->pos = (u64)np;
    return np;
}
static int cd_getstat_(int unit, const char *path, IofsStat *st) {
    (void)unit;
    u32 lsn, size;
    if (cd_find(path, &lsn, &size) != 0) return IOFS_ENOENT;
    memset(st, 0, sizeof *st);
    st->mode = IOFS_S_IFREG | 0555;      /* [guess: cdvdfsv's getstat; directories are not told apart] */
    st->size = size;
    st->attr = lsn;                      /* [guess: the attr word carries the sector, as some cdfs drivers do] */
    return 0;
}
static const IofsDevice cdrom_dev = {
    .name = "cdrom", .open = cd_open_, .close = cd_close_, .read = cd_read_, .lseek = cd_lseek_, .getstat = cd_getstat_,
};

/* ------------------------------------------------------------------------------- registry */
static void builtin(void) { if (!n_devs) devs[n_devs++] = &cdrom_dev; }
void iofs_register(const IofsDevice *dev) {
    builtin();
    for (int i = 0; i < n_devs; i++) if (!strcasecmp(devs[i]->name, dev->name)) { devs[i] = dev; return; }
    if (n_devs < MAX_DEVS) devs[n_devs++] = dev;
    else LOG("iofs: too many devices, %s not registered", dev->name);
}

static const IofsDevice *find_dev(const char *name, size_t len) {
    builtin();
    for (int i = 0; i < n_devs; i++) if (strlen(devs[i]->name) == len && !strncasecmp(devs[i]->name, name, len)) return devs[i];
    return NULL;
}

/* "dev12:rest" -> the device, unit 12 and "rest"; no ':' -> the disc */
static const IofsDevice *parse(const char *path, int *unit, const char **rest) {
    const char *colon = strchr(path, ':');
    *unit = 0;
    if (!colon) { *rest = path; return find_dev("cdrom", 5); }
    const char *e = colon;
    while (e > path && isdigit((unsigned char)e[-1])) e--;
    if (e < colon) *unit = atoi(e);
    *rest = colon + 1;
    return find_dev(path, (size_t)(e - path));
}

static int new_fd(const IofsDevice *dev, void *h, int dir) {
    for (int fd = 3; fd < MAX_FDS; fd++) if (!fds[fd].dev) { fds[fd] = (Fd){ dev, h, dir }; return fd; }
    return IOFS_EMFILE;
}
static Fd *fd_at(int fd) { return fd >= 0 && fd < MAX_FDS && fds[fd].dev ? &fds[fd] : NULL; }

void iofs_close_all(void) {
    for (int fd = 0; fd < MAX_FDS; fd++) if (fds[fd].dev) {
        if (fds[fd].dir) { if (fds[fd].dev->dclose) fds[fd].dev->dclose(fds[fd].h); }
        else if (fds[fd].dev->close) fds[fd].dev->close(fds[fd].h);
    }
    memset(fds, 0, sizeof fds);
}
int iofs_fd_count(void) { int n = 0; for (int fd = 0; fd < MAX_FDS; fd++) n += fds[fd].dev != NULL; return n; }

/* ------------------------------------------------------------------------------- operations */
#define DEV_OR(err) int unit; const char *rest; const IofsDevice *d = parse(path, &unit, &rest); if (!d) return IOFS_ENODEV
int iofs_open(const char *path, int flags, int mode) {
    DEV_OR();
    if (!d->open) return IOFS_EIO;
    void *h = NULL;
    const int r = d->open(unit, rest, flags, mode, &h);
    if (r < 0) return r;
    const int fd = new_fd(d, h, 0);
    if (fd < 0 && d->close) d->close(h);
    return fd;
}
int iofs_close(int fd) {
    Fd *f = fd_at(fd);
    if (!f) return IOFS_EBADF;
    int r = 0;
    if (f->dir) { if (f->dev->dclose) r = f->dev->dclose(f->h); }
    else if (f->dev->close) r = f->dev->close(f->h);
    *f = (Fd){ 0 };
    return r;
}
int iofs_read(int fd, void *buf, u32 n) {
    Fd *f = fd_at(fd);
    if (!f || f->dir) return IOFS_EBADF;
    return f->dev->read ? f->dev->read(f->h, buf, n) : IOFS_EIO;
}
int iofs_write(int fd, const void *buf, u32 n) {
    Fd *f = fd_at(fd);
    if (!f || f->dir || !f->dev->write) return IOFS_EBADF;
    return f->dev->write(f->h, buf, n);
}
s64 iofs_lseek(int fd, s64 off, int whence) {
    Fd *f = fd_at(fd);
    if (!f || f->dir) return IOFS_EBADF;
    if (whence < 0 || whence > 2) return IOFS_EINVAL;
    return f->dev->lseek ? f->dev->lseek(f->h, off, whence) : IOFS_EIO;
}
int iofs_ioctl(int fd, u32 req, void *data) {
    Fd *f = fd_at(fd);
    if (!f) return IOFS_EBADF;
    return f->dev->ioctl ? f->dev->ioctl(f->h, req, data) : IOFS_EIO;
}
int iofs_ioctl2(int fd, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen) {
    Fd *f = fd_at(fd);
    if (!f) return IOFS_EBADF;
    return f->dev->ioctl2 ? f->dev->ioctl2(f->h, cmd, arg, arglen, buf, buflen) : IOFS_EIO;
}
int iofs_dopen(const char *path) {
    DEV_OR();
    if (!d->dopen) return IOFS_EIO;
    void *h = NULL;
    const int r = d->dopen(unit, rest, &h);
    if (r < 0) return r;
    const int fd = new_fd(d, h, 1);
    if (fd < 0 && d->dclose) d->dclose(h);
    return fd;
}
int iofs_dread(int fd, IofsDirent *de) {
    Fd *f = fd_at(fd);
    if (!f || !f->dir) return IOFS_EBADF;
    memset(de, 0, sizeof *de);
    return f->dev->dread ? f->dev->dread(f->h, de) : IOFS_EIO;
}
int iofs_getstat(const char *path, IofsStat *st) {
    DEV_OR();
    memset(st, 0, sizeof *st);
    return d->getstat ? d->getstat(unit, rest, st) : IOFS_EIO;
}
int iofs_chstat(const char *path, const IofsStat *st, u32 mask) { DEV_OR(); return d->chstat ? d->chstat(unit, rest, st, mask) : IOFS_EIO; }
int iofs_mkdir(const char *path, int mode) { DEV_OR(); return d->mkdir ? d->mkdir(unit, rest, mode) : IOFS_EIO; }
int iofs_rmdir(const char *path) { DEV_OR(); return d->rmdir ? d->rmdir(unit, rest) : IOFS_EIO; }
int iofs_remove(const char *path) { DEV_OR(); return d->remove ? d->remove(unit, rest) : IOFS_EIO; }
int iofs_rename(const char *path, const char *to) {
    DEV_OR();
    /* the new name may repeat the device; it must be the same one [guess: iomanX refuses cross-device] */
    int unit2; const char *rest2 = to;
    if (strchr(to, ':')) { if (parse(to, &unit2, &rest2) != d || unit2 != unit) return IOFS_EINVAL; }
    return d->rename ? d->rename(unit, rest, rest2) : IOFS_EIO;
}
int iofs_mount(const char *mountpoint, const char *source, int flag) {
    const char *path = mountpoint;
    DEV_OR();
    return d->mount ? d->mount(unit, source, flag) : IOFS_EIO;
}
int iofs_umount(const char *mountpoint) { const char *path = mountpoint; DEV_OR(); return d->umount ? d->umount(unit) : IOFS_EIO; }
int iofs_devctl(const char *path, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen) {
    DEV_OR();
    return d->devctl ? d->devctl(unit, rest, cmd, arg, arglen, buf, buflen) : IOFS_EIO;
}
int iofs_format(const char *path, const char *blockdev, const void *arg, u32 arglen) {
    DEV_OR();
    return d->format ? d->format(unit, rest, blockdev, arg, arglen) : IOFS_EIO;
}

/* ------------------------------------------------------------------------------- helpers */
void iofs_stat_legacy(const IofsStat *st, u8 out[40]) {
    u32 m = (st->mode >> 6) & 7u;                /* the owner's rwx become the old "other" bits */
    if ((st->mode & 0xF000u) == IOFS_S_IFDIR) m |= 0x20;
    else if ((st->mode & 0xF000u) == IOFS_S_IFLNK) m |= 0x08;
    else m |= 0x10;
    const u32 size = (u32)st->size, hisize = (u32)(st->size >> 32);
    memset(out, 0, 40);
    memcpy(out, &m, 4); memcpy(out + 4, &st->attr, 4); memcpy(out + 8, &size, 4);
    memcpy(out + 12, st->ctime, 8); memcpy(out + 20, st->atime, 8); memcpy(out + 28, st->mtime, 8);
    memcpy(out + 36, &hisize, 4);
}

void iofs_time(s64 t, u8 out[8]) {
    const time_t tt = (time_t)t;
    struct tm tm;
    gmtime_r(&tt, &tm);
    const u16 y = (u16)(tm.tm_year + 1900);
    out[0] = 0; out[1] = (u8)tm.tm_sec; out[2] = (u8)tm.tm_min; out[3] = (u8)tm.tm_hour;
    out[4] = (u8)tm.tm_mday; out[5] = (u8)(tm.tm_mon + 1); memcpy(out + 6, &y, 2);
}
