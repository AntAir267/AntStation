/* hddfs (python2/runtime/hddfs.c) and iofs (runtime/iofs.c) on a synthetic tree this test writes itself: three
   partitions in a fake "unpacked HDD" folder, a fake "plain" folder with one file that wins over the HDD's, and an
   empty save folder. Checks partitions, mounts, names in any case, precedence, stat, directory order, lseek,
   writes allowed and refused (the source folders compared byte for byte before and after), copy-on-write,
   removes and renames over the read-only roots, _tmp creation, devctl; then the same files through the EE's
   FILEIO (SIF RPC 0x80000001 through sif.c, a real bind and call) and through the IOP's ioman HLE (a hand-made
   IRX importing ioman), sharing one fd table; cdrom0: on a small fake disc through ioman as before.
   No game files. Build and run: make -f python2/tests/python2.mk check. Prints "hddfs test: N checks, 0 failed". */
#define _GNU_SOURCE
#include <stdarg.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "iopcore.h"
#include "iofs.h"
#include "p2.h"
#include "mem.h"

/* ------------------------------------------------------------------------------- what the runtime needs */
int g_log_level = 1;
int g_vclock = 1;
const Ps2Game g_game = { .name = "hddfs_test" };
static u64 now_us;
u64 k_now_us(void) { return now_us; }
void k_dmac_raise(int ch) { (void)ch; }
void rpc_pad(u32 f, const u8 *i, u32 is, u8 *o, u32 *os, u32 r) { (void)f; (void)i; (void)is; (void)o; (void)os; (void)r; }
void rpc_mc(u32 f, const u8 *i, u32 is, u8 *o, u32 *os, u32 r) { (void)f; (void)i; (void)is; (void)o; (void)os; (void)r; }
static FILE *log_file;
void log_line(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(log_file ? log_file : stderr, fmt, ap); fputc('\n', log_file ? log_file : stderr);
    va_end(ap);
}
_Noreturn void fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap); exit(1);
}

static int checks, failed;
static void check(int ok, const char *what, s64 got, s64 want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %lld / %#llx, want %lld / %#llx)\n", what, (long long)got, (unsigned long long)got, (long long)want, (unsigned long long)want); }
}
#define EQ(got, want, what) do { s64 g_ = (s64)(got), w_ = (s64)(want); check(g_ == w_, what, g_, w_); } while (0)

/* ------------------------------------------------------------------------------- the synthetic tree */
static char top[1024], hdd[1100], plain[1100], save[1100];
static u8 pattern(u32 i) { return (u8)(i * 7u + (i >> 8) * 3u + 1u); }
static void put(const char *root, const char *rel, const void *data, size_t n) {
    char p[2048];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    for (char *s = p + strlen(root) + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    FILE *f = fopen(p, "wb");
    if (!f) { printf("can't write %s\n", p); exit(2); }
    fwrite(data, 1, n, f);
    fclose(f);
}
static void puts_(const char *root, const char *rel, const char *s) { put(root, rel, s, strlen(s)); }
static u8 big[5000];
static void make_tree(void) {
    char cmd[2200];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", top);
    if (system(cmd) != 0) { printf("can't clear %s\n", top); exit(2); }
    mkdir(top, 0755); mkdir(hdd, 0755); mkdir(plain, 0755); mkdir(save, 0755);
    for (u32 i = 0; i < sizeof big; i++) big[i] = pattern(i);
    puts_(hdd, "PP.KNAC_00001/ENTRY.TBL", "ENC-ENTRY");
    put(hdd, "PP.KNAC_00001/Data/Sub/file.bin", big, sizeof big);
    puts_(hdd, "PP.KNAC_00001/Data/b.txt", "b");
    puts_(hdd, "PP.KNAC_00001/Data/A.txt", "a");
    puts_(hdd, "PP.KNAC_00001.00672.D44-JA/game.rc", "ENC-GAME-RC-XXXXXXXX");
    puts_(hdd, "PP.KNAC_00001.00672.D44-JA/app.bin", "ENC-APP");
    puts_(hdd, "__common/MC01/nvram/sys.xml", "<sys/>");
    puts_(hdd, "__common/MC01/raw/gamedata.xml", "<save>1</save>");
    puts_(hdd, "__common/readme.txt", "not writable");
    puts_(plain, "PP.KNAC_00001.00672.D44-JA/game.rc", "#!RC plain");
}
/* a byte-for-byte fingerprint of a folder (paths, sizes, contents) */
static u64 fingerprint(const char *dir) {
    u64 h = 1469598103934665603ull;
    struct dirent **e;
    const int n = scandir(dir, &e, NULL, alphasort);
    for (int i = 0; i < n; i++) {
        if (e[i]->d_name[0] != '.') {
            char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, e[i]->d_name);
            for (const char *s = e[i]->d_name; *s; s++) h = (h ^ (u8)*s) * 1099511628211ull;
            struct stat st;
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) h = (h ^ fingerprint(p)) * 1099511628211ull;
            else { FILE *f = fopen(p, "rb"); int ch; while (f && (ch = fgetc(f)) != EOF) h = (h ^ (u8)ch) * 1099511628211ull; if (f) fclose(f); }
        }
        free(e[i]);
    }
    if (n >= 0) free(e);
    return h;
}
static int host_exists(const char *root, const char *rel) { char p[2048]; struct stat st; snprintf(p, sizeof p, "%s/%s", root, rel); return stat(p, &st) == 0; }

