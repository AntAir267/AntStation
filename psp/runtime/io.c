/* sceIo over host files. Asynchronous calls complete at once; the result waits for the poll. */
#define _GNU_SOURCE
#include "kernel.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char g_disc[512], g_save[512];
#define MAX_FD 64
/* Disc files are ranges of the disc image: base and size in bytes, pos within the file */
static struct { int host; u32 async_done; s64 async_result; int sector, disc; s64 base, size, pos; } fds[MAX_FD];
static char g_iso[600];
static int ready_fd(u32 fd) { return fd < MAX_FD && fds[fd].host > 0; }

void io_init(const char *disc, const char *save, const char *data) {
    snprintf(g_disc, sizeof g_disc, "%s", disc);
    snprintf(g_save, sizeof g_save, "%s", save);
    mkdir(g_save, 0755);
    /* umd0: is the whole disc, addressed in 2048-byte sectors: the game reads its big archive so */
    char dir[600];
    snprintf(dir, sizeof dir, "%s/disc", data);
    /* set-up keeps the player's image as game.iso (psp/tools/install.py); without one, the first .iso by name: a folder's own
       order differs from PC to PC, and another game's image may be in there */
    char best[256] = "";
    DIR *d = opendir(dir);
    g_iso[0] = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t n = strlen(e->d_name);
            if (n <= 4 || strcasecmp(e->d_name + n - 4, ".iso")) continue;
            if (strcmp(e->d_name, "game.iso") && best[0] && strcmp(e->d_name, best) >= 0) continue;
            snprintf(best, sizeof best, "%s", e->d_name);
            if (!strcmp(best, "game.iso")) break;
        }
        closedir(d);
        if (best[0]) snprintf(g_iso, sizeof g_iso, "%s/%s", dir, best);
    }
    if (!g_iso[0]) LOG("no disc image in %s", dir);
}
/* Device names are case-blind on a PSP: Rock Band Unplugged opens "DISC0:/..." [verified: rbu run r9] */
static const char *dev_lower(const char *p) {
    static char buf[4][1024]; static int k;
    char *o = buf[k = (k + 1) & 3];
    snprintf(o, 1024, "%s", p);
    char *colon = strchr(o, ':');
    if (colon) for (char *q = o; q < colon; q++) if (*q >= 'A' && *q <= 'Z') *q += 32;
    return o;
}
static int iso_find(const char *p, u32 *lba, u32 *bytes);
static int iso_found_dir;   /* the last iso_find match is a directory (the root for an empty name) */
/* The game's archives, as it names them when it stats them: the runtime never needs to know their names. An open handle on the
   disc image, with where the i-th one sits in it, for the runtime's own reads of game data (the MCLR port: MC3 glow reads its archive). */
