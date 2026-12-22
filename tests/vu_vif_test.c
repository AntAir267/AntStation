/* Test cases (instruction words and expected values) from ps2-native-recomp
   tests/test_vu_regression.cpp and tests/vif_cycle.cpp, commit 9b0eef1, MIT,
   Copyright (c) 2026 Samir Nuri, Copyright (c) 2026 exoteric33.

   Standalone regression checks for runtime/vu1.c (micro-mode interpreter) and runtime/vif.c.
   The harness is our own; only the test data comes from the files above. Build:
     clang-20 -O1 -g -fno-strict-aliasing -fwrapv -march=x86-64-v2 -Wall -I runtime \
       tests/vu_vif_test.c runtime/vu1.c runtime/vif.c -o work/vutest/vu_vif_test -lm */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include "kernel.h"
#include "dmac.h"
#include "vu.h"

int vif_reg_read(u32 phys, u32 *out);
int vif_reg_write(u32 phys, u32 val);

/* ------------------------------------------------------------------ stubs for the runtime */
int g_log_level = 0;
static int g_log_count;
void log_line(const char *fmt, ...) {
    if (++g_log_count > 50) return;
    va_list ap; va_start(ap, fmt);
    fputs("    [log] ", stdout); vprintf(fmt, ap); fputc('\n', stdout);
    va_end(ap);
}
_Noreturn void fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr); exit(2);
}
static int g_irqs;
void k_irq_raise(int cause) { (void)cause; g_irqs++; }
static int g_kicks; static u32 g_kick_at, g_kick_word;    /* the last XGKICK: its address and the first word there */
void gif_path1(const u8 *vu1_mem, u32 qw_addr) { g_kicks++; g_kick_at = qw_addr; memcpy(&g_kick_word, vu1_mem + (qw_addr & 0x3ffu) * 16, 4); }
void gif_path2(const u8 *qw, u32 qwc) { (void)qw; (void)qwc; }
void gif_mask_path3(int on) { (void)on; }
int giflog_on(void) { return 0; }                    /* dmac.c's PS2_GIFLOG switch, not linked here */

/* ------------------------------------------------------------------ helpers */
static int g_pass, g_fail;
static void result(int ok, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("%s  ", ok ? "PASS" : "FAIL"); vprintf(fmt, ap); putchar('\n');
    va_end(ap);
    if (ok) g_pass++; else g_fail++;
}

typedef struct { u32 lo, hi; } Pair;

/* fresh registers (vf0 = 0,0,0,1), cleared memory, the program at 0 */
static void vu_load(int n, const Pair *p, int count) {
    vu_init();
    VU *v = &g_vu[n];
    memset(v->micro, 0, v->micro_size);
    memset(v->data, 0, v->data_size);
    for (int i = 0; i < count; i++) {
        memcpy(v->micro + i * 8, &p[i].lo, 4);
        memcpy(v->micro + i * 8 + 4, &p[i].hi, 4);
    }
    vu_micro_written(n, 0, (u32)count * 8);
}
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ------------------------------------------------------------------ VU cases */
static void vu_test1(int n) {
    static const Pair loop[] = {
        {0x34082800u, 0x01C83B1Bu}, /* FMAND vi8, vi0 */
        {0x80082231u, 0x01C951ECu}, /* ISUB vi8, vi4, vi8 */
        {0x01F73002u, 0x00214218u}, /* LQ vf3, 2(vi3) */
        {0x12073801u, 0x01CA526Bu}, /* ISUBIU vi7, vi7, 1 */
        {0x10063003u, 0x000002FFu}, /* IADDIU vi6, vi6, 3 */
        {0x80081234u, 0x01CC3AFEu}, /* IAND vi8, vi2, vi8 */
        {0x800818F5u, 0x01C7602Eu}, /* IOR vi3, vi3, vi8 */
        {0x0A2337F9u, 0x01CAB93Du}, /* ISW vi3, 0x37F9(vi0) */
        {0x5A003FF7u, 0x000002FFu}, /* IBGTZ vi7 -> 0x00 */
        {0x80635BFCu, 0x0037BAEBu}, /* MFIR (delay slot) */
        {0x8000033Cu, 0x400002FFu}, /* NOP, E */
        {0x8000033Cu, 0x000002FFu}, /* NOP */
    };
    static const u16 init[] = {0x0000, 0x0001, 0x0002, 0x7FFF, 0x8000, 0xFFFF};
    for (int k = 0; k < COUNT(init); k++) {
        vu_load(n, loop, COUNT(loop));
        g_vu[n].vi[7] = init[k]; g_vu[n].vi[6] = 0;
        vu_run(n, 0);
        s16 s = (s16)init[k];
        u16 e6, e7;
        if (init[k] == 0x8000) { e6 = (u16)(32768u * 3u); e7 = 0; }
        else if (s <= 0) { e6 = 3; e7 = (u16)(s - 1); }
        else { e6 = (u16)(s * 3); e7 = 0; }
        u16 g6 = g_vu[n].vi[6], g7 = g_vu[n].vi[7];
        result(g6 == e6 && g7 == e7, "VU%d IBGTZ loop vi7=0x%04x: expected vi7=0x%04x vi6=0x%04x, got vi7=0x%04x vi6=0x%04x",
               n, init[k], e7, e6, g7, g6);
    }
}

