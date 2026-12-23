/* Checks for runtime/dmac.c (chains, the MFIFO), runtime/vu0_macro.c (against words assembled by hand from the VU User's Manual's
   encodings; tests/vu.mk checks tools/eedis.py names the same words the same way) and runtime/iop.c's sceSifLoadElf, no game needed. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "dmac.h"
#include "iop.h"
#include "vu.h"
#include "game.h"

static int g_pass, g_fail;
#define CHECK(c, ...) do { if (c) g_pass++; else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

/* ------------------------------------------------------------------ stubs */
int g_log_level;
void log_line(const char *fmt, ...) { (void)fmt; }
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); exit(2); }
u8 *g_mem, *g_ram, *g_spr;
u64 g_gs_frame;
static u8 regs[0x10000];
static u32 out[1024]; static int n_out, raised[10];
static void sent(const u8 *qw, u32 qwc) { for (u32 i = 0; i < qwc && n_out < 1024; i++) memcpy(&out[n_out++], qw + i * 16, 4); }
void vif_write(int n, const u32 *w, u32 count) { (void)n; sent((const u8 *)w, count / 4); }
void gif_write_path3(const u8 *qw, u32 qwc) { sent(qw, qwc); }
void hw_path3_sent(u32 qwc) { (void)qwc; }
void gif_vif1_idle(void) {}
u32 gif_read_local(u8 *dst, u32 qwc) { (void)dst; return qwc; }
void ipu_in(const u8 *qw, u32 qwc) { (void)qw; (void)qwc; }
void ipu_out(u8 *qw, u32 qwc) { (void)qw; (void)qwc; }
void k_dmac_raise(int ch) { raised[ch]++; }
VU g_vu[2];
const Ps2Game g_game;
int iop_core_load(const char *path, const u8 *irx, u32 size, const char *args, u32 argsize) { (void)path; (void)irx; (void)size; (void)args; (void)argsize; return -1; }
u8 g_iop_ram[0x200000];
void iop_core_run(void) {}
static u8 vu0_micro[4096], vu0_data[4096];
static int ran_n; static u32 ran_pc;
void vu_run(int n, u32 pc) { ran_n = n; ran_pc = pc; g_vu[0].vi[3] += 1; g_vu[0].vf[4].f[1] = 9; g_vu[0].clip = 0x123; }
static u8 disc[8192]; static u32 disc_size;
int cd_find(const char *path, u32 *lsn, u32 *size) { if (strcmp(path, "\\PROG.ELF;1")) return -1; *lsn = 0; *size = disc_size; return 0; }
int cd_read(u32 lsn, u32 count, void *dst) { memcpy(dst, disc + lsn * 2048, (size_t)count * 2048); return 0; }

#define R(o) (*(u32 *)(regs + (o)))
static void put(u8 *p, u32 a, u32 b) { memcpy(p, &a, 4); memcpy(p + 4, &b, 4); }
static void reset(void) { memset(regs, 0, sizeof regs); memset(g_mem, 0, 0x100000); memset(g_spr, 0, SPR_SIZE); n_out = 0; memset(raised, 0, sizeof raised); }
enum { GIF = 0xa000, FROM = 0xd000, CHCR = 0, MADR = 0x10, QWC = 0x20, TADR = 0x30, SADR = 0x80 };
#define TAG(id, qwc) ((u32)(id) << 28 | (qwc))

static void test_chain(void) {
    for (int mode = 1; mode <= 3; mode += 2) {                       /* the reserved mode runs as a chain too */
        reset();
        put(g_ram + 0x1000, TAG(1, 1), 0); put(g_ram + 0x1010, 11, 0);
        put(g_ram + 0x1020, TAG(3, 1), 0x2000); put(g_ram + 0x2000, 22, 0);
        put(g_ram + 0x1030, TAG(7, 1), 0); put(g_ram + 0x1040, 33, 0);
        R(GIF + TADR) = 0x1000; R(GIF + CHCR) = 0x101 | (u32)mode << 2;
        dmac_start(regs, 2);
        CHECK(n_out == 3 && out[0] == 11 && out[1] == 22 && out[2] == 33, "mode %d: %d sent", mode, n_out);
        CHECK(R(GIF + TADR) == 0x1030 && !(R(GIF + CHCR) & 0x100) && raised[2] == 1, "mode %d: ended with TADR %x", mode, R(GIF + TADR));
    }
}

