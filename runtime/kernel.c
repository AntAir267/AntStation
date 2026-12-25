/* EE kernel (HLE): threads as fibers on one host thread, semaphores, sleep/wakeup, INTC and DMAC
   handlers, alarms, and the other syscalls the game's libkernel wraps. One guest thread runs at a
   time; switches happen only inside kernel calls and hardware polls, and interrupts are delivered
   there too (and while every thread waits). The thread/fiber structure follows
   the MCLR port's runtime/kernel.c (public domain); the PS2 calls are written from the PS2 SDK docs. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <execinfo.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <signal.h>
#include "kernel.h"
#include "hang.h"
#include "iop.h"
static void prof_tick(long frame);      /* PS2_PROF, below */
#include "pad.h"
#include "game.h"

/* ---------------------------------------------------------------------------------- time */
static u64 g_start_ns;
static u64 mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
/* Test switch PS2_VCLOCK=N (N >= 1; 1 means the default 8): a deterministic clock for headless
   runs, so scripted pads, frame dumps and logs repeat exactly from run to run and PC to PC.
   Virtual time advances 1 us per N translated loop back-edges (g_irq_due stays set, so every
   IRQ_CHECK comes to irq_check, which counts), and jumps straight to the next event when every
   thread waits; nothing sleeps and no host timer runs. Everything timed reads k_now_us (VBLANK,
   alarms, EE timers, COP0 Count, the IOP core's catch-up, held SIF replies), so all of it follows.
   VU1 and GS work is charged too (below; PS2_VCLOCK_NOCHARGE=1 leaves it out). Off (unset or 0):
   the wall clock and the 1 ms SIGALRM, exactly as before, and no hooks are set. For tests only. */
int g_vclock;                           /* back-edges per virtual microsecond; 0 = wall clock */
static u64 v_us, v_ps;
/* Under PS2_VCLOCK the host-side work the EE waits on costs virtual time too, so a game paced by
   its own drawing doesn't get unlimited VU1 and GS work per VBLANK: VU1 runs at 150 MHz (Run.t,
   stalls included) and the GS fills ~1.2 Gpixels/s (textured, 8 pixels a cycle at 147 MHz)
   [guess: fill rate; the area is the primitive's box, halved for triangles]. */
static void v_charge_ps(u64 ps) { v_ps += ps; if (v_ps >= 1000000) { v_us += v_ps / 1000000; v_ps %= 1000000; } }
static void vu_cycles_charge(int n, u64 cycles) { if (n == 1) v_charge_ps(cycles * 6667); }
static void gs_fill_charge(u64 pixels) { v_charge_ps(pixels * 850); }
extern void (*g_vu_cycles_hook)(int n, u64 cycles);
extern void (*g_gs_fill_hook)(u64 pixels);
u64 k_now_us(void) { return g_vclock ? v_us : (mono_ns() - g_start_ns) / 1000; }
#define HSYNC_US 63.5555                  /* NTSC line [guess: 15734 Hz] */
#define VSYNC_US 16683.33                 /* 59.94 Hz */

/* ------------------------------------------------------------------------------- threads */
enum { TS_FREE, TS_DORMANT, TS_READY, TS_WAIT, TS_SUSPEND, TS_WAITSUSPEND };
enum { W_NONE, W_SLEEP, W_SEMA };
typedef struct Thread {
    CPU c;
    void *rsp;
    u8 *hstack;
    int id, status, prio, init_prio, wakeups, wait, wait_obj;
    u32 entry, stack, stack_size, gp, attr, option, arg;
    u64 readyseq;
    int started;
} Thread;
#define MAX_THREADS 256
static Thread *threads[MAX_THREADS];
static Thread *cur;
static u64 ready_counter;
static int g_intr_enabled = 1;

typedef struct Sema { int used, count, max, init, attr; u32 option; } Sema;
#define MAX_SEMAS 256
static Sema semas[MAX_SEMAS];

CPU *k_cur_cpu(void) { return &cur->c; }

/* fibers (from the MCLR port) */
__asm__(".text\n.globl fiber_switch\n.type fiber_switch,@function\nfiber_switch:\n"
        "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "mov %rsp,(%rdi)\nmov %rsi,%rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n");
void fiber_switch(void **save, void *to);
__attribute__((used)) void thread_main(void);
__asm__(".text\n.type fiber_start,@function\nfiber_start:\nand $-16,%rsp\ncall thread_main\nud2\n");
void fiber_start(void);
static void *idle_rsp;
#define HSTACK (1 << 20)

static void make_ready(Thread *t) { t->status = TS_READY; t->wait = W_NONE; t->readyseq = ++ready_counter; }

static Thread *pick(void) {
    Thread *best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_READY && (!best || t->prio < best->prio || (t->prio == best->prio && t->readyseq < best->readyseq)))
            best = t;
    }
    return best;
}

static void switch_to(Thread *t) {
    Thread *from = cur;
    if (t == from) return;
    cur = t;
    fiber_switch(&from->rsp, t->rsp);
}

/* The current thread can't go on (waiting, ended): run another one, or idle until one is ready. */
static void schedule(void) {
    for (;;) {
        Thread *t = pick();
        if (t) { if (t != cur) switch_to(t); return; }
        /* nothing ready: wait for the next event */
        Thread *me = cur;
        cur = NULL;
        fiber_switch(&me->rsp, idle_rsp);
        return;
    }
}

/* After something became ready: a higher-priority thread takes over now (EE kernel rule). */
static void preempt(void) {
    Thread *t = pick();
    if (t && cur && cur->status == TS_READY && t->prio < cur->prio) switch_to(t);
}

static void block(int kind, int obj) {
    cur->status = TS_WAIT; cur->wait = kind; cur->wait_obj = obj;
    schedule();
}

