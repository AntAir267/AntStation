/* Checks for psp/runtime/io.c's path guards and stat (v0.4.2): NULL and empty names refused before any host access,
   directories never opened as files (memory stick and disc), Getstat's error mapping and dates.
   Builds io.c itself with a tiny ISO 9660 image and a memory stick folder in a scratch directory.
   Build and run: make -f tests/psp_io.mk check (needs an empty hle.h on the include path: the .mk makes one) */
#include "../psp/runtime/io.c"
#include <sys/time.h>

u8 *M; int g_trace, g_test, g_secs;
u64 k_now(void) { return 0; }
void k_notify(u32 uid, u32 arg) { (void)uid; (void)arg; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static CPU cpu, *c = &cpu;
static u32 str(u32 at, const char *s) { strcpy((char *)M + at, s); return at; }
static u32 call(void (*f)(CPU *), u32 a0, u32 a1) { A0 = a0; A1 = a1; V0 = 0xdeadbeef; f(c); return V0; }
static u16 h16(u32 at) { u16 v; memcpy(&v, M + at, 2); return v; }

/* sector 16: primary volume descriptor, root directory at sector 18; DIR (a directory, sector 19), A.BIN (5 bytes, 20) */
static void make_iso(const char *path) {
    static u8 img[21 * 2048];
    memset(img, 0, sizeof img);
    u8 *pvd = img + 16 * 2048, *root = img + 18 * 2048;
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5);
    u32 lba = 18, size = 2048; memcpy(pvd + 156 + 2, &lba, 4); memcpy(pvd + 156 + 10, &size, 4);
    struct { const char *name; u32 lba, size; u8 flags; } e[] = { { "\0", 18, 2048, 2 }, { "\1", 18, 2048, 2 },
        { "DIR", 19, 2048, 2 }, { "A.BIN", 20, 5, 0 } };
    u8 *p = root;
    for (int i = 0; i < 4; i++) {
        int n = (int)strlen(e[i].name); if (!n) n = 1;
        p[0] = (u8)((33 + n + 1) & ~1); memcpy(p + 2, &e[i].lba, 4); memcpy(p + 10, &e[i].size, 4);
        p[25] = e[i].flags; p[32] = (u8)n; memcpy(p + 33, e[i].name, n);
        p += p[0];
    }
    memcpy(img + 20 * 2048, "hello", 5);
    FILE *f = fopen(path, "wb"); fwrite(img, 1, sizeof img, f); fclose(f);
}