static int read_all(const char *path, char *out, int max) {
    const int fd = iofs_open(path, IOFS_O_RDONLY, 0);
    if (fd < 0) return fd;
    const int n = iofs_read(fd, out, (u32)max - 1);
    iofs_close(fd);
    if (n >= 0) out[n] = 0;
    return n;
}

/* ------------------------------------------------------------------------------- hddfs through iofs */
static void test_partitions(void) {
    const int d = iofs_dopen("hdd0:");
    check(d >= 3, "hdd0: dopen", d, 3);
    IofsDirent e;
    const char *want[] = { "__common", "PP.KNAC_00001", "PP.KNAC_00001.00672.D44-JA" };
    for (int i = 0; i < 3; i++) {
        EQ(iofs_dread(d, &e), 1, "hdd0: dread gives a partition");
        check(!strcmp(e.name, want[i]), want[i], i, i);
        EQ(e.st.mode, 0x0100, "a partition's mode is the PFS type");
    }
    EQ(iofs_dread(d, &e), 0, "hdd0: three partitions, then the end");
    EQ(iofs_close(d), 0, "hdd0: dclose");
    IofsStat st;
    EQ(iofs_getstat("hdd0:PC.KNAC_00001.00672.D44-JA", &st), 0, "hdd0: getstat of a PC. name finds the PP. folder");
    EQ(iofs_getstat("hdd0:pp.knac_00001", &st), 0, "hdd0: partition names in any case");
    EQ(iofs_getstat("hdd0:PP.NOPE", &st), IOFS_ENOENT, "hdd0: a missing partition");
    EQ(iofs_open("hdd0:PP.NOPE,,,128M,PFS", IOFS_O_RDWR | IOFS_O_CREAT, 0), IOFS_ENOENT, "hdd0: no new game partitions");
    const int p = iofs_open("hdd0:PP.KNAC_00001,,,128M,PFS", IOFS_O_RDWR | IOFS_O_CREAT, 0);
    check(p >= 3, "hdd0: a create string on an existing partition opens it", p, 3);
    iofs_close(p);
    EQ(iofs_devctl("hdd0:", 0x4802, NULL, 0, NULL, 0), 78140160, "hdd0: devctl total sectors: 40 GB");
    u32 free_ = 0;
    EQ(iofs_devctl("hdd0:", 0x480A, NULL, 0, &free_, 4), 0, "hdd0: devctl free sectors");
    EQ(free_, 78140160u / 2, "hdd0: half the disk free");
    EQ(iofs_devctl("hdd0:", 0x4807, NULL, 0, NULL, 0), 0, "hdd0: status fine");
}

static void test_mounts_and_reads(void) {
    EQ(iofs_mount("pfs0:", "hdd0:PC.KNAC_00001.00672.D44-JA,,,128M,PFS", 0), 0, "mount pfs0: on the PC. name");
    EQ(iofs_mount("pfs0:", "hdd0:PP.KNAC_00001", 0), IOFS_EBUSY, "pfs0: is busy");
    EQ(iofs_mount("pfs1:", "hdd0:PP.KNAC_00001", 0), 0, "mount pfs1:");
    EQ(iofs_mount("pfs3:", "hdd0:PP.NOPE", 0), IOFS_ENOENT, "mount on a missing partition");
    EQ(iofs_open("pfs5:/x", IOFS_O_RDONLY, 0), IOFS_ENODEV, "pfs5: not mounted");
    char buf[256];
    EQ(read_all("pfs0:/GAME.RC", buf, sizeof buf), 10, "the plain folder's game.rc wins, found in any case");
    check(!strcmp(buf, "#!RC plain"), "the plain file's bytes", buf[0], '#');
    EQ(read_all("pfs0:app.bin", buf, sizeof buf), 7, "a file only the HDD has, no leading slash");
    IofsStat st;
    EQ(iofs_getstat("pfs0:/game.rc", &st), 0, "getstat");
    EQ(st.size, 10, "getstat size is the plain file's");
    EQ(st.mode & 0xF000, IOFS_S_IFREG, "getstat: a file");
    EQ(iofs_getstat("pfs1:/data/SUB", &st), 0, "getstat of a folder");
    EQ(st.mode & 0xF000, IOFS_S_IFDIR, "getstat: a folder");
    EQ(iofs_getstat("pfs1:/data/sub/file.bin", &st), 0, "getstat any case");
    EQ(st.size, 5000, "stat size 5000");

    const int fd = iofs_open("pfs1:\\DATA\\Sub\\FILE.BIN", IOFS_O_RDONLY, 0);
    check(fd >= 3, "open with backslashes", fd, 3);
    EQ(iofs_lseek(fd, 0, 2), 5000, "lseek to the end");
    EQ(iofs_lseek(fd, 1000, 0), 1000, "lseek set");
    u8 b[200];
    EQ(iofs_read(fd, b, 100), 100, "read 100");
    int same = 1; for (u32 i = 0; i < 100; i++) same &= b[i] == pattern(1000 + i);
    check(same, "read 100 bytes from 1000 match", b[0], pattern(1000));
    EQ(iofs_lseek(fd, -50, 1), 1050, "lseek back from the current position");
    EQ(iofs_lseek(fd, -2000, 1), IOFS_EINVAL, "lseek before the start");
    EQ(iofs_lseek(fd, -10, 2), 4990, "lseek from the end");
    EQ(iofs_read(fd, b, 200), 10, "a read at the end is cut");
    EQ(iofs_read(fd, b, 200), 0, "then nothing");
    EQ(iofs_write(fd, "x", 1), IOFS_EBADF, "a read-only fd takes no writes");
    EQ(iofs_close(fd), 0, "close");
    EQ(iofs_close(fd), IOFS_EBADF, "close twice");
    EQ(iofs_open("pfs1:/Data", IOFS_O_RDONLY, 0), IOFS_EISDIR, "open of a folder");
    EQ(iofs_open("pfs1:/nope.bin", IOFS_O_RDONLY, 0), IOFS_ENOENT, "open of a missing file");

    const int d = iofs_dopen("pfs1:/data");
    IofsDirent e;
    const char *want[] = { ".", "..", "A.txt", "b.txt", "Sub" };
    for (int i = 0; i < 5; i++) { EQ(iofs_dread(d, &e), 1, "dread"); check(!strcmp(e.name, want[i]), want[i], i, i); }
    EQ(iofs_dread(d, &e), 0, "dread: ., .., then names in any-case order");
    iofs_close(d);
    EQ(iofs_dopen("pfs1:/Data/A.txt"), IOFS_ENOTDIR, "dopen of a file");
}