void thread_main(void) {
    Thread *t = cur;
    CPU *c = &t->c;
    guest_fn(t->entry)(c);
    /* returning from the entry ends the thread, like ExitThread */
    LOG("thread %d returned from its entry", t->id);
    t->status = TS_DORMANT;
    schedule();
    fatal("dead thread %d resumed", t->id);
}

static Thread *thread_new(int id) {
    Thread *t = calloc(1, sizeof *t);
    t->hstack = mmap(NULL, HSTACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    t->id = id;
    threads[id] = t;
    return t;
}

static void thread_arm(Thread *t) {
    void **sp = (void **)(t->hstack + HSTACK);
    *--sp = 0;                             /* alignment */
    *--sp = (void *)fiber_start;           /* ret target */
    for (int i = 0; i < 6; i++) *--sp = 0; /* rbp rbx r12-r15 */
    t->rsp = sp;
    memset(&t->c, 0, sizeof t->c);
    VF0_FIX(&t->c);
    t->c.r[4].d[0] = t->arg;
    t->c.r[28].d[0] = t->gp;
    t->c.r[29].d[0] = (t->stack + t->stack_size - 0x2a0) & ~15u;   /* [guess: kernel reserves the top] */
    t->c.fcr31 = 0x01000001;
}

/* --------------------------------------------------------------------------- interrupts */
/* gp: the caller's $gp, which the EE kernel keeps with each handler and alarm and gives back when it runs them; a program
   made of several images has several (Thrill Drive 3: boot 0x1b44f70, game 0x4a70f0) */
typedef struct Handler { int used, cause, enabled; u32 fn, next, arg, gp; } Handler;
#define MAX_HANDLERS 64
static Handler intc_h[MAX_HANDLERS], dmac_h[MAX_HANDLERS];
static u32 intc_mask, dmac_mask;
static u32 intc_pending, dmac_pending;
static CPU irq_cpu;
#define IRQ_STACK 0x000f0000u              /* kernel RAM below the game; free on a real PS2 too */
static int in_irq;

static u32 call_guest(u32 fn, u32 a0, u32 a1, u32 a2, u32 gp) {
    CPU *c = &irq_cpu;
    memset(c, 0, sizeof *c);
    VF0_FIX(c);
    c->fcr31 = 0x01000001;
    c->r[4].d[0] = SX32(a0); c->r[5].d[0] = SX32(a1); c->r[6].d[0] = SX32(a2);
    c->r[28].d[0] = SX32(gp);
    c->r[29].d[0] = IRQ_STACK - 0x100;
    in_irq++;
    guest_fn(fn)(c);
    in_irq--;
    return (u32)c->r[2].d[0];
}

static void run_handlers(Handler *hs, int cause) {
    for (int i = 0; i < MAX_HANDLERS; i++) {
        Handler *h = &hs[i];
        if (!h->used || !h->enabled || h->cause != cause) continue;
        u32 r = call_guest(h->fn, cause, h->arg, 0, h->gp);
        if (r == 0) break;                 /* [guess: 0 stops the chain] */
    }
}

/* INTC_STAT as the game reads it is a latch the game clears itself (it spins on the VBLANK bit:
   write 4, poll until set) [verified: loop at 0x10264c]; handler dispatch keeps its own pending set. */
static u32 intc_stat_latch;
void k_irq_raise(int cause) { intc_pending |= 1u << cause; intc_stat_latch |= 1u << cause; }
void k_dmac_raise(int ch) { dmac_pending |= 1u << ch; }
u32 k_intc_mask(void) { return intc_mask; }
u32 k_intc_stat(void) { return intc_stat_latch; }
void k_intc_ack(u32 bits) { intc_stat_latch &= ~bits; }

/* alarms: SetAlarm(hsyncs, handler, arg) */
typedef struct Alarm { int used; u64 due_us; u32 fn, arg, time, gp; } Alarm;
#define MAX_ALARMS 64
static Alarm alarms[MAX_ALARMS];

static u64 next_vsync_us;
static u32 vsync_flag_addr, vsync_csr_addr;
u64 gs_priv_read(u32 a);
static int vblank_end_pending;
static u64 vblank_end_us;

void hw_timers_poll(u64 now);              /* hw.c */
u64 hw_timers_next(void);
static void deci2_events(CPU *caller);
static void deliver(void) {
    if (in_irq || !g_intr_enabled) return;
    u64 now = k_now_us();
    if (now >= next_vsync_us) {
        next_vsync_us += (u64)VSYNC_US;
        if (now > next_vsync_us + 100000) next_vsync_us = now + (u64)VSYNC_US;   /* fell far behind */
        hw_tick(now);
        static long frames; extern long g_max_frames;
        frames++;                       /* every VBLANK counts (--bt-frame works without --frames) */
        prof_tick(frames);
        if (g_max_frames && frames >= g_max_frames) { LOG("--frames %ld reached", g_max_frames); exit(0); }
        extern long g_bt_frame;
        if (g_bt_frame && frames == g_bt_frame) {          /* --bt-frame N: where the running thread is at VBLANK N */
            void *bt[32]; int nb = backtrace(bt, 32);
            LOG("--bt-frame %ld: thread %d", g_bt_frame, cur ? cur->id : -1);
            backtrace_symbols_fd(bt, nb, 2);
            for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->status != TS_FREE)
                LOG("  thread %d entry %08x prio %d status %d wait %d obj %d ra %08x pc-ish %08x", i, threads[i]->entry, threads[i]->prio,
                    threads[i]->status, threads[i]->wait, threads[i]->wait_obj, (u32)threads[i]->c.r[31].d[0], (u32)threads[i]->c.r[25].d[0]);
        }
        {   /* Test switch PS2_MEMDUMP="N:DIR": at VBLANK N write GS local memory (gsmem.bin, 4 MB)
               and EE RAM (eeram.bin, 32 MB) to DIR, for offline texture and data checks */
            static long at = -2; static const char *dir;
            if (at == -2) {
                const char *e = getenv("PS2_MEMDUMP"); at = -1;
                if (e) { at = atol(e); dir = strchr(e, ':'); dir = dir ? dir + 1 : "."; }
            }
            if (at >= 0 && frames == at) {
                extern u8 g_gs_mem[]; char path[1024]; FILE *f;
                extern void gsvk_sync(void);
                gsvk_sync();            /* the GPU GS brings back only the shown picture each VBLANK */
                snprintf(path, sizeof path, "%s/gsmem.bin", dir);
                if ((f = fopen(path, "wb"))) { fwrite(g_gs_mem, 1, 4u << 20, f); fclose(f); }
                snprintf(path, sizeof path, "%s/eeram.bin", dir);
                if ((f = fopen(path, "wb"))) { fwrite(g_ram, 1, RAM_SIZE, f); fclose(f); }
                LOG("PS2_MEMDUMP: GS memory and EE RAM written to %s at VBLANK %ld", dir, frames);
            }
        }
        video_pump();
        if (g_game.vblank) g_game.vblank();
        gs_vsync();
        {   /* PS2_GS_STATS: VIF1/VU1 traffic every 300 VBLANKs, beside gs.c's GIF line (vif.c g_vif_stats) */
            static int on = -1; extern u64 g_vif_stats[8];
            extern u64 g_vu1_ns; extern int g_vu1_clock;
            if (on < 0) g_vu1_clock = on = getenv("PS2_GS_STATS") != NULL;
            if (on && frames % 300 == 0) {
                LOG("vif1 stats @%ld: words %llu mscal %llu mpg %llu unpack %llu direct %llu | vu1 runs %llu translated %llu interpreted, xgkicks %llu; VU1 %.1f ms, %.2f us a run",
                    (long)frames, (unsigned long long)g_vif_stats[0], (unsigned long long)g_vif_stats[1], (unsigned long long)g_vif_stats[2],
                    (unsigned long long)g_vif_stats[3], (unsigned long long)g_vif_stats[4], (unsigned long long)g_vif_stats[5],
                    (unsigned long long)g_vif_stats[6], (unsigned long long)g_vif_stats[7], (double)g_vu1_ns * 1e-6,
                    (double)g_vu1_ns * 1e-3 / (double)(g_vif_stats[5] + g_vif_stats[6] + 1));
                { extern void vu_miss_report(void); if (frames % 3000 == 0) vu_miss_report(); }
                g_vu1_ns = 0;
                memset(g_vif_stats, 0, sizeof g_vif_stats);
            }
        }
        {   /* PS2_PERF: every 300 VBLANKs, three game-frame markers (DISPFB changes and writes, gs.c;
               VBLANKs in which the GS drew), wall time and host CPU time. Under PS2_VCLOCK they give
               the game's own rate; on the wall clock fewer mean the PC didn't keep up (for F&F) */
            static int on = -1; static u64 last_ns, last_cpu_ns, last_writes[2], last_kicks, drawn, kicks0, pix0;
            extern u64 g_gs_kicks, g_gs_pixels; u64 gs_pictures(u64 from[2]);
            if (on < 0) on = getenv("PS2_PERF") != NULL;
            if (on) {
                if (g_gs_kicks != last_kicks) drawn++;
                last_kicks = g_gs_kicks;
            }
            if (on && frames % 300 == 0) {
                struct timespec ts; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
                u64 now = mono_ns(), cpu = (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
                const double gf = (double)gs_pictures(last_writes);
                if (last_ns) {
                    double wall = (double)(now - last_ns) / 1e9;
                    LOG("perf @%ld %s: 300 VBLANKs in %.2f s wall; %.0f game frames (%.2f/s; writes to the busier DISPFB, drawing in %llu VBLANKs); "
                        "per game frame %.0f primitives, %.0f pixels visited; host CPU %.0f%% of one core",
                        frames, g_vclock ? "vclock" : "wall", wall, gf, gf / wall, (unsigned long long)drawn,
                        gf > 0 ? (double)(g_gs_kicks - kicks0) / gf : 0, gf > 0 ? (double)(g_gs_pixels - pix0) / gf : 0,
                        100.0 * (double)(cpu - last_cpu_ns) / (double)(now - last_ns));
                }
                last_ns = now; last_cpu_ns = cpu; drawn = 0;
                kicks0 = g_gs_kicks; pix0 = g_gs_pixels;
            }
        }
        iop_core_run();                 /* the IOP core catches up once per frame too */                     /* GS: present the frame the CRTC shows (the GS side's gs code) */
        movie_vsync();
        {   /* the hang watch: new drawing, a new display address or a movie playing (hang.c) */
            extern u64 g_gs_kicks, g_gs_flips; extern int movie_active(void); static u64 movie_vblanks;
            if (movie_active()) movie_vblanks++;
            hang_progress(g_gs_kicks + g_gs_flips + movie_vblanks);
        }
        pad_vsync();
        k_irq_raise(2);
        vblank_end_pending = 1; vblank_end_us = now + 1400;
        /* SetVSyncFlag(flag, csr) arms one VBLANK: the flag gets 1 and *csr the GS CSR, once.
           Writing the flag every VBLANK forever put 1 into a dead stack slot (F&F's only caller,
           f_0044f900, passes stack variables), which later calls reuse for saved registers
           [verified 2026-11-18: F&F's s0 corruption and the crash after its logo] */
        if (vsync_flag_addr) {
            WRF32(vsync_flag_addr, 1);
            if (vsync_csr_addr) WRF64(vsync_csr_addr, gs_priv_read(0x12001000u));
            vsync_flag_addr = vsync_csr_addr = 0;
        }
    }
    if (vblank_end_pending && now >= vblank_end_us) { vblank_end_pending = 0; k_irq_raise(3); }
    for (int i = 0; i < MAX_ALARMS; i++) {
        Alarm *a = &alarms[i];
        if (a->used && now >= a->due_us) {
            a->used = 0;
            call_guest(a->fn, i + 1, a->time, a->arg, a->gp);
        }
    }
    hw_timers_poll(now);
    for (int cause = 0; cause < 15; cause++) {
        if ((intc_pending >> cause) & 1 && (intc_mask >> cause) & 1) {
            intc_pending &= ~(1u << cause);
            run_handlers(intc_h, cause);
        }
    }
    deci2_events(NULL);
    sif_pump();
    for (int ch = 0; ch < 16; ch++) {
        if ((dmac_pending >> ch) & 1 && (dmac_mask >> ch) & 1) {
            dmac_pending &= ~(1u << ch);
            run_handlers(dmac_h, ch);
        }
    }
}

/* Deci2Call: Sony's debugger link, which some libraries print through (sceTty: open, send, then poll until the "sent" event comes).
   There is no debugger, so the printed text goes to the log and the events come as if one had taken it [verified: Thrill Drive 3's
   0x169428 (the handler: 3 = ready for data, 4 = all sent) and 0x1695c0]. */
typedef struct Deci2 { int used, pending; u32 handler, opt, left, gp; int head; } Deci2;
static Deci2 deci2[8];
static int deci2_now = -1;                           /* the socket whose handler runs */
static void deci2_text(const u8 *s, u32 n) {
    static char line[512]; static u32 len;
    for (u32 i = 0; i < n; i++) {
        if (s[i] == '\n' || len == sizeof line - 1) { line[len] = 0; if (len) LOG("> %s", line); len = 0; if (s[i] == '\n') continue; }
        if (s[i] >= 32 || s[i] == '\t') line[len++] = (char)s[i];
    }
}
/* the handler's events for whatever was asked to be sent; on the caller's own stack when a thread polls */
static void deci2_events(CPU *caller) {
    if (deci2_now >= 0) return;
    for (int i = 0; i < 8; i++) {
        Deci2 *d = &deci2[i];
        if (!d->used || !d->pending) continue;
        d->pending = 0; d->head = 1; d->left = ~0u;
        deci2_now = i;
        for (int k = 0; k < 65 && d->used; k++) {
            const u32 before = d->left;
            const int ev = k < 64 && before ? 3 : 4;
            if (caller) {
                static CPU h;
                memset(&h, 0, sizeof h); VF0_FIX((&h));
                h.fcr31 = 0x01000001;
                h.r[4].d[0] = (u64)ev; h.r[6].d[0] = SX32(d->opt);
                h.r[28].d[0] = SX32(d->gp); h.r[29].d[0] = SX32(((u32)caller->r[29].d[0] - 0x100) & ~15u);
                in_irq++; guest_fn(d->handler)(&h); in_irq--;
            } else call_guest(d->handler, (u32)ev, 0, d->opt, d->gp);
            if (ev == 4) break;
            if (d->left == before) d->left = 0;     /* it had nothing (more) to send */
        }
        deci2_now = -1;
    }
}
static int deci2_call(CPU *c, int fn, u32 param) {
    const u32 s = param ? RDF32(param) : 0;
    Deci2 *d = s >= 1 && s <= 8 && deci2[s - 1].used ? &deci2[s - 1] : NULL;
    switch (fn) {
    case 1:                                          /* open {protocol, opt, handler, buffer} */
        for (int i = 0; i < 8; i++) if (!deci2[i].used) {
            deci2[i] = (Deci2){ .used = 1, .opt = RDF32(param + 4), .handler = RDF32(param + 8), .gp = (u32)c->r[28].d[0] };
            LOG("Deci2: protocol %#x opened: what it prints goes to the log", s);
            return i + 1;
        }
        return -1;
    case 2: if (!d) return -1; memset(d, 0, sizeof *d); return 1;
    case 3: if (!d) return -1; d->pending = 1; return 1;           /* send {socket, destination} */
    case 4: if (!d) return -1; if (!in_irq) deci2_events(c); return 1;     /* poll {socket} */
    case 5: case -5: return 0;                       /* receive: nobody writes to us */
    case 6: case -6: {                               /* from the handler: send {socket, address, bytes}, the first with a 12-byte header */
        const u32 at = RDF32(param + 4), n = RDF32(param + 8) & 0xffffu;
        if (!d) return -1;
        const u8 *p = n ? guest_ptr(at) : NULL, *e = n ? guest_ptr(at + n - 1) : NULL;
        if (!p || !e || (uintptr_t)e - (uintptr_t)p != n - 1) return n ? -1 : 0;
        if (d->head && n >= 12) { const u32 total = (u32)(p[0] | p[1] << 8); d->left = total; deci2_text(p + 12, n - 12); }
        else deci2_text(p, n);
        d->head = 0;
        d->left = d->left > n ? d->left - n : 0;
        return (int)n;
    }
    case 7: case -7: if (d) d->pending = 1; return 1;
    case 16: for (u32 i = 0; s && i < 1024; i++) { const u8 *t = guest_ptr(s + i); if (!t || !*t) break; deci2_text(t, 1); } return 0;     /* kputs {text} */
    default: return 0;
    }
}

static u64 next_event_us(void) {
    const u64 timer = hw_timers_next();
    u64 t = next_vsync_us;
    if (vblank_end_pending && vblank_end_us < t) t = vblank_end_us;
    for (int i = 0; i < MAX_ALARMS; i++) if (alarms[i].used && alarms[i].due_us < t) t = alarms[i].due_us;
    u64 sif = sif_next_due_us();                /* a held SIF reply (a disc read finishing) */
    if (sif && sif < t) t = sif;
    return timer < t ? timer : t;
}

/* Called from syscalls and hardware polls: run due interrupts, then let a better thread run. */
void k_poll(void) {
    if (!cur || in_irq) return;
    deliver();
    preempt();
}

/* ------------------------------------------------------------------------------ syscalls */
static u32 heap_start, heap_end;

static void sys_setup_thread(CPU *c) {
    u32 gp = A0, stack = A1, size = A2, args = A3;
    if (stack == 0xffffffffu) stack = RAM_SIZE - size;
    Thread *t = cur;
    t->gp = gp; t->stack = stack; t->stack_size = size;
    if (args) {      /* argc = 1, argv[0] = the boot path */
        char path[64];
        int n = snprintf(path, sizeof path, "cdrom0:\\%s;1", g_game.boot);
        WRF32(args, 1);
        WRF32(args + 4, args + 0x44);
        memcpy(g_mem + args + 0x44, path, n + 1);
    }
    RET(stack + size);
    TRACE("SetupThread gp=%08x stack=%08x size=%08x -> sp %08x", gp, stack, size, stack + size);
}

static int thread_id_ok(u32 id) { return id > 0 && id < MAX_THREADS && threads[id]; }

/* The syscall table lives in guest kernel memory, as on the EE. Newer Sony libkernels install
   their own helpers with SetSyscall (FindAddress 0x83, a kernel-memory copy 0x5a), find the table
   by searching kernel memory for them, then copy replacement BIOS code into kernel memory and
   install that too [verified 2026-11-06, F&F: f_00455728 searches 0x80000000-0x80080000].
   An installed entry runs only if it is translated game code; entries pointing into kernel
   memory are BIOS patches this kernel doesn't need: calling one returns 0, so the game's
   installer writes 0 back and the built-in call stays in charge. */
#define SYSCALL_TABLE 0x00010000u
void guest_syscall(CPU *c, u32 pc) {
    s32 n = (s32)c->r[3].d[0];
    int num = n < 0 ? -n : n;            /* negative numbers are the interrupt-context (i) forms */
    if (num < 256) {
        u32 user = RDF32(SYSCALL_TABLE + num * 4);
        if (user >= guest_text_start && user < guest_text_end) {
            /* the EE kernel saves the caller's registers on syscall entry and restores all but
               v0/v1 on return, so the game's own handlers (kernel-mode code) may use s0..s7 freely
               [verified 2026-11-18: F&F's s0 came back as 1 from sceSifCallRpc, crash at 0x216490] */
            Q save[32], hi = c->hi, lo = c->lo;
            memcpy(save, c->r, sizeof save);
            guest_fn(user)(c);
            Q v0 = c->r[2], v1 = c->r[3];
            memcpy(c->r, save, sizeof save);
            c->r[2] = v0; c->r[3] = v1; c->hi = hi; c->lo = lo;
            return;
        }
        if (user) { TRACE("syscall 0x%x: kernel-memory patch code at %08x not run", num, user); RET(0); return; }
    }
    switch (num) {
    case 0x02: hw_set_crt(A0, A1, A2); RET(0); break;                          /* SetGsCrt */
    case 0x04: LOG("Exit(%d)", A0); exit(0);
    case 0x10: case 0x12: {                                                     /* AddIntcHandler, AddDmacHandler */
        Handler *hs = num == 0x10 ? intc_h : dmac_h;
        int i;
        for (i = 1; i < MAX_HANDLERS && hs[i].used; i++) {}
        if (i == MAX_HANDLERS) { RET(-1); break; }
        hs[i] = (Handler){ 1, (int)A0, 1, A1, A2, T0, (u32)c->r[28].d[0] };
        TRACE("Add%sHandler(%d, %08x) $gp %08x -> %d", num == 0x10 ? "Intc" : "Dmac", A0, A1, hs[i].gp, i);
        if (!hs[i].gp) LOG("Add%sHandler(%d, %08x): registered with $gp 0, and runs with that", num == 0x10 ? "Intc" : "Dmac", A0, A1);
        RET(i); break;
    }
    case 0x11: case 0x13: {                                                     /* Remove...Handler */
        Handler *hs = num == 0x11 ? intc_h : dmac_h;
        if (A1 < MAX_HANDLERS) hs[A1].used = 0;
        RET(0); break;
    }
    case 0x14: case 0x1a: intc_mask |= 1u << A0; RET(1); break;               /* EnableIntc */
    case 0x15: case 0x1b: intc_mask &= ~(1u << A0); RET(1); break;            /* DisableIntc */
    case 0x16: case 0x1c: dmac_mask |= 1u << A0; RET(1); break;               /* EnableDmac */
    case 0x17: case 0x1d: dmac_mask &= ~(1u << A0); RET(1); break;            /* DisableDmac */
    case 0x18: case 0x1e: {                                                     /* SetAlarm */
        int i;
        for (i = 0; i < MAX_ALARMS && alarms[i].used; i++) {}
        if (i == MAX_ALARMS) { RET(-1); break; }
        alarms[i] = (Alarm){ 1, k_now_us() + (u64)(A0 * HSYNC_US), A1, A2, A0, (u32)c->r[28].d[0] };
        RET(i + 1); break;
    }
    case 0x19: case 0x1f: if (A0 >= 1 && A0 <= MAX_ALARMS) alarms[A0 - 1].used = 0; RET(0); break;
    case 0x20: {                                                                /* CreateThread */
        u32 p = A0;
        int id;
        for (id = 2; id < MAX_THREADS && threads[id] && threads[id]->status != TS_FREE; id++) {}
        if (id == MAX_THREADS) { RET(-1); break; }
        Thread *t = threads[id] ? threads[id] : thread_new(id);
        t->status = TS_DORMANT;
        t->entry = RDF32(p + 4); t->stack = RDF32(p + 8); t->stack_size = RDF32(p + 12);
        t->gp = RDF32(p + 16); t->init_prio = t->prio = RDF32(p + 20); t->attr = RDF32(p + 28); t->option = RDF32(p + 32);
        TRACE("CreateThread %d entry=%08x stack=%08x+%x prio=%d", id, t->entry, t->stack, t->stack_size, t->prio);
        RET(id); break;
    }
    case 0x21: if (thread_id_ok(A0) && threads[A0]->status == TS_DORMANT) threads[A0]->status = TS_FREE; RET(0); break;
    case 0x22: {                                                                /* StartThread */
        if (!thread_id_ok(A0)) { RET(-1); break; }
        Thread *t = threads[A0];
        t->arg = A1; t->prio = t->init_prio;
        thread_arm(t);
        make_ready(t);
        RET(0);
        preempt();
        break;
    }
    case 0x23: case 0x24:                                                       /* ExitThread, ExitDeleteThread */
        cur->status = num == 0x24 ? TS_FREE : TS_DORMANT;
        schedule();
        fatal("exited thread resumed");
    case 0x25: case 0x26:                                                       /* TerminateThread */
        if (thread_id_ok(A0) && threads[A0] != cur) threads[A0]->status = TS_DORMANT;
        RET(0); break;
    case 0x29: case 0x2a: {                                                     /* ChangeThreadPriority */
        Thread *t = A0 == 0 ? cur : thread_id_ok(A0) ? threads[A0] : NULL;
        if (!t) { RET(-1); break; }
        int old = t->prio;
        t->prio = (int)A1;
        if (t->status == TS_READY && t != cur) t->readyseq = ++ready_counter;
        RET(old);
        if (num == 0x29) preempt();
        break;
    }
    case 0x2b: case 0x2c: {                                                     /* RotateThreadReadyQueue */
        for (int i = 0; i < MAX_THREADS; i++) {
            Thread *t = threads[i];
            if (t && t->status == TS_READY && t->prio == (int)A0) t->readyseq = ++ready_counter;
        }
        RET(0);
        if (num == 0x2b) { Thread *t = pick(); if (t && t != cur) switch_to(t); }
        break;
    }
    case 0x2d: case 0x2e:                                                       /* ReleaseWaitThread */
        if (thread_id_ok(A0) && threads[A0]->status == TS_WAIT) { threads[A0]->c.r[2].d[0] = SX32(-418); make_ready(threads[A0]); }
        RET(0); break;
    case 0x2f: RET(cur->id); break;                                             /* GetThreadId */
    case 0x30: case 0x31: {                                                     /* ReferThreadStatus */
        Thread *t = A0 == 0 ? cur : thread_id_ok(A0) ? threads[A0] : NULL;
        if (!t) { RET(-1); break; }
        static const int st[] = { 0, 16, 2, 4, 8, 12 };
        int s = t == cur ? 1 : st[t->status];
        if (A1) {
            u32 p = A1;
            WRF32(p, s); WRF32(p + 4, t->entry); WRF32(p + 8, t->stack); WRF32(p + 12, t->stack_size);
            WRF32(p + 16, t->gp); WRF32(p + 20, t->init_prio); WRF32(p + 24, t->prio); WRF32(p + 28, t->attr);
            WRF32(p + 32, t->option); WRF32(p + 36, t->wait); WRF32(p + 40, t->wait_obj); WRF32(p + 44, t->wakeups);
        }
        RET(s); break;
    }
    case 0x32:                                                                  /* SleepThread */
        if (cur->wakeups > 0) { cur->wakeups--; RET(cur->id); break; }
        RET(cur->id);
        block(W_SLEEP, 0);
        break;
    case 0x33: case 0x34: {                                                     /* WakeupThread */
        if (!thread_id_ok(A0)) { RET(-1); break; }
        Thread *t = threads[A0];
        if (t->status == TS_WAIT && t->wait == W_SLEEP) make_ready(t); else t->wakeups++;
        RET(A0);
        if (num == 0x33) preempt();
        break;
    }
    case 0x35: case 0x36: {                                                     /* CancelWakeupThread */
        Thread *t = A0 == 0 ? cur : thread_id_ok(A0) ? threads[A0] : NULL;
        int n = t ? t->wakeups : -1;
        if (t) t->wakeups = 0;
        RET(n); break;
    }
    case 0x37: case 0x38: if (thread_id_ok(A0) && threads[A0] != cur && threads[A0]->status == TS_READY) threads[A0]->status = TS_SUSPEND; RET(0); break;
    case 0x39: case 0x3a: if (thread_id_ok(A0) && threads[A0]->status == TS_SUSPEND) make_ready(threads[A0]); RET(0); if (num == 0x39) preempt(); break;
    case 0x3c: sys_setup_thread(c); break;
    case 0x3d: heap_start = A0; heap_end = A1 == 0xffffffffu ? cur->stack : A0 + A1; RET(heap_start); break;   /* SetupHeap */
    case 0x3e: RET(heap_end); break;                                            /* EndOfHeap */
    case 0x40: {                                                                /* CreateSema */
        int i;
        for (i = 1; i < MAX_SEMAS && semas[i].used; i++) {}
        if (i == MAX_SEMAS) { RET(-1); break; }
        u32 p = A0;
        semas[i] = (Sema){ 1, (int)RDF32(p + 8), (int)RDF32(p + 4), (int)RDF32(p + 8), (int)RDF32(p + 16), RDF32(p + 20) };
        TRACE("CreateSema %d count=%d max=%d", i, semas[i].count, semas[i].max);
        RET(i); break;
    }
    case 0x41: if (A0 < MAX_SEMAS) semas[A0].used = 0; RET(A0); break;
    case 0x42: case 0x43: {                                                     /* SignalSema */
        if (A0 >= MAX_SEMAS || !semas[A0].used) { RET(-1); break; }
        Thread *w = NULL;
        for (int i = 0; i < MAX_THREADS; i++) {
            Thread *t = threads[i];
            if (t && t->status == TS_WAIT && t->wait == W_SEMA && t->wait_obj == (int)A0 && (!w || t->prio < w->prio))
                w = t;
        }
        if (w) make_ready(w); else semas[A0].count++;
        RET(A0);
        if (num == 0x42) preempt();
        break;
    }
    case 0x44: {                                                                /* WaitSema */
        if (A0 >= MAX_SEMAS || !semas[A0].used) { RET(-1); break; }
        RET(A0);
        if (semas[A0].count > 0) { semas[A0].count--; break; }
        block(W_SEMA, A0);
        break;
    }
    case 0x45: case 0x46:                                                       /* PollSema */
        if (A0 < MAX_SEMAS && semas[A0].used && semas[A0].count > 0) { semas[A0].count--; RET(A0); }
        else RET(-419);
        break;
    case 0x47: case 0x48: {                                                     /* ReferSemaStatus */
        if (A0 >= MAX_SEMAS || !semas[A0].used) { RET(-1); break; }
        int waiting = 0;
        for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->status == TS_WAIT && threads[i]->wait == W_SEMA && threads[i]->wait_obj == (int)A0) waiting++;
        u32 p = A1;
        WRF32(p, semas[A0].count); WRF32(p + 4, semas[A0].max); WRF32(p + 8, semas[A0].init); WRF32(p + 12, waiting);
        WRF32(p + 16, semas[A0].attr); WRF32(p + 20, semas[A0].option);
        RET(A0); break;
    }
    case 0x4b: {                                       /* GetOsdConfigParam: English, 4:3 [guess: bit layout from ps2sdk]; PS2_LANGUAGE=0-7:
                                                          Japanese, English, French, Spanish, German, Italian, Dutch, Portuguese */
        static int lang = -1;
        if (lang < 0) { const char *e = getenv("PS2_LANGUAGE"); lang = e && *e >= '0' && *e <= '7' ? *e - '0' : 1; }
        WRF32(A0, (u32)lang << 16); RET(0); break;
    }
    case 0x4a: RET(0); break;
    case 0x5c: case 0x5d: case 0x5e: case 0x5f: {      /* Enable/DisableIntcHandler, Enable/DisableDmacHandler */
        Handler *hs = num < 0x5e ? intc_h : dmac_h;
        if (A1 < MAX_HANDLERS) hs[A1].enabled = (num & 1) == 0;
        RET(0); break;
    }
    case 0x64: case 0x68: RET(0); break;               /* FlushCache */
    case 0x70: RET(hw_gs_imr()); break;                /* GsGetIMR */
    case 0x71: hw_set_gs_imr(A0); RET(0); break;       /* GsPutIMR */
    case 0x73: vsync_flag_addr = A0; vsync_csr_addr = A1; RET(0); break;
    case 0x74: TRACE("SetSyscall(0x%x, %08x)", A0, A1); if (A0 < 256) WRF32(SYSCALL_TABLE + A0 * 4, A1); RET(0); break;
    case 0x76: RET(sif_dma_stat(A0)); break;
    case 0x77: RET(sif_set_dma(A0, A1)); break;
    case 0x78: RET(0); break;                          /* SifSetDChain */
    case 0x79: sif_set_reg(A0, A1); RET(1); break;
    case 0x7a: RET(sif_get_reg(A0)); break;
    case 0x7c: RET(deci2_call(c, (int)A0, A1)); break;                          /* Deci2Call */
    case 0x7e: RET(0); break;                          /* MachineType */
    case 0x7f: RET(RAM_SIZE); break;                   /* GetMemorySize */
    default:
        LOG("syscall %s0x%x at %08x not implemented (a0=%08x a1=%08x)", n < 0 ? "-" : "", num, pc, A0, A1);
        RET(0);
    }
    k_poll();
}