int main(int argc, char **argv) {
    M = calloc(1, 0x10000);
    char root[500], disc[600], save[600], p[700];
    snprintf(root, sizeof root, "%s/scratchXXXXXX", argc > 1 ? argv[1] : ".");   /* the .mk gives its work folder */
    if (!mkdtemp(root)) return 2;
    snprintf(disc, sizeof disc, "%s/discfiles", root); mkdir(disc, 0755);
    snprintf(save, sizeof save, "%s/save", root);
    snprintf(p, sizeof p, "%s/disc", root); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/disc/test.iso", root); make_iso(p);
    io_init(disc, save, root);
    snprintf(p, sizeof p, "%s/sub", save); mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/f.txt", save);
    FILE *f = fopen(p, "w"); fputs("abc", f); fclose(f);
    struct timeval tv[2] = { { 981173106, 0 }, { 981173106, 0 } };     /* 2001-02-03 04:05:06 UTC */
    utimes(p, tv);
    u32 out = 0x8000, s;

    /* NULL = EINVAL, "" = ENOENT, for every call that takes a path */
    CHECK(call(hle_sceIoOpen, 0, 1) == 0x80010016u, "Open(NULL) %#x", V0);
    CHECK(call(hle_sceIoOpen, str(0x100, ""), 1) == 0x80010002u, "Open(\"\") %#x", V0);
    s = call(hle_sceIoOpenAsync, 0, 1);
    CHECK(s >= 3 && s < MAX_FD && fds[s].async_result == (s64)(s32)0x80010016u, "OpenAsync(NULL) fd %#x result %#llx", s, (long long)fds[s].async_result);
    s = call(hle_sceIoOpenAsync, str(0x100, ""), 1);
    CHECK(s >= 3 && s < MAX_FD && fds[s].async_result == (s64)(s32)0x80010002u, "OpenAsync(\"\") fd %#x result %#llx", s, (long long)fds[s].async_result);
    CHECK(call(hle_sceIoGetstat, 0, out) == 0x80010016u, "Getstat(NULL) %#x", V0);
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/f.txt"), 0) == 0x80010016u, "Getstat(out NULL) %#x", V0);
    CHECK(call(hle_sceIoGetstat, str(0x100, ""), out) == 0x80010002u, "Getstat(\"\") %#x", V0);
    CHECK(call(hle_sceIoDopen, 0, 0) == 0x80010016u, "Dopen(NULL) %#x", V0);
    CHECK(call(hle_sceIoDopen, str(0x100, ""), 0) == 0x80010002u, "Dopen(\"\") %#x", V0);

    /* a directory is no file: memory stick (host) and disc (ISO directory records) */
    CHECK(call(hle_sceIoOpen, str(0x100, "ms0:/"), 1) == 0x80010002u, "Open(ms0:/) %#x", V0);
    CHECK(call(hle_sceIoOpen, str(0x100, "ms0:/sub"), 1) == 0x80010002u, "Open(ms0:/sub) %#x", V0);
    CHECK(call(hle_sceIoOpen, str(0x100, "disc0:/"), 1) == 0x80010002u, "Open(disc0:/) %#x", V0);
    CHECK(call(hle_sceIoOpen, str(0x100, "disc0:/DIR"), 1) == 0x80010002u, "Open(disc0:/DIR) %#x", V0);
    s = call(hle_sceIoOpen, str(0x100, "disc0:/A.BIN"), 1);
    CHECK(s >= 3 && s < MAX_FD && fds[s].size == 5 && fds[s].base == 20 * 2048, "Open(disc0:/A.BIN) %#x", s);
    s = call(hle_sceIoOpen, str(0x100, "ms0:/f.txt"), 1);
    CHECK(s >= 3 && s < MAX_FD, "Open(ms0:/f.txt) %#x", s);
    CHECK(call(hle_sceIoOpen, str(0x100, "umd0:"), 1) < MAX_FD, "Open(umd0:) whole disc %#x", V0);

    /* Getstat on the memory stick: size, mode, the dates (UTC), errors */
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/f.txt"), out) == 0, "Getstat(f.txt) %#x", V0);
    u32 mode; u64 size; memcpy(&mode, M + out, 4); memcpy(&size, M + out + 8, 8);
    CHECK(mode == 0x21ff && size == 3, "f.txt mode %#x size %llu", mode, (unsigned long long)size);
    CHECK(h16(out + 48) == 2001 && h16(out + 50) == 2 && h16(out + 52) == 3 && h16(out + 54) == 4 && h16(out + 56) == 5 && h16(out + 58) == 6,
          "mtime %u-%u-%u %u:%u:%u", h16(out + 48), h16(out + 50), h16(out + 52), h16(out + 54), h16(out + 56), h16(out + 58));
    CHECK(h16(out + 32) == 2001 && h16(out + 16) >= 2026, "atime year %u, ctime year %u", h16(out + 32), h16(out + 16));
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/sub"), out) == 0 && (memcpy(&mode, M + out, 4), mode == 0x11ff), "Getstat(sub) %#x mode %#x", V0, mode);
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/none"), out) == 0x80010002u, "Getstat(missing) %#x", V0);
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/f.txt/x"), out) == 0x80010002u, "Getstat(ENOTDIR) %#x", V0);
    snprintf(p, sizeof p, "%s/loop", save); symlink("loop", p);
    CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/loop"), out) == 0x80010005u, "Getstat(ELOOP -> EIO) %#x", V0);
    if (geteuid()) {
        snprintf(p, sizeof p, "%s/sub", save); chmod(p, 0);
        CHECK(call(hle_sceIoGetstat, str(0x100, "ms0:/sub/x"), out) == 0x8001000du, "Getstat(EACCES) %#x", V0);
        chmod(p, 0755);
    }
    /* the disc's stat is unchanged: file mode, size, first sector in st_private[0] */
    CHECK(call(hle_sceIoGetstat, str(0x100, "disc0:/A.BIN"), out) == 0, "Getstat(disc0:/A.BIN) %#x", V0);
    u32 lba; memcpy(&lba, M + out + 64, 4); memcpy(&size, M + out + 8, 8);
    CHECK(lba == 20 && size == 5, "disc stat lba %u size %llu", lba, (unsigned long long)size);

    /* Dread gives the same dates */
    u32 d = call(hle_sceIoDopen, str(0x100, "ms0:/"), 0);
    int seen = 0;
    while (call(hle_sceIoDread, d, 0x9000) == 1)
        if (!strcmp((char *)M + 0x9000 + 88, "f.txt")) seen = h16(0x9000 + 48) == 2001 && h16(0x9000 + 58) == 6;
    call(hle_sceIoDclose, d, 0);
    CHECK(seen, "Dread f.txt with its mtime");

    /* several images in disc/: game.iso, which set-up makes, else the first by name; whatever order the folder has */
    static const char *const other[] = {"zz.iso", "another game.iso", "b.ISO", "game.iso.old", "m.iso", "c.iso", "y.iso", "notes.txt"};
    for (int i = 0; i < 8; i++) { snprintf(p, sizeof p, "%s/disc/%s", root, other[i]); f = fopen(p, "w"); fclose(f); }
    io_init(disc, save, root);
    CHECK(!strcmp(strrchr(g_iso, '/'), "/another game.iso"), "no game.iso: opened %s", g_iso);
    snprintf(p, sizeof p, "%s/disc/game.iso", root); make_iso(p);
    io_init(disc, save, root);
    CHECK(!strcmp(strrchr(g_iso, '/'), "/game.iso"), "game.iso among others: opened %s", g_iso);

    char cmd[800]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); if (system(cmd)) {}
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