static void test_writes(u64 hdd_print, u64 plain_print) {
    EQ(iofs_open("pfs1:/ENTRY.TBL", IOFS_O_RDWR, 0), IOFS_EACCES, "a game file can't be opened for writing");
    EQ(iofs_open("pfs1:/new.txt", IOFS_O_WRONLY | IOFS_O_CREAT, 0), IOFS_EACCES, "no new files in a game partition");
    EQ(iofs_mkdir("pfs1:/newdir", 0777), IOFS_EACCES, "no folders in a game partition");
    EQ(iofs_remove("pfs1:/ENTRY.TBL"), IOFS_EACCES, "no removes in a game partition");
    EQ(iofs_rename("pfs1:/ENTRY.TBL", "pfs1:/x"), IOFS_EACCES, "no renames in a game partition");
    EQ(iofs_mount("pfs2:", "hdd0:__common", 0), 0, "mount __common");
    EQ(iofs_open("pfs2:/readme.txt", IOFS_O_RDWR, 0), IOFS_EACCES, "__common's own files aren't writable");
    EQ(iofs_open("pfs2:/MC01/other.txt", IOFS_O_WRONLY | IOFS_O_CREAT, 0), IOFS_EACCES, "only nvram/ and raw/ below <mcode>");

    /* copy-on-write: append to the HDD's nvram file */
    int fd = iofs_open("pfs2:/mc01/NVRAM/sys.xml", IOFS_O_RDWR, 0);
    check(fd >= 3, "nvram file opens for writing", fd, 3);
    EQ(iofs_lseek(fd, 0, 2), 6, "the copy has the original's size");
    EQ(iofs_write(fd, "XYZ", 3), 3, "write 3 bytes");
    iofs_close(fd);
    char buf[256];
    EQ(read_all("pfs2:/MC01/nvram/sys.xml", buf, sizeof buf), 9, "read back: original + 3");
    check(!strcmp(buf, "<sys/>XYZ"), "read back bytes", buf[6], 'X');
    check(host_exists(save, "__common/MC01/nvram/sys.xml"), "the copy is in the save folder, in the HDD's spelling", 0, 1);

    /* a new file in a folder spelt differently */
    fd = iofs_open("pfs2:/mc01/RAW/new.bin", IOFS_O_WRONLY | IOFS_O_CREAT | IOFS_O_TRUNC, 0);
    check(fd >= 3, "a new file in raw/", fd, 3);
    EQ(iofs_write(fd, "0123456789", 10), 10, "write 10");
    iofs_close(fd);
    check(host_exists(save, "__common/MC01/raw/new.bin"), "the new file follows the HDD's folder names", 0, 1);
    EQ(read_all("pfs2:/MC01/raw/NEW.BIN", buf, sizeof buf), 10, "read back the new file");
    fd = iofs_open("pfs2:/MC01/raw/new.bin", IOFS_O_WRONLY | IOFS_O_APPEND, 0);
    EQ(iofs_write(fd, "ab", 2), 2, "append");
    iofs_close(fd);
    EQ(read_all("pfs2:/MC01/raw/new.bin", buf, sizeof buf), 12, "append went to the end");
    EQ(iofs_open("pfs2:/MC01/raw/new.bin", IOFS_O_WRONLY | IOFS_O_CREAT | IOFS_O_EXCL, 0), IOFS_EEXIST, "O_EXCL on an existing file");
    EQ(iofs_open("pfs2:/MC01/raw/nodir/x.bin", IOFS_O_WRONLY | IOFS_O_CREAT, 0), IOFS_ENOENT, "a new file needs its folder");

    /* remove and rename over the read-only roots */
    EQ(iofs_remove("pfs2:/MC01/raw/gamedata.xml"), 0, "remove a file only the HDD has");
    IofsStat st;
    EQ(iofs_getstat("pfs2:/MC01/raw/gamedata.xml", &st), IOFS_ENOENT, "it is gone");
    check(host_exists(hdd, "__common/MC01/raw/gamedata.xml"), "the HDD's file is still there", 0, 1);
    int d = iofs_dopen("pfs2:/MC01/raw");
    IofsDirent e; int listed = 0, n = 0;
    while (iofs_dread(d, &e) > 0) { n++; listed |= !strcasecmp(e.name, "gamedata.xml"); }
    iofs_close(d);
    EQ(listed, 0, "a removed file is not listed");
    EQ(n, 3, "raw/ lists ., .., new.bin");
    fd = iofs_open("pfs2:/MC01/raw/gamedata.xml", IOFS_O_WRONLY | IOFS_O_CREAT | IOFS_O_TRUNC, 0);
    EQ(iofs_write(fd, "<save>2</save>", 14), 14, "write a new save");
    iofs_close(fd);
    EQ(read_all("pfs2:/MC01/raw/gamedata.xml", buf, sizeof buf), 14, "the new save reads back");
    check(!strcmp(buf, "<save>2</save>"), "the new save's bytes", buf[6], '2');
    EQ(iofs_rename("pfs2:/MC01/raw/new.bin", "pfs2:/MC01/raw/renamed.bin"), 0, "rename in raw/");
    EQ(iofs_getstat("pfs2:/MC01/raw/new.bin", &st), IOFS_ENOENT, "the old name is gone");
    EQ(read_all("pfs2:/MC01/raw/renamed.bin", buf, sizeof buf), 12, "the new name reads");
    EQ(iofs_rename("pfs2:/MC01/nvram/sys.xml", "pfs2:/MC01/nvram/sys2.xml"), 0, "rename a copied file the HDD also has");
    EQ(iofs_getstat("pfs2:/MC01/nvram/sys.xml", &st), IOFS_ENOENT, "the HDD's copy is hidden after the rename");
    EQ(read_all("pfs2:/MC01/nvram/sys2.xml", buf, sizeof buf), 9, "the renamed copy keeps the written bytes");
    EQ(iofs_mkdir("pfs2:/MC01/nvram/sub", 0777), 0, "mkdir in nvram/");
    EQ(iofs_mkdir("pfs2:/MC01/nvram/sub", 0777), IOFS_EEXIST, "mkdir twice");
    EQ(iofs_mkdir("pfs2:/MC02", 0777), 0, "mkdir of a new <mcode>");
    EQ(iofs_rmdir("pfs2:/MC01/nvram/sub"), 0, "rmdir");
    EQ(iofs_rmdir("pfs2:/MC01/raw"), IOFS_ENOTEMPTY, "rmdir of a full folder");

    /* _tmp */
    fd = iofs_open("hdd0:_tmp,,,128M,PFS", IOFS_O_RDWR | IOFS_O_CREAT, 0);
    check(fd >= 3, "create _tmp", fd, 3);
    iofs_close(fd);
    check(host_exists(save, "_tmp"), "_tmp is a save folder", 0, 1);
    EQ(iofs_mount("pfs3:", "hdd0:_tmp", 0), 0, "mount _tmp");
    fd = iofs_open("pfs3:/t.dat", IOFS_O_WRONLY | IOFS_O_CREAT, 0);
    EQ(iofs_write(fd, "t", 1), 1, "write in _tmp");
    iofs_close(fd);
    EQ(iofs_umount("pfs3:"), 0, "umount");
    EQ(iofs_umount("pfs3:"), IOFS_ENODEV, "umount twice");
    EQ(iofs_open("pfs3:/t.dat", IOFS_O_RDONLY, 0), IOFS_ENODEV, "an unmounted pfs3:");
    EQ(iofs_devctl("pfs0:", 0x5001, NULL, 0, NULL, 0), 8192, "pfs devctl zone size");

    EQ(fingerprint(hdd) == hdd_print, 1, "the HDD folder is byte for byte unchanged");
    EQ(fingerprint(plain) == plain_print, 1, "the plain folder is byte for byte unchanged");
}