static void vu_test2(int n) {
    static const Pair sub[] = {
        {0x42010003u, 0x000002FFu}, /* BAL vi1 -> 0x20 */
        {0x8000033Cu, 0x000002FFu}, /* NOP (delay slot) */
        {0x8000033Cu, 0x400002FFu}, /* return target, E */
        {0x8000033Cu, 0x000002FFu}, /* NOP */
        {0x1002002Au, 0x000002FFu}, /* IADDIU vi2, vi0, 42 */
        {0x48000800u, 0x000002FFu}, /* JR vi1 */
        {0x8000033Cu, 0x000002FFu}, /* NOP (delay slot) */
    };
    vu_load(n, sub, COUNT(sub));
    vu_run(n, 0);
    u16 g1 = g_vu[n].vi[1], g2 = g_vu[n].vi[2];
    result(g2 == 42 && g1 == 2, "VU%d BAL/JR + E bit: expected vi2=42 vi1=0x0002, got vi2=%u vi1=0x%04x", n, g2, g1);
}

static void vu_test3(int n) {
    const u32 ilw_lo = (0x04u << 25) | (2u << 21) | (4u << 16);          /* ILW.z vi4, 0(vi0) */
    const u32 ibeq_lo = (0x28u << 25) | (4u << 16) | (0u << 21) | 0x0002u; /* IBEQ vi4, vi0 -> 0x20 */
    const Pair prog[] = {
        {ilw_lo, 0x000002FFu},
        {ibeq_lo, 0x000002FFu},
        {0x100503E7u, 0x000002FFu}, /* IADDIU vi5, vi0, 999 (delay slot) */
        {0x10020001u, 0x000002FFu}, /* IADDIU vi2, vi0, 1 (fall-through) */
        {0x10030001u, 0x400002FFu}, /* IADDIU vi3, vi0, 1 (target), E */
        {0x8000033Cu, 0x000002FFu}, /* NOP */
    };
    vu_load(n, prog, COUNT(prog));
    g_vu[n].vi[4] = 0x8080; g_vu[n].vi[5] = 0; g_vu[n].vi[2] = 0; g_vu[n].vi[3] = 0;
    vu_run(n, 0);
    VU *v = &g_vu[n];
    int ok = v->vi[4] == 0 && v->vi[2] == 0 && v->vi[3] == 1 && v->vi[5] == 999;
    result(ok, "VU%d ILW -> IBEQ (no branch delay): expected vi4=0 vi2=0 vi3=1 vi5=999, got vi4=0x%04x vi2=%u vi3=%u vi5=%u",
           n, v->vi[4], v->vi[2], v->vi[3], v->vi[5]);
}

