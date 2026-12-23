/* Emotion Engine state and the operations generated code (gen/, tools/eec.py) uses.

   Guest memory is reached through the GS segment: a guest address is the offset into a 4 GB
   reservation where main RAM and its mirrors, the scratchpad and the BIOS are mapped (see
   runtime/mem.c). Hardware registers (physical 0x10000000-0x1fffffff, seen at 0x1..., 0x9...
   and 0xb... addresses) go to hw_read/hw_write instead. Stack- and gp-relative accesses use the
   F (fast) forms with no check.

   Semantics follow the R5900 manual; each helper that hasn't been checked against PCSX2 yet is
   marked [guess]. Written for this project; nothing here is copied from eod-recomp or PCSX2. */
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>
#include <float.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

typedef union Q {
    u64 d[2]; s64 sd[2]; u32 w[4]; s32 sw[4]; u16 h[8]; s16 sh[8]; u8 b[16]; s8 sb[16]; float f[4];
} __attribute__((aligned(16))) Q;

typedef struct CPU {
    Q r[32];
    Q hi, lo;                       /* .d[1] are HI1/LO1 (pipeline 1) */
    u32 sa;                         /* funnel shift amount, in bytes */
    union { float f[32]; u32 fi[32]; };
    float facc;
    u32 fcc, fcr31;
    Q vf[32];                       /* VU0 floating registers; vf[0] is always (0,0,0,1) */
    Q vacc;
    u32 vi[32];                     /* VU0 integer and control registers (16 status, 17 MAC, 18 clip, 20 R, 21 I, 22 Q, 23 P...) */
    u32 cop0[32];
} CPU;

typedef void (*guest_fn_t)(CPU *);
extern const u32 guest_text_start, guest_text_end;
extern const guest_fn_t guest_table[];
guest_fn_t guest_fn_slow(u32 a);
void guest_syscall(CPU *c, u32 pc);
void guest_break(CPU *c, u32 pc, u32 code);
_Noreturn void guest_unimpl(u32 pc, u32 w);
_Noreturn void guest_felloff(u32 pc);
void guest_ei(CPU *c);
void guest_di(CPU *c);
u32 cop0_read(CPU *c, int n);
void cop0_write(CPU *c, int n, u32 v);
int cop0_cond(CPU *c);
int vu0_busy(CPU *c);
u32 vu0_cfc2(CPU *c, int n);
void vu0_ctc2(CPU *c, int n, u32 v);
void vu0_macro(CPU *c, u32 w);          /* vu0_macro.c */
#define VU0_MACRO(c, w) vu0_macro(c, w)

/* interrupt delivery at loop back-edges: a host timer sets g_irq_due (runtime/kernel.c) */
extern volatile int g_irq_due;
void irq_check(CPU *c);
#define IRQ_CHECK(c) do { if (__builtin_expect(g_irq_due, 0)) irq_check(c); } while (0)

void cop0_eret(CPU *c);

#define UNIMPL(a, w) guest_unimpl(a, w)
#define FELL_OFF(a) guest_felloff(a)
#define SX32(x) ((u64)(s64)(s32)(u32)(x))

static inline guest_fn_t guest_fn(u32 a) {
    u32 i = (a - guest_text_start) >> 2;
    if (i < ((guest_text_end - guest_text_start) >> 2) && guest_table[i]) return guest_table[i];
    return guest_fn_slow(a);
}
/* Programs of several images (tools/eec.py --image): the main image's table above, every other image's in
   this list, which guest_fn_slow searches (weak: a one-image build defines none). */
typedef struct GuestRange { u32 start, end; const guest_fn_t *table; } GuestRange;
extern const GuestRange guest_ranges[] __attribute__((weak));
extern const u32 guest_n_ranges __attribute__((weak));
static inline guest_fn_t guest_fn_ranges(u32 a) {
    if (!&guest_n_ranges) return 0;
    for (u32 k = 0; k < guest_n_ranges; k++)
        if (a >= guest_ranges[k].start && a < guest_ranges[k].end && !(a & 3)) return guest_ranges[k].table[(a - guest_ranges[k].start) >> 2];
    return 0;
}

/* ------------------------------------------------------------------------------- memory */
u32 hw_read32(u32 a); u64 hw_read64(u32 a); void hw_read128(u32 a, Q *q);
u16 hw_read16(u32 a); u8 hw_read8(u32 a);
void hw_write32(u32 a, u32 v); void hw_write64(u32 a, u64 v); void hw_write128(u32 a, const Q *q);
void hw_write16(u32 a, u16 v); void hw_write8(u32 a, u8 v);