/* a second start (as the next launch): the save copy and the hidden files persist */
static void test_restart(void) {
    hddfs_init(hdd, plain, save);
    EQ(iofs_mount("pfs2:", "hdd0:__common", 0), 0, "mount again after a restart");
    IofsStat st;
    EQ(iofs_getstat("pfs2:/MC01/nvram/sys.xml", &st), IOFS_ENOENT, "hidden files stay hidden");
    EQ(iofs_getstat("pfs2:/MC01/raw/gamedata.xml", &st), 0, "the written save is there");
    EQ(st.size, 14, "the written save's size");
    /* a save folder copied elsewhere: the write time is kept, Linux's creation time can't be */
    char path[4096]; u8 when[8];
    const struct timespec ts[2] = { { 1100000000, 0 }, { 1000000000, 0 } };     /* read later than written */
    snprintf(path, sizeof path, "%s/__common/MC01/raw/gamedata.xml", save);
    EQ(utimensat(AT_FDCWD, path, ts, 0), 0, "set the save's times");
    iofs_time(1000000000, when);
    EQ(iofs_getstat("pfs2:/MC01/raw/gamedata.xml", &st), 0, "getstat of the copied save");
    EQ(memcmp(st.mtime, when, 8), 0, "the write time is kept");
    EQ(memcmp(st.ctime, when, 8), 0, "the creation time is the write time");
    EQ(memcmp(st.atime, when, 8), 0, "the access time is the write time");
    iofs_umount("pfs2:");
}

