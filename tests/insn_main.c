/* Runs the translated instruction test (tools/insntest.py) natively and prints what it writes
   to the EE serial port, like PCSX2's EE console. Usage: insn_test insn.elf */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include "mem.h"

extern void (*const insn_entry)(CPU *);
static CPU cpu;

guest_fn_t guest_fn_slow(u32 a) { fprintf(stderr, "no function at %08x\n", a); exit(2); }
void guest_syscall(CPU *c, u32 pc) { (void)pc; fflush(stdout); exit((int)c->r[3].d[0] == 4 ? 0 : 3); }
void guest_break(CPU *c, u32 pc, u32 code) { (void)c; fprintf(stderr, "break %08x %u\n", pc, code); exit(2); }
_Noreturn void guest_unimpl(u32 pc, u32 w) { fprintf(stderr, "unimpl %08x %08x\n", pc, w); exit(2); }
_Noreturn void guest_felloff(u32 pc) { fprintf(stderr, "fell off at %08x\n", pc); exit(2); }
void guest_ei(CPU *c) { (void)c; }
volatile int g_irq_due;                       /* the translator emits IRQ_CHECK at back-edges */
void irq_check(CPU *c) { (void)c; g_irq_due = 0; }
void guest_di(CPU *c) { (void)c; }
u32 cop0_read(CPU *c, int n) { return c->cop0[n]; }
void cop0_write(CPU *c, int n, u32 v) { c->cop0[n] = v; }
int cop0_cond(CPU *c) { (void)c; return 1; }
int vu0_busy(CPU *c) { (void)c; return 0; }
u32 vu0_cfc2(CPU *c, int n) { return c->vi[n]; }
void vu0_ctc2(CPU *c, int n, u32 v) { c->vi[n] = n == 18 ? v & 0xffffff : v; }

#define HW_BAD(a) (fprintf(stderr, "hw access %08x\n", a), exit(2), 0)
u8 hw_read8(u32 a) { return HW_BAD(a); }
u16 hw_read16(u32 a) { return HW_BAD(a); }
u32 hw_read32(u32 a) { return HW_BAD(a); }
u64 hw_read64(u32 a) { return HW_BAD(a); }
void hw_read128(u32 a, Q *q) { (void)q; HW_BAD(a); }
void hw_write8(u32 a, u8 v) { if ((a & 0x1fffffff) == 0x1000f180) putchar(v); else HW_BAD(a); }
void hw_write16(u32 a, u16 v) { (void)v; HW_BAD(a); }
void hw_write32(u32 a, u32 v) { (void)v; HW_BAD(a); }
void hw_write64(u32 a, u64 v) { (void)v; HW_BAD(a); }
void hw_write128(u32 a, const Q *q) { (void)q; HW_BAD(a); }

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    static u8 elf[16 << 20];
    size_t n = fread(elf, 1, sizeof elf, f);
    fclose(f);
    mem_init();
    u32 phoff, off, va, fsz; u16 phnum;
    memcpy(&phoff, elf + 0x1c, 4); memcpy(&phnum, elf + 0x2c, 2);
    for (int i = 0; i < phnum; i++) {
        memcpy(&off, elf + phoff + i * 32 + 4, 4); memcpy(&va, elf + phoff + i * 32 + 8, 4); memcpy(&fsz, elf + phoff + i * 32 + 16, 4);
        if (off + fsz <= n) memcpy(g_ram + va, elf + off, fsz);
    }
    /* PS2-like float mode: denormals flush to zero; rounding from INSN_RC (nearest|chop) */
    unsigned m = _mm_getcsr() | _MM_FLUSH_ZERO_ON | _MM_DENORMALS_ZERO_ON;
    const char *rc = getenv("INSN_RC");
    if (rc && !strcmp(rc, "chop")) m = (m & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO;
    _mm_setcsr(m);
    VF0_FIX(&cpu);
    insn_entry(&cpu);
    return 4;
}