/* hardware iff the top nibble is 1, 9 or b (kuseg, kseg0, kseg1 views of physical 0x1xxxxxxx) */
#define IS_HW(a) ((0x0a02u >> ((u32)(a) >> 28)) & 1)
#define LIKELY_RAM(a) __builtin_expect(!IS_HW(a), 1)
/* unaligned-capable types: an attribute inside a cast is ignored, so use typedefs */
typedef u8 u8u; typedef u16 __attribute__((aligned(1))) u16u; typedef u32 __attribute__((aligned(1))) u32u;
typedef u64 __attribute__((aligned(1))) u64u;
#define GSP(T, a) ((T##u __seg_gs *)(uintptr_t)(u32)(a))

static inline u8  RDF8(u32 a)  { return *GSP(u8, a); }
static inline u16 RDF16(u32 a) { return *GSP(u16, a); }
static inline u32 RDF32(u32 a) { return *GSP(u32, a); }
static inline u64 RDF64(u32 a) { return *GSP(u64, a); }
static inline void RDF128(u32 a, Q *q) { a &= ~15u; q->d[0] = *GSP(u64, a); q->d[1] = *GSP(u64, a + 8); }
static inline void WRF8(u32 a, u32 v)  { *GSP(u8, a) = (u8)v; }
static inline void WRF16(u32 a, u32 v) { *GSP(u16, a) = (u16)v; }
static inline void WRF32(u32 a, u32 v) { *GSP(u32, a) = v; }
static inline void WRF64(u32 a, u64 v) { *GSP(u64, a) = v; }
static inline void WRF128(u32 a, const Q *q) { a &= ~15u; *GSP(u64, a) = q->d[0]; *GSP(u64, a + 8) = q->d[1]; }

static inline u8  RD8(u32 a)  { return LIKELY_RAM(a) ? RDF8(a) : hw_read8(a); }
static inline u16 RD16(u32 a) { return LIKELY_RAM(a) ? RDF16(a) : hw_read16(a); }
static inline u32 RD32(u32 a) { return LIKELY_RAM(a) ? RDF32(a) : hw_read32(a); }
static inline u64 RD64(u32 a) { return LIKELY_RAM(a) ? RDF64(a) : hw_read64(a); }
static inline void RD128(u32 a, Q *q) { if (LIKELY_RAM(a)) RDF128(a, q); else hw_read128(a & ~15u, q); }
static inline void WR8(u32 a, u32 v)  { if (LIKELY_RAM(a)) WRF8(a, v); else hw_write8(a, (u8)v); }
static inline void WR16(u32 a, u32 v) { if (LIKELY_RAM(a)) WRF16(a, v); else hw_write16(a, (u16)v); }
static inline void WR32(u32 a, u32 v) { if (LIKELY_RAM(a)) WRF32(a, v); else hw_write32(a, v); }
static inline void WR64(u32 a, u64 v) { if (LIKELY_RAM(a)) WRF64(a, v); else hw_write64(a, v); }
static inline void WR128(u32 a, const Q *q) { if (LIKELY_RAM(a)) WRF128(a, q); else hw_write128(a & ~15u, q); }

/* unaligned pairs, little-endian [guess: R5900 manual; to check against PCSX2] */
static inline u32 LWL(u32 a, u32 rt) { u32 s = (a & 3) * 8; return (rt & (0x00ffffffu >> s)) | (RD32(a & ~3u) << (24 - s)); }
static inline u64 LWR64(u32 a, u64 rt) {
    u32 s = (a & 3) * 8, m = RD32(a & ~3u);
    if (!s) return SX32(m);
    return (rt & ~0xffffffffull) | ((u32)rt & (0xffffff00u << (24 - s))) | (m >> s);
}
static inline u64 LDL(u32 a, u64 rt) { u32 s = (a & 7) * 8; return (rt & (0x00ffffffffffffffull >> s)) | (RD64(a & ~7u) << (56 - s)); }
static inline u64 LDR(u32 a, u64 rt) { u32 s = (a & 7) * 8; return (rt & (0xffffffffffffff00ull << (56 - s))) | (RD64(a & ~7u) >> s); }
static inline void SWL(u32 a, u32 rt) { u32 s = (a & 3) * 8, b = a & ~3u; WR32(b, (rt >> (24 - s)) | (RD32(b) & (0xffffff00u << s))); }
static inline void SWR(u32 a, u32 rt) { u32 s = (a & 3) * 8, b = a & ~3u; WR32(b, (rt << s) | (RD32(b) & (0x00ffffffu >> (24 - s)))); }
static inline void SDL(u32 a, u64 rt) { u32 s = (a & 7) * 8, b = a & ~7u; WR64(b, (rt >> (56 - s)) | (RD64(b) & (0xffffffffffffff00ull << s))); }
static inline void SDR(u32 a, u64 rt) { u32 s = (a & 7) * 8, b = a & ~7u; WR64(b, (rt << s) | (RD64(b) & (0x00ffffffffffffffull >> (56 - s)))); }

