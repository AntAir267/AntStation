/* Runs the toy program erx_check.py translated (python2/tests/erx_make.py: main.elf at 0x100000 and mod.erx placed
   at 0x207f80), with python2/runtime/erx.c doing the run-time half: the module is placed, relocated and linked
   from its file into EE memory and must give the bytes the build translated (images/mod.bin, and the hash in
   erx_table.c); then main() runs translated: a call through the main image's linked stub into the module, an
   indirect call (jalr) found through the module's dispatch range (ee.h guest_ranges), a relocated jal, and a call
   back through the module's own stub. Built once per translation (gen_plain, gen_excl).
     erx_test TOYDIR GENDIR EXPECTED     prints "erx test: N checks, 0 failed" */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mem.h"
#include "kernel.h"
#include "erx.h"
#include "funcs.h"

int g_log_level = 1;
void log_line(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap); }
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); fputs("fatal: ", stdout); vprintf(fmt, ap); putchar('\n'); va_end(ap); exit(3); }
guest_fn_t guest_fn_slow(u32 a) {                 /* as runtime/kernel.c: the other images' ranges, else fatal */
    const guest_fn_t f = guest_fn_ranges(a);
    if (f) return f;
    fatal("no translated function at %08x", a);
}
void guest_syscall(CPU *c, u32 pc) { (void)c; fatal("syscall at %08x", pc); }
void guest_break(CPU *c, u32 pc, u32 code) { (void)c; fatal("break %u at %08x (an unlinked stub?)", code, pc); }
_Noreturn void guest_unimpl(u32 pc, u32 w) { fatal("unimpl %08x at %08x", w, pc); }
_Noreturn void guest_felloff(u32 pc) { fatal("fell off at %08x", pc); }
void guest_ei(CPU *c) { (void)c; }
void guest_di(CPU *c) { (void)c; }
volatile int g_irq_due;
void irq_check(CPU *c) { (void)c; g_irq_due = 0; }
u32 cop0_read(CPU *c, int n) { return c->cop0[n]; }
void cop0_write(CPU *c, int n, u32 v) { c->cop0[n] = v; }
int cop0_cond(CPU *c) { (void)c; return 1; }
int vu0_busy(CPU *c) { (void)c; return 0; }
u32 vu0_cfc2(CPU *c, int n) { return c->vi[n]; }
void vu0_ctc2(CPU *c, int n, u32 v) { c->vi[n] = v; }
#define HW_BAD(a) (fatal("hw access %08x", a), 0)
u8 hw_read8(u32 a) { return HW_BAD(a); }
u16 hw_read16(u32 a) { return HW_BAD(a); }
u32 hw_read32(u32 a) { return HW_BAD(a); }
u64 hw_read64(u32 a) { return HW_BAD(a); }
void hw_read128(u32 a, Q *q) { (void)q; HW_BAD(a); }
void hw_write8(u32 a, u8 v) { (void)v; HW_BAD(a); }
void hw_write16(u32 a, u16 v) { (void)v; HW_BAD(a); }
void hw_write32(u32 a, u32 v) { (void)v; HW_BAD(a); }
void hw_write64(u32 a, u64 v) { (void)v; HW_BAD(a); }
void hw_write128(u32 a, const Q *q) { (void)q; HW_BAD(a); }

static int checks, failed;
static void check(int ok, const char *what, long long got, long long want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %#llx, want %#llx)\n", what, got, want); }
}
#define EQ(got, want, what) do { long long g_ = (long long)(got), w_ = (long long)(want); check(g_ == w_, what, g_, w_); } while (0)

static u8 *slurp(const char *dir, const char *name, u32 *n) {
    char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) { printf("can't read %s\n", p); exit(2); }
    static u8 bufs[3][1 << 16]; static int k;
    u8 *b = bufs[k++ % 3];
    *n = (u32)fread(b, 1, sizeof bufs[0], f);
    fclose(f);
    return b;
}

int main(int argc, char **argv) {
    if (argc < 4) { printf("usage: erx_test TOYDIR GENDIR EXPECTED\n"); return 2; }
    const u32 expected = (u32)strtoul(argv[3], NULL, 0);
    mem_init();
    /* the main image, as the PS2 loader leaves it (its stub not linked yet) */
    u32 n;
    const u8 *e = slurp(argv[1], "main.elf", &n);
    u32 phoff, off, va, fsz; u16 phnum;
    memcpy(&phoff, e + 0x1c, 4); memcpy(&phnum, e + 0x2c, 2);
    for (int i = 0; i < phnum; i++) {
        memcpy(&off, e + phoff + i * 32 + 4, 4); memcpy(&va, e + phoff + i * 32 + 8, 4); memcpy(&fsz, e + phoff + i * 32 + 16, 4);
        memcpy(g_ram + va, e + off, fsz);
    }
    EQ(&erx_n_images ? erx_n_images : 0, 2, "the build records two images");
    const ErxImage *im = erx_image("mod");
    check(im && im->erx && im->addr == 0x207f80, "the module's build address", im ? im->addr : 0, 0x207f80);
    /* the module from its file, placed and linked by erx.c: the build's bytes */
    u32 fn;
    const u8 *file = slurp(argv[1], "mod.erx", &fn);
    const u32 entry = erx_load_bytes("mod", file, fn);
    EQ(entry, 0x207f80, "the module's entry");
    u32 bn;
    const u8 *built = slurp(argv[2], "images/mod.bin", &bn);
    EQ(bn, 0x100, "the build's image size");
    check(!memcmp(g_ram + 0x207f80, built, bn), "erx.c places, relocates and links the module to the build's bytes", g_ram[0x207f80], built[0]);
    u32 w; memcpy(&w, g_ram + 0x207f88, 4);
    EQ(w, 0x3c080021, "HI16 rounded up for a negative LO16 half");
    memcpy(&w, g_ram + 0x207f8c, 4);
    EQ(w, 0x8d098000, "LO16");
    memcpy(&w, g_ram + 0x207fe0, 4);
    EQ(w, 0x08000000u | (0x100040u >> 2), "the module's import stub jumps to host()");
    /* the boot program would link its own stubs; erx_link does it here */
    int left = -1;
    EQ(erx_link(0x100000, 0x100200, &left), 1, "the main image's stub links at run time");
    EQ(left, 0, "nothing left unlinked");
    memcpy(&w, g_ram + 0x100080, 4);
    EQ(w, 0x08000000u | (0x207f80u >> 2), "the main image's stub jumps to modA");
    check(guest_fn_ranges(0x207fc0) != 0, "modB is found through the module's dispatch range", 0, 1);
    EQ((long long)(guest_fn_ranges(0x100040) != 0), 0, "the main image is not in the range list");
    /* run main() translated */
    static CPU cpu;
    cpu.r[29].d[0] = 0x01f00000;
    cpu.r[31].d[0] = 0;
    f_00100000(&cpu);
    memcpy(&w, g_ram + 0x180000, 4);
    EQ(w, expected, "main() = host(modC(5)) through both images");
    printf("erx test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