static char g_archives[4][128]; static int g_narchives;
int io_archive(int i, s64 *base, s64 *size) {
    u32 lba, bytes;
    if (i >= g_narchives || !iso_find(g_archives[i], &lba, &bytes)) return -1;
    *base = (s64)lba * 2048; *size = bytes;
    return open(g_iso, O_RDONLY);
}
static void note_archive(const char *p) {
    size_t n = strlen(p);
    if (n < 4 || strcasecmp(p + n - 4, ".dat") || g_narchives >= 4 || n >= sizeof g_archives[0]) return;
    for (int i = 0; i < g_narchives; i++) if (!strcmp(g_archives[i], p)) return;
    strcpy(g_archives[g_narchives++], p);
}
/* disc0:/..., umd0:/..., ms0:/..., fatms0:/... */
static int host_path(const char *p, char *out, size_t n) {
    p = dev_lower(p);
    const char *colon = strchr(p, ':');
    if (!colon) { snprintf(out, n, "%s/%s", g_disc, p); return 0; }
    const char *rest = colon + 1;
    while (*rest == '/') rest++;
    if (!strncmp(p, "disc", 4) || !strncmp(p, "umd", 3)) {
        snprintf(out, n, "%s/%s", g_disc, rest);
        for (char *q = out + strlen(g_disc); *q; q++) if (*q == '\\') *q = '/';
        return 0;
    }
    if (!strncmp(p, "ms", 2) || !strncmp(p, "fatms", 5)) { snprintf(out, n, "%s/%s", g_save, rest); return 1; }
    return -1;
}
static void mkparents(char *path) {
    for (char *q = path + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(path, 0755); *q = '/'; }
}
static int do_open(const char *p, u32 flags) {
    p = dev_lower(p);
    char path[1024];
    TRACE("open %s flags=%#x", p, flags);
    if ((!strncmp(p, "disc0:/", 7) || !strncmp(p, "umd0:/", 6)) && (flags & 3) == 1) {
        u32 lba, bytes;
        /* "disc0:/sce_lbn0x94500_size0x1b800": a raw run of sectors, how Rock Band Unplugged reads data its FAT points at [verified: rbu run r10] */
        const char *raw = strstr(p, "sce_lbn");
        unsigned rl, rs;
        if (raw && sscanf(raw, "sce_lbn%x_size%x", &rl, &rs) == 2) { lba = rl; bytes = rs; }
        else if (!iso_find(p, &lba, &bytes) || iso_found_dir) return (int)ERR_NOENT;
        int h = open(g_iso, O_RDONLY);
        if (h < 0) return (int)ERR_NOENT;
        for (int i = 3; i < MAX_FD; i++) if (!fds[i].host) {
            fds[i].host = h; fds[i].async_done = 0; fds[i].sector = 0; fds[i].disc = 1;
            fds[i].base = (s64)lba * 2048; fds[i].size = bytes; fds[i].pos = 0;
            return i;
        }
        close(h);
        return (int)0x80010018;
    }
    if (!strcmp(p, "umd0:") || !strcmp(p, "umd:") || !strcmp(p, "umd1:") || !strcmp(p, "disc0:")) {
        int h = open(g_iso, O_RDONLY);
        if (h < 0) { LOG("can't open the disc image %s", g_iso); return (int)ERR_NOENT; }
        for (int i = 3; i < MAX_FD; i++) if (!fds[i].host) { fds[i].host = h; fds[i].async_done = 0; fds[i].sector = 1; fds[i].disc = 0; return i; }
    }
    int kind = host_path(p, path, sizeof path);
    if (kind < 0) return (int)0x80010013;
    int o = 0;
    switch (flags & 3) { case 1: o = O_RDONLY; break; case 2: o = O_WRONLY; break; default: o = O_RDWR; }
    if (flags & 0x100) o |= O_APPEND;
    if (flags & 0x200) o |= O_CREAT;
    if (flags & 0x400) o |= O_TRUNC;
    if (kind == 0) o = O_RDONLY; else if (flags & 0x200) mkparents(path);
    int h = open(path, o, 0644);
    if (h < 0) return (int)ERR_NOENT;
    /* a host directory opens fine read-only on Linux, but is no file to the game [guess: a PSP's own error for
       opening a directory isn't checked; ENOENT, as for the empty name] */
    struct stat hs;
    if (fstat(h, &hs) || S_ISDIR(hs.st_mode)) { close(h); return (int)ERR_NOENT; }
    for (int i = 3; i < MAX_FD; i++) if (!fds[i].host) { fds[i].host = h; fds[i].async_done = 0; fds[i].sector = 0; fds[i].disc = 0; return i; }
    close(h);
    return (int)0x80010018;
}
static void open_failed(const char *p, int r) {
    static int n;
    if (n < 40) { n++; LOG("open %s failed: %#x", p, (u32)r); }
}
/* A path the call can't use, checked before any host access: NULL is EINVAL, "" is ENOENT. An empty name would
   otherwise become the disc's or memory stick's root, and a host open of a directory succeeds as a file
   (from psprecomp 349663a's checks; our own code). 0 = usable. */
