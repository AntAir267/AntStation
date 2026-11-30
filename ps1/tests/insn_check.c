/* PS1 instruction check, the translated side (ps1/tools/insncheck.py writes the cases; ps1/tests/ps1.mk builds).
   Every case runs from STATES register states through the C that psxc.py made and through the oracle
   (insn_oracle.c), and every general register, HI/LO, COP0, the GTE registers and the 4 KB buffer are compared.
   Prints "ps1 insn check: N cases x M states, F failed" and each failing case's first difference. Our own code. */
#include <stdio.h>
#include <stdlib.h>
#include "cpu.h"
#include "funcs.h"
#include "insn_check.h"
#include "cases.h"

#ifndef STATES
#define STATES 64
#endif

static u8 ram[PS1_RAM_SIZE];
u8 *ps1_ram = ram;
u8 *ps1_scratch_ptr;                 /* no scratchpad in the check */
u32 ps1_text_lo, ps1_text_hi;
const u32 *ps1_text_code;
static int bad_access;

u32 ps1_read8(u32 a) { bad_access = 1; fprintf(stderr, "read8 %08x outside RAM\n", a); return 0; }
u32 ps1_read16(u32 a) { bad_access = 1; fprintf(stderr, "read16 %08x outside RAM\n", a); return 0; }
u32 ps1_read32(u32 a) { bad_access = 1; fprintf(stderr, "read32 %08x outside RAM\n", a); return 0; }
void ps1_write8(u32 a, u32 v) { (void)v; bad_access = 1; fprintf(stderr, "write8 %08x outside RAM\n", a); }
void ps1_write16(u32 a, u32 v) { (void)v; bad_access = 1; fprintf(stderr, "write16 %08x outside RAM\n", a); }
void ps1_write32(u32 a, u32 v) { (void)v; bad_access = 1; fprintf(stderr, "write32 %08x outside RAM\n", a); }

u32 cop0_read(CPU *c, int r) { return r == 15 ? 2u : c->cop0[r]; }
void cop0_write(CPU *c, int r, u32 v) { c->cop0[r] = v; }
void cop0_rfe(CPU *c) { c->cop0[12] = (c->cop0[12] & ~0xfu) | ((c->cop0[12] >> 2) & 0xfu); }

static int unknown;
static void sentinel(CPU *c) { (void)c; }
static void lost(CPU *c) { (void)c; unknown = 1; }
guest_fn_t guest_fn_slow(u32 a) {
    if (a == TEST_SENT) return sentinel;
    fprintf(stderr, "jump to unknown guest address %08x\n", a);
    return lost;
}
void guest_syscall(CPU *c, u32 pc) { (void)c; (void)pc; unknown = 1; }
void guest_break(CPU *c, u32 pc, u32 code) { (void)c; (void)pc; (void)code; unknown = 1; }
void guest_unimpl(CPU *c, u32 pc, u32 w) { (void)c; fprintf(stderr, "UNIMPL %08x: %08x\n", pc, w); unknown = 1; }
void guest_fell_off(CPU *c, u32 pc) { (void)c; fprintf(stderr, "fell off at %08x\n", pc); unknown = 1; }
void ps1_event(CPU *c) { c->next_event = INT64_MAX; }

/* xorshift: the same states every run */
static u64 rng = 0x9e3779b97f4a7c15ull;
static u32 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (u32)(rng >> 16); }
static u32 value(void) {
    static const u32 edge[] = { 0, 1, 2, 3, 0xffffffffu, 0x80000000u, 0x7fffffffu, 0x8000u, 0x7fffu, 0xffff8000u, 0xffu, 0x100u,
                                31, 32, 0xfffffffeu, 0x00010000u };
    const u32 k = rnd() & 7;
    if (k == 0) return edge[rnd() % (sizeof edge / sizeof edge[0])];
    if (k == 1) return rnd() & 0xff;
    if (k == 2) return (u32)(s32)(s16)rnd();
    return rnd() ^ (rnd() << 16);
}