/* ------------------------------------------------------------------------- multiply/divide */
/* R5900: 32-bit results sign-extended into LO/HI (pipeline p), and rd gets LO [guess: manual] */
static inline void MULT(CPU *c, int p, u64 prod, int rd) {
    c->lo.d[p] = SX32(prod); c->hi.d[p] = SX32(prod >> 32);
    if (rd) c->r[rd].d[0] = c->lo.d[p];
}
static inline void MADD(CPU *c, int p, u64 prod, int rd) {
    u64 acc = ((u64)(u32)c->hi.d[p] << 32 | (u32)c->lo.d[p]) + prod;
    MULT(c, p, acc, rd);
}
static inline void DIV(CPU *c, int p, u32 a, u32 b) {
    s32 x = (s32)a, y = (s32)b;
    if (y == 0) { c->lo.d[p] = x < 0 ? 1 : ~0ull; c->hi.d[p] = SX32(a); }
    else if (x == INT32_MIN && y == -1) { c->lo.d[p] = SX32(a); c->hi.d[p] = 0; }
    else { c->lo.d[p] = SX32(x / y); c->hi.d[p] = SX32(x % y); }
}
static inline void DIVU(CPU *c, int p, u32 a, u32 b) {
    if (b == 0) { c->lo.d[p] = ~0ull; c->hi.d[p] = SX32(a); }
    else { c->lo.d[p] = SX32(a / b); c->hi.d[p] = SX32(a % b); }
}

/* ------------------------------------------------------------------------------------ FPU */
/* The R5900 FPU has no infinities or NaNs: results that overflow become +-FLT_MAX [guess: matches
   PCSX2's default clamping]. The game thread runs with MXCSR round-toward-zero and denormals
   flushed [verified: insntest matches PCSX2 on 134 of 167 instructions with chop, 125 with
   nearest; set in runtime/main.c]. */
static inline float FPU(float x) {
    union { float f; u32 u; } v = { x };
    if ((v.u & 0x7f800000u) == 0x7f800000u) v.u = (v.u & 0x80000000u) | 0x7f7fffffu;
    return v.f;
}
/* Round a double to float, nearest-even, whatever the MXCSR mode (the game thread runs in
   round-toward-zero); clamps like FPU() and flushes denormals. */
static inline float f32_rn(double d) {
    union { double d; u64 u; } v = { d };
    union { float f; u32 u; } r;
    u32 sign = (u32)(v.u >> 32) & 0x80000000u;
    int e = (int)((v.u >> 52) & 0x7ff) - 1023 + 127;
    u64 mant = v.u & ((1ull << 52) - 1);
    if (((v.u >> 52) & 0x7ff) == 0 || e <= 0) { r.u = sign; return r.f; }
    u32 m = (u32)(mant >> 29), rem = (u32)(mant & ((1u << 29) - 1));
    if (rem > (1u << 28) || (rem == (1u << 28) && (m & 1))) m++;
    if (m == (1u << 23)) { m = 0; e++; }
    if (e >= 255) { r.u = sign | 0x7f7fffffu; return r.f; }
    r.u = sign | (u32)e << 23 | m;
    return r.f;
}
/* div.s rounds to nearest, unlike add/mul [verified: insntest vs PCSX2 2.8.2 (FPUDiv.Roundmode=0)].
   The double quotient of two floats rounds to the same float as the exact quotient. */
static inline float FDIV(CPU *c, float a, float b) {
    if (b == 0.0f) {
        union { float f; u32 u; } x = { a }, y = { b }, r;
        r.u = ((x.u ^ y.u) & 0x80000000u) | 0x7f7fffffu;
        c->fcr31 |= 0x10020;                   /* D and sticky D [verified: insntest vs PCSX2] */
        return r.f;
    }
    return f32_rn((double)a / (double)b);
}
/* sqrt.s takes |x|; a negative input sets I and sticky I (0x20040) [verified 2026-11-18:
   insntest vs PCSX2, F&F case 1481; -0 sets nothing [guess]] */