/* A 1 ms host timer marks interrupts as possibly due; translated loops check the flag on every
   backward branch (IRQ_CHECK in ee.h) and come here. */
/* Test switch PS2_PROF=VBLANK:FILE (for F&F): from that VBLANK on, sample the host program counter
   1000 times a second of CPU time (SIGPROF) and, at exit, write "offset count" lines to FILE, offsets
   into this binary (resolve with nm -n; translated functions are hidden symbols). No system setup,
   unlike perf. */
#include <ucontext.h>
#include <dlfcn.h>
#define PROF_SLOTS (1 << 18)
static u64 prof_key[PROF_SLOTS]; static u32 prof_cnt[PROF_SLOTS];
static long prof_start = -1; static const char *prof_file; static u64 prof_lost;
static void on_prof(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    u64 pc = (u64)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
    u64 h = (pc * 0x9e3779b97f4a7c15ull) >> 46;
    for (int i = 0; i < 64; i++, h = (h + 1) & (PROF_SLOTS - 1)) {
        if (prof_key[h] == pc) { prof_cnt[h]++; return; }
        if (!prof_key[h]) { prof_key[h] = pc; prof_cnt[h] = 1; return; }
    }
    prof_lost++;
}
static void prof_write(void) {
    if (!prof_file || prof_start >= 0) return;          /* never started */
    struct itimerval off = { { 0, 0 }, { 0, 0 } }; setitimer(ITIMER_PROF, &off, NULL);
    Dl_info di; u64 base = 0;
    if (dladdr((void *)&prof_write, &di)) base = (u64)di.dli_fbase;
    FILE *f = fopen(prof_file, "w"); if (!f) return;
    for (u32 i = 0; i < PROF_SLOTS; i++) if (prof_key[i]) fprintf(f, "%llx %u\n", (unsigned long long)(prof_key[i] - base), prof_cnt[i]);
    fclose(f);
    LOG("PS2_PROF: samples written to %s (%llu lost)", prof_file, (unsigned long long)prof_lost);
}
static void prof_tick(long frame) {
    if (prof_start < 0 || frame < prof_start) return;
    prof_start = -1;
    struct sigaction sa = { 0 }; sa.sa_sigaction = on_prof; sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } }; setitimer(ITIMER_PROF, &it, NULL);
    atexit(prof_write);
    LOG("PS2_PROF: sampling from VBLANK %ld", frame);
}