static void make_state(TestState *s, const TestCase *t, int k) {
    for (int i = 0; i < 32; i++) s->r[i] = value();
    s->r[0] = 0;
    s->hi = value();
    s->lo = value();
    for (int i = 0; i < 32; i++) { s->cop0[i] = value(); s->gd[i] = value(); s->gc[i] = value(); }
    for (u32 i = 0; i < BUF_SIZE; i++) s->buf[i] = (u8)rnd();
    if ((t->flags & F_EQ) && t->eqa) {
        if ((k & 3) == 1 && t->eqb) s->r[t->eqb] = s->r[t->eqa];
        if ((k & 3) == 2) s->r[t->eqa] = 0;
    }
    if ((t->flags & F_MEM) && t->base) {
        u32 off = (rnd() % 0x600u) - 0x300u;
        off &= (t->flags & F_ALIGN4) ? ~3u : (t->flags & F_ALIGN2) ? ~1u : ~0u;
        if (!(t->flags & (F_ALIGN4 | F_ALIGN2))) off = (off & ~3u) | (u32)(k & 3);   /* every byte offset */
        s->r[t->base] = BUF_ADDR + 0x800u + off - (u32)t->imm;
    }
}

static int compare(const TestCase *t, int k, const TestState *want, const CPU *c, const u8 *buf) {
    char what[64] = "";
    u32 g = 0, w = 0;
    for (int i = 1; i < 32 && !what[0]; i++) if (c->r[i] != want->r[i]) { snprintf(what, sizeof what, "r%d", i); g = c->r[i]; w = want->r[i]; }
    if (!what[0] && c->hi != want->hi) { snprintf(what, sizeof what, "hi"); g = c->hi; w = want->hi; }
    if (!what[0] && c->lo != want->lo) { snprintf(what, sizeof what, "lo"); g = c->lo; w = want->lo; }
    for (int i = 0; i < 32 && !what[0]; i++) if (c->cop0[i] != want->cop0[i]) { snprintf(what, sizeof what, "cop0 %d", i); g = c->cop0[i]; w = want->cop0[i]; }
    for (int i = 0; i < 32 && !what[0]; i++) if (c->gte_d[i] != want->gd[i]) { snprintf(what, sizeof what, "gte data %d", i); g = c->gte_d[i]; w = want->gd[i]; }
    for (int i = 0; i < 32 && !what[0]; i++) if (c->gte_c[i] != want->gc[i]) { snprintf(what, sizeof what, "gte ctrl %d", i); g = c->gte_c[i]; w = want->gc[i]; }
    for (u32 i = 0; i < BUF_SIZE && !what[0]; i++) if (buf[i] != want->buf[i]) { snprintf(what, sizeof what, "buffer +%#x", i); g = buf[i]; w = want->buf[i]; }
    if (!what[0]) return 0;
    printf("FAIL %08x %-48s state %2d: %s = %08x, oracle %08x\n", t->entry, t->name, k, what, g, w);
    return 1;
}

int main(void) {
    const int n = (int)(sizeof test_cases / sizeof test_cases[0]);
    oracle_load_image(test_image, TEST_WORDS, TEST_BASE);
    memcpy(ram + (TEST_BASE & (PS1_RAM_SIZE - 1)), test_image, sizeof test_image);
    ps1_text_lo = guest_text_start;          /* armed over the test image itself (RAM always matches) */
    ps1_text_hi = guest_text_end;
    ps1_text_code = (const u32 *)(ram + (guest_text_start & (PS1_RAM_SIZE - 1)));
    int failed = 0, oracle_err = 0;
    static TestState s, want;
    for (int i = 0; i < n; i++) {
        const TestCase *t = &test_cases[i];
        int bad = 0;
        for (int k = 0; k < STATES && !bad; k++) {
            make_state(&s, t, k);
            want = s;
            if (oracle_run(&want, t->entry, TEST_SENT)) { printf("ORACLE %08x %s: stopped\n", t->entry, t->name); oracle_err++; bad = 1; break; }
            CPU c;
            memset(&c, 0, sizeof c);
            memcpy(c.r, s.r, sizeof c.r);
            c.hi = s.hi; c.lo = s.lo;
            memcpy(c.cop0, s.cop0, sizeof c.cop0);
            memcpy(c.gte_d, s.gd, sizeof c.gte_d);
            memcpy(c.gte_c, s.gc, sizeof c.gte_c);
            c.next_event = INT64_MAX;
            memcpy(ram + (BUF_ADDR & (PS1_RAM_SIZE - 1)), s.buf, BUF_SIZE);
            unknown = bad_access = 0;
            guest_fn(t->entry)(&c);
            if (unknown || bad_access) { printf("FAIL %08x %s state %d: left the case\n", t->entry, t->name, k); bad = 1; break; }
            bad = compare(t, k, &want, &c, ram + (BUF_ADDR & (PS1_RAM_SIZE - 1)));
        }
        failed += bad;
    }
    printf("ps1 insn check: %d cases x %d states, %d failed, %d oracle errors\n", n, STATES, failed, oracle_err);
    return failed || oracle_err;
}