static inline float FSQRT(CPU *c, float x) {
    if (x < 0.0f) c->fcr31 |= 0x20040;
    return sqrtf(fabsf(x));
}
/* add/sub: the adder drops the smaller operand's bits below one guard bit before adding, then
   truncates [verified: insntest vs PCSX2 2.8.2; 1-ulp differences with a plain chopped add].
   Used by add.s, sub.s, adda.s, suba.s and the add step of madd/msub. VU0 adds are plain. */
static inline float FADD(float a, float b) {
    union { float f; u32 u; } x = { a }, y = { b };
    int d = (int)((x.u >> 23) & 0xff) - (int)((y.u >> 23) & 0xff);
    if (d > 24) y.u &= 0x80000000u;
    else if (d > 0) y.u &= 0xffffffffu << (d - 1);
    else if (d < -24) x.u &= 0x80000000u;
    else if (d < 0) x.u &= 0xffffffffu << (-d - 1);
    return FPU(x.f + y.f);
}
static inline float FMAX(float a, float b) { return a > b ? a : b; }
static inline float FMIN(float a, float b) { return a < b ? a : b; }
/* cvt.w.s always truncates and saturates on the R5900 [guess: manual] */
static inline u32 CVT_W_S(float x) {
    if (x >= 2147483647.0f) return 0x7fffffffu;
    if (x <= -2147483648.0f) return 0x80000000u;
    return (u32)(s32)x;
}
/* FCR31 reads back with bits 0 and 24 set; only the flag/cause bits are writable [verified: insntest
   against PCSX2 2.8.2 reads 0x01000001 after ctc1 0] */
static inline u32 CFC1(CPU *c, int n) { return n == 31 ? (c->fcr31 & ~(1u << 23)) | ((u32)!!c->fcc << 23) : n == 0 ? 0x2e30 : 0; }
static inline void CTC1(CPU *c, int n, u32 v) { if (n == 31) { c->fcr31 = (v & 0x0083c078u) | 0x01000001u; c->fcc = (v >> 23) & 1; } }

/* ------------------------------------------------------------------------------------ MMI */
#define QR(n) (c->r[n])
static inline Q MMIz(CPU *c, int n) { Q z = {{0, 0}}; return n ? c->r[n] : z; }
#define MMI_BEGIN Q s = MMIz(c, rs), t = MMIz(c, rt), d; (void)s; (void)t;
#define MMI_END if (rd) c->r[rd] = d;
static inline u8 sat_u8(int x) { return x > 255 ? 255 : x < 0 ? 0 : (u8)x; }
static inline s16 sat_s16(int x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : (s16)x; }

/* plzcw: for each of rs's two low words, how many bits below the sign bit equal it; rd's upper half stays (from Thrill Drive 3's port) */
static inline void MMI_PLZCW(CPU *c, int rd, int rs, int rt) {
    (void)rt;
    const u64 v = rs ? c->r[rs].d[0] : 0;
    u64 out = 0;
    for (int k = 0; k < 2; k++) {
        u32 w = (u32)(v >> (32 * k));
        if (w >> 31) w = ~w;
        out |= (u64)((w ? (u32)__builtin_clz(w) : 32u) - 1) << (32 * k);
    }
    if (rd) c->r[rd].d[0] = out;
}
static inline void MMI_PADDUB(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 16; i++) d.b[i] = sat_u8(s.b[i] + t.b[i]); MMI_END }
static inline void MMI_PADDH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) d.h[i] = s.h[i] + t.h[i]; MMI_END }
static inline void MMI_PADDW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = s.w[i] + t.w[i]; MMI_END }
static inline void MMI_PSUBB(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 16; i++) d.b[i] = s.b[i] - t.b[i]; MMI_END }
static inline void MMI_PSUBH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) d.h[i] = s.h[i] - t.h[i]; MMI_END }
static inline void MMI_PSUBW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = s.w[i] - t.w[i]; MMI_END }
/* added for F&F (2026-11-18); checked by insntest.py against PCSX2 */
static inline void MMI_PADDUW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) { u64 x = (u64)s.w[i] + t.w[i]; d.w[i] = x > 0xffffffffu ? 0xffffffffu : (u32)x; } MMI_END }
static inline void MMI_PSUBUW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = s.w[i] > t.w[i] ? s.w[i] - t.w[i] : 0; MMI_END }
static inline void MMI_PEXEW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[2]; d.w[1] = t.w[1]; d.w[2] = t.w[0]; d.w[3] = t.w[3]; MMI_END }
static inline void MMI_PEXCW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[0]; d.w[1] = t.w[2]; d.w[2] = t.w[1]; d.w[3] = t.w[3]; MMI_END }
static inline void MMI_PROT3W(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[1]; d.w[1] = t.w[2]; d.w[2] = t.w[0]; d.w[3] = t.w[3]; MMI_END }
/* PMULTH: 8 halfword products; even pairs to LO/HI as the R5900 lays them out, rd gets the
   ones in LO.w0, HI.w0, LO.w2, HI.w2 */