volatile int g_irq_due;
static void on_alarm(int sig) { (void)sig; g_irq_due = 1; }
static void wall_timer_start(void) {
    struct sigaction sa = { 0 };
    sa.sa_handler = on_alarm;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = { { 0, 1000 }, { 0, 1000 } };
    setitimer(ITIMER_REAL, &it, NULL);
}
/* PS2_VCLOCK_UNTIL=N (with PS2_VCLOCK; for speed checks): the deterministic clock runs until VBLANK
   N, so a scripted route reaches the same place every time, then the wall clock takes over at the
   same time value and the rest runs in real time. */
static u64 vclock_until;
static void vclock_maybe_end(void) {
    extern u64 g_gs_frame;
    if (!vclock_until || g_gs_frame < vclock_until) return;
    g_start_ns = mono_ns() - v_us * 1000;
    g_vclock = 0; vclock_until = 0;
    g_vu_cycles_hook = NULL; g_gs_fill_hook = NULL;
    g_irq_due = 0;
    wall_timer_start();
    LOG("PS2_VCLOCK_UNTIL: wall clock from VBLANK %llu (virtual %llu us)", (unsigned long long)g_gs_frame, (unsigned long long)v_us);
}
void irq_check(CPU *c) {
    (void)c;
    if (g_vclock) {                     /* g_irq_due stays 1: count back-edges, poll every 32 us */
        static int edges;
        if (++edges < g_vclock * 32) return;
        edges = 0; v_us += 32;
        k_poll();
        vclock_maybe_end();
        return;
    }
    g_irq_due = 0; k_poll();
}

