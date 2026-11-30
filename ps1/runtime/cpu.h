/* PS1 layer: the guest CPU (R3000A) and the operations code from ps1/tools/psxc.py uses. Our own code (Unlicense).

   Stage 1 (ps1/DESIGN.md): the translator's interface. Memory is the 2 MB of RAM (and its mirrors through KUSEG,
   KSEG0 and KSEG1) and the 1 KB scratchpad (KUSEG/KSEG0 0x1f800000) reached directly; everything else (hardware
   registers, BIOS ROM, the cache control register at 0xfffe0130) goes through ps1_read/ps1_write, which the
   runtime (or a test) supplies. COP0 and the GTE are runtime functions too (gte.c; gte_stub.c for the
   instruction check, plain registers).
   Stage 2: guest_fn looks in the program table only while it is armed (ps1_text_*: set by the runtime once the
   translated program's image is in RAM, see main.c), and only while the word at the address is still the one
   that was translated (an overlay or a different program in the same place goes to the interpreter). */
#pragma once
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

typedef struct CPU {
    u32 r[32];
    u32 hi, lo;
    u32 cop0[32];               /* SR = 12, Cause = 13, EPC = 14, PRId = 15 (reads 2) */
    u32 gte_d[32], gte_c[32];   /* GTE data and control registers (the GTE's own rules on read/write: gte.c) */
    s64 cycles, next_event;     /* time in CPU cycles (33.8688 MHz); ps1_event runs what is due */
    u32 pc;                     /* last known guest address (hooks, logs) */
} CPU;

typedef void (*guest_fn_t)(CPU *);

#define PS1_RAM_SIZE 0x200000u
extern u8 *ps1_ram;             /* 2 MB, mirrored over the first 8 MB of each segment */

u32 ps1_read8(u32 a), ps1_read16(u32 a), ps1_read32(u32 a);
void ps1_write8(u32 a, u32 v), ps1_write16(u32 a, u32 v), ps1_write32(u32 a, u32 v);

static inline int ps1_is_ram(u32 a) { return (a & 0x1fffffffu) < 0x00800000u && (a >> 29) != 6 && (a >> 29) != 7; }
static inline u8 *ps1_ram_ptr(u32 a) { return ps1_ram + (a & (PS1_RAM_SIZE - 1)); }

extern u8 *ps1_scratch_ptr;      /* 1 KB; NULL in the instruction check (no scratchpad there) */
/* the scratchpad answers in KUSEG and KSEG0 only (0x1f800000 / 0x9f800000), not KSEG1 */
static inline u8 *ps1_sp(u32 a) {
    return ((a & 0x7ffffc00u) == 0x1f800000u && ps1_scratch_ptr) ? ps1_scratch_ptr + (a & 0x3ffu) : 0;
}

static inline u32 RD8(u32 a) { u8 *p; if (ps1_is_ram(a)) return *ps1_ram_ptr(a); if ((p = ps1_sp(a))) return *p; return ps1_read8(a); }
static inline s32 RD8S(u32 a) { return (s8)RD8(a); }
static inline u32 RD16(u32 a) {
    u16 v; u8 *p;
    if (ps1_is_ram(a)) { memcpy(&v, ps1_ram_ptr(a), 2); return v; }
    if ((p = ps1_sp(a))) { memcpy(&v, p, 2); return v; }
    return ps1_read16(a) & 0xffffu;
}
static inline s32 RD16S(u32 a) { return (s16)RD16(a); }
static inline u32 RD32(u32 a) {
    u32 v; u8 *p;
    if (ps1_is_ram(a)) { memcpy(&v, ps1_ram_ptr(a), 4); return v; }
    if ((p = ps1_sp(a))) { memcpy(&v, p, 4); return v; }
    return ps1_read32(a);
}
static inline void WR8(u32 a, u32 v) { u8 *p; if (ps1_is_ram(a)) *ps1_ram_ptr(a) = (u8)v; else if ((p = ps1_sp(a))) *p = (u8)v; else ps1_write8(a, v & 0xffu); }
static inline void WR16(u32 a, u32 v) {
    u16 h = (u16)v; u8 *p;
    if (ps1_is_ram(a)) memcpy(ps1_ram_ptr(a), &h, 2); else if ((p = ps1_sp(a))) memcpy(p, &h, 2); else ps1_write16(a, h);
}
static inline void WR32(u32 a, u32 v) {
    u8 *p;
    if (ps1_is_ram(a)) memcpy(ps1_ram_ptr(a), &v, 4); else if ((p = ps1_sp(a))) memcpy(p, &v, 4); else ps1_write32(a, v);
}

