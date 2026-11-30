/* Guest CPU state and the operations generated code uses. Guest memory is reached through the
   GS segment: a guest address is the offset, and the compiler knows it can't alias the CPU
   struct, so registers stay in host registers across loads and stores. */
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

typedef struct CPU {
    u32 r[32];
    u32 hi, lo;
    union { float f[32]; u32 fi[32]; };
    u32 fcc, fcr31;
    union { float v[128]; u32 vi[128]; };
    u32 vc[16];                 /* VFPU control; [3] is VCC */
    u32 rnd;
} CPU;

typedef void (*guest_fn_t)(CPU *);
struct guest_stub { u32 addr; guest_fn_t fn; };
extern const u32 guest_text_start, guest_text_end;
extern const guest_fn_t guest_table[];
extern const struct guest_stub guest_stubs[];
guest_fn_t guest_fn_slow(u32 a);
void hle_unimpl(CPU *c, const char *lib, const char *name);
void guest_syscall(CPU *c, u32 pc);
void guest_break(CPU *c, u32 pc, u32 code);
_Noreturn void guest_unimpl(u32 pc, u32 w);
_Noreturn void guest_felloff(u32 pc);
#define UNIMPL(a, w) guest_unimpl(a, w)
#define FELL_OFF(a) guest_felloff(a)
/* A game's LOOP_HOOK (config/patches.py, off by default) puts LOOP_POLL on every backward branch: a countdown that
   calls k_loop_poll (kernel.c) every guest_loop_every back edges, a safe point inside long loops that make no calls */
extern u32 g_loop_left;
void k_loop_poll(CPU *c);
#define LOOP_POLL(c) do { if (__builtin_expect(--g_loop_left == 0, 0)) k_loop_poll(c); } while (0)

static inline guest_fn_t guest_fn(u32 a) {
    u32 i = (a - guest_text_start) >> 2;
    if (i < ((guest_text_end - guest_text_start) >> 2) && guest_table[i]) return guest_table[i];
    return guest_fn_slow(a);
}

typedef u32 __attribute__((aligned(1))) u32u;
typedef u16 __attribute__((aligned(1))) u16u;
#define GP32(a) ((volatile u32u __seg_gs *)(uintptr_t)(u32)(a))
#define RD32(a) (*(u32u __seg_gs *)(uintptr_t)(u32)(a))
#define RD16(a) (*(u16u __seg_gs *)(uintptr_t)(u32)(a))
#define RD16S(a) (*(s16 __attribute__((aligned(1))) __seg_gs *)(uintptr_t)(u32)(a))
#define RD8(a) (*(u8 __seg_gs *)(uintptr_t)(u32)(a))
#define RD8S(a) (*(s8 __seg_gs *)(uintptr_t)(u32)(a))
#define WR32(a, v) (RD32(a) = (u32)(v))
#define WR16(a, v) (RD16(a) = (u16)(v))
#define WR8(a, v) (RD8(a) = (u8)(v))