/* ------------------------------------------------------------------------------- FILEIO through sif.c */
#define EE_LIST 0x00100000u
#define EE_RECV 0x00101000u                 /* SIF receive buffer (the EE's) */
#define EE_ARGS 0x00102000u
#define EE_RBUF 0x00103000u
#define EE_DATA 0x00110003u                 /* an odd address on purpose */
#define IOP_CMDBUF 0x0001f000u
static u8 *ee(u32 a) { return guest_ptr(a); }
static void ee32(u32 a, u32 v) { memcpy(ee(a), &v, 4); }
static u32 ree32(u32 a) { u32 v; memcpy(&v, ee(a), 4); return v; }
static u32 server_addr, server_buff;
/* one SIF command: optional data to IOP `dst`, then the packet to the command buffer */
static void sif_send(const void *data, u32 n, u32 dst, const u8 *pkt, u32 psize) {
    u32 k = 0;
    if (n) { memcpy(ee(EE_ARGS), data, n); ee32(EE_LIST, EE_ARGS); ee32(EE_LIST + 4, dst); ee32(EE_LIST + 8, n); ee32(EE_LIST + 12, 0); k = 1; }
    memcpy(ee(EE_ARGS + 0x800), pkt, psize);
    ee32(EE_LIST + k * 16, EE_ARGS + 0x800); ee32(EE_LIST + k * 16 + 4, IOP_CMDBUF); ee32(EE_LIST + k * 16 + 8, psize); ee32(EE_LIST + k * 16 + 12, 0);
    sif_set_dma(EE_LIST, k + 1);
}
/* the next IOP->EE packet in the receive buffer (cid), then free it */
static u32 sif_take(u8 *body, u32 n) {
    sif_pump();
    u8 *b = ee(EE_RECV);
    if (!b[0]) return 0;
    u32 cid; memcpy(&cid, b + 8, 4);
    if (body) memcpy(body, b + 16, n);
    b[0] = 0;
    return cid;
}
static void fio_bind(void) {
    u8 pkt[64] = { 0 };
    pkt[0] = 16; ee32(EE_ARGS, 0);
    u32 w = 0x80000000u; memcpy(pkt + 8, &w, 4); w = EE_RECV; memcpy(pkt + 16, &w, 4);
    sif_send(NULL, 0, 0, pkt, 32);              /* change saddr: our receive buffer */
    memset(pkt, 0, sizeof pkt); pkt[0] = 0x24;
    w = 0x80000009u; memcpy(pkt + 8, &w, 4); w = 0x80000001u; memcpy(pkt + 0x20, &w, 4);
    sif_send(NULL, 0, 0, pkt, 0x24);
    u32 body[8];
    EQ(sif_take((u8 *)body, 32), 0x80000008u, "FILEIO bind: an RPC end packet");
    EQ(body[4], 0x80000009u, "FILEIO bind: for the bind");
    server_addr = body[5]; server_buff = body[6];
    check(server_addr && server_buff, "FILEIO bind: server and buffer", server_addr, 1);
}
static s32 fio(u32 fno, const void *args, u32 n, u32 rsize) {
    u8 pkt[64] = { 0 };
    pkt[0] = 0x38;
    u32 w = 0x8000000au; memcpy(pkt + 8, &w, 4);
    const u32 f[6] = { fno, n, EE_RBUF, rsize, 0, server_addr };
    memcpy(pkt + 0x20, f, sizeof f);
    memset(ee(EE_RBUF), 0xEE, 16);
    sif_send(args, n, server_buff, pkt, 0x38);
    u32 body[8];
    const u32 cid = sif_take((u8 *)body, 32);
    check(cid == 0x80000008u && body[4] == 0x8000000au, "FILEIO call ends with an RPC end packet", cid, 0x80000008u);
    return (s32)ree32(EE_RBUF);
}
static void test_fileio(void) {
    fio_bind();
    struct { u32 mode; char name[256]; } op = { IOFS_O_RDONLY, "pfs1:/Data/Sub/file.bin" };
    EQ(iofs_mount("pfs1:", "hdd0:PP.KNAC_00001", 0), 0, "mount pfs1: for FILEIO");
    const s32 fd = fio(0, &op, sizeof op, 4);
    check(fd >= 3, "FILEIO open", fd, 3);
    const u32 rd[4] = { (u32)fd, EE_DATA, 64, EE_RBUF + 0x100 };
    memset(ee(EE_DATA - 3), 0x55, 80);
    ee32(EE_RBUF + 0x100, 0xAAAA); ee32(EE_RBUF + 0x104, 0xBBBB);
    EQ(fio(2, rd, 16, 4), 64, "FILEIO read 64 bytes to an odd EE address");
    int same = 1; for (u32 i = 0; i < 64; i++) same &= ee(EE_DATA)[i] == pattern(i);
    check(same, "FILEIO read: the bytes in EE memory", ee(EE_DATA)[0], pattern(0));
    EQ(ee(EE_DATA)[64], 0x55, "FILEIO read: nothing past the 64 bytes");
    EQ(ree32(EE_RBUF + 0x100) | ree32(EE_RBUF + 0x104), 0, "FILEIO read: head/tail sizes zeroed");
    const u32 ls[3] = { (u32)fd, (u32)-16, 2 };
    EQ(fio(4, ls, 12, 4), 5000 - 16, "FILEIO lseek from the end");
    EQ(fio(2, rd, 16, 4), 16, "FILEIO read at the end is cut");
    struct { u32 buf; char name[256]; } gs = { EE_DATA + 0x200, "pfs1:/data/sub/FILE.BIN" };
    EQ(fio(12, &gs, sizeof gs, 4), 0, "FILEIO getstat");
    EQ(ree32(EE_DATA + 0x200 + 8), 5000, "FILEIO getstat: size");
    EQ(ree32(EE_DATA + 0x200), 0x17, "FILEIO getstat: the old ioman mode (file, rwx)");
    /* one fd table: the FILEIO fd is closed from C */
    EQ(iofs_close(fd), 0, "the FILEIO fd is iofs's");
    const u32 cl = (u32)fd;
    EQ(fio(1, &cl, 4, 4), IOFS_EBADF, "FILEIO close of a closed fd");
    /* write through FILEIO */
    EQ(iofs_mount("pfs2:", "hdd0:__common", 0), 0, "mount __common for FILEIO");
    struct { u32 mode; char name[256]; } ow = { IOFS_O_WRONLY | IOFS_O_CREAT | IOFS_O_TRUNC, "pfs2:/MC01/raw/fio.bin" };
    const s32 wfd = fio(0, &ow, sizeof ow, 4);
    check(wfd >= 3, "FILEIO open for writing", wfd, 3);
    memcpy(ee(EE_DATA), "fileio!", 7);
    const u32 wr[8] = { (u32)wfd, EE_DATA, 7, 0 };
    EQ(fio(3, wr, 32, 4), 7, "FILEIO write 7 bytes from an odd EE address");
    const u32 cw = (u32)wfd;
    EQ(fio(1, &cw, 4, 4), 0, "FILEIO close");
    char buf[64];
    EQ(read_all("pfs2:/MC01/raw/fio.bin", buf, sizeof buf), 7, "the FILEIO write reads back");
    check(!strcmp(buf, "fileio!"), "FILEIO write bytes", buf[0], 'f');
    struct { char name[256]; } dn = { "pfs2:/MC01" };
    const s32 dfd = fio(9, &dn, sizeof dn, 4);
    check(dfd >= 3, "FILEIO dopen", dfd, 3);
    const u32 dr[2] = { (u32)dfd, EE_DATA + 0x400 };
    EQ(fio(11, dr, 8, 4), 1, "FILEIO dread: '.' (length 1)");
    check(!strcmp((char *)ee(EE_DATA + 0x400 + 40), "."), "FILEIO dread: the name at +40", 0, 0);
    EQ(ree32(EE_DATA + 0x400) & 0x20, 0x20, "FILEIO dread: a folder's old mode");
    fio(11, dr, 8, 4);
    EQ(fio(11, dr, 8, 4), 5, "FILEIO dread: nvram");
    EQ(fio(11, dr, 8, 4), 3, "FILEIO dread: raw");
    EQ(fio(11, dr, 8, 4), 0, "FILEIO dread: the end");
    EQ(fio(10, dr, 4, 4), 0, "FILEIO dclose");
    EQ(fio(255, dr, 4, 4), -1, "FILEIO fn 255 answers -1 as before");
    iofs_umount("pfs2:");
}

