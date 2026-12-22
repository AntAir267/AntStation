/* cdvdman (runtime/iop_kernel_cdvd.c) unit tests on a fake disc: a 40-sector ISO9660 image this test writes
   itself (root with DATA.BIN and SUB\X.DAT, every data sector a known pattern). A hand-made IRX imports the
   cdvdman exports so the loader links them; the test then calls them from C with the linked HLE ids, and from
   guest code on an IOP thread where a call blocks (sceCdSync(0)) or the callback must run.
   Build and run: make -f tests/iop.mk check (writes $(OUT)/cdvd_test.iso). Prints "iop cdvd test: N checks, 0 failed". */
#include "iop_stubs.h"

static int checks, failed;
static void check(int ok, const char *what, u64 got, u64 want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %#llx, want %#llx)\n", what, (unsigned long long)got, (unsigned long long)want); }
}
#define EQ(got, want, what) do { u64 g_ = (u64)(got), w_ = (u64)(want); check(g_ == w_, what, g_, w_); } while (0)

static u32 I(u32 op, u32 rs, u32 rt, u32 imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
static u32 R(u32 funct, u32 rs, u32 rt, u32 rd, u32 sa) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | funct; }
#define NOP 0u

/* ------------------------------------------------------------------------------- the fake disc */
#define DISC_SECTORS 40u
#define DATA_LSN 20u
#define DATA_SIZE (3u * 2048u + 100u)
#define X_LSN 24u
static u8 pattern(u32 lsn, u32 i) { return (u8)(lsn * 13u + i * 7u + (i >> 8)); }
static void put32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static u32 dir_record(u8 *at, const char *name, u32 lsn, u32 size, int is_dir) {
    const u32 nl = (u32)strlen(name), len = (33u + nl + 1u) & ~1u;
    memset(at, 0, len);
    at[0] = (u8)len;
    put32(at + 2, lsn); put32(at + 10, size);
    at[25] = is_dir ? 2 : 0;
    at[32] = (u8)nl;
    memcpy(at + 33, name, nl);
    return len;
}
static int write_disc(const char *path) {
    static u8 img[DISC_SECTORS * 2048];
    memset(img, 0, sizeof img);
    for (u32 s = DATA_LSN; s < DISC_SECTORS; s++) for (u32 i = 0; i < 2048; i++) img[s * 2048 + i] = pattern(s, i);
    u8 *pvd = img + 16 * 2048;
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[6] = 1;
    dir_record(pvd + 156, "\0", 18, 2048, 1);
    pvd[156 + 32] = 1;
    img[17 * 2048] = 255; memcpy(img + 17 * 2048 + 1, "CD001", 5);
    u8 *root = img + 18 * 2048, *sub = img + 19 * 2048;
    u32 o = dir_record(root, "\0", 18, 2048, 1); root[32] = 1;
    o += dir_record(root + o, "\1", 18, 2048, 1);
    o += dir_record(root + o, "DATA.BIN;1", DATA_LSN, DATA_SIZE, 0);
    dir_record(root + o, "SUB", 19, 2048, 1);
    o = dir_record(sub, "\0", 19, 2048, 1);
    o += dir_record(sub + o, "\1", 18, 2048, 1);
    dir_record(sub + o, "X.DAT;1", X_LSN, 10, 0);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(img, 1, sizeof img, f);
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------------------- linking the exports */
static const u32 wanted[] = { 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 28, 37, 75 };
#define N_WANTED (sizeof wanted / sizeof wanted[0])
static u32 ids[80], stub_at[80];
static int link_cdvdman(void) {
    u8 elf[0x400];
    memset(elf, 0, sizeof elf);
#define PUT32(at, v) do { u32 v_ = (v); memcpy(elf + (at), &v_, 4); } while (0)
#define PUT16(at, v) do { u16 v_ = (v); memcpy(elf + (at), &v_, 2); } while (0)
    memcpy(elf, "\177ELF\1\1\1", 7);
    PUT16(16, 0xFF80); PUT16(18, 8); PUT32(20, 1);
    PUT32(28, 52); PUT16(40, 52); PUT16(42, 32); PUT16(44, 2);
    PUT32(52, 0x70000080u); PUT32(56, 0x80);                               /* iopmod at 0x80 */
    PUT32(84, 1); PUT32(88, 0x100); PUT32(100, 0x200); PUT32(104, 0x200);   /* load: file 0x100, 0x200 bytes */
    PUT32(0x84, 0x180);                                                    /* entry */
    PUT32(0x100, 0x41E00000u); PUT32(0x108, 0x101); memcpy(elf + 0x10C, "cdvdman", 7);
    for (u32 i = 0; i < N_WANTED; i++) { PUT32(0x114 + i * 8, 0x03E00008u); PUT32(0x118 + i * 8, 0x24000000u | wanted[i]); }
    PUT32(0x280, R(0x08, 31, 0, 0, 0)); PUT32(0x284, R(0x21, 0, 0, 2, 0));  /* start: jr ra; v0 = 0 */
    const int id = iop_core_load("host:CDTEST.IRX", elf, sizeof elf, "", 0);
    const IopModule *m = id > 0 ? iop_module_at(id - 1) : NULL;
    check(m && m->started && m->result == 0, "test module loads and starts", m ? (u64)m->result : 99, 0);
    if (!m) return -1;
    for (u32 i = 0; i < N_WANTED; i++) {
        const u32 w = iop_ram32(m->base + 0x14 + i * 8);
        check(w >> 26 == IOP_HLE_OP, "cdvdman export linked to an HLE function", w >> 26, IOP_HLE_OP);
        ids[wanted[i]] = w & 0x03FFFFFFu;
        stub_at[wanted[i]] = m->base + 0x14 + i * 8;
    }
    for (int i = 0; i < iop_missing_count(); i++)
        if (!strcmp(iop_missing_at(i)->lib, "cdvdman")) check(0, "cdvdman export missing", iop_missing_at(i)->index, 0);
    return 0;
}

/* an HLE call from C (no thread: nothing may block) */
static u32 hcall(u32 index, u32 a0, u32 a1, u32 a2, u32 a3) {
    IopCpu c;
    memset(&c, 0, sizeof c);
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = 0x1C0000u;
    iop_call_hle(&c, ids[index]);
    return c.r[2];
}
/* a jal to the module's linked stub (an HLE call word returns to ra, as the stub's jr ra did) */
static u32 jal_stub(u32 index) { return 3u << 26 | ((stub_at[index] >> 2) & 0x03FFFFFFu); }

/* ------------------------------------------------------------------------------- the tests */
#define BUF 0x00150000u
#define FILEREC 0x00148000u
#define TOC 0x00149000u
#define CODE 0x00140000u
#define CB 0x00141000u
#define FLAGS 0x00142000u                 /* +0 read result, +4 sync result, +8 done, +0x10 callback arg, +0x14 calls */
static const u64 per_sector = 250u * 36864u / 1000u, base_time = 400u * 36864u / 1000u;

static int sectors_match(u32 at, u32 lsn, u32 n) {
    for (u32 s = 0; s < n; s++) for (u32 i = 0; i < 2048; i++) if (g_iop_ram[at + s * 2048 + i] != pattern(lsn + s, i)) return 0;
    return 1;
}

static void write_code(u32 at, const u32 *w, int n) { for (int i = 0; i < n; i++) iop_set_ram32(at + 4u * (u32)i, w[i]); }

static void test_info(void) {
    EQ(hcall(4, 0, 0, 0, 0), 1, "sceCdInit answers 1");
    EQ(hcall(75, 2, 0, 0, 0), 1, "sceCdMmode answers 1");
    EQ(iop_cdvd_mmode(), 2, "sceCdMmode keeps the mode");
    EQ(hcall(13, 1, 0, 0, 0), 2, "sceCdDiskReady(1): complete");
    EQ(hcall(13, 0, 0, 0, 0), 2, "sceCdDiskReady(0): complete");
    EQ(hcall(12, 0, 0, 0, 0), 0x12, "sceCdGetDiskType: a small image is a PS2 CD");
    EQ(hcall(28, 0, 0, 0, 0), 0x0A, "sceCdStatus idle: paused");
    iop_set_ram32(FLAGS + 0x20, 0xDEADu);
    EQ(hcall(14, 2, FLAGS + 0x20, 0, 0), 1, "sceCdTrayReq answers 1");
    EQ(iop_ram32(FLAGS + 0x20), 0, "sceCdTrayReq: tray not opened");
    memset(g_iop_ram + TOC, 0xAA, 2100);
    EQ(hcall(9, TOC, 0, 0, 0), 1, "sceCdGetToc answers 1");
    EQ(g_iop_ram[TOC] | g_iop_ram[TOC + 1023], 0, "sceCdGetToc: a CD's 1024 bytes written");
    EQ(g_iop_ram[TOC + 1024], 0xAA, "sceCdGetToc: nothing past 1024 bytes for a CD");
    EQ(hcall(5, 0, 0, 0, 0), 1, "sceCdStandby answers 1");
    EQ(hcall(7, 30, 0, 0, 0), 1, "sceCdSeek starts");
    EQ(hcall(13, 1, 0, 0, 0), 6, "sceCdDiskReady(1) while it seeks: not ready");
    EQ(hcall(28, 0, 0, 0, 0), 0x12, "sceCdStatus while it seeks");
    EQ(hcall(6, DATA_LSN, 1, BUF, 0), 0, "sceCdRead while it seeks answers 0");
    iop_core_run_until(iop_now() + IOP_CLOCK / 10);
    EQ(hcall(13, 1, 0, 0, 0), 2, "sceCdDiskReady(1) after the seek: complete");
    EQ(hcall(15, 0, 0, 0, 0), 1, "sceCdStop answers 1");
    EQ(hcall(8, 0, 0, 0, 0), 0, "sceCdGetError: none");

    /* sceCdSearchFile */
    char name[] = "\\SUB\\X.DAT;1";
    memcpy(g_iop_ram + FLAGS + 0x100, name, sizeof name);
    memset(g_iop_ram + FILEREC, 0xEE, 32);
    EQ(hcall(10, FILEREC, FLAGS + 0x100, 0, 0), 1, "sceCdSearchFile \\SUB\\X.DAT;1 found");
    EQ(iop_ram32(FILEREC), X_LSN, "sceCdSearchFile: lsn");
    EQ(iop_ram32(FILEREC + 4), 10, "sceCdSearchFile: size");
    check(!memcmp(g_iop_ram + FILEREC + 8, "X.DAT;1\0\0\0\0\0\0\0\0\0", 16), "sceCdSearchFile: name, 0-filled", g_iop_ram[FILEREC + 8], 'X');
    memcpy(g_iop_ram + FLAGS + 0x100, "\\data.bin", 10);
    EQ(hcall(10, FILEREC, FLAGS + 0x100, 0, 0), 1, "sceCdSearchFile: any case, no version");
    EQ(iop_ram32(FILEREC + 4), DATA_SIZE, "sceCdSearchFile DATA.BIN size");
    memcpy(g_iop_ram + FLAGS + 0x100, "\\NOPE.BIN;1", 12);
    EQ(hcall(10, FILEREC, FLAGS + 0x100, 0, 0), 0, "sceCdSearchFile: a missing file answers 0");
}

/* a read from C: asynchronous, timed on the IOP clock, the callback when it is done */
static void test_async_read(void) {
    /* the callback: t0 = FLAGS; sw a0, 0x10(t0); lw t1, 0x14(t0); addiu t1, 1; sw t1, 0x14(t0); jr ra; nop */
    const u32 cb[] = { I(0x0F, 0, 8, FLAGS >> 16), I(0x0D, 8, 8, FLAGS & 0xFFFF), I(0x2B, 8, 4, 0x10), I(0x23, 8, 9, 0x14),
                       I(0x09, 9, 9, 1), I(0x2B, 8, 9, 0x14), R(0x08, 31, 0, 0, 0), NOP };
    write_code(CB, cb, 8);
    iop_set_ram32(FLAGS + 0x10, 0); iop_set_ram32(FLAGS + 0x14, 0);
    EQ(hcall(37, CB, 0, 0, 0), 0, "sceCdCallback: no old callback");
    memset(g_iop_ram + BUF, 0, 4 * 2048);
    const u64 t0 = iop_now();
    EQ(hcall(6, DATA_LSN + 1, 3, BUF, 0), 1, "sceCdRead starts");
    EQ(iop_cdvd_busy(), 1, "a read runs");
    EQ(hcall(6, DATA_LSN, 1, BUF, 0), 0, "sceCdRead while busy answers 0");
    EQ(hcall(11, 1, 0, 0, 0), 1, "sceCdSync(1): busy");
    EQ(hcall(13, 1, 0, 0, 0), 6, "sceCdDiskReady(1) while a read runs: not ready");
    EQ(hcall(28, 0, 0, 0, 0), 0x06, "sceCdStatus busy: reading");
    const u64 due = t0 + base_time + 3 * per_sector;
    iop_core_run_until(due - 64);
    EQ(g_iop_ram[BUF] | g_iop_ram[BUF + 3 * 2048 - 1], 0, "no data before the read's time is up");
    EQ(iop_ram32(FLAGS + 0x14), 0, "no callback before the read's time is up");
    EQ(iop_cdvd_busy(), 1, "still busy just before the end");
    iop_core_run_until(due + 2000);
    EQ(iop_cdvd_busy(), 0, "the read ended");
    check(sectors_match(BUF, DATA_LSN + 1, 3), "3 sectors read from lsn 21 match the disc", g_iop_ram[BUF], pattern(DATA_LSN + 1, 0));
    EQ(g_iop_ram[BUF + 3 * 2048], 0, "nothing written past the 3 sectors");
    EQ(iop_ram32(FLAGS + 0x14), 1, "the callback ran once");
    EQ(iop_ram32(FLAGS + 0x10), 1, "the callback's argument is 1 (SCECdFuncRead)");
    EQ(hcall(11, 1, 0, 0, 0), 0, "sceCdSync(1): done");
    EQ(hcall(8, 0, 0, 0, 0), 0, "sceCdGetError after a good read: 0");

    /* past the end of the disc: an error, nothing written, the callback still runs */
    memset(g_iop_ram + BUF, 0x55, 2048);
    EQ(hcall(6, DISC_SECTORS - 1, 2, BUF, 0), 1, "sceCdRead past the end starts");
    iop_core_run_until(iop_now() + base_time + 2 * per_sector + 2000);
    EQ(hcall(8, 0, 0, 0, 0), 0x32, "sceCdGetError past the end: 0x32 (end of media)");
    EQ(g_iop_ram[BUF], 0x55, "a failed read writes nothing");
    EQ(iop_ram32(FLAGS + 0x14), 2, "the callback runs for a failed read too");

    EQ(hcall(7, 30, 0, 0, 0), 1, "sceCdSeek with a callback");
    iop_core_run_until(iop_now() + IOP_CLOCK / 10);
    EQ(iop_ram32(FLAGS + 0x14), 3, "the callback runs for a seek");
    EQ(iop_ram32(FLAGS + 0x10), 4, "with 4 (SCECdFuncSeek)");

    /* 0 unregisters */
    EQ(hcall(37, 0, 0, 0, 0), CB, "sceCdCallback(0) answers the old callback");
    EQ(hcall(6, DATA_LSN, 1, BUF, 0), 1, "sceCdRead with no callback");
    iop_core_run_until(iop_now() + base_time + per_sector + 2000);
    EQ(iop_ram32(FLAGS + 0x14), 3, "no callback after sceCdCallback(0)");
    EQ(hcall(8, 0, 0, 0, 0), 0, "sceCdGetError reset by the next read");
    check(sectors_match(BUF, DATA_LSN, 1), "lsn 20 read", g_iop_ram[BUF], pattern(DATA_LSN, 0));
}

/* a thread: sceCdRead then sceCdSync(0) blocks until the read's time is up */
static void test_sync_thread(void) {
    memset(g_iop_ram + BUF, 0, 8 * 2048);
    iop_set_ram32(FLAGS, 0xDEADu); iop_set_ram32(FLAGS + 4, 0xDEADu); iop_set_ram32(FLAGS + 8, 0);
    /* s0 = ra; s1 = FLAGS; a0 = lsn 22; a1 = 2; a2 = BUF; jal sceCdRead (a3 = 0); sw v0, 0(s1); jal sceCdSync (a0 = 0);
       sw v0, 4(s1); t1 = 1; sw t1, 8(s1); jr s0; nop */
    const u32 p[] = { R(0x21, 31, 0, 16, 0), I(0x0F, 0, 17, FLAGS >> 16), I(0x0D, 17, 17, FLAGS & 0xFFFF), I(0x09, 0, 4, DATA_LSN + 2),
                      I(0x09, 0, 5, 2), I(0x0F, 0, 6, BUF >> 16), jal_stub(6), R(0x21, 0, 0, 7, 0), I(0x2B, 17, 2, 0),
                      jal_stub(11), R(0x21, 0, 0, 4, 0), I(0x2B, 17, 2, 4), I(0x09, 0, 9, 1), I(0x2B, 17, 9, 8), R(0x08, 16, 0, 0, 0), NOP };
    write_code(CODE, p, (int)(sizeof p / 4));
    const int tid = iop_create_thread(CODE, 0x1000, 20, 0, 0x02000000u, 0);
    const u64 t0 = iop_now();
    iop_start_thread(tid, 0, 0);
    u64 done_at = 0;
    while (iop_now() < t0 + IOP_CLOCK / 10 && !done_at) {
        iop_core_run_until(iop_now() + 256);
        if (iop_ram32(FLAGS + 8)) done_at = iop_now();
    }
    if (!done_at) { LOG("thread %d did not finish", tid); iop_core_dump_threads(); }
    EQ(iop_ram32(FLAGS), 1, "thread: sceCdRead started");
    EQ(iop_ram32(FLAGS + 4), 0, "thread: sceCdSync(0) answers 0");
    check(done_at >= t0 + base_time + 2 * per_sector, "thread: sceCdSync(0) waited for the read's time", done_at - t0, base_time + 2 * per_sector);
    check(done_at && done_at < t0 + base_time + 2 * per_sector + 4096, "thread: woke soon after the read ended", done_at - t0, base_time + 2 * per_sector);
    check(sectors_match(BUF, DATA_LSN + 2, 2), "thread: 2 sectors from lsn 22", g_iop_ram[BUF], pattern(DATA_LSN + 2, 0));
    EQ(iop_cdvd_sectors_read(), 3 + 1 + 2, "sectors read in all");
}

int main(int argc, char **argv) {
    const char *iso = argc > 1 ? argv[1] : "work/iop/build/cdvd_test.iso";
    stub_log = fopen(getenv("IOP_TEST_LOG") ? getenv("IOP_TEST_LOG") : "/dev/null", "w");   /* IOP_TEST_LOG=file keeps the core's log */
    if (getenv("PS2_IOP_TRACE")) g_iop_trace = atoi(getenv("PS2_IOP_TRACE"));
    if (write_disc(iso) != 0 || cd_open(iso) != 0) { printf("can't write the fake disc %s\n", iso); return 2; }
    if (link_cdvdman() == 0) {
        test_info();
        test_async_read();
        test_sync_thread();
    }
    printf("iop cdvd test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
