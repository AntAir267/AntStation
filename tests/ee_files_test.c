/* The EE's newer file protocol (sceFs), modules loaded from IOP memory and the IOP heap (runtime/iop.c), on a device in memory.
   Build: make -f tests/ee_sys.mk check */
#include "../runtime/iop.c"
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
u8 g_iop_ram[0x200000]; u8 *g_ram; int g_log_level, g_vclock;
static u8 ee[0x100000];
static u32 pkts, last_cmd, heap = 0x80000;
static char loaded[64]; static int core_loads;
static void module_loaded(const char *p, int id) { snprintf(loaded, sizeof loaded, "%s %d", p, id); }
static const char *file_name(const char *n) { return strstr(n, "gone") ? NULL : n; }
static const char *const core_modules[] = { "sound", NULL };
const Ps2Game g_game = { .name = "test", .loadfile_version = "3000", .module_loaded = module_loaded, .file_name = file_name, .iop_modules = core_modules };
u64 k_now_us(void) { return 0; }
void log_line(const char *f, ...) { (void)f; }
_Noreturn void fatal(const char *f, ...) { printf("fatal: %s\n", f); exit(1); }
void *guest_ptr(u32 a) { return a < sizeof ee ? ee + a : NULL; }
void sif_ee_write(u32 a, const void *s, u32 n) { if (a < sizeof ee && n <= sizeof ee - a) memcpy(ee + a, s, n); }
void sif_ee_packet(const u32 p[8]) { pkts++; last_cmd = p[2]; }
void sif_delay_reply(u64 us) { (void)us; }
u32 iop_alloc_try(u32 n) { u32 a = heap; if (n > 0x200000 - heap) return 0; heap = (heap + n + 63) & ~63u; return a; }
void iop_free_last(u32 a, u32 n) { if (((a + n + 63) & ~63u) == heap) heap = a; }
int iop_core_load(const char *p, const u8 *d, u32 n, const char *a, u32 an) { (void)p; (void)d; (void)n; (void)a; (void)an; core_loads++; return 7; }
void iop_core_run(void) {}
int cd_find(const char *p, u32 *l, u32 *s) { (void)p; (void)l; (void)s; return -1; }
int cd_read(u32 l, u32 n, void *d) { (void)l; (void)n; (void)d; return -1; }
/* the device: one file, one directory entry */
static u8 file[4096]; static u32 flen; static s64 pos; static int listed;
static int d_open(int u, const char *p, int f, int m, void **h) { (void)u; (void)m; if (strcmp(p, "/save") && !(f & IOFS_O_CREAT)) return IOFS_ENOENT; *h = file; pos = 0; return 0; }
static int d_close(void *h) { (void)h; return 0; }
static int d_read(void *h, void *b, u32 n) { (void)h; if (pos >= (s64)flen) return 0; if (n > flen - pos) n = (u32)(flen - pos); memcpy(b, file + pos, n); pos += n; return (int)n; }
static int d_write(void *h, const void *b, u32 n) { (void)h; if ((u64)pos + n > sizeof file) return IOFS_ENOSPC; memcpy(file + pos, b, n); pos += n; if (pos > (s64)flen) flen = (u32)pos; return (int)n; }
static s64 d_seek(void *h, s64 o, int w) { (void)h; return pos = w == 0 ? o : w == 1 ? pos + o : flen + o; }
static int d_dopen(int u, const char *p, void **h) { (void)u; (void)p; *h = file; listed = 0; return 0; }
static int d_dread(void *h, IofsDirent *d) { (void)h; if (listed++) return 0; memset(d, 0, sizeof *d); d->st.mode = IOFS_S_IFREG | 0777; d->st.size = flen; strcpy(d->name, "save"); return 1; }
static int d_stat(int u, const char *p, IofsStat *s) { (void)u; (void)p; memset(s, 0, sizeof *s); s->mode = IOFS_S_IFREG | 0777; s->size = flen; return 0; }
static int d_devctl(int u, const char *p, int c, const void *a, u32 an, void *b, u32 bn) { (void)u; (void)p; if (bn < an) return IOFS_EINVAL; memcpy(b, a, an); return c; }
static const IofsDevice dev = { .name = "tst", .open = d_open, .close = d_close, .read = d_read, .write = d_write, .lseek = d_seek, .dopen = d_dopen, .dclose = d_close, .dread = d_dread, .getstat = d_stat, .devctl = d_devctl };
enum { REP = 0x1000, RES = 0x2000, BUF = 0x3000 };
static u8 q[0x1000], out[64];
static s32 call(u32 fn, u32 n) {
    u32 os = 4;
    wr32(q, 5); wr32(q + 4, RES); wr32(q + 8, 4);
    memset(ee + REP, 0xee, 0x500); wr32(out, 99);
    const u32 before = pkts;
    rpc_fileio(fn, q, n, out, &os, 0);
    CHECK(rd32(out) == 1 && pkts == before + 1 && last_cmd == 0x80000011u, "fn %u: taken and told", fn);
    CHECK(rd32(ee + REP) == 5 && rd32(ee + REP + 4) == fn && rd32(ee + REP + 8) == RES && rd32(ee + REP + 12) == 4, "fn %u: reply header", fn);
    memset(q, 0, sizeof q);
    return (s32)rd32(ee + REP + 16);
}
static void irx(u32 at, const char *name) {          /* an ELF with one section, .iopmod */
    u8 *d = g_iop_ram + at; memset(d, 0, 512);
    memcpy(d, "\177ELF", 4); wr32(d + 32, 256); d[48] = 1;
    wr32(d + 256 + 4, 0x70000080u); wr32(d + 256 + 16, 64); wr32(d + 256 + 20, 26 + (u32)strlen(name) + 1);
    strcpy((char *)d + 64 + 26, name);
}
static s32 load(u32 at) { u8 in[512] = { 0 }; u32 os = 8; wr32(in, at); rpc_loadfile(6, in, 512, out, &os, 0); return (s32)rd32(out); }
int main(void) {
    u32 os = 4;
    iofs_register(&dev);
    /* the older protocol's version question keeps its answer, and doesn't switch */
    rpc_fileio(255, q, 4, out, &os, 0); CHECK(rd32(out) == ~0u && !fio2.buf, "short 255: %d", (s32)rd32(out));
    wr32(q, REP); wr32(q + 4, REP + 0x440); os = 8;
    rpc_fileio(255, q, 8, out, &os, 0); CHECK(!memcmp(out, "3000", 4) && fio2.buf == REP, "version");
    memset(q, 0, sizeof q);
    strcpy((char *)q + 20, "tst0:/nothing"); wr32(q + 12, 1); CHECK(call(0, 0x418) == IOFS_ENOENT, "open of nothing");
    strcpy((char *)q + 20, "tst0:/gone"); wr32(q + 12, 0x202); CHECK(call(0, 0x418) == IOFS_ENOENT, "the game's file_name");
    strcpy((char *)q + 20, "tst0:/save"); wr32(q + 12, 0x203);
    const s32 fd = call(0, 0x418); CHECK(fd >= 0, "open %d", fd);
    memcpy(ee + BUF, "hello, disc", 11);
    wr32(q + 12, (u32)fd); wr32(q + 16, BUF); wr32(q + 20, 11); CHECK(call(3, 0x30 + 64) == 11, "write");
    wr32(q + 12, (u32)fd); wr32(q + 16, 7); CHECK(call(4, 0x1c) == 7, "seek");
    wr32(q + 12, (u32)fd); wr32(q + 16, BUF + 100); wr32(q + 20, 64); CHECK(call(2, 0x20) == 4 && !memcmp(ee + BUF + 100, "disc", 4), "read");
    CHECK(rd32(ee + REP + 0x14) == 0 && rd32(ee + REP + 0x18) == 0, "no loose ends");
    wr32(q + 12, (u32)fd); wr32(q + 16, 0xffff0000u); wr32(q + 20, 64); CHECK(call(2, 0x20) == IOFS_EINVAL, "read outside memory");
    wr32(q + 12, (u32)fd); wr32(q + 16, 3); CHECK(call(22, 0x20) == 3 && rd32(ee + REP + 0x14) == 0, "seek64");
    wr32(q + 12, (u32)fd); CHECK(call(1, 0x14) == 0, "close");
    wr32(q + 12, RES); strcpy((char *)q + 16, "tst0:/save"); CHECK(call(12, 0x410) >= 0 && rd32(ee + REP + 0x14) == RES && rd32(ee + REP + 0x18 + 8) == 11, "getstat");
    strcpy((char *)q + 12, "tst0:/"); const s32 dd = call(9, 0x40c); CHECK(dd >= 0, "dopen");
    wr32(q + 12, (u32)dd); wr32(q + 16, RES); CHECK(call(11, 0x20) == 4 && !strcmp((char *)ee + REP + 0x18 + 64, "save"), "dread");
    wr32(q + 12, (u32)dd); wr32(q + 16, RES); CHECK(call(11, 0x20) == 0, "dread's end");
    strcpy((char *)q + 12, "tst0:"); memcpy(q + 0x40c, "ping", 4); wr32(q + 0x80c, 77); wr32(q + 0x810, 4); wr32(q + 0x814, BUF); wr32(q + 0x818, 16);
    CHECK(call(23, 0x81c) == 77 && rd32(ee + REP + 0x14) == BUF && rd32(ee + REP + 0x18) == 16 && !memcmp(ee + REP + 0x1c, "ping", 4), "devctl");
    CHECK(call(99, 16) < 0, "an unknown function fails, and still answers");
    /* modules from memory */
    irx(0x90000, "pad_driver"); const s32 a = load(0x90000); CHECK(a == 100 && !strcmp(loaded, "pad_driver 100"), "stands in: %d %s", a, loaded);
    irx(0x91000, "sound_lib"); const s32 b = load(0x91000); CHECK(b == 101 && core_loads == 1, "on the core: %d", b);
    irx(0x92000, "pad_driver"); CHECK(load(0x92000) == a, "the same module again");
    { u8 in[4] = { 0 }; wr32(in, 0x90000); os = 8; rpc_loadfile(6, in, 4, out, &os, 0); CHECK((s32)rd32(out) == KE_ILLEGAL_OBJECT, "a cut-off request"); }
    CHECK(load(0xa0000) == KE_ILLEGAL_OBJECT, "no module there");
    irx(0x93000, "far"); wr32(g_iop_ram + 0x93000 + 32, 0xfffffff0u); CHECK(load(0x93000) == KE_ILLEGAL_OBJECT, "section table outside memory");
    irx(0x1ffe00, "end"); wr32(g_iop_ram + 0x1ffe00 + 32, 500); CHECK(load(0x1ffe00) == KE_ILLEGAL_OBJECT, "cut off by the end of memory");
    { u8 in[512] = { 0 }; strcpy((char *)in + 8, "sound_lib"); os = 4; rpc_loadfile(9, in, 512, out, &os, 0); CHECK((s32)rd32(out) == b, "search");
      strcpy((char *)in + 8, "sound_lib"); rpc_loadfile(9, in, 13, out, &os, 0); CHECK((s32)rd32(out) < 0, "a short request ends where it ends");
      strcpy((char *)in + 8, "other"); rpc_loadfile(9, in, 512, out, &os, 0); CHECK((s32)rd32(out) < 0, "search misses"); }
    /* the heap: the last block comes back, a too large one is refused */
    { u8 in[4]; os = 4; wr32(in, 1000); rpc_iopheap(1, in, 4, out, &os, 0); const u32 p = rd32(out);
      wr32(in, p); rpc_iopheap(2, in, 4, out, &os, 0); wr32(in, 2000); rpc_iopheap(1, in, 4, out, &os, 0); CHECK(p && rd32(out) == p, "freed block reused");
      { u8 m[12] = { 0 }; wr32(m, 500); wr32(m + 4, 1); rpc_iopheap(4, m, 12, out, &os, 0); const u32 h = rd32(out); CHECK(h && h >= p + 2000, "with a mode");
        rpc_iopheap(7, m, 0, out, &os, 0); CHECK(rd32(out) == 0x200000 - heap, "free memory");
        wr32(m + 4, 2); rpc_iopheap(4, m, 12, out, &os, 0); CHECK(!rd32(out), "at an address: refused"); }
      wr32(in, 0x400000); rpc_iopheap(1, in, 4, out, &os, 0); CHECK(rd32(out) == 0, "too large"); }
    rpc_iop_reset(); CHECK(!fio2.buf, "reset");
    /* memory is handed out afresh after a reset: an address from before must not free what lies there now */
    { u8 in[4]; os = 4; heap = 0x80000; wr32(in, 1000); rpc_iopheap(1, in, 4, out, &os, 0); const u32 p = rd32(out);
      heap = 0x80000; rpc_iop_reset(); const u32 q2 = iop_alloc_try(1000), end = heap;
      wr32(in, p); rpc_iopheap(2, in, 4, out, &os, 0); CHECK(p == q2 && heap == end, "a block from before the reset freed a new one"); }
    printf("EE files and modules: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
