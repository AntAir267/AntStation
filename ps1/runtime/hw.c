/* PS1 layer: time, interrupts, COP0, root counters (timers 0-2) and the field clock. Our own code.

   Time is CPU.cycles (33.8688 MHz), advanced by the generated code at its safe points (IRQ_CHECK: the length of a
   loop per iteration), by the interpreter (one per instruction), and by idle waits in the BIOS (time jumps to the
   next event). ps1_event runs whatever is due (scheduler below), then takes an interrupt if I_STAT & I_MASK has a
   bit and COP0 SR allows it (IEc, IM2): bios_take_irq is the exception handler.

   Root counters (psx-spx "Timers"): clock sources (system clock, dot clock from the GPU's display mode, hblank,
   system clock / 8), target reset, IRQ on target / 0xffff, one-shot or repeat, pulse or toggle, the reached-target
   and reached-0xffff bits that a mode read clears. Sync modes: timer 2's stop/free run exactly; timers 0/1 (hblank/
   vblank gates) as: 1 = reset at each blank, 2 = reset at each blank and count only inside it, 3 = wait for the
   first blank then run free, 0 = run free (not paused during the blank: a deviation, see DESIGN.md "Stage 2"). */
#include <math.h>
#include <stdarg.h>
#include "ps1.h"

CPU ps1_cpu;
u32 irq_stat, irq_mask;
static s64 when[EV_COUNT];

/* ---------------------------------------------------------------- scheduler */
static void resched(CPU *c) {
    s64 n = INT64_MAX;
    for (int i = 0; i < EV_COUNT; i++) if (when[i] > 0 && when[i] < n) n = when[i];
    c->next_event = n;
}
int64_t ps1_now(void) { return ps1_cpu.cycles; }
/* the time the event being run was due (ps1_event): periodic events (the field clock, the SPU's ticks, CD sectors)
   schedule their next one from it, so they keep their exact period however late a safe point ran them (Stage 6: from
   "now" each tick lost the safe point's lateness; the SPU's 24,576-cycle ticks lost more of their rate than the CD's
   225,792-cycle sectors, and the CD audio ring overflowed in long music) */
int64_t sched_due;
void sched_at(int ev, s64 t) { when[ev] = t; resched(&ps1_cpu); }
s64 sched_when(int ev) { return when[ev]; }

static u32 irq_fresh;                    /* raised since the last exception was taken, not merely still unacknowledged */
void irq_raise(int n) {
    if (!(irq_stat & (1u << n))) irq_fresh |= 1u << n;
    irq_stat |= 1u << n;
    if (ps1_cpu.next_event > ps1_cpu.cycles) ps1_cpu.next_event = ps1_cpu.cycles;   /* deliver at the next safe point */
}

static void vblank_event(CPU *c);
static double line_cycles(void) { return gpu_pal() ? PS1_PAL_LINE_CYCLES : PS1_LINE_CYCLES; }
static double field_lines(void) { return gpu_pal() ? PS1_PAL_LINES : PS1_LINES; }
/* fields at the exact NTSC rate: 263 lines of 2,152.86 cycles (a fractional count), kept as a running sum; PAL's from the
   first field after the game sets that mode */
static double field_t;
static void vblank_next(s64 at) {
    if (!field_t || (s64)field_t != at) field_t = (double)at;
    field_t += line_cycles() * field_lines();
    sched_at(EV_VBLANK, (s64)field_t);
}

void ps1_event(CPU *c) {
    for (int guard = 0; guard < 64; guard++) {
        int ev = -1;
        s64 best = INT64_MAX;
        for (int i = 0; i < EV_COUNT; i++) if (when[i] > 0 && when[i] <= c->cycles && when[i] < best) { best = when[i]; ev = i; }
        if (ev < 0) break;
        when[ev] = 0;
        sched_due = best;
        switch (ev) {
        case EV_VBLANK: vblank_event(c); break;
        case EV_TIMER: timers_event(); break;
        case EV_CDROM: cdrom_event(); break;
        case EV_DMA: dma_event(); break;
        case EV_SIO: sio_event(); break;
        case EV_SPU: spu_event(); break;
        case EV_STOP: longjmp(ps1_exit_jmp, 1);
        default: break;
        }
    }
    resched(c);
    ps1_check_irq(c);
}