static void vu_test4(int n) {
    static const Pair prog[] = {
        {0x10010040u, 0x000002FFu}, /* IADDIU vi1, vi0, 0x40 */
        {0x10020000u, 0x000002FFu}, /* IADDIU vi2, vi0, 0 */
        {0x100310FBu, 0x000002FFu}, /* IADDIU vi3, vi2, 0xFB */
        {0x81E20B7Du, 0x000002FFu}, /* SQI vf1, (vi2++) */
        {0x81E2137Du, 0x000002FFu}, /* SQI vf2, (vi2++) */
        {0x81E21B7Du, 0x000002FFu}, /* SQI vf3, (vi2++) */
        {0x52021FFCu, 0x000002FFu}, /* IBNE vi3, vi2 -> 0x18 */
        {0x81E2237Du, 0x000002FFu}, /* SQI vf4, (vi2++) (delay slot) */
        {0x8000033Cu, 0x400002FFu}, /* NOP, E */
        {0x8000033Cu, 0x000002FFu}, /* NOP */
    };
    vu_load(n, prog, COUNT(prog));
    vu_run(n, 0);
    u16 g2 = g_vu[n].vi[2], g3 = g_vu[n].vi[3];
    result(g2 == 256 && g3 == 251, "VU%d 4x SQI loop: expected vi2=256 vi3=251, got vi2=%u vi3=%u", n, g2, g3);
}

/* ------------------------------------------------------------------ VIF cases */
enum { kData = 0x01002000u, kStcycl = 0x01000000u, kMark = 0x07000000u, kStmask = 0x20000000u, kStcol = 0x31000000u };

static u32 vreg(int n, u32 off) {
    u32 x = 0xdeadbeefu;
    if (!vif_reg_read(0x10003800u + (u32)n * 0x400u + off, &x)) printf("    [vif_reg_read %03x not handled]\n", off);
    return x;
}
static void vif_reset(void) {
    vif_reg_write(0x10003810u, 1);
    vif_reg_write(0x10003c10u, 1);
}
static u32 qword(int n, u32 q, int w) { u32 x; memcpy(&x, g_vu[n].data + q * 16 + w * 4, 4); return x; }
static void clear_vu(int n) { memset(g_vu[n].data, 0, g_vu[n].data_size); }

static u32 sbuf[1200];
/* [STCYCL cycle] [STMASK 0xaaaaaaaa, STCOL 1 2 3 4] UNPACK V4-32 num @0, data words kData+i, MARK mark */
static u32 stream(u32 cycle, int set_cycle, u32 num, u32 data_words, u32 mark, int masked) {
    u32 k = 0;
    if (set_cycle) sbuf[k++] = kStcycl | cycle;
    if (masked) {
        sbuf[k++] = kStmask; sbuf[k++] = 0xAAAAAAAAu;
        sbuf[k++] = kStcol; sbuf[k++] = 1; sbuf[k++] = 2; sbuf[k++] = 3; sbuf[k++] = 4;
    }
    sbuf[k++] = (masked ? 0x7C000000u : 0x6C000000u) | (num << 16);
    for (u32 i = 0; i < data_words; i++) sbuf[k++] = kData + i;
    sbuf[k++] = kMark | mark;
    return k;
}
static void feed(int n, const u32 *w, u32 count, u32 cut) {
    if (!cut || cut >= count) { vif_write(n, w, count); return; }
    vif_write(n, w, cut);
    vif_write(n, w + cut, count - cut);
}

/* an UNPACK with its data and a MARK behind: MARK ran, nothing pending, CYCLE as set */
static void in_step(int n, const char *what, u32 cycle, int set_cycle, u32 num, u32 data_quads, u32 cut) {
    vif_reset();
    clear_vu(n);
    u32 k = stream(cycle, set_cycle, num, data_quads * 4, 0x1234, 0);
    feed(n, sbuf, k, cut);
    u32 mark = vreg(n, 0x30), stat = vreg(n, 0x00), cyc = vreg(n, 0x40), want = set_cycle ? cycle : 0;
    result(mark == 0x1234 && (stat & 3) == 0 && cyc == want,
           "VIF%d %s: expected MARK=0x1234 STAT&3=0 CYCLE=0x%04x, got MARK=0x%x STAT&3=%u CYCLE=0x%04x",
           n, what, want, mark, stat & 3, cyc);
}