/* unaligned word halves (little endian): the merge register is the old value, or the pending load's */
static inline u32 LWL(u32 a, u32 old) {
    const u32 sh = (3u - (a & 3u)) * 8u, m = RD32(a & ~3u);
    return (m << sh) | (sh ? (old & ((1u << sh) - 1u)) : 0u);
}
static inline u32 LWR(u32 a, u32 old) {
    const u32 sh = (a & 3u) * 8u, m = RD32(a & ~3u);
    return (m >> sh) | (sh ? (old & ~(0xffffffffu >> sh)) : 0u);
}
static inline void SWL(u32 a, u32 v) {
    const u32 sh = (3u - (a & 3u)) * 8u, m = RD32(a & ~3u);
    WR32(a & ~3u, (v >> sh) | (sh ? (m & ~(0xffffffffu >> sh)) : 0u));
}
static inline void SWR(u32 a, u32 v) {
    const u32 sh = (a & 3u) * 8u, m = RD32(a & ~3u);
    WR32(a & ~3u, (v << sh) | (sh ? (m & ((1u << sh) - 1u)) : 0u));
}

static inline void MULT(CPU *c, u64 p) { c->lo = (u32)p; c->hi = (u32)(p >> 32); }
/* division by zero and INT_MIN / -1 give what the R3000 gives (psx-spx "CPU Arithmetic") */
static inline void DIV(CPU *c, u32 a, u32 b) {
    const s32 n = (s32)a, d = (s32)b;
    if (d == 0) { c->lo = n < 0 ? 1u : 0xffffffffu; c->hi = (u32)n; }
    else if (n == INT32_MIN && d == -1) { c->lo = (u32)INT32_MIN; c->hi = 0; }
    else { c->lo = (u32)(n / d); c->hi = (u32)(n % d); }
}
static inline void DIVU(CPU *c, u32 a, u32 b) {
    if (b == 0) { c->lo = 0xffffffffu; c->hi = a; }
    else { c->lo = a / b; c->hi = a % b; }
}

/* ADD/ADDI/SUB: the trapping forms. They don't trap (DESIGN.md "Overflow"); PS1_OVERFLOW_LOG makes them say so. */
#ifdef PS1_OVERFLOW_LOG
void ps1_overflow(CPU *c, u32 pc);
static inline u32 ADDO(CPU *c, u32 pc, u32 a, u32 b) { u32 r = a + b; if (((a ^ r) & (b ^ r)) >> 31) ps1_overflow(c, pc); return r; }
static inline u32 SUBO(CPU *c, u32 pc, u32 a, u32 b) { u32 r = a - b; if (((a ^ b) & (a ^ r)) >> 31) ps1_overflow(c, pc); return r; }
#else
#define ADDO(c, pc, a, b) ((u32)(a) + (u32)(b))
#define SUBO(c, pc, a, b) ((u32)(a) - (u32)(b))
#endif