static inline void MMI_PMULTH(CPU *c, int rd, int rs, int rt) {
    MMI_BEGIN s32 p[8];
    for (int i = 0; i < 8; i++) p[i] = (s32)s.sh[i] * t.sh[i];
    c->lo.w[0] = p[0]; c->lo.w[1] = p[1]; c->hi.w[0] = p[2]; c->hi.w[1] = p[3];
    c->lo.w[2] = p[4]; c->lo.w[3] = p[5]; c->hi.w[2] = p[6]; c->hi.w[3] = p[7];
    d.w[0] = c->lo.w[0]; d.w[1] = c->hi.w[0]; d.w[2] = c->lo.w[2]; d.w[3] = c->hi.w[2];
    MMI_END
}
/* PMFHL/PMTHL: LO/HI as 128-bit registers (pipeline 1 in the upper doubleword), per the EE Core
   Instruction Set Manual [verified: tests/mmi_hl_test.c against the manual's tables]. rt is unused. */
static inline void MMI_PMFHL_LW(CPU *c, int rd, int rs) { (void)rs; Q d;
    d.w[0] = c->lo.w[0]; d.w[1] = c->hi.w[0]; d.w[2] = c->lo.w[2]; d.w[3] = c->hi.w[2]; if (rd) c->r[rd] = d; }
static inline void MMI_PMFHL_UW(CPU *c, int rd, int rs) { (void)rs; Q d;
    d.w[0] = c->lo.w[1]; d.w[1] = c->hi.w[1]; d.w[2] = c->lo.w[3]; d.w[3] = c->hi.w[3]; if (rd) c->r[rd] = d; }
static inline s64 pmfhl_slw(u32 hi, u32 lo) {
    s64 v = (s64)((u64)hi << 32 | lo);
    return v >= 0x7FFFFFFFll ? 0x7FFFFFFFll : v <= -0x80000000ll ? -0x80000000ll : (s64)(s32)lo; }
static inline void MMI_PMFHL_SLW(CPU *c, int rd, int rs) { (void)rs; Q d;
    d.sd[0] = pmfhl_slw(c->hi.w[0], c->lo.w[0]); d.sd[1] = pmfhl_slw(c->hi.w[2], c->lo.w[2]); if (rd) c->r[rd] = d; }
static inline void MMI_PMFHL_LH(CPU *c, int rd, int rs) { (void)rs; Q d;
    d.h[0] = c->lo.h[0]; d.h[1] = c->lo.h[2]; d.h[2] = c->hi.h[0]; d.h[3] = c->hi.h[2];
    d.h[4] = c->lo.h[4]; d.h[5] = c->lo.h[6]; d.h[6] = c->hi.h[4]; d.h[7] = c->hi.h[6]; if (rd) c->r[rd] = d; }
static inline void MMI_PMFHL_SH(CPU *c, int rd, int rs) { (void)rs; Q d;
    d.sh[0] = sat_s16(c->lo.sw[0]); d.sh[1] = sat_s16(c->lo.sw[1]); d.sh[2] = sat_s16(c->hi.sw[0]); d.sh[3] = sat_s16(c->hi.sw[1]);
    d.sh[4] = sat_s16(c->lo.sw[2]); d.sh[5] = sat_s16(c->lo.sw[3]); d.sh[6] = sat_s16(c->hi.sw[2]); d.sh[7] = sat_s16(c->hi.sw[3]);
    if (rd) c->r[rd] = d; }
static inline void MMI_PMTHL_LW(CPU *c, int rd, int rs) { (void)rd; Q s = c->r[rs];
    c->lo.w[0] = s.w[0]; c->hi.w[0] = s.w[1]; c->lo.w[2] = s.w[2]; c->hi.w[2] = s.w[3]; }