void guest_ei(CPU *c) { (void)c; g_intr_enabled = 1; k_poll(); }
void guest_di(CPU *c) { (void)c; g_intr_enabled = 0; }

void guest_break(CPU *c, u32 pc, u32 code) { (void)c; fatal("break %u at %08x", code, pc); }
_Noreturn void guest_unimpl(u32 pc, u32 w) { fatal("unimplemented instruction %08x at %08x", w, pc); }
_Noreturn void guest_felloff(u32 pc) { fatal("fell off translated code at %08x", pc); }
guest_fn_t guest_fn_slow(u32 a) {
    const guest_fn_t f = guest_fn_ranges(a);      /* another image of a several-image program */
    if (f) return f;
    fatal("no translated function at %08x (ra %08x)", a, cur ? (u32)cur->c.r[31].d[0] : 0);
}

u32 cop0_read(CPU *c, int n) {
    if (n == 9) return (u32)(k_now_us() * 294912 / 1000);    /* Count at 294.912 MHz */
    if (n == 12) return 0x70020c13 | (g_intr_enabled ? 0x10000 : 0);  /* Status; bit 16 = EIE, polled after di [verified: loop at 0x10f078] */
    if (n == 15) return 0x2e20;                                /* PRId */
    return c->cop0[n];
}
void cop0_write(CPU *c, int n, u32 v) { c->cop0[n] = v; }
/* eret: libkernel's kernel-mode helpers set ErrorEPC (or EPC) to their own ra and eret, which
   is a return [verified 2026-11-06, F&F 0x455d94-0x455d9c]; the translator emits ERET + return. */