/* n qwords from the scratchpad into the ring */
static void fill(u32 n) { R(FROM + QWC) = n; R(FROM + CHCR) = 0x100; dmac_start(regs, 8); }
static void test_mfifo(void) {
    reset();
    R(0xe000) = 1 | 3 << 2;                                          /* DMAE, MFD = GIF */
    R(0xe040) = 0x70; R(0xe050) = 0x4000;                            /* 8 qwords at 0x4000 */
    R(FROM + MADR) = R(GIF + TADR) = 0x4000;
    R(GIF + CHCR) = 0x105;
    dmac_start(regs, 2);
    CHECK((R(GIF + CHCR) & 0x100) && !raised[2] && !n_out, "an empty ring: the drain waits");
    CHECK(R(0xe010) & 1u << 14, "an empty ring sets MEIS");
    put(g_spr, TAG(1, 3), 0); put(g_spr + 16, 1, 0); put(g_spr + 32, 2, 0); put(g_spr + 48, 3, 0);
    fill(2);
    CHECK(!n_out && !raised[2], "half a packet: still waiting (%d sent)", n_out);
    fill(2);
    CHECK(n_out == 3 && out[2] == 3 && R(GIF + TADR) == 0x4040 && !raised[2], "the rest came: %d sent, TADR %x", n_out, R(GIF + TADR));
    /* a ref out of the ring, then a packet across its end */
    put(g_ram + 0x9000, 77, 0);
    put(g_spr + 64, TAG(3, 1), 0x9000);
    put(g_spr + 80, TAG(1, 4), 0); for (u32 i = 0; i < 4; i++) put(g_spr + 96 + i * 16, 50 + i, 0);
    fill(6);
    CHECK(n_out == 8 && out[3] == 77 && out[4] == 50 && out[7] == 53, "ref and wrap: %d sent, %u %u %u", n_out, out[3], out[4], out[7]);
    CHECK(*(u32 *)(g_ram + 0x4000) == 52 && !*(u32 *)(g_ram + 0x4080), "the ring wrapped in memory");
    CHECK(R(FROM + MADR) == 0x4020, "channel 8's address stays in the ring: %x", R(FROM + MADR));
    put(g_spr + 160, TAG(7, 0), 0);
    fill(1);
    CHECK(raised[2] == 1 && !(R(GIF + CHCR) & 0x100), "the end tag finishes the drain");
    CHECK(raised[8] == 4, "channel 8 raised %d times", raised[8]);
    /* a packet that fills the ring to its last qword: the write address is TADR again, and it isn't empty */
    n_out = 0; R(FROM + SADR) = 0; R(FROM + MADR) = R(GIF + TADR) = 0x4000; R(GIF + CHCR) = 0x105;
    dmac_start(regs, 2);
    put(g_spr, TAG(1, 7), 0); for (u32 i = 0; i < 7; i++) put(g_spr + 16 + i * 16, 60 + i, 0);
    fill(8);
    CHECK(n_out == 7 && out[6] == 66 && R(GIF + TADR) == 0x4000 && (R(GIF + CHCR) & 0x100), "a full ring drains: %d sent, TADR %x", n_out, R(GIF + TADR));
}