void ps1_check_irq(CPU *c) {
    const u32 sr = c->cop0[12];
    if (!(irq_stat & irq_mask) || !(sr & 1) || !(sr & 0x400)) return;
    /* inside a handler: only when the game turned interrupts back on there and a new one came (Tomba! 2 waits for a VBLANK inside
       its VBLANK handler; behaviour from psxrecomp 46d7dd4, our own code) */
    if (bios_in_exception && (!(irq_stat & irq_mask & irq_fresh) || bios_in_exception >= 4)) return;
    irq_fresh = 0;
    bios_take_irq(c);
}

/* ---------------------------------------------------------------- COP0 */
u32 cop0_read(CPU *c, int r) {
    if (r == 15) return 2;                                   /* PRId: R3000A */
    if (r == 13) return (c->cop0[13] & ~0x400u) | ((irq_stat & irq_mask) ? 0x400u : 0);
    return c->cop0[r];
}
void cop0_write(CPU *c, int r, u32 v) {
    if (r == 13) { c->cop0[13] = (c->cop0[13] & ~0x300u) | (v & 0x300u); return; }
    if (r == 15 || r == 8) return;
    c->cop0[r] = v;
    if (r == 12) ps1_check_irq(c);
}
void cop0_rfe(CPU *c) { c->cop0[12] = (c->cop0[12] & ~0xfu) | ((c->cop0[12] >> 2) & 0xfu); }

/* ---------------------------------------------------------------- field clock */
int ps1_frames, ps1_max_frames;
static s64 field_start;

static void vblank_event(CPU *c) {
    field_start = sched_due;
    irq_raise(IRQ_VBLANK);
    gpu_vblank();
    timers_vblank();
    ps1_frames++;
    ps1_field();
    if (ps1_max_frames && ps1_frames >= ps1_max_frames) longjmp(ps1_exit_jmp, 1);
    vblank_next(field_start);
}

/* the line inside the field and the time since the line started */
static double line_now(s64 now, double *in_line) {
    const double t = (double)(now - field_start);
    const double l = t / line_cycles();
    if (in_line) *in_line = t - (double)(s64)l * line_cycles();
    return l;
}

/* ---------------------------------------------------------------- root counters */
typedef struct Timer {
    u32 mode, target;
    double val;          /* counter value with the fraction of the next tick */
    s64 last;            /* time val was worked out at */
    int fired;           /* a one-shot IRQ has happened */
    int waiting;         /* sync mode 3: waiting for the first blank */
} Timer;
static Timer tm[3];

static double cycles_per_tick(int n) {
    const u32 src = (tm[n].mode >> 8) & 3;
    if (n == 0 && (src & 1)) return gpu_cycles_per_dot();
    if (n == 1 && (src & 1)) return line_cycles();
    if (n == 2 && (src & 2)) return 8.0;
    return 1.0;
}

static int stopped(int n) {
    const u32 m = tm[n].mode;
    if (!(m & 1)) return 0;
    const u32 s = (m >> 1) & 3;
    if (n == 2) return s == 0 || s == 3;
    if (s == 3) return tm[n].waiting;
    return 0;
}

static void timer_irq(int n) {
    Timer *t = &tm[n];
    if (!(t->mode & 0x40) && t->fired) return;               /* one-shot: once until the mode is written */
    t->fired = 1;
    if (t->mode & 0x80) t->mode ^= 0x400;                    /* toggle */
    else t->mode &= ~0x400u;                                 /* pulse: low for a moment ... */
    if (!(t->mode & 0x400)) irq_raise(IRQ_T0 + n);
    if (!(t->mode & 0x80)) t->mode |= 0x400;                 /* ... and back */
}

/* hits of value x + k*period (k >= 0 whole) in (o, v] */
static long hits(double o, double v, double x, double period) {
    return (long)floor((v - x) / period) - (long)floor((o - x) / period);
}