static inline void MMI_PMAXH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i]; MMI_END }
static inline void MMI_PMINH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) d.sh[i] = s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i]; MMI_END }
static inline void MMI_PMAXW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i]; MMI_END }
static inline void MMI_PMINW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.sw[i] = s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i]; MMI_END }
static inline void MMI_PCGTH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) d.h[i] = s.sh[i] > t.sh[i] ? 0xffff : 0; MMI_END }
static inline void MMI_PCGTW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = s.sw[i] > t.sw[i] ? ~0u : 0; MMI_END }
static inline void MMI_PCEQW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = s.w[i] == t.w[i] ? ~0u : 0; MMI_END }
static inline void MMI_PAND(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = s.d[0] & t.d[0]; d.d[1] = s.d[1] & t.d[1]; MMI_END }
static inline void MMI_POR(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = s.d[0] | t.d[0]; d.d[1] = s.d[1] | t.d[1]; MMI_END }
static inline void MMI_PXOR(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = s.d[0] ^ t.d[0]; d.d[1] = s.d[1] ^ t.d[1]; MMI_END }
static inline void MMI_PNOR(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = ~(s.d[0] | t.d[0]); d.d[1] = ~(s.d[1] | t.d[1]); MMI_END }
static inline void MMI_PCPYLD(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = t.d[0]; d.d[1] = s.d[0]; MMI_END }
static inline void MMI_PCPYUD(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.d[0] = s.d[1]; d.d[1] = t.d[1]; MMI_END }
static inline void MMI_PCPYH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) { d.h[i] = t.h[0]; d.h[i + 4] = t.h[4]; } MMI_END }
static inline void MMI_PEXTLW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[0]; d.w[1] = s.w[0]; d.w[2] = t.w[1]; d.w[3] = s.w[1]; MMI_END }
static inline void MMI_PEXTUW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[2]; d.w[1] = s.w[2]; d.w[2] = t.w[3]; d.w[3] = s.w[3]; MMI_END }
static inline void MMI_PEXTLB(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[i]; d.b[2 * i + 1] = s.b[i]; } MMI_END }
static inline void MMI_PEXTUB(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) { d.b[2 * i] = t.b[i + 8]; d.b[2 * i + 1] = s.b[i + 8]; } MMI_END }
static inline void MMI_PEXTLH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) { d.h[2 * i] = t.h[i]; d.h[2 * i + 1] = s.h[i]; } MMI_END }
static inline void MMI_PPACB(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 8; i++) { d.b[i] = t.b[2 * i]; d.b[i + 8] = s.b[2 * i]; } MMI_END }
static inline void MMI_PPACH(CPU *c, int rd, int rs, int rt) { MMI_BEGIN for (int i = 0; i < 4; i++) { d.h[i] = t.h[2 * i]; d.h[i + 4] = s.h[2 * i]; } MMI_END }
static inline void MMI_PPACW(CPU *c, int rd, int rs, int rt) { MMI_BEGIN d.w[0] = t.w[0]; d.w[1] = t.w[2]; d.w[2] = s.w[0]; d.w[3] = s.w[2]; MMI_END }
static inline void MMI_PSLLH(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 8; i++) d.h[i] = t.h[i] << (sa & 15); MMI_END }
static inline void MMI_PSRLH(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 8; i++) d.h[i] = t.h[i] >> (sa & 15); MMI_END }
static inline void MMI_PSRAH(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 8; i++) d.sh[i] = t.sh[i] >> (sa & 15); MMI_END }
static inline void MMI_PSLLW(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = t.w[i] << sa; MMI_END }
static inline void MMI_PSRLW(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 4; i++) d.w[i] = t.w[i] >> sa; MMI_END }
static inline void MMI_PSRAW(CPU *c, int rd, int rt, int sa) { int rs = 0; MMI_BEGIN for (int i = 0; i < 4; i++) d.sw[i] = t.sw[i] >> sa; MMI_END }
/* rd = low 128 bits of (rs:rt) >> (sa * 8) */
static inline void MMI_QFSRV(CPU *c, int rd, int rs, int rt) {
    MMI_BEGIN
    u8 buf[32]; memcpy(buf, t.b, 16); memcpy(buf + 16, s.b, 16);
    memcpy(d.b, buf + (c->sa & 15), 16);
    MMI_END
}

/* -------------------------------------------------------------------------- VU0 macro mode */
/* dest: x is bit 3, w is bit 0. Results clamp like the FPU [guess]. vf0 stays (0,0,0,1). MAC and
   status flags are not computed yet (only clip, which the game reads with cfc2 vi18). */