static u32 lower(u32 dest, u32 t, u32 s, u32 op) { return 0x4a000000u | dest << 21 | t << 16 | s << 11 | (op & 0x7c) << 4 | 0x3c | (op & 3); }
static u32 alu(u32 d, u32 s, u32 t, u32 f) { return 0x4a000000u | t << 16 | s << 11 | d << 6 | f; }
static void test_macro(int print) {
    static CPU cpu; CPU *c = &cpu;
    g_vu[0].micro = vu0_micro; g_vu[0].data = vu0_data; g_vu[0].micro_size = g_vu[0].data_size = 4096;
    const u32 words[] = { alu(3, 1, 2, 0x30), alu(3, 1, 2, 0x31), alu(0x1f, 1, 3, 0x32), alu(3, 1, 2, 0x34), alu(3, 1, 2, 0x35),
        lower(15, 5, 1, 0x34), lower(8, 1, 5, 0x35), lower(15, 5, 1, 0x36), lower(8, 1, 5, 0x37), lower(2, 3, 5, 0x3c), lower(15, 5, 1, 0x3d),
        lower(4, 3, 1, 0x3e), lower(4, 3, 1, 0x3f), lower(8, 5, 0, 0x40), lower(8, 5, 0, 0x41), lower(0, 0, 5, 0x42), lower(0, 0, 5, 0x43),
        0x4a000038u | 5u << 6, 0x4a000039u };
    static const char *const names[] = { "viadd", "visub", "viaddi", "viand", "vior", "vlqi", "vsqi", "vlqd", "vsqd", "vmtir", "vmfir",
        "vilwr", "viswr", "vrnext", "vrget", "vrinit", "vrxor", "vcallms", "vcallmsr" };
    if (print) { for (int i = 0; i < 19; i++) printf("%08x %s\n", words[i], names[i]); return; }
#define RESET() do { memset(c, 0, sizeof *c); c->vf[0].f[3] = 1; c->vi[1] = 7; c->vi[2] = 0xfffe; memset(vu0_data, 0, 4096); } while (0)
#define DO(i) vu0_macro(c, words[i])
    RESET(); DO(0); CHECK(c->vi[3] == 5, "viadd %x", c->vi[3]);
    RESET(); DO(1); CHECK(c->vi[3] == 9, "visub %x", c->vi[3]);
    RESET(); DO(2); CHECK(c->vi[3] == 6, "viaddi -1: %x", c->vi[3]);
    RESET(); DO(3); CHECK(c->vi[3] == 6, "viand %x", c->vi[3]);
    RESET(); DO(4); CHECK(c->vi[3] == 0xffff, "vior %x", c->vi[3]);
    RESET(); vu0_macro(c, alu(0, 1, 2, 0x30)); CHECK(c->vi[0] == 0, "vi0 stays 0");
    u32 *q = (u32 *)vu0_data;
    RESET(); q[7 * 4 + 2] = 99; DO(5); CHECK(c->vf[5].w[2] == 99 && c->vi[1] == 8, "vlqi %u, vi1 %u", c->vf[5].w[2], c->vi[1]);
    RESET(); c->vf[5].w[0] = 42; c->vf[5].w[1] = 43; DO(6); CHECK(q[28] == 42 && q[29] == 0 && c->vi[1] == 8, "vsqi.x");
    RESET(); q[6 * 4 + 3] = 98; DO(7); CHECK(c->vf[5].w[3] == 98 && c->vi[1] == 6, "vlqd");
    RESET(); c->vf[5].w[0] = 41; DO(8); CHECK(q[24] == 41 && c->vi[1] == 6, "vsqd.x");
    RESET(); c->vi[1] = 0x107; c->vf[5].w[0] = 40; DO(6); CHECK(q[28] == 40 && c->vi[1] == 0x108, "VU0 data wraps at 4 KB");
    RESET(); c->vf[5].w[2] = 0x12345678; DO(9); CHECK(c->vi[3] == 0x5678, "vmtir z %x", c->vi[3]);
    RESET(); c->vi[1] = 0x8000; DO(10); CHECK(c->vf[5].w[0] == 0xffff8000u && c->vf[5].w[3] == 0xffff8000u, "vmfir sign");
    RESET(); q[29] = 0x1abcd; DO(11); CHECK(c->vi[3] == 0xabcd, "vilwr.y %x", c->vi[3]);
    RESET(); c->vi[3] = 0xbeef; DO(12); CHECK(q[29] == 0xbeef && q[28] == 0, "viswr.y");
    RESET(); c->vi[20] = 0x3f800011u; DO(13); CHECK(c->vi[20] == 0x3f800023u && c->vf[5].w[0] == 0x3f800023u, "vrnext %x", c->vi[20]);
    DO(14); CHECK(c->vf[5].w[0] == 0x3f800023u && c->vf[5].w[1] == 0, "vrget.x");
    RESET(); c->vf[5].w[0] = 0xffc00001u; DO(15); CHECK(c->vi[20] == 0x3fc00001u, "vrinit %x", c->vi[20]);
    DO(16); CHECK(c->vi[20] == 0x3f800000u, "vrxor %x", c->vi[20]);
    RESET(); c->vi[3] = 4; c->vf[4].f[0] = 2; DO(17);
    CHECK(ran_n == 0 && ran_pc == 40 && c->vi[3] == 5 && c->vf[4].f[0] == 2 && c->vf[4].f[1] == 9 && c->vi[18] == 0x123, "vcallms: pc %u", ran_pc);
    c->vi[27] = 3; DO(18); CHECK(ran_pc == 24, "vcallmsr: pc %u", ran_pc);
}