#define ROR(x, n) ({ u32 x_ = (x), n_ = (n); n_ ? (x_ >> n_) | (x_ << (32 - n_)) : x_; })
#define CLZ(x) ({ u32 x_ = (x); x_ ? (u32)__builtin_clz(x_) : 32u; })
#define MULT(c, v) ({ u64 m_ = (u64)(v); (c)->lo = (u32)m_; (c)->hi = (u32)(m_ >> 32); })
#define MADD(c, v) ({ u64 m_ = ((u64)(c)->hi << 32 | (c)->lo) + (u64)(v); (c)->lo = (u32)m_; (c)->hi = (u32)(m_ >> 32); })
#define MSUB(c, v) ({ u64 m_ = ((u64)(c)->hi << 32 | (c)->lo) - (u64)(v); (c)->lo = (u32)m_; (c)->hi = (u32)(m_ >> 32); })
static inline void DIV(CPU *c, u32 a, u32 b) {
    s32 x = (s32)a, y = (s32)b;
    if (y == 0) { c->lo = x < 0 ? 1 : 0xffffffffu; c->hi = a; }
    else if (x == INT32_MIN && y == -1) { c->lo = a; c->hi = 0; }
    else { c->lo = (u32)(x / y); c->hi = (u32)(x % y); }
}
static inline void DIVU(CPU *c, u32 a, u32 b) {
    if (b == 0) { c->lo = 0xffffffffu; c->hi = a; }
    else { c->lo = a / b; c->hi = a % b; }
}
static inline u32 LWL(u32 a, u32 rt) { u32 s = (a & 3) * 8; return (rt & (0x00ffffffu >> s)) | (RD32(a & ~3u) << (24 - s)); }
static inline u32 LWR(u32 a, u32 rt) { u32 s = (a & 3) * 8; return (RD32(a & ~3u) >> s) | (s ? rt & (0xffffff00u << (24 - s)) : 0); }
static inline void SWL(u32 a, u32 rt) { u32 s = (a & 3) * 8, w = RD32(a & ~3u); WR32(a & ~3u, (s == 24 ? 0 : w & (0xffffff00u << s)) | (rt >> (24 - s))); }
static inline void SWR(u32 a, u32 rt) { u32 s = (a & 3) * 8, w = RD32(a & ~3u); WR32(a & ~3u, (s ? w & (0x00ffffffu >> (24 - s)) : 0) | (rt << s)); }
static inline u32 WSBH(u32 x) { return ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu); }
static inline u32 BITREV(u32 x) {
    x = ((x >> 1) & 0x55555555u) | ((x & 0x55555555u) << 1);
    x = ((x >> 2) & 0x33333333u) | ((x & 0x33333333u) << 2);
    x = ((x >> 4) & 0x0f0f0f0fu) | ((x & 0x0f0f0f0fu) << 4);
    return __builtin_bswap32(x);
}
/* Saturating float to int, as the Allegrex FPU and VFPU do [guess: same as PPSSPP's results] */
static inline u32 F2I_SAT(double d) {
    if (d != d) return 0x7fffffffu;
    if (d >= 2147483647.0) return 0x7fffffffu;
    if (d <= -2147483648.0) return 0x80000000u;
    return (u32)(s32)d;
}
#define F2I_ROUND_D(d) F2I_SAT(rint((double)(d)))
#define F2I_TRUNC_D(d) F2I_SAT(trunc((double)(d)))
#define F2I_CEIL_D(d) F2I_SAT(ceil((double)(d)))
#define F2I_FLOOR_D(d) F2I_SAT(floor((double)(d)))
#define F2I_ROUND(x) F2I_ROUND_D(x)
#define F2I_TRUNC(x) F2I_TRUNC_D(x)
#define F2I_CEIL(x) F2I_CEIL_D(x)
#define F2I_FLOOR(x) F2I_FLOOR_D(x)
static inline u32 F2I_CVT(CPU *c, float x) {
    switch (c->fcr31 & 3) {
    case 1: return F2I_TRUNC(x);
    case 2: return F2I_CEIL(x);
    case 3: return F2I_FLOOR(x);
    default: return F2I_ROUND(x);
    }
}
static inline u32 CFC1(CPU *c, int n) { return n == 31 ? (c->fcr31 & ~(1u << 23)) | ((u32)!!c->fcc << 23) : n == 0 ? 0x3351 : 0; }
static inline void CTC1(CPU *c, int n, u32 v) { if (n == 31) { c->fcr31 = v; c->fcc = (v >> 23) & 1; } }
static inline float SAT0(float x) { return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }
static inline float SAT1(float x) { return x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x; }
static inline float VMIN(float a, float b) { return a < b ? a : b; }
static inline float VMAX(float a, float b) { return a > b ? a : b; }
static inline float VSCMP(float a, float b) { return a < b ? -1.0f : a > b ? 1.0f : 0.0f; }
static inline float VSGN(float a) { return a < 0.0f ? -1.0f : a > 0.0f ? 1.0f : 0.0f; }
static inline float V_SIN(float x) { return (float)sin(fmod((double)x, 4.0) * 1.5707963267948966); }
static inline float V_COS(float x) { return (float)cos(fmod((double)x, 4.0) * 1.5707963267948966); }
static inline float V_ASIN(float x) { return (float)(asin((double)x) * 0.6366197723675814); }
static inline float V_RND(CPU *c, int kind) {
    u32 x = c->rnd ? c->rnd : 0x12345678u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5; c->rnd = x;
    union { u32 u; float f; } r;
    switch (kind) {
    case 0: return 0.0f;                               /* vrnds seeds */
    case 1: r.u = x; return r.f;
    case 2: return 1.0f + (float)(x >> 9) / 8388608.0f;
    default: return 2.0f + 2.0f * (float)(x >> 9) / 8388608.0f;
    }
}
static inline float HALF2F(u32 h) {
    int e = (h >> 10) & 31, m = h & 1023;
    union { u32 u; float f; } r;
    r.u = (h & 0x8000) << 16;
    if (e == 31) r.u |= 0x7f800000u | ((u32)m << 13);
    else if (e) r.u |= ((u32)(e + 112) << 23) | ((u32)m << 13);
    else if (m) { float f = (float)m / 16777216.0f; return (h & 0x8000) ? -f : f; }
    return r.f;
}
static inline void LVL_Q(CPU *c, u32 a, const int *r) { int o = (a >> 2) & 3; for (int i = 0; i <= o; i++) c->vi[r[3 - o + i]] = RD32((a & ~3u) - o * 4 + i * 4); }
static inline void LVR_Q(CPU *c, u32 a, const int *r) { int o = (a >> 2) & 3; for (int i = 0; i < 4 - o; i++) c->vi[r[i]] = RD32((a & ~3u) + i * 4); }
static inline void SVL_Q(CPU *c, u32 a, const int *r) { int o = (a >> 2) & 3; for (int i = 0; i <= o; i++) WR32((a & ~3u) - o * 4 + i * 4, c->vi[r[3 - o + i]]); }
static inline void SVR_Q(CPU *c, u32 a, const int *r) { int o = (a >> 2) & 3; for (int i = 0; i < 4 - o; i++) WR32((a & ~3u) + i * 4, c->vi[r[i]]); }