static void vif_run(int n) {
    in_step(n, "first UNPACK before any STCYCL", 0, 0, 2, 2, 0);
    {
        u32 a = qword(n, 0, 0), b = qword(n, 0, 3), c = qword(n, 1, 0), d = qword(n, 1, 3), e = qword(n, 2, 0);
        result(a == kData && b == kData + 3 && c == kData + 4 && d == kData + 7,
               "VIF%d first UNPACK before any STCYCL, layout: expected q0.x=%08x q0.w=%08x q1.x=%08x q1.w=%08x, got %08x %08x %08x %08x",
               n, kData, kData + 3, kData + 4, kData + 7, a, b, c, d);
        result(e == 0, "VIF%d first UNPACK before any STCYCL, nothing behind: expected q2.x=0, got %08x", n, e);
    }
    in_step(n, "first UNPACK before any STCYCL, cut inside the data", 0, 0, 2, 2, 4);
    in_step(n, "NUM 91 before any STCYCL", 0, 0, 91, 91, 0);
    in_step(n, "NUM 91 before any STCYCL, cut", 0, 0, 91, 91, 100);

    in_step(n, "STCYCL 0", 0x0000, 1, 8, 8, 0);
    { u32 g = qword(n, 7, 0);
      result(g == kData + 28, "VIF%d STCYCL 0 back to back: expected q7.x=%08x, got %08x", n, kData + 28, g); }

    vif_reset(); clear_vu(n);
    { u32 k = stream(0x0404, 1, 4, 16, 1, 0); feed(n, sbuf, k, 0);
      k = stream(0x0000, 1, 4, 16, 2, 0); feed(n, sbuf, k, 0);
      u32 mark = vreg(n, 0x30), cyc = vreg(n, 0x40);
      result(mark == 2 && cyc == 0, "VIF%d STCYCL 4,4 then STCYCL 0: expected MARK=2 CYCLE=0, got MARK=0x%x CYCLE=0x%04x", n, mark, cyc); }

    vif_reset(); clear_vu(n);
    { u32 k = stream(0x0000, 1, 8, 32, 0x77, 1); feed(n, sbuf, k, 0);
      u32 got[8]; int ok = 1;
      for (u32 q = 0; q < 8; q++) { got[q] = qword(n, q, 0); if (got[q] != (q < 4 ? q + 1 : 4)) ok = 0; }
      result(ok, "VIF%d CYCLE 0 all-column mask: expected 1 2 3 4 4 4 4 4, got %u %u %u %u %u %u %u %u",
             n, got[0], got[1], got[2], got[3], got[4], got[5], got[6], got[7]);
      u32 mark = vreg(n, 0x30);
      result(mark == 0x77, "VIF%d CYCLE 0 all-column mask, MARK ran: expected 0x77, got 0x%x", n, mark); }

    static const u32 wls[2] = {1, 5};
    for (int i = 0; i < 2; i++) {
        u32 wl = wls[i];
        vif_reset(); clear_vu(n);
        u32 w[16], k = 0;
        w[k++] = kStcycl | (wl << 8); w[k++] = kStmask; w[k++] = 0xAAAAAAAAu;
        w[k++] = kStcol; w[k++] = 1; w[k++] = 2; w[k++] = 3; w[k++] = 4;
        static const u32 at[3] = {1, 0x5B, 0xB5};
        for (int j = 0; j < 3; j++) w[k++] = 0x70060000u | at[j];
        w[k++] = kMark | 0x55;
        feed(n, w, k, 0);
        u32 mark = vreg(n, 0x30), stat = vreg(n, 0x00);
        result(mark == 0x55 && (stat & 3) == 0, "VIF%d CL 0 WL %u takes no data, stream in step: expected MARK=0x55 STAT&3=0, got MARK=0x%x STAT&3=%u",
               n, wl, mark, stat & 3);
        u32 a = qword(n, 1, 0), b = qword(n, 0x5B, 0), c = qword(n, 0xB5, 0), d = qword(n, 0xB5 + 4, 0), dw = wl == 5 ? 4u : 1u;
        result(a == 1 && b == 1 && c == 1 && d == dw,
               "VIF%d CL 0 WL %u column fill: expected q1=1 q5B=1 qB5=1 qB9=%u, got %u %u %u %u", n, wl, dw, a, b, c, d);
    }

    in_step(n, "filling CL 1 WL 4, NUM 8 takes 2 qwords", 0x0401, 1, 8, 2, 0);
    in_step(n, "filling CL 1 WL 0, NUM 8 takes 1 qword", 0x0001, 1, 8, 1, 0);
    in_step(n, "skipping CL 4 WL 2, NUM 4 takes 4 qwords", 0x0204, 1, 4, 4, 0);
    { u32 a = qword(n, 4, 0), b = qword(n, 2, 0), c = qword(n, 3, 0);
      result(a == kData + 8 && b == 0 && c == 0,
             "VIF%d skipping CL 4 WL 2 layout: expected q4.x=%08x q2.x=0 q3.x=0, got %08x %08x %08x", n, kData + 8, a, b, c); }
    in_step(n, "normal CL 4 WL 4", 0x0404, 1, 8, 8, 0);
}