void cop0_eret(CPU *c) {
    u32 st = c->cop0[12], to = (st & 4) ? c->cop0[30] : c->cop0[14];
    if (to != (u32)c->r[31].d[0]) LOG("eret to %08x but ra is %08x: treated as a return", to, (u32)c->r[31].d[0]);
    c->cop0[12] = st & ((st & 4) ? ~4u : ~2u);
}
int cop0_cond(CPU *c) { (void)c; return 1; }

/* -------------------------------------------------------------------------------- start */
void k_init(u32 entry) {
    g_start_ns = mono_ns();
    { const char *p = getenv("PS2_PROF"); static char pf[512];
      if (p && sscanf(p, "%ld:%511s", &prof_start, pf) == 2) prof_file = pf; else prof_start = -1; }
    const char *vc = getenv("PS2_VCLOCK");
    if (vc && atoi(vc) > 0) {
        g_vclock = atoi(vc) == 1 ? 8 : atoi(vc);
        g_irq_due = 1;
        if (!getenv("PS2_VCLOCK_NOCHARGE")) { g_vu_cycles_hook = vu_cycles_charge; g_gs_fill_hook = gs_fill_charge; }
        LOG("PS2_VCLOCK: deterministic clock, %d back-edges per microsecond%s", g_vclock,
            g_vu_cycles_hook ? ", VU1 and GS work charged" : "");
        const char *u = getenv("PS2_VCLOCK_UNTIL"); if (u) vclock_until = strtoull(u, NULL, 0);
    } else wall_timer_start();
    next_vsync_us = (u64)VSYNC_US;
    Thread *t = thread_new(1);
    t->entry = entry; t->prio = t->init_prio = 0;
    t->stack = RAM_SIZE - 0x10000; t->stack_size = 0x10000;     /* until SetupThread says */
    thread_arm(t);
    make_ready(t);
}

_Noreturn void k_run(void) {
    for (;;) {
        Thread *t = pick();
        if (t) {
            cur = t;
            fiber_switch(&idle_rsp, t->rsp);
            continue;
        }
        /* idle: sleep until the next event, then deliver it */
        u64 now = k_now_us(), due = next_event_us();
        if (g_vclock) { v_us = due > v_us ? due : v_us + 32; vclock_maybe_end(); }   /* nothing runs: jump to the next event (a due
                                                                but blocked one, e.g. a held SIF reply, still moves on) */
        else if (due > now) usleep(due - now > 2000 ? 2000 : (useconds_t)(due - now));
        Thread dummy = { 0 };
        cur = &dummy;          /* handlers need a current thread for k_cur_cpu; none is running */
        deliver();
        cur = NULL;
    }
}