#define ERR_INVAL 0x80010016u
static u32 bad_path(u32 p) { return !p ? ERR_INVAL : !*(char *)HP(p) ? ERR_NOENT : 0; }
void hle_sceIoOpen(CPU *c) {
    u32 bad = bad_path(A0);
    if (bad) { open_failed("(null or empty)", (int)bad); V0 = bad; return; }
    int r = do_open(HP(A0), A1); if (r < 0) open_failed(HP(A0), r); V0 = r;
}
void hle_sceIoOpenAsync(CPU *c) {
    u32 bad = bad_path(A0);
    int r = bad ? (int)bad : do_open(HP(A0), A1);
    if (r < 0) open_failed(bad ? "(null or empty)" : HP(A0), r);
    if (r >= 0) { fds[r].async_done = 1; fds[r].async_result = r; }
    else { /* the error comes from a fresh descriptor the game polls */
        for (int i = 3; i < MAX_FD; i++) if (!fds[i].host) { fds[i].host = open("/dev/null", O_RDONLY); fds[i].async_done = 1; fds[i].async_result = r; r = i; break; }
    }
    V0 = r;
}
void hle_sceIoClose(CPU *c) {
    if (!ready_fd(A0)) { if (A0 > 2) V0 = 0x80020323; else V0 = 0; return; }
    close(fds[A0].host); fds[A0].host = 0; V0 = 0;
}
void hle_sceIoCloseAsync(CPU *c) {
    if (!ready_fd(A0)) { V0 = 0x80020323; return; }
    fds[A0].async_done = 2; fds[A0].async_result = 0; V0 = 0;
}
static s64 fd_read(u32 fd, u32 addr, u32 size) {
    if (!size) return 0;
    if (fds[fd].disc) {
        s64 left = fds[fd].size - fds[fd].pos;
        if (left <= 0) return 0;
        if (size > left) size = (u32)left;
        ssize_t n = pread(fds[fd].host, HP(addr), size, fds[fd].base + fds[fd].pos);
        if (n < 0) return 0;
        fds[fd].pos += n;
        return n;
    }
    if (fds[fd].sector) {
        ssize_t n = read(fds[fd].host, HP(addr), (size_t)size * 2048);
        return n < 0 ? 0 : n / 2048;
    }
    ssize_t n = read(fds[fd].host, HP(addr), size);
    return n < 0 ? 0 : n;
}
void hle_sceIoRead(CPU *c) {
    if (!ready_fd(A0)) { V0 = 0x80020323; return; }
    TRACE("read fd=%d %#x size=%#x", A0, A1, A2);
    V0 = (u32)fd_read(A0, A1, A2);
}
void hle_sceIoReadAsync(CPU *c) {
    if (!ready_fd(A0)) { V0 = 0x80020323; return; }
    fds[A0].async_result = fd_read(A0, A1, A2); fds[A0].async_done = 1; V0 = 0;
    TRACE("readasync fd=%d %#x size=%#x -> %lld t=%llu", A0, A1, A2, (long long)fds[A0].async_result, (unsigned long long)k_now());
}
void hle_sceIoWrite(CPU *c) {
    if (A0 == 1 || A0 == 2) { if (g_trace) fwrite(HP(A1), 1, A2, stderr); V0 = A2; return; }
    if (!ready_fd(A0)) { V0 = 0x80020323; return; }
    ssize_t n = write(fds[A0].host, HP(A1), A2);
    V0 = n < 0 ? 0 : (u32)n;
}
/* sceIoLseek(fd, u64 offset, whence): the offset takes a6 pair r6:r7, whence r8 */
static s64 do_seek(u32 fd, s64 off, int whence) {
    if (fds[fd].disc) {
        s64 np = whence == 1 ? fds[fd].pos + off : whence == 2 ? fds[fd].size + off : off;
        if (np < 0) np = 0;
        return fds[fd].pos = np;
    }
    int sec = fds[fd].sector;
    s64 r = lseek(fds[fd].host, sec ? off * 2048 : off, whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : SEEK_SET);
    return sec ? r / 2048 : r;
}
void hle_sceIoLseek(CPU *c) {
    if (!ready_fd(A0)) { V0 = 0x80020323; V1 = 0xffffffff; return; }
    s64 r = do_seek(A0, (s64)((u64)A2 | (u64)A3 << 32), A4);
    TRACE("seek fd=%d off=%#x whence=%d -> %lld", A0, A2, A4, (long long)r);
    V0 = (u32)r; V1 = (u32)(r >> 32);
}
void hle_sceIoLseekAsync(CPU *c) {
    if (!ready_fd(A0)) { V0 = 0x80020323; return; }
    fds[A0].async_result = do_seek(A0, (s64)((u64)A2 | (u64)A3 << 32), A4); fds[A0].async_done = 1; V0 = 0;
    TRACE("seekasync fd=%d off=%#x whence=%d -> %lld", A0, A2, A4, (long long)fds[A0].async_result);
}
static void async_finish(CPU *c) {
    int fd = A0;
    TRACE("asyncwait fd=%d done=%d res=%lld ra=%#x", fd, fd < MAX_FD ? fds[fd].async_done : -1, fd < MAX_FD ? (long long)fds[fd].async_result : -1, c->r[31]);
    if (!ready_fd(fd) || !fds[fd].async_done) { V0 = 0x80020329; return; }
    u32 out = A1;
    s64 r = fds[fd].async_result;
    if (out) { WR32(out, (u32)r); WR32(out + 4, (u32)(r >> 32)); }
    if (fds[fd].async_done == 2 || (r < 0 && r >= -2147483648LL)) { close(fds[fd].host); fds[fd].host = 0; }
    else fds[fd].async_done = 0;
    V0 = 0;
}
void hle_sceIoPollAsync(CPU *c) { async_finish(c); }
void hle_sceIoWaitAsyncCB(CPU *c) { async_finish(c); }
void hle_sceIoRename(CPU *c) {
    char a[1024], b[1024];
    if (host_path(HP(A0), a, sizeof a) != 1 || host_path(HP(A1), b, sizeof b) != 1) { V0 = 0x80010013; return; }
    V0 = rename(a, b) ? ERR_NOENT : 0;
}
/* A disc file's first sector, from the image's ISO 9660 directories: the game reads its archives
   through umd0: and learns where they start from sceIoGetstat's st_private[0] */