typedef struct { float v[4]; } V4;
#define ACC (-1)
static inline V4 VF(CPU *c, int n) { V4 r; memcpy(r.v, c->vf[n].f, 16); return r; }
static inline V4 BC(CPU *c, int n, int lane) { float x = c->vf[n].f[lane]; V4 r = {{x, x, x, x}}; return r; }
static inline V4 BCQ(CPU *c) { float x; memcpy(&x, &c->vi[22], 4); V4 r = {{x, x, x, x}}; return r; }
static inline V4 BCI(CPU *c) { float x; memcpy(&x, &c->vi[21], 4); V4 r = {{x, x, x, x}}; return r; }
static inline void VF0_FIX(CPU *c) { c->vf[0].f[0] = c->vf[0].f[1] = c->vf[0].f[2] = 0.0f; c->vf[0].f[3] = 1.0f; }
static inline float *VDST(CPU *c, int fd) { return fd == ACC ? c->vacc.f : c->vf[fd].f; }
#define VU_LANES(c, dest, fd, expr) do { \
    float r_[4]; for (int i = 0; i < 4; i++) r_[i] = (expr); \
    if ((fd) == 0) break; float *o_ = VDST(c, fd); \
    for (int i = 0; i < 4; i++) if ((dest) & (8 >> i)) o_[i] = FPU(r_[i]); } while (0)
#define VU_ADD(c, dest, fd, fs, t)   do { V4 t_ = t, s_ = VF(c, fs); VU_LANES(c, dest, fd, s_.v[i] + t_.v[i]); } while (0)
#define VU_SUB(c, dest, fd, fs, t)   do { V4 t_ = t, s_ = VF(c, fs); VU_LANES(c, dest, fd, s_.v[i] - t_.v[i]); } while (0)
#define VU_MUL(c, dest, fd, fs, t)   do { V4 t_ = t, s_ = VF(c, fs); VU_LANES(c, dest, fd, s_.v[i] * t_.v[i]); } while (0)
#define VU_MADD(c, dest, fd, fs, t)  do { V4 t_ = t, s_ = VF(c, fs), a_ = VF(c, 0); memcpy(a_.v, c->vacc.f, 16); VU_LANES(c, dest, fd, a_.v[i] + s_.v[i] * t_.v[i]); } while (0)
#define VU_MSUB(c, dest, fd, fs, t)  do { V4 t_ = t, s_ = VF(c, fs), a_ = VF(c, 0); memcpy(a_.v, c->vacc.f, 16); VU_LANES(c, dest, fd, a_.v[i] - s_.v[i] * t_.v[i]); } while (0)
#define VU_MAX(c, dest, fd, fs, t)   do { V4 t_ = t, s_ = VF(c, fs); VU_LANES(c, dest, fd, FMAX(s_.v[i], t_.v[i])); } while (0)
#define VU_MINI(c, dest, fd, fs, t)  do { V4 t_ = t, s_ = VF(c, fs); VU_LANES(c, dest, fd, FMIN(s_.v[i], t_.v[i])); } while (0)
/* MAC flags of the result just written (fd or ACC), lanes in dest: zero bits 3..0 = x..w, sign
   bits 7..4; read by cfc2 $vi17. Emitted only after ops whose flags the game reads (eec.py). */
static inline void VU_MACF(CPU *c, int dest, int fd) {
    const float *d = VDST(c, fd); u32 m = 0;
    for (int i = 0; i < 4; i++) if (dest & (8 >> i)) {
        if (d[i] == 0.0f) m |= 1u << (3 - i);
        if (signbit(d[i])) m |= 1u << (7 - i);
    }
    c->vi[17] = m;
}
#define VU_ADDA(c, dest, fd, fs, t)  VU_ADD(c, dest, ACC, fs, t)
#define VU_SUBA(c, dest, fd, fs, t)  VU_SUB(c, dest, ACC, fs, t)
#define VU_MULA(c, dest, fd, fs, t)  VU_MUL(c, dest, ACC, fs, t)
#define VU_MADDA(c, dest, fd, fs, t) VU_MADD(c, dest, ACC, fs, t)
#define VU_MSUBA(c, dest, fd, fs, t) VU_MSUB(c, dest, ACC, fs, t)