/* Our own: the GIF reads a kicked packet one pair later: a store in the next pair is in it, one two pairs on is not; a kick in the
   last pair still goes */
static void vu_test_kick(void) {
    const u32 kick = 0x80000000u | (1u << 11) | (0x1bu << 6) | 0x3c;                                  /* XGKICK vi1 (special 6Ch) */
    const u32 sq_a = (0x01u << 25) | (8u << 21) | (1u << 16) | (2u << 11), sq_b = (0x01u << 25) | (8u << 21) | (1u << 16) | (3u << 11);   /* SQ.x vf2 / vf3, 0(vi1) */
    const u32 up = 0x2FFu, e = 0x400002FFu, nop = 0x8000033Cu;
    static const u32 two = 0x40000000u, three = 0x40400000u;
    const Pair p[3][4] = {
        { { kick, up }, { sq_a, up }, { sq_b, e }, { nop, up } },          /* sees vf2 */
        { { kick, up }, { nop, up }, { sq_a, e }, { nop, up } },           /* sees what was there: 0 */
        { { sq_a, up }, { nop, up }, { nop, e }, { kick, up } },           /* the delay slot of the end */
    };
    static const u32 want[3] = { 0x40000000u, 0, 0x40000000u };
    for (int k = 0; k < 3; k++) {
        vu_load(1, p[k], 4);
        VU *v = &g_vu[1];
        v->vi[1] = 5; memcpy(&v->vf[2], &two, 4); memcpy(&v->vf[3], &three, 4);
        g_kicks = 0; g_kick_word = 0xdeadu;
        vu_run(1, 0);
        result(g_kicks == 1 && g_kick_at == 5 && g_kick_word == want[k], "VU1 XGKICK case %d: 1 kick at 5 reading %08x, got %d at %u reading %08x", k, want[k], g_kicks, g_kick_at, g_kick_word);
    }
}

/* Our own cases: MAX/MINI choose by the raw bits (sign and magnitude) and keep them, so small integers held in vf
   registers and all-ones patterns come out as they went in; the flags stay as they were. The oracle is the list below,
   written in order from lowest to highest: every pair of its values, both ways round, through every form; the answer is
   the one further along (MAX) or further back (MINI). Fields a form must not read hold a value that isn't in the list.
   (vu_prog_check can't show this: translated code and interpreter share the operation.) */