static int iso_find(const char *p, u32 *out_lba, u32 *out_size) {
    const char *colon = strchr(p, ':');
    if (!colon) return 0;
    const char *rest = colon + 1;
    int h = open(g_iso, O_RDONLY);
    if (h < 0) return 0;
    u8 buf[2048];
    u32 lba = 0, size = 0;
    iso_found_dir = 1;
    if (pread(h, buf, 2048, 16 * 2048) == 2048) { memcpy(&lba, buf + 156 + 2, 4); memcpy(&size, buf + 156 + 10, 4); }
    while (*rest && lba) {
        while (*rest == '/') rest++;
        const char *e = strchr(rest, '/');
        size_t n = e ? (size_t)(e - rest) : strlen(rest);
        if (!n) break;
        u32 found = 0, fsize = 0;
        for (u32 off = 0; off < size && !found; off += 2048) {
            if (pread(h, buf, 2048, (off_t)lba * 2048 + off) != 2048) break;
            for (u32 i = 0; i < 2048 && buf[i]; i += buf[i]) {
                if (buf[i + 32] == n && !strncasecmp((char *)buf + i + 33, rest, n)) {
                    memcpy(&found, buf + i + 2, 4); memcpy(&fsize, buf + i + 10, 4);
                    iso_found_dir = buf[i + 25] & 2;   /* ISO 9660 file flags: bit 1 = directory */
                    break;
                }
            }
        }
        lba = found; size = fsize;
        rest += n;
    }
    close(h);
    if (!lba) return 0;
    *out_lba = lba; *out_size = size;
    return 1;
}
static void fill_stat(u8 *o, const struct stat *st);
void hle_sceIoGetstat(CPU *c) {
    if (!A0 || !A1) { V0 = ERR_INVAL; return; }   /* before any write */
    if (!*(char *)HP(A0)) { V0 = ERR_NOENT; return; }
    note_archive(HP(A0));
    char path[1024];
    const char *g = dev_lower(HP(A0));
    TRACE("getstat %s", g);
    u8 *o = HP(A1);
    if (!strncmp(g, "disc", 4) || !strncmp(g, "umd", 3)) {
        u32 lba, bytes;
        if (!iso_find(g, &lba, &bytes)) { V0 = ERR_NOENT; return; }
        memset(o, 0, 88);
        u32 mode = 0x21ff, attr = 0x20; u64 size = bytes;
        memcpy(o, &mode, 4); memcpy(o + 4, &attr, 4); memcpy(o + 8, &size, 8); memcpy(o + 64, &lba, 4);
        V0 = 0;
        return;
    }
    if (host_path(g, path, sizeof path) < 0) { V0 = 0x80010013; return; }
    struct stat st;
    /* host errors as the PSP's (psprecomp 679fdc0's mapping): missing = ENOENT, no permission = EACCES, else EIO */
    if (stat(path, &st)) { V0 = errno == ENOENT || errno == ENOTDIR ? ERR_NOENT : errno == EACCES ? 0x8001000du : 0x80010005u; return; }
    fill_stat(o, &st);
    V0 = 0;
}
void hle_sceIoDevctl(CPU *c) {
    const char *dev = HP(A0);
    u32 cmd = A1, in = A2, out = A4;
    TRACE("devctl %s %#x", dev, cmd);
    V0 = 0;
    if (g_trace && A3) { LOG("  in: %08x %08x outlen %d", RD32(in), A3 > 4 ? RD32(in + 4) : 0, A5); }
    if (cmd == 0x02425818) {      /* memory stick free space */
        u32 p = RD32(in);
        WR32(p, 0x10000); WR32(p + 4, 0x8000); WR32(p + 8, 32768); WR32(p + 12, 512); WR32(p + 16, 64);
    } else if (cmd == 0x02025801 || cmd == 0x02025806 || cmd == 0x02425823) { /* inserted, ready */
        WR32(out, 1);
    } else if (cmd == 0x02415821) {  /* register the memory stick callback: the system says "inserted" (1) at once, as on a PSP */
        extern void k_notify(u32 uid, u32 arg);
        if (in) k_notify(RD32(in), 1);
    } else if (cmd == 0x02415822 || cmd == 0x02415823) { /* unregister */
    } else if (cmd == 0x01f100a4 || cmd == 0x01f20002 || cmd == 0x01f20003) { /* umd media cache */
    }
}