static inline void VU_VMOVE(CPU *c, int dest, int ft, int fs) { V4 s = VF(c, fs); if (ft) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) c->vf[ft].f[i] = s.v[i]; }
static inline void VU_VMR32(CPU *c, int dest, int ft, int fs) { V4 s = VF(c, fs); if (ft) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) c->vf[ft].f[i] = s.v[(i + 1) & 3]; }
static inline void VU_VABS(CPU *c, int dest, int ft, int fs) { V4 s = VF(c, fs); if (ft) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) c->vf[ft].f[i] = fabsf(s.v[i]); }
static inline s32 vu_ftoi(float x) { if (x >= 2147483647.0f) return INT32_MAX; if (x <= -2147483648.0f) return INT32_MIN; return (s32)x; }
#define VU_FTOI(N, SH) static inline void VU_VFTOI##N(CPU *c, int dest, int ft, int fs) { \
    V4 s = VF(c, fs); if (ft) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) c->vf[ft].sw[i] = vu_ftoi(s.v[i] * (float)(1 << SH)); }
#define VU_ITOF(N, SH) static inline void VU_VITOF##N(CPU *c, int dest, int ft, int fs) { \
    Q s = c->vf[fs]; if (ft) for (int i = 0; i < 4; i++) if (dest & (8 >> i)) c->vf[ft].f[i] = (float)s.sw[i] / (float)(1 << SH); }
VU_FTOI(0, 0) VU_FTOI(4, 4) VU_FTOI(12, 12) VU_FTOI(15, 15)
VU_ITOF(0, 0) VU_ITOF(4, 4) VU_ITOF(12, 12) VU_ITOF(15, 15)
static inline void vu_setq(CPU *c, float q) { q = FPU(q); memcpy(&c->vi[22], &q, 4); }
static inline void VU_VDIV(CPU *c, int fs, int fsf, int ft, int ftf) {
    float a = c->vf[fs].f[fsf], b = c->vf[ft].f[ftf];
    vu_setq(c, b == 0.0f ? (signbit(a) != signbit(b) ? -FLT_MAX : FLT_MAX) : a / b);
}
/* sqrt inputs with exponent 255 count as the largest float [verified: vsqrt of 0x7fc00000 gives
   0x5f7fffff in PCSX2] */
static inline void VU_VSQRT(CPU *c, int fs, int fsf, int ft, int ftf) { (void)fs; (void)fsf; vu_setq(c, sqrtf(fabsf(FPU(c->vf[ft].f[ftf])))); }
static inline void VU_VRSQRT(CPU *c, int fs, int fsf, int ft, int ftf) {
    float a = FPU(c->vf[fs].f[fsf]), b = sqrtf(fabsf(FPU(c->vf[ft].f[ftf])));
    vu_setq(c, b == 0.0f ? (signbit(a) ? -FLT_MAX : FLT_MAX) : a / b);
}
/* clip: shift the 24-bit history left by 6, add +x -x +y -y +z -z against |w| */
static inline void VU_CLIPW(CPU *c, int fs, int ft) {
    float w = fabsf(c->vf[ft].f[3]); const float *v = c->vf[fs].f;
    u32 f = 0;
    for (int i = 0; i < 3; i++) { if (v[i] > w) f |= 1u << (2 * i); if (v[i] < -w) f |= 2u << (2 * i); }
    c->vi[18] = ((c->vi[18] << 6) | f) & 0xffffff;
}
static inline void VU_VOPMULA(CPU *c, int fd, int fs, int ft) {
    (void)fd; const float *s = c->vf[fs].f, *t = c->vf[ft].f;
    float x = s[1] * t[2], y = s[2] * t[0], z = s[0] * t[1];
    c->vacc.f[0] = FPU(x); c->vacc.f[1] = FPU(y); c->vacc.f[2] = FPU(z);
}
static inline void VU_VOPMSUB(CPU *c, int fd, int fs, int ft) {
    const float *s = c->vf[fs].f, *t = c->vf[ft].f;
    float x = c->vacc.f[0] - s[1] * t[2], y = c->vacc.f[1] - s[2] * t[0], z = c->vacc.f[2] - s[0] * t[1];
    if (fd) { c->vf[fd].f[0] = FPU(x); c->vf[fd].f[1] = FPU(y); c->vf[fd].f[2] = FPU(z); }
}
static inline u32 CFC2(CPU *c, int n) { return n < 16 ? c->vi[n] & 0xffff : vu0_cfc2(c, n); }
static inline void CTC2(CPU *c, int n, u32 v) { if (n == 0) return; if (n < 16) c->vi[n] = v & 0xffff; else vu0_ctc2(c, n, v); }
