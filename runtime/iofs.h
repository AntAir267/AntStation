/* iofs: the IOP's file devices, shared by the ioman HLE (iop_kernel_libs.c, what IOP modules call) and the C
   FILEIO server (iop.c, what the EE's fileio library reaches over SIF RPC 0x80000001). One fd table for both, as
   on the PS2, where FILEIO calls ioman on the IOP. cdrom0: (the disc image through cd.c) is always there;
   layers register more devices (python2/runtime/hddfs.c: hdd0: and pfsN:).

   Paths are "dev[unit]:rest". The device is the name before the unit digits ("cdrom0:" -> "cdrom", unit 0;
   "pfs3:" -> "pfs", unit 3). A path with no device is the disc, as the ioman HLE always took it.
   Results follow ioman: >= 0 success, a negative errno on failure (the IOFS_E* values below). */
#pragma once
#include "ee.h"

/* errno values as ps2sdk's (newlib) errno.h [guess: Sony's are the same numbers] */
#define IOFS_ENOENT  (-2)
#define IOFS_EIO     (-5)
#define IOFS_EBADF   (-9)
#define IOFS_EACCES  (-13)
#define IOFS_EBUSY   (-16)
#define IOFS_EEXIST  (-17)
#define IOFS_ENODEV  (-19)
#define IOFS_ENOTDIR (-20)
#define IOFS_EISDIR  (-21)
#define IOFS_EINVAL  (-22)
#define IOFS_EMFILE  (-24)
#define IOFS_ENOSPC  (-28)
#define IOFS_EROFS   (-30)
#define IOFS_ENOTEMPTY (-39)

/* open flags (ioman / iomanX) */
#define IOFS_O_RDONLY 0x0001
#define IOFS_O_WRONLY 0x0002
#define IOFS_O_RDWR   0x0003
#define IOFS_O_APPEND 0x0100
#define IOFS_O_CREAT  0x0200
#define IOFS_O_TRUNC  0x0400
#define IOFS_O_EXCL   0x0800

/* stat mode bits, iomanX's (FIO_S_*): the type in 0xF000, rwx in 0777 */
#define IOFS_S_IFLNK 0x4000
#define IOFS_S_IFREG 0x2000
#define IOFS_S_IFDIR 0x1000

/* a file's status, host-neutral. Times as the PS2 keeps them: [0] 0, [1] sec, [2] min, [3] hour, [4] day,
   [5] month, [6..7] year (little-endian u16) [guess: ps2sdk io_common.h's layout]. */
typedef struct IofsStat {
    u32 mode, attr;
    u64 size;
    u8 ctime[8], atime[8], mtime[8];
} IofsStat;
typedef struct IofsDirent { IofsStat st; char name[256]; } IofsDirent;

/* A device: every operation is optional (NULL answers IOFS_EIO, or IOFS_EBADF for write). `path` is what
   follows "dev<unit>:". A handle (`void *`) is the device's own per-open state. */
typedef struct IofsDevice {
    const char *name;
    int (*open)(int unit, const char *path, int flags, int mode, void **h);
    int (*close)(void *h);
    int (*read)(void *h, void *buf, u32 n);
    int (*write)(void *h, const void *buf, u32 n);
    s64 (*lseek)(void *h, s64 off, int whence);       /* the new position, or < 0 */
    int (*ioctl)(void *h, u32 req, void *data);
    int (*dopen)(int unit, const char *path, void **h);
    int (*dclose)(void *h);
    int (*dread)(void *h, IofsDirent *d);             /* 1 an entry, 0 the end, < 0 an error */
    int (*getstat)(int unit, const char *path, IofsStat *st);
    int (*chstat)(int unit, const char *path, const IofsStat *st, u32 mask);
    int (*mkdir)(int unit, const char *path, int mode);
    int (*rmdir)(int unit, const char *path);
    int (*remove)(int unit, const char *path);
    int (*rename)(int unit, const char *from, const char *to);   /* `to` without its device */
    int (*mount)(int unit, const char *source, int flag);       /* this device's unit becomes `source` */
    int (*umount)(int unit);
    int (*devctl)(int unit, const char *path, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen);
    int (*ioctl2)(void *h, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen);
    int (*format)(int unit, const char *path, const char *blockdev, const void *arg, u32 arglen);
} IofsDevice;

void iofs_register(const IofsDevice *dev);   /* by name; a later registration of the same name replaces it */
void iofs_close_all(void);                    /* every fd (an IOP reset) */
int iofs_fd_count(void);                      /* open fds, for tests */

int iofs_open(const char *path, int flags, int mode);
int iofs_close(int fd);                       /* files and directories */
int iofs_read(int fd, void *buf, u32 n);
int iofs_write(int fd, const void *buf, u32 n);
s64 iofs_lseek(int fd, s64 off, int whence);
int iofs_ioctl(int fd, u32 req, void *data);
int iofs_ioctl2(int fd, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen);
int iofs_dopen(const char *path);
int iofs_dread(int fd, IofsDirent *d);
int iofs_getstat(const char *path, IofsStat *st);
int iofs_chstat(const char *path, const IofsStat *st, u32 mask);
int iofs_mkdir(const char *path, int mode);
int iofs_rmdir(const char *path);
int iofs_remove(const char *path);
int iofs_rename(const char *from, const char *to);
int iofs_mount(const char *mountpoint, const char *source, int flag);
int iofs_umount(const char *mountpoint);
int iofs_devctl(const char *path, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen);
int iofs_format(const char *path, const char *blockdev, const void *arg, u32 arglen);

/* the legacy ioman io_stat_t (40 bytes: mode, attr, size, ctime, atime, mtime, hisize) that ioman's getstat /
   dread and the EE's FILEIO see, with ioman's old mode bits (0x10 file, 0x20 dir, 0x08 link, rwx in 7)
   [guess: ps2sdk iomanX's ioman compatibility conversion] */
void iofs_stat_legacy(const IofsStat *st, u8 out[40]);
/* host time -> the PS2's 8 time bytes (UTC) */
void iofs_time(s64 t, u8 out[8]);