/* ---- added for Rock Band Unplugged (the RBU port): directories, removal, ioctl, plain WaitAsync */
void hle_sceIoWaitAsync(CPU *c) { async_finish(c); }
/* ScePspDateTime at o: year, month, day, hour, minute, second (u16 each), microsecond (u32); the host's time in UTC
   (as psprecomp 679fdc0's stat_date; our own code). Left zero if the time doesn't convert. */
static void stat_date(u8 *o, time_t t) {
    struct tm d;
    if (!gmtime_r(&t, &d)) return;
    u16 v[6] = { (u16)(d.tm_year + 1900), (u16)(d.tm_mon + 1), (u16)d.tm_mday, (u16)d.tm_hour, (u16)d.tm_min, (u16)d.tm_sec };
    memcpy(o, v, 12);
}
/* SceIoStat (88 bytes): mode, attr, size (u64), ctime, atime, mtime (ScePspDateTime), private[6]. ctime is the host's
   status change time (Linux keeps no creation time in struct stat). */
static void fill_stat(u8 *o, const struct stat *st) {
    memset(o, 0, 88);
    u32 mode = S_ISDIR(st->st_mode) ? 0x11ff : 0x21ff, attr = S_ISDIR(st->st_mode) ? 0x10 : 0x20;
    u64 size = st->st_size;
    memcpy(o, &mode, 4); memcpy(o + 4, &attr, 4); memcpy(o + 8, &size, 8);
    stat_date(o + 16, st->st_ctime); stat_date(o + 32, st->st_atime); stat_date(o + 48, st->st_mtime);
}
#define MAX_DIR 16
static struct { DIR *d; char path[1024]; int disc; } dirs[MAX_DIR];
void hle_sceIoDopen(CPU *c) {
    char path[1024];
    { u32 bad = bad_path(A0); if (bad) { V0 = bad; return; } }
    int kind = host_path(HP(A0), path, sizeof path);
    if (kind < 0) { V0 = 0x80010013; return; }
    for (int i = 0; i < MAX_DIR; i++) if (!dirs[i].d) {
        dirs[i].d = opendir(path);
        dirs[i].disc = kind != 1;
        if (!dirs[i].d) { V0 = ERR_NOENT; return; }
        snprintf(dirs[i].path, sizeof dirs[i].path, "%s", path);
        V0 = 0x100 + i;
        return;
    }
    V0 = 0x80010018;
}
/* SceIoDirent: SceIoStat (88 bytes), d_name[256], d_private, dummy */
void hle_sceIoDread(CPU *c) {
    u32 i = A0 - 0x100;
    if (i >= MAX_DIR || !dirs[i].d) { V0 = 0x80020323; return; }
    struct dirent *e;
    /* A UMD listing has no "." or "..": Burnout Legends walks disc0:/ recursively into every directory entry
       without checking for them [verified by its port: disassembly at 0x08a43710], so the host's would send it
       down disc0:/./././ until no handle is left. The memory stick keeps the host's listing. */
    do e = readdir(dirs[i].d);
    while (e && dirs[i].disc && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")));
    if (!e) { V0 = 0; return; }
    char full[1400]; struct stat st;
    snprintf(full, sizeof full, "%s/%s", dirs[i].path, e->d_name);
    if (stat(full, &st)) memset(&st, 0, sizeof st);
    u8 *o = HP(A1);
    fill_stat(o, &st);
    memset(o + 88, 0, 256);
    snprintf((char *)o + 88, 256, "%s", e->d_name);
    V0 = 1;
}
void hle_sceIoDclose(CPU *c) {
    u32 i = A0 - 0x100;
    if (i >= MAX_DIR || !dirs[i].d) { V0 = 0x80020323; return; }
    closedir(dirs[i].d); dirs[i].d = NULL; V0 = 0;
}
void hle_sceIoMkdir(CPU *c) {
    char path[1024];
    if (host_path(HP(A0), path, sizeof path) != 1) { V0 = 0x80010013; return; }
    mkparents(path);
    V0 = mkdir(path, 0755) && errno != EEXIST ? 0x80010011 : 0;
}
void hle_sceIoRmdir(CPU *c) {
    char path[1024];
    if (host_path(HP(A0), path, sizeof path) != 1) { V0 = 0x80010013; return; }
    V0 = rmdir(path) ? ERR_NOENT : 0;
}
void hle_sceIoRemove(CPU *c) {
    char path[1024];
    if (host_path(HP(A0), path, sizeof path) != 1) { V0 = 0x80010013; return; }
    V0 = unlink(path) ? ERR_NOENT : 0;
}
/* The UMD file ioctls (as PPSSPP's sceIo answers them): start sector, position, size, seek */
void hle_sceIoIoctl(CPU *c) {
    u32 fd = A0, cmd = A1, in = A2, out = A4;
    V0 = 0;
    if (ready_fd(fd) && fds[fd].disc) {
        switch (cmd) {
        case 0x01020001: case 0x01020006: if (out) WR32(out, (u32)(fds[fd].base / 2048)); return;   /* start sector */
        case 0x01020004: if (out) WR32(out, (u32)fds[fd].pos); return;                              /* position */
        case 0x01020007: if (out) { WR32(out, (u32)fds[fd].size); WR32(out + 4, (u32)(fds[fd].size >> 32)); } return;
        case 0x01010005: if (in) { fds[fd].pos = RD32(in); } return;                                 /* seek */
        case 0x01f30003: return;                                                                     /* read-ahead hint */
        }
    }
    static int n;
    if (n++ < 20) LOG("sceIoIoctl fd=%d cmd=%#x in=%#x/%d out=%#x/%d (answered 0)", fd, cmd, in, A3, out, A5);
}