/* COP0 and the GTE (runtime) */
u32 cop0_read(CPU *c, int r);
void cop0_write(CPU *c, int r, u32 v);
void cop0_rfe(CPU *c);
#define COP0_READ(c, r) cop0_read(c, r)
#define COP0_WRITE(c, r, v) cop0_write(c, r, v)
#define COP0_RFE(c) cop0_rfe(c)
u32 gte_read_data(CPU *c, int r), gte_read_ctrl(CPU *c, int r);
void gte_write_data(CPU *c, int r, u32 v), gte_write_ctrl(CPU *c, int r, u32 v);
void gte_command(CPU *c, u32 cmd);       /* the instruction's low 25 bits */
#define GTE_RD(c, r) gte_read_data(c, r)
#define GTE_RC(c, r) gte_read_ctrl(c, r)
#define GTE_WD(c, r, v) gte_write_data(c, r, v)
#define GTE_WC(c, r, v) gte_write_ctrl(c, r, v)
#define GTE_CMD(c, w) gte_command(c, w)

/* calls the translator can't resolve: guest_fn gives the C function for any guest address (the program's own
   table, an overlay's, the BIOS's 0xa0/0xb0/0xc0 dispatchers, else a fallback) */
extern const u32 guest_text_start, guest_text_end;     /* the generated dispatch.c */
extern const guest_fn_t guest_table[];
extern const u64 guest_image_hash;                     /* FNV-1a of the translated image */
extern const u32 guest_entry;
extern u32 ps1_text_lo, ps1_text_hi;                   /* the armed table: lo..hi, or lo = hi = 0 */
extern const u32 *ps1_text_code;                       /* the words that were translated (lo..hi) */
guest_fn_t guest_fn_slow(u32 a);
static inline guest_fn_t guest_fn(u32 a) {
    const u32 k = a - ps1_text_lo;
    if (k < ps1_text_hi - ps1_text_lo && !(a & 3)) {
        guest_fn_t f = guest_table[(a - guest_text_start) >> 2];
        if (f && ps1_text_code[k >> 2] == RD32(a)) return f;
    }
    return guest_fn_slow(a);
}

/* overlays translated ahead of time (psxc.py --name, ps1/runtime/ovl.c): each function with the words it was
   translated from; guest_fn_slow runs it only while RAM still holds exactly those words */
typedef struct Ps1OvlFn { u32 entry, lo, words; guest_fn_t fn; } Ps1OvlFn;
typedef struct Ps1Ovl { const char *name; u32 base, end; u64 hash; const u32 *code; const Ps1OvlFn *fns; int n; } Ps1Ovl;

void guest_syscall(CPU *c, u32 pc);
void guest_break(CPU *c, u32 pc, u32 code);
void guest_unimpl(CPU *c, u32 pc, u32 w);
void guest_fell_off(CPU *c, u32 pc);
#define UNIMPL(c, pc, w) guest_unimpl(c, pc, w)
#define FELL_OFF(c, pc) guest_fell_off(c, pc)

/* safe point on backward branches: n instructions of time, then whatever is due (interrupts, timers) */
void ps1_event(CPU *c);
#ifdef PS1_PROF
/* the guest-time profile (prof.c): each loop site adds its cycles to itself while the profile window is open */
typedef struct ProfSite { const char *file; int line, reg; u64 cyc, hits; struct ProfSite *next; } ProfSite;
extern int ps1_prof_on;
extern u64 ps1_prof_loop_cyc;
void ps1_prof_site(ProfSite *s);
#define PS1_PROF_LOOP(n) do { static ProfSite ps_ = { __FILE__, __LINE__, 0, 0, 0, 0 }; \
        if (ps1_prof_on) { if (!ps_.reg) { ps_.reg = 1; ps1_prof_site(&ps_); } ps_.hits++; ps_.cyc += (u64)(n); ps1_prof_loop_cyc += (u64)(n); } } while (0)
#else
#define PS1_PROF_LOOP(n) do { } while (0)
#endif
void ps1_prof_fn(CPU *c, u32 a);         /* config PATCH_ENTRY marks for the profile (prof.c) */
#define IRQ_CHECK(c, n) do { PS1_PROF_LOOP(n); (c)->cycles += (n); if ((c)->cycles >= (c)->next_event) ps1_event(c); } while (0)