static void w32(u32 at, u32 v) { memcpy(disc + at, &v, 4); }
static void test_loadelf(void) {
    static u8 in[512], o[16]; u32 n = 16; s32 err; u32 entry;
    memset(disc, 0, sizeof disc); memset(g_ram + 0x90000, 0xee, 0x100);
    memcpy(disc, "\177ELF", 4); disc[0x12] = 8; w32(0x18, 0x90010); w32(0x1c, 0x34); w32(0x20, 0x200);
    disc[0x2a] = 32; disc[0x2c] = 1; disc[0x2e] = 40; disc[0x30] = 3; disc[0x32] = 2;
    w32(0x34, 1); w32(0x38, 0x100); w32(0x3c, 0x90000); w32(0x44, 8); w32(0x48, 64);              /* a segment, 8 of 64 bytes in the file */
    memcpy(disc + 0x100, "SEGMENT!", 8);
    w32(0x228, 1); w32(0x228 + 12, 0x90040); w32(0x228 + 16, 0x104); w32(0x228 + 20, 4);           /* section 1: ".part" */
    w32(0x250 + 16, 0x300); w32(0x250 + 20, 16); memcpy(disc + 0x300, "\0.part\0", 7);              /* section 2: the names */
    disc_size = 0x400;
    w32(0x200 , 7); w32(0x204, 8); w32(0x20c, 0x90000); w32(0x210, 0x9999); w32(0x214, 0x20); memcpy(disc + 0x307, ".bss", 5);   /* section 0: no data */
    strcpy((char *)in + 8, "cdrom0:\\PROG.ELF;1"); strcpy((char *)in + 260, "all");
#define LOAD() do { memset(o, 0, 16); rpc_loadfile(1, in, sizeof in, o, &n, 0); memcpy(&entry, o, 4); memcpy(&err, o + 12, 4); } while (0)
    LOAD(); CHECK(entry == 0x90010 && err == 0 && !memcmp(g_ram + 0x90000, "SEGMENT!\xee", 9), "all: entry %x, error %d", entry, err);
    strcpy((char *)in + 260, ".part");
    LOAD(); CHECK(entry == 0x90010 && !memcmp(g_ram + 0x90040, "ENT!\xee", 5), "a section: entry %x, error %d", entry, err);
    strcpy((char *)in + 260, ".bss");
    LOAD(); CHECK(entry == 0x90010 && !memcmp(g_ram + 0x90000, "SEGMENT!\xee", 9), "a section without data: entry %x, error %d", entry, err);
    strcpy((char *)in + 260, ".none");
    LOAD(); CHECK(entry == 0 && err == -201, "no such section: %d", err);
    strcpy((char *)in + 260, "all"); w32(0x44, 0x1000);
    LOAD(); CHECK(entry == 0 && err == -201, "a segment past the file: %d", err);
    strcpy((char *)in + 8, "cdrom0:\\NONE.ELF;1");
    LOAD(); CHECK(entry == 0 && err == -203, "no such file: %d", err);
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) { test_macro(1); return 0; }
    g_mem = g_ram = calloc(1, RAM_SIZE); g_spr = calloc(1, SPR_SIZE);
    test_chain(); test_mfifo(); test_macro(0); test_loadelf();
    printf("dma_vu0_test: %d checks, %d failed\n", g_pass + g_fail, g_fail);
    return g_fail != 0;
}