/* ------------------------------------------------------------------------------- ioman HLE */
static u32 I(u32 op, u32 rs, u32 rt, u32 imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
static const u32 wanted[] = { 4, 5, 6, 7, 8, 13, 14, 15, 16, 28, 29, 31 };
#define N_WANTED (sizeof wanted / sizeof wanted[0])
static u32 ids[40];
static int link_ioman(void) {
    u8 elf[0x400];
    memset(elf, 0, sizeof elf);
#define PUT32(at, v) do { u32 v_ = (v); memcpy(elf + (at), &v_, 4); } while (0)
#define PUT16(at, v) do { u16 v_ = (v); memcpy(elf + (at), &v_, 2); } while (0)
    memcpy(elf, "\177ELF\1\1\1", 7);
    PUT16(16, 0xFF80); PUT16(18, 8); PUT32(20, 1);
    PUT32(28, 52); PUT16(40, 52); PUT16(42, 32); PUT16(44, 2);
    PUT32(52, 0x70000080u); PUT32(56, 0x80);
    PUT32(84, 1); PUT32(88, 0x100); PUT32(100, 0x200); PUT32(104, 0x200);
    PUT32(0x84, 0x180);
    PUT32(0x100, 0x41E00000u); PUT32(0x108, 0x104); memcpy(elf + 0x10C, "ioman", 5);
    for (u32 i = 0; i < N_WANTED; i++) { PUT32(0x114 + i * 8, 0x03E00008u); PUT32(0x118 + i * 8, 0x24000000u | wanted[i]); }
    PUT32(0x280, 0x03E00008u); PUT32(0x284, I(0x09, 0, 2, 0));   /* start: jr ra; v0 = 0 */
    const int id = iop_core_load("host:IOMANTEST.IRX", elf, sizeof elf, "", 0);
    const IopModule *m = id > 0 ? iop_module_at(id - 1) : NULL;
    check(m && m->started && m->result == 0, "ioman test module loads and starts", m ? m->result : 99, 0);
    if (!m) return -1;
    for (u32 i = 0; i < N_WANTED; i++) {
        const u32 w = iop_ram32(m->base + 0x14 + i * 8);
        check(w >> 26 == IOP_HLE_OP, "ioman export linked to an HLE function", w >> 26, IOP_HLE_OP);
        ids[wanted[i]] = w & 0x03FFFFFFu;
    }
    for (int i = 0; i < iop_missing_count(); i++)
        if (!strcmp(iop_missing_at(i)->lib, "ioman")) check(0, "ioman export missing", iop_missing_at(i)->index, 0);
    return 0;
#undef PUT32
#undef PUT16
}
static u32 hcall(u32 index, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5) {
    IopCpu c;
    memset(&c, 0, sizeof c);
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = 0x1C0000u;
    iop_set_ram32(0x1C0010u, a4); iop_set_ram32(0x1C0014u, a5);
    iop_call_hle(&c, ids[index]);
    return c.r[2];
}
#define STR 0x00150000u
#define BUF 0x00151000u
static u32 istr(u32 at, const char *s) { memcpy(g_iop_ram + at, s, strlen(s) + 1); return at; }

/* a tiny ISO9660 disc: DATA.BIN (3000 bytes, a pattern) in the root */
static int write_disc(const char *path) {
    static u8 img[24 * 2048];
    memset(img, 0, sizeof img);
    for (u32 i = 0; i < 3000; i++) img[20 * 2048 + i] = pattern(i);
    u8 *pvd = img + 16 * 2048;
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[6] = 1;
    const u32 root = 18, rsize = 2048;
    u8 *r = pvd + 156; r[0] = 34; memcpy(r + 2, &root, 4); memcpy(r + 10, &rsize, 4); r[25] = 2; r[32] = 1;
    img[17 * 2048] = 255; memcpy(img + 17 * 2048 + 1, "CD001", 5);
    u8 *d = img + 18 * 2048;
    d[0] = 34; memcpy(d + 2, &root, 4); memcpy(d + 10, &rsize, 4); d[25] = 2; d[32] = 1;
    d += 34; d[0] = 34; memcpy(d + 2, &root, 4); memcpy(d + 10, &rsize, 4); d[25] = 2; d[32] = 1; d[33] = 1;
    d += 34; const u32 lsn = 20, size = 3000;
    d[0] = 44; memcpy(d + 2, &lsn, 4); memcpy(d + 10, &size, 4); d[32] = 10; memcpy(d + 33, "DATA.BIN;1", 10);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(img, 1, sizeof img, f);
    fclose(f);
    return 0;
}

static void test_ioman(const char *iso) {
    if (link_ioman() != 0) return;
    /* cdrom0: as before */
    s32 fd = (s32)hcall(4, istr(STR, "cdrom0:\\DATA.BIN;1"), 1, 0, 0, 0, 0);
    check(fd >= 3, "ioman open cdrom0:", fd, 3);
    EQ(hcall(8, (u32)fd, 2000, 0, 0, 0, 0), 2000, "ioman lseek on the disc");
    memset(g_iop_ram + BUF, 0, 2048);
    EQ(hcall(6, (u32)fd, BUF, 1500, 0, 0, 0), 1000, "ioman read across a sector, cut at the end");
    int same = 1; for (u32 i = 0; i < 1000; i++) same &= g_iop_ram[BUF + i] == pattern(2000 + i);
    check(same, "ioman read: the disc's bytes", g_iop_ram[BUF], pattern(2000));
    EQ(hcall(8, (u32)fd, 0, 2, 0, 0, 0), 3000, "ioman lseek end");
    EQ(hcall(7, (u32)fd, BUF, 4, 0, 0, 0), (u32)IOFS_EBADF, "ioman write to a disc file: -9 as before");
    EQ(hcall(5, (u32)fd, 0, 0, 0, 0, 0), 0, "ioman close");
    EQ(hcall(4, istr(STR, "\\DATA.BIN;1"), 1, 0, 0, 0, 0) >= 3, 1, "ioman open with no device: the disc");
    iofs_close_all();
    EQ(hcall(4, istr(STR, "cdrom0:\\NOPE.BIN;1"), 1, 0, 0, 0, 0), (u32)IOFS_ENOENT, "ioman open of a missing disc file: -2");
    EQ(hcall(4, istr(STR, "mc0:/x"), 1, 0, 0, 0, 0), (u32)IOFS_ENODEV, "ioman open on an unknown device: -19");
    (void)iso;

    /* hdd through ioman */
    EQ(hcall(28, istr(STR, "pfs4:"), istr(STR + 0x100, "hdd0:PC.KNAC_00001.00672.D44-JA"), 0, 0, 0, 0), 0, "ioman mount");
    fd = (s32)hcall(4, istr(STR, "pfs4:/game.rc"), 1, 0, 0, 0, 0);
    check(fd >= 3, "ioman open on pfs4:", fd, 3);
    EQ(hcall(6, (u32)fd, BUF, 100, 0, 0, 0), 10, "ioman read: the plain game.rc");
    check(!memcmp(g_iop_ram + BUF, "#!RC plain", 10), "ioman read bytes", g_iop_ram[BUF], '#');
    EQ(iofs_read(fd, g_iop_ram + BUF, 1), 0, "the ioman fd is iofs's (at the end)");
    EQ(hcall(5, (u32)fd, 0, 0, 0, 0, 0), 0, "ioman close");
    EQ(hcall(16, istr(STR, "pfs4:/APP.BIN"), BUF, 0, 0, 0, 0), 0, "ioman getstat");
    EQ(iop_ram32(BUF + 8), 7, "ioman getstat size");
    EQ(iop_ram32(BUF) & 0x30, 0x10, "ioman getstat: a file in the old mode bits");
    const u32 d = hcall(13, istr(STR, "pfs4:/"), 0, 0, 0, 0, 0);
    check((s32)d >= 3, "ioman dopen", (s32)d, 3);
    hcall(15, d, BUF, 0, 0, 0, 0); hcall(15, d, BUF, 0, 0, 0, 0);
    EQ(hcall(15, d, BUF, 0, 0, 0, 0), 7, "ioman dread: app.bin's name length");
    check(!strcmp((char *)g_iop_ram + BUF + 40, "app.bin"), "ioman dread: name at +40", g_iop_ram[BUF + 40], 'a');
    EQ(hcall(15, d, BUF, 0, 0, 0, 0), 7, "ioman dread: game.rc");
    EQ(hcall(15, d, BUF, 0, 0, 0, 0), 0, "ioman dread: the end");
    EQ(hcall(14, d, 0, 0, 0, 0, 0), 0, "ioman dclose");
    EQ(hcall(31, istr(STR, "hdd0:"), 0x4802, 0, 0, 0, 0), 78140160u, "ioman devctl (args 5 and 6 on the stack)");
    EQ(hcall(29, istr(STR, "pfs4:"), 0, 0, 0, 0, 0), 0, "ioman umount");
}

int main(int argc, char **argv) {
    snprintf(top, sizeof top, "%s", argc > 1 ? argv[1] : "work/python2/hddfs_test");
    snprintf(hdd, sizeof hdd, "%s/hdd", top); snprintf(plain, sizeof plain, "%s/plain", top); snprintf(save, sizeof save, "%s/save", top);
    log_file = fopen(getenv("P2_TEST_LOG") ? getenv("P2_TEST_LOG") : "/dev/null", "w");
    mem_init();
    make_tree();
    char iso[1200]; snprintf(iso, sizeof iso, "%s/disc.iso", top);
    if (write_disc(iso) != 0 || cd_open(iso) != 0) { printf("can't write the fake disc\n"); return 2; }
    const u64 hp = fingerprint(hdd), pp = fingerprint(plain);
    hddfs_init(hdd, plain, save);
    test_partitions();
    test_mounts_and_reads();
    test_writes(hp, pp);
    iofs_umount("pfs0:"); iofs_umount("pfs1:"); iofs_umount("pfs2:");
    test_restart();
    test_fileio();
    test_ioman(iso);
    iofs_umount("pfs0:"); iofs_umount("pfs1:");
    EQ(iofs_fd_count(), 0, "no fds left open");
    EQ(fingerprint(hdd) == hp && fingerprint(plain) == pp, 1, "source folders unchanged at the end");
    printf("hddfs test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