static void vu_test_minmax(int n) {
    static const u32 order[] = {0xFFFFFFFFu, 0xBF800000u, 0x80400001u, 0x80000005u, 0x80000003u,
                                0x00000003u, 0x00000005u, 0x00400001u, 0x3F800000u, 0x7F7FFFFFu, 0x7FFFFFFFu};
    enum { N = COUNT(order), VEC = 4, IREG = 5 };          /* src: 0-3 a field of vf2, all of vf2, or I */
    static const struct { const char *name; u32 func; int max, src; } c[] = {
        {"MAX",   0x2B, 1, VEC}, {"MAXx",  0x10, 1, 0}, {"MAXy",  0x11, 1, 1}, {"MAXz",  0x12, 1, 2}, {"MAXw",  0x13, 1, 3}, {"MAXi",  0x1D, 1, IREG},
        {"MINI",  0x2F, 0, VEC}, {"MINIx", 0x14, 0, 0}, {"MINIy", 0x15, 0, 1}, {"MINIz", 0x16, 0, 2}, {"MINIw", 0x17, 0, 3}, {"MINIi", 0x1F, 0, IREG},
    };
    const u32 unread = 0x40490FDBu, mac = 0x5A3Cu, status = 0x3C5u;      /* flags set, so clearing them shows too */
    for (int k = 0; k < COUNT(c); k++) {
        const Pair prog[] = {
            {0x8000033Cu, (15u << 21) | (2u << 16) | (1u << 11) | (3u << 6) | c[k].func},     /* op.xyzw vf3, vf1, vf2 */
            {0x8000033Cu, 0x400002FFu}, /* NOP, E */
            {0x8000033Cu, 0x000002FFu}, /* NOP */
        };
        int lanes = 0, wrong = 0; char first[120] = "";
        for (int i = 0; i < N; i++) for (int j = 0; j < N; j++) {
            u32 fs[4], ft[4], want[4], got[4], ireg = c[k].src == IREG ? order[j] : unread;
            for (int e = 0; e < 4; e++) {
                const int a = (i + e) % N, b = c[k].src == VEC ? (j + 3 * e) % N : j;       /* four different pairs at once */
                fs[e] = order[a];
                ft[e] = c[k].src == VEC || c[k].src == e ? order[b] : unread;
                want[e] = order[c[k].max ? (a > b ? a : b) : (a < b ? a : b)];
            }
            vu_load(n, prog, COUNT(prog));
            VU *v = &g_vu[n];
            memcpy(&v->vf[1], fs, 16); memcpy(&v->vf[2], ft, 16); memcpy(&v->i, &ireg, 4);
            v->mac = mac; v->status = status;
            vu_run(n, 0);
            memcpy(got, &v->vf[3], 16);
            for (int e = 0; e < 4; e++) {
                lanes++;
                if (got[e] == want[e] && v->mac == mac && v->status == status) continue;
                if (!wrong++) snprintf(first, sizeof first, "; first: fs=%08x other=%08x expected %08x got %08x mac=%04x status=%03x",
                                       fs[e], c[k].src == IREG ? ireg : ft[c[k].src == VEC ? e : c[k].src], want[e], got[e], v->mac, v->status);
            }
        }
        result(!wrong && lanes == N * N * 4, "VU%d %s on raw bits: %d of %d lanes wrong%s", n, c[k].name, wrong, lanes, first);
    }
}

int main(void) {
    _mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO | _MM_FLUSH_ZERO_ON | _MM_DENORMALS_ZERO_ON);
    setvbuf(stdout, NULL, _IOLBF, 0);
    vu_init();
    printf("== VU micro programs ==\n");
    for (int n = 1; n >= 0; n--) { vu_test1(n); vu_test2(n); vu_test3(n); vu_test4(n); vu_test_minmax(n); }
    vu_test_kick();
    printf("== VIF write cycles ==\n");
    vu_init();
    vif_run(0);
    vif_run(1);
    printf("== %d passed, %d failed ==\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