/* runs timer n forward to now, raising its target / 0xffff events on the way */
static void timer_update(int n, s64 now) {
    Timer *t = &tm[n];
    const double dt = (double)(now - t->last);
    t->last = now;
    if (dt <= 0 || stopped(n)) return;
    const double o = t->val, v = o + dt / cycles_per_tick(n);
    const double period = (t->mode & 8) ? (double)t->target + 1.0 : 65536.0;
    const long ht = hits(o, v, (double)t->target, period);
    const long ho = period > 65535.0 ? hits(o, v, 65535.0, period) : 0;
    if (ht > 0) { t->mode |= 0x800; if (t->mode & 0x10) timer_irq(n); }
    if (ho > 0) { t->mode |= 0x1000; if (t->mode & 0x20) timer_irq(n); }
    t->val = fmod(v, period);
}

/* the next time timer n reaches a value that raises its IRQ */
static s64 timer_next(int n) {
    Timer *t = &tm[n];
    if (!(t->mode & 0x30) || stopped(n)) return 0;
    if (!(t->mode & 0x40) && t->fired) return 0;
    const double period = (t->mode & 8) ? (double)t->target + 1.0 : 65536.0, v = t->val;
    double goal = 1e300;
    if (t->mode & 0x10) { double g = t->target; while (g <= v) g += period; goal = g; }
    if ((t->mode & 0x20) && period > 65535.0) { double g = 65535.0; while (g <= v) g += period; if (g < goal) goal = g; }
    if (goal > 1e299) return 0;
    return t->last + (s64)ceil((goal - v) * cycles_per_tick(n));
}

static void timers_schedule(void) {
    s64 best = 0;
    for (int n = 0; n < 3; n++) { const s64 at = timer_next(n); if (at > 0 && (!best || at < best)) best = at; }
    if (best && best <= ps1_cpu.cycles) best = ps1_cpu.cycles + 1;
    sched_at(EV_TIMER, best);
}

void timers_event(void) {
    for (int n = 0; n < 3; n++) timer_update(n, ps1_cpu.cycles);
    timers_schedule();
}

void timers_reset(void) { memset(tm, 0, sizeof tm); for (int n = 0; n < 3; n++) tm[n].mode = 0x400; }

void timers_vblank(void) {
    /* timer 1's vblank sync modes */
    Timer *t = &tm[1];
    timer_update(1, ps1_cpu.cycles);
    if (t->mode & 1) {
        const u32 s = (t->mode >> 1) & 3;
        if (s == 1 || s == 2) t->val = 0;
        if (s == 3) t->waiting = 0;
    }
}

u32 timers_read(u32 a) {
    const int n = (a >> 4) & 3;
    if (n > 2) return 0;
    Timer *t = &tm[n];
    timer_update(n, ps1_cpu.cycles);
    switch (a & 0xf) {
    case 0: {
        if (n == 0 && (t->mode & 1)) {                                   /* hblank-gated sync modes */
            const u32 s = (t->mode >> 1) & 3;
            double in_line;
            line_now(ps1_cpu.cycles, &in_line);
            if (s == 1) return (u32)(in_line / cycles_per_tick(0)) & 0xffff;
            if (s == 2) return 0;
        }
        return (u32)t->val & 0xffff;
    }
    case 4: { const u32 m = t->mode; t->mode &= ~0x1800u; return m; }
    case 8: return t->target;
    }
    return 0;
}

void timers_write(u32 a, u32 v) {
    const int n = (a >> 4) & 3;
    if (n > 2) return;
    Timer *t = &tm[n];
    timer_update(n, ps1_cpu.cycles);
    switch (a & 0xf) {
    case 0: t->val = v & 0xffff; break;
    case 4:
        t->mode = (v & 0x3ff) | 0x400;
        t->val = 0;
        t->fired = 0;
        t->waiting = (v & 1) && ((v >> 1) & 3) == 3;
        break;
    case 8: t->target = v & 0xffff; break;
    }
    t->last = ps1_cpu.cycles;
    timers_schedule();
}

/* ---------------------------------------------------------------- logging */
FILE *ps1_log;
int ps1_verbose;
int ps1_headless = 1;
void ps1_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(ps1_log ? ps1_log : stderr, fmt, ap);
    va_end(ap);
    fflush(ps1_log ? ps1_log : stderr);
}
