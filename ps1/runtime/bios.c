/* PS1 layer: BIOS HLE (no BIOS image). Our own code; PCSX-Redux's OpenBIOS (MIT, Copyright (c) 2019 PCSX-Redux
   authors, commit 56e2e25; NOTICE) is the reference for the behaviour: the function tables, the exception
   handler's priority chains and jmp_buf exit, the IRQ and root-counter handlers with their auto-acknowledge, the
   events. Rules and names from psx-spx "BIOS Function Summary". Nothing is copied from it as code.

   Kernel RAM (0x0-0xffff) holds what games read: the A0/B0/C0 tables (0x200, 0x874, 0x674, entries pointing at our
   stubs), the system table at 0x100 (ExCB chains, PCB, TCB, EvCB pointers and sizes), the TCB with the registers
   an exception saved, the EvCB array, the stubs (0xc000-0xcfff: an address there means "this BIOS function" or
   "this BIOS handler"; guest_fn maps it to C), the exception stack. A game that patches a table entry gets its
   own function called. A game that reads the exception handler's code (Psy-Q's _patch_gte and friends compare it
   with a pattern) sees zeros and leaves it alone.

   Exceptions: interrupts only (syscalls are handled at the instruction; overflow, address and bus errors aren't
   raised). bios_take_irq is the BIOS's exception handler in C: the registers go to the TCB, SR is pushed as the
   CPU does, the four priority chains run (verifier, then handler with its result) as guest calls, then the
   exception jmp_buf is "longjmp'd" to (HookEntryInt's, i.e. the game's own dispatcher, run as a guest call with
   its saved registers; or the default: return from the exception). ReturnFromException, from wherever the game
   calls it, unwinds to the end of bios_take_irq with a host longjmp; the registers come back from the TCB (so a
   game that edits the saved registers is obeyed) and SR is popped. */
#include <sys/mman.h>
#include <ucontext.h>
#include <ctype.h>
#include <stdarg.h>
#include "ps1.h"
#include "game.h"

/* ---------------------------------------------------------------- kernel RAM layout */
#define K_SYSTAB   0x100u
#define K_A0TAB    0x200u
#define K_C0TAB    0x674u
#define K_B0TAB    0x874u
#define K_EXCB     0xa000u      /* 4 chains x 8 bytes */
#define K_PCB      0xa020u
#define K_TCB      0xb000u      /* TCB_N threads of 0xc0 bytes */
#define TCB_N      4
#define K_EVCB     0xa200u      /* EVCB_N x 0x1c */
#define EVCB_N     64
#define K_STUBS    0xc000u      /* A0 0x000-0x3ff, B0 0x400-0x7ff, C0 0x800-0xbff, handlers 0xc00- */
#define K_HANDLERS (K_STUBS + 0xc00u)
#define K_RET      (K_STUBS + 0xffcu)   /* return address of the C side's guest calls */
#define K_NODES    0xd000u      /* our own chain nodes (16 bytes each) */
#define K_EXC_SP   0x8000f000u  /* exception stack top */
#define K_KHEAP    0x80007000u  /* kernel malloc area (B0:00) */
#define K_KHEAP_N  0x2000u

enum { H_T0V, H_T0H, H_T1V, H_T1H, H_T2V, H_T2H, H_T3V, H_T3H, H_IRQV, H_COUNT };

#define R(c, n) ((c)->r[n])
#define A0 r[4]
#define A1 r[5]
#define A2 r[6]
#define A3 r[7]
#define V0 r[2]

int bios_in_exception;
static u32 exc_jmpbuf;                       /* 0 = the default exit (return from the exception) */
static int timer_autoack[4] = { 1, 1, 1, 1 }, irq_autoack[11];
static u64 n_calls[3][256], n_irqs;
static int bios_unknown_logged;

static u32 rd32(u32 a) { return RD32(a); }
static void wr32(u32 a, u32 v) { WR32(a, v); }

/* the guest string at a (bounded) */
static void gstr(u32 a, char *out, size_t n) {
    size_t i = 0;
    for (; i + 1 < n; i++) { const u8 ch = (u8)RD8(a + (u32)i); if (!ch) break; out[i] = (char)ch; }
    out[i] = 0;
}

/* ---------------------------------------------------------------- guest calls */
void guest_call(CPU *c, u32 a) {
    c->r[31] = K_RET;
    guest_fn(a)(c);
}
static void ret_stub(CPU *c) { (void)c; }

/* ---------------------------------------------------------------- events */
enum { EV_FREE = 0, EV_DISABLED = 0x1000, EV_ENABLED = 0x2000, EV_READY = 0x4000 };
static u32 ev_addr(u32 id) { return K_EVCB + (id & 0xffff) % EVCB_N * 0x1c; }

static void deliver_event(CPU *c, u32 cls, u32 spec) {
    for (int i = 0; i < EVCB_N; i++) {
        const u32 e = K_EVCB + (u32)i * 0x1c;
        if (rd32(e + 4) != EV_ENABLED || rd32(e) != cls || rd32(e + 8) != spec) continue;
        const u32 mode = rd32(e + 12), fn = rd32(e + 16);
        if (mode == 0x2000) wr32(e + 4, EV_READY);
        else if (mode == 0x1000 && fn) {
            CPU save = *c;
            guest_call(c, fn);
            memcpy(c->r, save.r, sizeof c->r);
            c->hi = save.hi; c->lo = save.lo;
        }
    }
}

/* ---------------------------------------------------------------- the exception handler */
#define RFE_MAX 16
static jmp_buf rfe_jmp[RFE_MAX];
static int rfe_depth;

/* the running thread's TCB: the first word of the process block. (Until 2026-12-22 its status word was taken for the address, and the
   registers went to 4008h.) */
static u32 cur_tcb(void) { return rd32(K_PCB); }
static void tcb_save(CPU *c, u32 sr, u32 cause) {
    const u32 t = cur_tcb() + 8;
    for (int i = 0; i < 32; i++) wr32(t + 4u * (u32)i, c->r[i]);
    wr32(t + 0x80, c->pc);
    wr32(t + 0x84, c->hi);
    wr32(t + 0x88, c->lo);
    wr32(t + 0x8c, sr);
    wr32(t + 0x90, cause);
}
static void tcb_restore(CPU *c) {
    const u32 t = cur_tcb() + 8;
    for (int i = 1; i < 32; i++) c->r[i] = rd32(t + 4u * (u32)i);
    c->hi = rd32(t + 0x84);
    c->lo = rd32(t + 0x88);
    c->cop0[12] = rd32(t + 0x8c);
    c->pc = rd32(t + 0x80);
    cop0_rfe(c);
}

void bios_take_irq(CPU *c) {
    n_irqs++;
    /* a nested one: the thread's saved registers are the outer exception's and are kept here (the BIOS loses them) */
    u8 outer[0xc0];
    const int nested = bios_in_exception++;
    u32 tcb = cur_tcb() & (PS1_RAM_SIZE - 1);
    if (tcb > PS1_RAM_SIZE - sizeof outer) tcb = PS1_RAM_SIZE - sizeof outer;      /* a game wrote a bad address there */
    if (nested) memcpy(outer, ps1_ram + tcb, sizeof outer);
    const u32 sr = c->cop0[12];
    c->cop0[12] = (sr & ~0x3fu) | ((sr & 0xfu) << 2);       /* the CPU's push: interrupts off, kernel mode */
    c->cop0[13] = (c->cop0[13] & ~0x7cu) | 0x400u;          /* excode 0 (interrupt), IP2 */
    c->cop0[14] = c->pc;
    tcb_save(c, c->cop0[12], c->cop0[13]);
    const s64 cyc = c->cycles;
    if (rfe_depth >= RFE_MAX) { ps1_logf("bios: exceptions nested too deep\n"); longjmp(ps1_exit_jmp, 3); }
    if (!setjmp(rfe_jmp[rfe_depth++])) {
        c->r[29] = c->r[30] = K_EXC_SP - 0x600u * (u32)nested;
        for (int p = 0; p < 4; p++) {
            u32 node = rd32(K_EXCB + 8u * (u32)p);
            for (int guard = 0; node && guard < 64; guard++) {
                const u32 handler = rd32(node + 4), verifier = rd32(node + 8), next = rd32(node);
                if (verifier) {
                    guest_call(c, verifier);
                    const u32 v = c->V0;
                    if (v && handler) { c->A0 = v; guest_call(c, handler); }
                }
                node = next;
            }
        }
        if (exc_jmpbuf) {                                  /* the game's exit (HookEntryInt) */
            const u32 j = exc_jmpbuf;
            c->r[31] = rd32(j);
            c->r[29] = rd32(j + 4);
            c->r[30] = rd32(j + 8);
            for (int i = 0; i < 8; i++) c->r[16 + i] = rd32(j + 12 + 4u * (u32)i);
            c->r[28] = rd32(j + 44);
            c->V0 = 1;
            const u32 at = c->r[31];
            guest_fn_t f = ps1_native(at);
            if (f) f(c);
            else interp_run(c, at, 0xfffffffcu, 0);
        }
    }
    rfe_depth--;
    tcb_restore(c);
    (void)cyc;
    if (nested) memcpy(ps1_ram + tcb, outer, sizeof outer);
    bios_in_exception--;
}

/* ---------------------------------------------------------------- threads (B0:0E OpenTh, 0F CloseTh, 10 ChangeTh) */
/* The registers live in the TCBs as on the console (games set a new thread's SR there); a thread's C call stack is a host context
   of its own, since translated code keeps its calls on the host's. The idea of a host stack per thread is RecompOne's (d81dec8,
   NOTICE); the code is ours. A switch inside an exception isn't done (the handler's own C stack is in the way). */
static struct { ucontext_t ctx; void *stack; int live; } th[TCB_N];
static u32 tcb_of(int i) { return K_TCB + 0xc0u * (u32)i; }
static int th_cur(void) { return (int)((rd32(K_PCB) - K_TCB) / 0xc0u) % TCB_N; }
#define TH_STACK (1u << 20)

static void th_main(void) {
    CPU *c = &ps1_cpu;
    tcb_restore(c);
    const u32 pc = c->pc;
    c->r[31] = 0xfffffffcu;
    guest_fn_t f = ps1_native(pc);
    if (f) f(c);
    else interp_run(c, pc, 0xfffffffcu, 0);
    /* it returned, which nothing on the console catches: thread 0 goes on */
    const int i = th_cur();
    ps1_logf("bios: thread %d returned from its entry %08x\n", i, pc);
    wr32(tcb_of(i), 0x1000);
    th[i].live = 0;
    wr32(K_PCB, tcb_of(0));
    setcontext(&th[0].ctx);
}
static u32 open_th(CPU *c, u32 pc, u32 sp, u32 gp) {
    for (int i = 1; i < TCB_N; i++) {
        const u32 t = tcb_of(i);
        if (rd32(t) == 0x4000 || i == th_cur()) continue;
        for (u32 k = 0; k < 0xc0; k += 4) wr32(t + k, 0);
        wr32(t, 0x4000);
        wr32(t + 8 + 4 * 28, gp); wr32(t + 8 + 4 * 29, sp); wr32(t + 8 + 4 * 30, sp);
        wr32(t + 8 + 0x80, pc);
        wr32(t + 8 + 0x8c, (c->cop0[12] & ~0x3fu) | (c->cop0[12] & 0xf) << 2);      /* interrupts as now, in the pushed form */
        th[i].live = 0;
        return 0xff000000u | (u32)i;
    }
    return 0xffffffffu;
}
static u32 close_th(u32 h) {
    const u32 i = h & 0xff;
    if (i >= TCB_N || rd32(tcb_of((int)i)) != 0x4000) return 0;
    wr32(tcb_of((int)i), 0x1000);              /* its context goes when the slot is used again; the running thread runs on until it changes */
    return 1;
}
static void change_th(CPU *c, u32 h) {
    const int to = (int)(h & 0xff), from = th_cur();
    if (to >= TCB_N || rd32(tcb_of(to)) != 0x4000) { c->V0 = 0; return; }
    c->V0 = 1;
    if (to == from) return;
    if (bios_in_exception) { static int said; if (!said++) ps1_logf("bios: ChangeTh(%d) inside an exception: not done\n", to); c->V0 = 0; return; }
    if (!th[to].live && to) {
        if (!th[to].stack) {
            th[to].stack = mmap(NULL, TH_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (th[to].stack == MAP_FAILED) { th[to].stack = NULL; c->V0 = 0; return; }
        }
        getcontext(&th[to].ctx);
        th[to].ctx.uc_stack.ss_sp = th[to].stack; th[to].ctx.uc_stack.ss_size = TH_STACK; th[to].ctx.uc_link = NULL;
        makecontext(&th[to].ctx, th_main, 0);
        th[to].live = 1;
    }
    const u32 pc = c->pc;
    c->pc = c->r[31];
    tcb_save(c, (c->cop0[12] & ~0x3fu) | (c->cop0[12] & 0xf) << 2, 0);
    c->pc = pc;
    wr32(K_PCB, tcb_of(to));
    swapcontext(&th[from].ctx, &th[to].ctx);
    tcb_restore(c);                                 /* another thread changed back to this one */
}

static void return_from_exception(CPU *c) {
    if (rfe_depth > 0) longjmp(rfe_jmp[rfe_depth - 1], 1);
    if (bios_unknown_logged++ < 16) ps1_logf("bios: ReturnFromException outside an exception (ra %08x)\n", c->r[31]);
}

/* ---------------------------------------------------------------- our handlers (C0:00, C0:0C) */
static u32 irq_on(int n) { return irq_stat & irq_mask & (1u << n); }
static void h_timer_verifier(CPU *c, int t) {
    const int irq = t == 3 ? IRQ_VBLANK : IRQ_T0 + t;
    c->V0 = 0;
    if (!irq_on(irq)) return;
    deliver_event(c, 0xf2000000u + (u32)t, 2);
    c->V0 = 1;
}
static void h_timer_handler(CPU *c, int t) {
    const int irq = t == 3 ? IRQ_VBLANK : IRQ_T0 + t;
    if (!timer_autoack[t]) return;
    irq_stat &= ~(1u << irq);
    return_from_exception(c);
}
static void h_irq_verifier(CPU *c) {
    static const struct { int irq; u32 cls; } map[] = {
        { IRQ_CDROM, 0xf0000003u }, { IRQ_SPU, 0xf0000009u }, { IRQ_GPU, 0xf0000002u }, { IRQ_PIO, 0xf000000au },
        { IRQ_SIO1, 0xf000000bu }, { IRQ_VBLANK, 0xf0000001u }, { IRQ_T0, 0xf0000005u }, { IRQ_T1, 0xf0000006u },
        { IRQ_T2, 0xf0000006u }, { IRQ_SIO0, 0xf0000008u }, { IRQ_DMA, 0xf0000004u },   /* T2 as T1: the BIOS's own slip */
    };
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (!irq_on(map[i].irq)) continue;
        deliver_event(c, map[i].cls, 0x1000);
        if (irq_autoack[map[i].irq]) irq_stat &= ~(1u << map[i].irq);
    }
    c->V0 = 0;
}

static u32 pending_stub;
static void handler_stub(CPU *c) {
    const u32 k = pending_stub;
    switch (k) {
    case H_T0V: case H_T1V: case H_T2V: case H_T3V: h_timer_verifier(c, (int)(k / 2)); break;
    case H_T0H: case H_T1H: case H_T2H: case H_T3H: h_timer_handler(c, (int)(k / 2)); break;
    case H_IRQV: h_irq_verifier(c); break;
    }
}

static void enq(u32 prio, u32 node) {                          /* SysEnqIntRP: at the head of the chain */
    const u32 head = K_EXCB + 8u * (prio & 3);
    wr32(node, rd32(head));
    wr32(head, node);
}
static void deq(u32 prio, u32 node) {
    u32 p = K_EXCB + 8u * (prio & 3);
    for (int guard = 0; guard < 64; guard++) {
        const u32 n = rd32(p);
        if (!n) return;
        if (n == node) { wr32(p, rd32(n)); return; }
        p = n;
    }
}
static void own_node(u32 prio, int i, u32 handler, u32 verifier) {
    const u32 n = K_NODES + 16u * (u32)i;
    wr32(n + 4, handler);
    wr32(n + 8, verifier);
    wr32(n + 12, 0);
    deq(prio, n);
    enq(prio, n);
}
static void enqueue_rcnt_irqs(u32 prio) {
    irq_mask &= ~((1u << IRQ_VBLANK) | (1u << IRQ_T0) | (1u << IRQ_T1) | (1u << IRQ_T2));
    for (int t = 0; t < 4; t++) {
        timer_autoack[t] = 1;
        own_node(prio, t, K_HANDLERS + 4u * (u32)(2 * t + 1), K_HANDLERS + 4u * (u32)(2 * t));
    }
}
static void enqueue_irq_handler(u32 prio) {
    memset(irq_autoack, 0, sizeof irq_autoack);
    own_node(prio, 4, 0, K_HANDLERS + 4u * H_IRQV);
}

/* ---------------------------------------------------------------- heap (A0:33-39) and kernel heap (B0:00/01) */
/* blocks: a header word (size | 1 when in use) before each; first fit; neighbours merged on free */
static u32 heap_lo, heap_hi;
static u32 h_alloc(u32 lo, u32 hi, u32 n) {
    n = (n + 3) & ~3u;
    for (u32 p = lo; p + 4 <= hi;) {
        const u32 h = rd32(p), sz = h & ~3u;
        if (!sz) return 0;
        if (!(h & 1) && sz >= n) {
            if (sz >= n + 8) { wr32(p + 4 + n, sz - n - 4); wr32(p, n | 1); }
            else wr32(p, sz | 1);
            return p + 4;
        }
        p += 4 + sz;
    }
    return 0;
}
static void h_free(u32 lo, u32 hi, u32 a) {
    if (a < lo + 4 || a >= hi) return;
    wr32(a - 4, rd32(a - 4) & ~1u);
    for (u32 p = lo; p + 4 <= hi;) {                           /* merge free neighbours */
        const u32 h = rd32(p), sz = h & ~3u;
        if (!sz) break;
        const u32 q = p + 4 + sz;
        if (!(h & 1) && q + 4 <= hi && !(rd32(q) & 1) && (rd32(q) & ~3u)) { wr32(p, sz + 4 + (rd32(q) & ~3u)); continue; }
        p = q;
    }
}
static void h_init(u32 lo, u32 n) { if (n >= 8) wr32(lo, (n - 4) & ~3u); }

/* ---------------------------------------------------------------- printf (A0:3F) */
static void bios_printf(CPU *c) {
    char fmt[1024], out[4096];
    gstr(c->A0, fmt, sizeof fmt);
    int argi = 1;
    size_t o = 0;
#define ARG() (argi < 4 ? c->r[4 + argi++] : rd32(c->r[29] + 4u * (u32)(argi++)))
    for (const char *p = fmt; *p && o < sizeof out - 64; p++) {
        if (*p != '%') { out[o++] = *p; continue; }
        char spec[32] = "%";
        size_t k = 1;
        p++;
        while (*p && strchr("-+ #0", *p) && k < 8) spec[k++] = *p++;
        if (*p == '*') { k += (size_t)snprintf(spec + k, 12, "%d", (int)ARG()); p++; }
        while (isdigit((u8)*p) && k < 16) spec[k++] = *p++;
        if (*p == '.') { spec[k++] = *p++; while (isdigit((u8)*p) && k < 24) spec[k++] = *p++; }
        while (*p == 'l' || *p == 'h') p++;
        if (!*p) break;
        const char cv = *p;
        switch (cv) {
        case 'd': case 'i': spec[k++] = 'd'; spec[k] = 0; o += (size_t)snprintf(out + o, sizeof out - o, spec, (int)ARG()); break;
        case 'u': case 'x': case 'X': case 'o': spec[k++] = cv; spec[k] = 0; o += (size_t)snprintf(out + o, sizeof out - o, spec, (unsigned)ARG()); break;
        case 'p': o += (size_t)snprintf(out + o, sizeof out - o, "%x", (unsigned)ARG()); break;
        case 'c': spec[k++] = 'c'; spec[k] = 0; o += (size_t)snprintf(out + o, sizeof out - o, spec, (int)ARG()); break;
        case 's': { char s[512]; gstr(ARG(), s, sizeof s); spec[k++] = 's'; spec[k] = 0; o += (size_t)snprintf(out + o, sizeof out - o, spec, s); break; }
        case '%': out[o++] = '%'; break;
        default: out[o++] = cv; break;
        }
        if (o > sizeof out - 64) o = sizeof out - 64;
    }
#undef ARG
    fwrite(out, 1, o, stdout);
    fflush(stdout);
    c->V0 = (u32)o;
}

/* ---------------------------------------------------------------- files: cdrom: on the drive's disc; bu00:/bu10: the
   memory cards' file level (card.c). Card reads and writes finish at once; opened with 0x8000 (async) they also
   deliver the card's done events (HwCARD/SwCARD, EvSpIOE) as the BIOS does when the transfer ends. */
typedef struct Fd { int used, disc; u32 lba, size, pos; int port, first; u32 mode; } Fd;
static Fd fds[16];
static u32 last_error;

static void card_events(CPU *c, int ok) {
    deliver_event(c, 0xf0000011u, ok ? 0x0004 : 0x0100);      /* HwCARD: done, or timeout (no card) */
    deliver_event(c, 0xf4000001u, ok ? 0x0004 : 0x0100);      /* SwCARD */
}

static int fd_alloc(void) { for (int i = 2; i < 16; i++) if (!fds[i].used) return i; return -1; }

static void f_open(CPU *c) {
    char path[256];
    gstr(c->A0, path, sizeof path);
    const u32 mode = c->A1;
    const char *name;
    const int port = card_dev_port(path, &name);
    if (port >= 0) {
        int first = -1;
        if (mode & 0x200) { const int blocks = (int)(mode >> 16) ? (int)(mode >> 16) : 1; first = card_create(port, name, blocks); }
        else first = card_find(port, name);
        const int i = first >= 0 ? fd_alloc() : -1;
        if (i < 0) { ps1_logf("bios: open %s (mode %x): %s\n", path, mode, card_present(port) ? "no such file / no room" : "no card"); c->V0 = 0xffffffffu; last_error = 2; return; }
        fds[i] = (Fd){ 1, 0, 0, card_file_size(port, first), 0, port, first, mode };
        ps1_logf("bios: open %s (mode %x, block %d, %u bytes) -> %d\n", path, mode, first, fds[i].size, i);
        c->V0 = (u32)i;
        return;
    }
    if (!strncasecmp(path, "cdrom", 5)) {
        u32 lba, size;
        if (!iso_find(cd_current(), path, &lba, &size)) { ps1_logf("bios: open %s: not on the disc\n", path); c->V0 = 0xffffffffu; last_error = 2; return; }
        const int i = fd_alloc();
        if (i >= 0) {
            fds[i] = (Fd){ 1, cd_current(), lba, size, 0, -1, 0, mode };
            ps1_logf("bios: open %s (LBA %u, %u bytes) -> %d\n", path, lba, size, i);
            c->V0 = (u32)i;
            return;
        }
    }
    ps1_logf("bios: open %s: no such device\n", path);
    last_error = 2;
    c->V0 = 0xffffffffu;
}
static void f_read(CPU *c) {
    const u32 fd = c->A0, dst = c->A1;
    u32 n = c->A2;
    if (fd >= 16 || !fds[fd].used) { c->V0 = 0xffffffffu; return; }
    Fd *f = &fds[fd];
    if (f->pos >= f->size) { c->V0 = 0; return; }
    if (n > f->size - f->pos) n = f->size - f->pos;
    if (f->port >= 0) {
        u8 *b = malloc(n ? n : 1);
        const int got = card_rw(f->port, f->first, f->pos, b, n, 0);
        for (int i = 0; i < got; i++) WR8(dst + (u32)i, b[i]);
        free(b);
        f->pos += (u32)got;
        c->V0 = (u32)got;
        if (f->mode & 0x8000) card_events(c, 1);
        return;
    }
    u8 sec[2352];
    for (u32 done = 0; done < n;) {
        const u32 p = f->pos + done, off = p % 2048, k = (n - done) < 2048 - off ? n - done : 2048 - off;
        if (!cd_read_sector(f->disc, f->lba + p / 2048, sec)) break;
        for (u32 i = 0; i < k; i++) WR8(dst + done + i, sec[24 + off + i]);
        done += k;
    }
    f->pos += n;
    c->V0 = n;
}
static void f_write(CPU *c) {
    const u32 fd = c->A0, src = c->A1, n = c->A2;
    if (fd == 1) { for (u32 i = 0; i < n; i++) putchar((int)RD8(src + i)); fflush(stdout); c->V0 = n; return; }
    if (fd >= 16 || !fds[fd].used || fds[fd].port < 0) { c->V0 = 0xffffffffu; return; }
    Fd *f = &fds[fd];
    u32 k = f->pos < f->size ? f->size - f->pos : 0;
    if (k > n) k = n;
    u8 *b = malloc(k ? k : 1);
    for (u32 i = 0; i < k; i++) b[i] = (u8)RD8(src + i);
    const int put = card_rw(f->port, f->first, f->pos, b, k, 1);
    free(b);
    f->pos += (u32)put;
    c->V0 = (u32)put;
    if (f->mode & 0x8000) card_events(c, 1);
}

/* firstfile(pattern, DIRENTRY) / nextfile(DIRENTRY): name[20], attr, size, next, head (first block), system[4] */
static int ff_port, ff_it;
static char ff_pat[64];
static void dir_next(CPU *c, u32 de) {
    char name[21];
    u32 size;
    const int b = card_dir_next(ff_port, &ff_it, ff_pat, name, &size);
    if (b < 0) { c->V0 = 0; return; }
    for (int i = 0; i < 20; i++) WR8(de + (u32)i, (u32)(u8)name[i]);
    wr32(de + 20, 0x50); wr32(de + 24, size); wr32(de + 28, 0); wr32(de + 32, (u32)b); wr32(de + 36, 0);
    c->V0 = de;
}
static void first_file(CPU *c) {
    char path[256];
    gstr(c->A0, path, sizeof path);
    const char *name;
    ff_port = card_dev_port(path, &name);
    ff_it = 1;
    c->V0 = 0;
    if (ff_port < 0) { ps1_logf("bios: firstfile %s: only bu00:/bu10: are listed\n", path); return; }
    snprintf(ff_pat, sizeof ff_pat, "%s", *name ? name : "*");
    card_events(c, card_present(ff_port));                     /* the BIOS reads the card's first sector here, found or not */
    dir_next(c, c->A1);
    ps1_logf("bios: firstfile %s -> %s\n", path, c->V0 ? "found" : "none");
}

/* ---------------------------------------------------------------- Exec / Load (A0:41-43, A0:51) */
u32 ps1_exe_entry;
static int load_exe(CPU *c, const char *path, u32 header) {
    u8 *d;
    u32 size;
    if (!iso_read_file(cd_current(), path, &d, &size) || size < 0x800 || memcmp(d, "PS-X EXE", 8)) {
        ps1_logf("bios: load %s: not found or not a PS-X EXE\n", path);
        return 0;
    }
    u32 h[13];
    memcpy(h, d + 0x10, sizeof h);                 /* pc0 gp0 t_addr t_size d_addr d_size b_addr b_size s_addr s_size ... */
    for (u32 i = 0; i < h[3] && 0x800 + i < size; i++) WR8(h[2] + i, d[0x800 + i]);
    for (int i = 0; i < 13; i++) wr32(header + 4u * (u32)i, h[i]);
    ps1_logf("bios: loaded %s: %u bytes at %08x, entry %08x\n", path, h[3], h[2], h[0]);
    free(d);
    (void)c;
    ps1_arm_program();
    return 1;
}

/* Exec(header, param1, param2): clears the BSS, sets gp, sp (from the header's s_addr + s_size when s_addr isn't
   0), calls the entry with a0 = param1, a1 = param2, and when the program returns comes back with 1 */
static void exec(CPU *c, u32 header, u32 p1, u32 p2) {
    const u32 pc0 = rd32(header), gp0 = rd32(header + 4), b = rd32(header + 24), bs = rd32(header + 28);
    const u32 sp = rd32(header + 32), sp_size = rd32(header + 36);
    for (u32 i = 0; i < bs; i += 4) wr32(b + i, 0);
    CPU save = *c;
    if (sp) c->r[29] = c->r[30] = sp + sp_size;
    c->r[28] = gp0;
    c->A0 = p1; c->A1 = p2;
    ps1_logf("bios: exec %08x (gp %08x sp %08x, a0 %08x a1 %08x)%s\n", pc0, gp0, c->r[29], p1, p2,
             ps1_program_armed() ? ", translated" : ", interpreted");
    guest_call(c, pc0);
    memcpy(c->r, save.r, sizeof c->r);
    c->V0 = 1;
}

static char next_exe[256];
static u32 next_sp, next_sp_size;
/* as LoadExec: the stack given replaces the header's (s_addr, s_size), then Exec(header, 1, 0) */
void bios_exec_header(CPU *c, u32 header, u32 sp, u32 sp_size) {
    if (sp) { wr32(header + 32, sp); wr32(header + 36, sp_size); }
    exec(c, header, 1, 0);
}
int bios_exec_file(CPU *c, const char *path, int disc, u32 sp, u32 sp_size) {
    (void)disc;
    const u32 hdr = 0x8000b800u;                               /* a header buffer in kernel RAM */
    if (!load_exe(c, path, hdr)) return 0;
    bios_exec_header(c, hdr, sp, sp_size);
    return 1;
}

/* LoadExec never returns to its caller: the run starts over from the top (main.c) with the new program */
static void load_exec(CPU *c) {
    gstr(c->A0, next_exe, sizeof next_exe);
    next_sp = c->A1;
    next_sp_size = c->A2;
    ps1_logf("bios: LoadExec %s (sp %08x + %x)\n", next_exe, next_sp, next_sp_size);
    longjmp(ps1_exit_jmp, 2);
}
const char *bios_next_exe(u32 *sp, u32 *sp_size) { *sp = next_sp; *sp_size = next_sp_size; return next_exe; }

/* ---------------------------------------------------------------- memory cards: the sector calls (chan 0x00 slot 1,
   0x10 slot 2), finished at once with their events delivered (the BIOS delivers them from its SIO interrupt) */
static int chan_port(u32 chan) { return (int)((chan >> 4) & 1); }
static void card_sector_call(CPU *c, int write) {
    const int port = chan_port(c->A0);
    const u32 sec = c->A1 & 0x3ff, buf = c->A2;
    const int ok = card_present(port) && c->A1 < 1024;
    if (ok && write) {
        u8 b[128];
        for (u32 i = 0; i < 128; i++) b[i] = (u8)RD8(buf + i);
        card_write_sector(port, sec, b);
    } else if (ok) {
        const u8 *p = card_sector(port, sec);
        for (u32 i = 0; i < 128; i++) WR8(buf + i, p[i]);
    }
    card_events(c, ok);
    c->V0 = 1;
}
static void card_info(CPU *c) { card_events(c, card_present(chan_port(c->A0))); c->V0 = 1; }

/* ---------------------------------------------------------------- the tables */
static void unknown(CPU *c, int t, u32 n) {
    static u8 seen[3][256];
    if (!seen[t][n & 255]) { seen[t][n & 255] = 1; ps1_logf("bios: %c0:%02x not implemented (ra %08x)\n", "ABC"[t], n, c->r[31]); }
    c->V0 = 0;
}

static void a0(CPU *c, u32 n) {
    char s[256];
    const u32 a0 = c->A0, a1 = c->A1, a2 = c->A2;
    switch (n) {
    case 0x0e: case 0x0f: c->V0 = (u32)abs((s32)a0); break;
    case 0x10: case 0x11: gstr(a0, s, sizeof s); c->V0 = (u32)atoi(s); break;
    case 0x13: ps1_logf("bios: setjmp (A0:13) at ra %08x: guest setjmp/longjmp not supported\n", c->r[31]); c->V0 = 0; break;
    case 0x14: ps1_logf("bios: longjmp (A0:14) not supported\n"); longjmp(ps1_exit_jmp, 3);
    case 0x15: { u32 d = a0; while (RD8(d)) d++; for (u32 i = 0;; i++) { const u32 ch = RD8(a1 + i); WR8(d + i, ch); if (!ch) break; } c->V0 = a0; break; }
    case 0x17: case 0x18: {                                    /* strcmp, strncmp */
        int r = 0;
        for (u32 i = 0; n == 0x17 || i < a2; i++) {
            const int x = (int)RD8(a0 + i), y = (int)RD8(a1 + i);
            if (x != y) { r = x - y; break; }
            if (!x) break;
        }
        c->V0 = (u32)r;
        break;
    }
    case 0x19: for (u32 i = 0;; i++) { const u32 ch = RD8(a1 + i); WR8(a0 + i, ch); if (!ch) break; } c->V0 = a0; break;
    case 0x1a: { u32 i = 0; for (; i < a2; i++) { const u32 ch = RD8(a1 + i); WR8(a0 + i, ch); if (!ch) break; } for (; i < a2; i++) WR8(a0 + i, 0); c->V0 = a0; break; }
    case 0x1b: { u32 i = 0; while (RD8(a0 + i)) i++; c->V0 = i; break; }
    case 0x1c: case 0x1e: { u32 p = a0; c->V0 = 0; for (;; p++) { const u32 ch = RD8(p); if (ch == (a1 & 0xff)) { c->V0 = p; break; } if (!ch) break; } break; }
    case 0x1d: case 0x1f: { u32 p = a0, r = 0; for (;; p++) { const u32 ch = RD8(p); if (ch == (a1 & 0xff)) r = p; if (!ch) break; } c->V0 = r; break; }
    case 0x25: c->V0 = (u32)toupper((int)(a0 & 0xff)); break;
    case 0x26: c->V0 = (u32)tolower((int)(a0 & 0xff)); break;
    case 0x27: for (u32 i = 0; i < a2; i++) WR8(a1 + i, RD8(a0 + i)); break;     /* bcopy(src, dst, n) */
    case 0x28: for (u32 i = 0; i < a1; i++) WR8(a0 + i, 0); break;
    case 0x29: case 0x2d: { int r = 0; for (u32 i = 0; i < a2; i++) { const int x = (int)RD8(a0 + i), y = (int)RD8(a1 + i); if (x != y) { r = x - y; break; } } c->V0 = (u32)r; break; }
    case 0x2a: for (u32 i = 0; i < a2; i++) WR8(a0 + i, RD8(a1 + i)); c->V0 = a0; break;
    case 0x2b: for (u32 i = 0; i < a2; i++) WR8(a0 + i, a1); c->V0 = a0; break;
    case 0x2c:
        if (a0 < a1) for (u32 i = 0; i < a2; i++) WR8(a0 + i, RD8(a1 + i));
        else for (u32 i = a2; i-- > 0;) WR8(a0 + i, RD8(a1 + i));
        c->V0 = a0;
        break;
    case 0x2e: { c->V0 = 0; for (u32 i = 0; i < a2; i++) if (RD8(a0 + i) == (a1 & 0xff)) { c->V0 = a0 + i; break; } break; }
    case 0x2f: { static u32 seed = 0x24040001; seed = seed * 0x41c64e6d + 12345; c->V0 = (seed >> 16) & 0x7fff; break; }
    case 0x30: { break; }
    case 0x33: c->V0 = h_alloc(heap_lo, heap_hi, a0); break;
    case 0x34: h_free(heap_lo, heap_hi, a0); break;
    case 0x37: { const u32 p = h_alloc(heap_lo, heap_hi, a0 * a1); for (u32 i = 0; p && i < a0 * a1; i++) WR8(p + i, 0); c->V0 = p; break; }
    case 0x38: {
        const u32 p = h_alloc(heap_lo, heap_hi, a1);
        if (p && a0) { const u32 old = rd32(a0 - 4) & ~3u; for (u32 i = 0; i < old && i < a1; i++) WR8(p + i, RD8(a0 + i)); h_free(heap_lo, heap_hi, a0); }
        c->V0 = p;
        break;
    }
    case 0x39: heap_lo = a0; heap_hi = a0 + a1; h_init(a0, a1); ps1_logf("bios: InitHeap %08x + %x\n", a0, a1); break;
    case 0x3c: putchar((int)(a0 & 0xff)); fflush(stdout); c->V0 = a0; break;
    case 0x3e: gstr(a0, s, sizeof s); puts(s); fflush(stdout); break;
    case 0x3f: bios_printf(c); break;
    case 0x42: { gstr(a0, s, sizeof s); c->V0 = (u32)load_exe(c, s, a1); break; }
    case 0x43: exec(c, a0, a1, a2); break;
    case 0x44: case 0x45: break;                               /* FlushCache; init_a0_b0_c0 */
    case 0x46: case 0x47: case 0x48: case 0x4a: break;
    case 0x49: gpu_gp0(a0); break;                             /* GPU_cw */
    case 0x4d: c->V0 = gpu_read(0x1f801814); break;
    case 0x4e: break;                                          /* GPU_sync: transfers finish at once */
    case 0x51: load_exec(c); break;
    case 0x54: case 0x56: case 0x71: case 0x72: case 0x55: case 0x70: case 0xa3: case 0xa2: break;  /* CD/card BIOS setup */
    case 0x9f: break;
    case 0xab: case 0xac: card_info(c); break;                 /* _card_info, _card_load */
    case 0xb4: c->V0 = 0; break;
    default: unknown(c, 0, n); break;
    }
}

static void b0(CPU *c, u32 n) {
    const u32 a0 = c->A0, a1 = c->A1, a2 = c->A2, a3 = c->A3;
    switch (n) {
    case 0x00: c->V0 = h_alloc(K_KHEAP, K_KHEAP + K_KHEAP_N, a0); break;
    case 0x01: h_free(K_KHEAP, K_KHEAP + K_KHEAP_N, a0); break;
    case 0x02: {                                               /* SetRCnt(spec, target, flags) */
        const u32 t = a0 & 0xffff;
        c->V0 = 0;
        if (t >= 3) break;
        u32 mode = 0x48;
        if (a2 & 0x10) mode |= 1;
        if (a2 & 1) mode |= 0x100;
        if (a2 & 0x1000) mode |= 0x10;
        timers_write(0x1f801104 + 16 * t, 0);
        timers_write(0x1f801108 + 16 * t, a1);
        timers_write(0x1f801104 + 16 * t, mode);
        c->V0 = 1;
        break;
    }
    case 0x03: c->V0 = (a0 & 0xffff) < 3 ? timers_read(0x1f801100 + 16 * (a0 & 0xffff)) : 0; break;
    case 0x04: { static const int m[4] = { IRQ_T0, IRQ_T1, IRQ_T2, IRQ_VBLANK }; irq_mask |= 1u << m[a0 & 3]; c->V0 = (a0 & 0xffff) <= 2; break; }
    case 0x05: { static const int m[4] = { IRQ_T0, IRQ_T1, IRQ_T2, IRQ_VBLANK }; irq_mask &= ~(1u << m[a0 & 3]); c->V0 = 1; break; }
    case 0x06: if ((a0 & 0xffff) < 3) timers_write(0x1f801100 + 16 * (a0 & 0xffff), 0); c->V0 = (a0 & 0xffff) < 3; break;
    case 0x07: deliver_event(c, a0, a1); break;
    case 0x08: {                                               /* OpenEvent(class, spec, mode, func) */
        c->V0 = 0xffffffffu;
        for (int i = 0; i < EVCB_N; i++) {
            const u32 e = K_EVCB + (u32)i * 0x1c;
            if (rd32(e + 4) != EV_FREE) continue;
            wr32(e, a0); wr32(e + 4, EV_DISABLED); wr32(e + 8, a1); wr32(e + 12, a2); wr32(e + 16, a3);
            c->V0 = 0xf1000000u | (u32)i;
            break;
        }
        break;
    }
    case 0x09: wr32(ev_addr(a0) + 4, EV_FREE); c->V0 = 1; break;
    case 0x0a: {                                               /* WaitEvent: time runs until it is ready */
        const u32 e = ev_addr(a0);
        c->V0 = 0;
        if (rd32(e + 4) == EV_READY) { wr32(e + 4, EV_ENABLED); c->V0 = 1; break; }
        if (rd32(e + 4) != EV_ENABLED) break;
        for (int guard = 0; rd32(e + 4) != EV_READY && guard < 100000; guard++) {
            if (c->next_event > c->cycles) { PROF_ADD(ps1_prof_idle_cyc, c->next_event - c->cycles); c->cycles = c->next_event; }
            ps1_event(c);
        }
        wr32(e + 4, EV_ENABLED);
        c->V0 = 1;
        break;
    }
    case 0x0b: { const u32 e = ev_addr(a0); c->V0 = 0; if (rd32(e + 4) == EV_READY) { wr32(e + 4, EV_ENABLED); c->V0 = 1; } c->cycles += 20; PROF_ADD(ps1_prof_bios_cyc, 20); break; }
    case 0x0c: { const u32 e = ev_addr(a0); if (rd32(e + 4) != EV_FREE) wr32(e + 4, EV_ENABLED); c->V0 = 1; break; }
    case 0x0d: { const u32 e = ev_addr(a0); if (rd32(e + 4) != EV_FREE) wr32(e + 4, EV_DISABLED); c->V0 = 1; break; }
    case 0x0e: c->V0 = open_th(c, a0, a1, a2); break;
    case 0x0f: c->V0 = close_th(a0); break;
    case 0x10: change_th(c, a0); break;
    case 0x12: case 0x13: case 0x14: {                         /* InitPad, StartPad, StopPad: no pads (Stage 3) */
        static u32 b1, n1, b2, n2;
        if (n == 0x12) { b1 = a0; n1 = a1; b2 = a2; n2 = a3; }
        for (u32 i = 0; i < n1 && b1; i++) WR8(b1 + i, 0xff);
        for (u32 i = 0; i < n2 && b2; i++) WR8(b2 + i, 0xff);
        c->V0 = 1;
        break;
    }
    case 0x17: return_from_exception(c); break;
    case 0x18: exc_jmpbuf = 0; break;                          /* ResetEntryInt */
    case 0x19: exc_jmpbuf = a0; ps1_logf("bios: HookEntryInt %08x (ra %08x, sp %08x)\n", a0, rd32(a0), rd32(a0 + 4)); break;
    case 0x20: {                                               /* UnDeliverEvent */
        for (int i = 0; i < EVCB_N; i++) {
            const u32 e = K_EVCB + (u32)i * 0x1c;
            if (rd32(e + 4) == EV_READY && rd32(e) == a0 && rd32(e + 8) == a1 && rd32(e + 12) == 0x2000) wr32(e + 4, EV_ENABLED);
        }
        break;
    }
    case 0x32: f_open(c); break;
    case 0x33: {                                               /* lseek(fd, off, whence) */
        if (a0 >= 16 || !fds[a0].used) { c->V0 = 0xffffffffu; break; }
        Fd *f = &fds[a0];
        f->pos = a2 == 0 ? a1 : a2 == 1 ? f->pos + a1 : f->size + a1;
        c->V0 = f->pos;
        break;
    }
    case 0x34: f_read(c); break;
    case 0x35: f_write(c); break;
    case 0x36: if (a0 < 16) fds[a0].used = 0; c->V0 = a0; break;
    case 0x37: c->V0 = 0; break;
    case 0x38: ps1_logf("bios: exit(%d)\n", (int)a0); longjmp(ps1_exit_jmp, 1);
    case 0x3b: case 0x3d: putchar((int)(a0 & 0xff)); fflush(stdout); c->V0 = a0; break;
    case 0x3f: { char s[512]; gstr(a0, s, sizeof s); puts(s); fflush(stdout); break; }
    case 0x41: { char p[64]; const char *nm; gstr(a0, p, sizeof p); const int port = card_dev_port(p, &nm); c->V0 = port >= 0 && card_format(port); break; }
    case 0x42: first_file(c); break;
    case 0x43: dir_next(c, a0); break;
    case 0x44: c->V0 = 0; break;                               /* rename: not done */
    case 0x45: { char p[64]; const char *nm; gstr(a0, p, sizeof p); const int port = card_dev_port(p, &nm); c->V0 = port >= 0 && card_erase(port, nm); ps1_logf("bios: erase %s -> %u\n", p, c->V0); break; }
    case 0x46: c->V0 = 0; break;
    case 0x47: case 0x48: break;
    case 0x4a: case 0x4b: case 0x4c: c->V0 = 1; break;         /* InitCard, StartCard, StopCard */
    case 0x4d: card_info(c); break;                            /* _card_info's sub-function */
    case 0x4e: card_sector_call(c, 1); break;                  /* _card_write */
    case 0x4f: card_sector_call(c, 0); break;                  /* _card_read */
    case 0x50: break;
    case 0x51: c->V0 = 0xbfc66000u; break;                     /* Krom2RawAdd: the ROM font (blank: no ROM) */
    case 0x53: c->V0 = 0; break;
    case 0x54: case 0x55: c->V0 = last_error; break;
    case 0x56: c->V0 = K_C0TAB; break;
    case 0x57: c->V0 = K_B0TAB; break;
    case 0x5b: c->V0 = 0; break;
    case 0x5c: c->V0 = 0x01; break;                            /* _card_status: ready */
    case 0x5d: c->V0 = 0x01; break;
    default: unknown(c, 1, n); break;
    }
}

static void c0(CPU *c, u32 n) {
    const u32 a0 = c->A0, a1 = c->A1;
    switch (n) {
    case 0x00: enqueue_rcnt_irqs(a0); break;
    case 0x01: break;                                          /* syscall handler: syscalls are done in C */
    case 0x02: enq(a0, a1); c->V0 = 1; break;
    case 0x03: deq(a0, a1); c->V0 = 1; break;
    case 0x0a: { const u32 t = a0 & 3; const int old = timer_autoack[t]; timer_autoack[t] = (int)a1; c->V0 = (u32)old; break; }
    case 0x0c: enqueue_irq_handler(a0); break;
    case 0x0d: if (a0 < 11) irq_autoack[a0] = (int)a1; break;
    case 0x07: case 0x08: case 0x09: case 0x12: case 0x13: case 0x1c: break;
    default: unknown(c, 2, n); break;
    }
}

static void dispatch(CPU *c, int t, u32 n) {
    n &= 0xff;
    n_calls[t][n]++;
    c->cycles += 40;
    PROF_ADD(ps1_prof_bios_cyc, 40);
    /* a table entry the game replaced: its function, called as the BIOS would have jumped there */
    static const u32 tab[3] = { K_A0TAB, K_B0TAB, K_C0TAB };
    static const u32 len[3] = { 0xc0, 0x60, 0x20 };
    if (n < len[t]) {
        const u32 e = rd32(tab[t] + 4 * n);
        if (e && e != K_STUBS + 0x400u * (u32)t + 4 * n) { guest_fn(e)(c); return; }
    }
    if (ps1_verbose > 1) ps1_logf("bios: %c0:%02x a0=%08x a1=%08x a2=%08x ra=%08x\n", "ABC"[t], n, c->A0, c->A1, c->A2, c->r[31]);
    if (t == 0) a0(c, n); else if (t == 1) b0(c, n); else c0(c, n);
}
void bios_a0(CPU *c) { dispatch(c, 0, c->r[9]); }
void bios_b0(CPU *c) { dispatch(c, 1, c->r[9]); }
void bios_c0(CPU *c) { dispatch(c, 2, c->r[9]); }

/* a table entry's stub, called directly (a jalr through a table the game read) */
static void table_stub(CPU *c) {
    const u32 k = pending_stub;
    const int t = (int)(k >> 8);
    const u32 n = k & 0xff;
    n_calls[t][n]++;
    if (t == 0) a0(c, n); else if (t == 1) b0(c, n); else c0(c, n);
}

guest_fn_t bios_stub_fn(u32 a) {
    const u32 p = a & 0x1fffffffu;
    if (p == 0xa0) return bios_a0;
    if (p == 0xb0) return bios_b0;
    if (p == 0xc0) return bios_c0;
    if (p < K_STUBS || p >= K_STUBS + 0x1000u || (p & 3)) return 0;
    if (p == K_RET) return ret_stub;
    const u32 k = (p - K_STUBS) >> 2;
    if (k < 0x300) { pending_stub = ((k >> 8) << 8) | (k & 0xff); return table_stub; }
    if (k - 0x300 < H_COUNT) { pending_stub = k - 0x300; return handler_stub; }
    return 0;
}

/* ---------------------------------------------------------------- syscalls */
void bios_syscall(CPU *c, u32 pc) {
    c->cycles += 20;
    PROF_ADD(ps1_prof_bios_cyc, 20);
    switch (c->A0) {
    case 0: break;
    case 1: {                                                  /* EnterCriticalSection */
        const u32 sr = c->cop0[12];
        c->V0 = (sr & 0x401) == 0x401;
        c->cop0[12] = sr & ~0x401u;
        break;
    }
    case 2: c->cop0[12] |= 0x401; ps1_check_irq(c); break;     /* ExitCriticalSection */
    default:
        if (bios_unknown_logged++ < 16) ps1_logf("bios: syscall %u at %08x not implemented\n", c->A0, pc);
        break;
    }
}
void guest_syscall(CPU *c, u32 pc) { c->pc = pc; bios_syscall(c, pc); }

/* ---------------------------------------------------------------- boot state */
void bios_init(void) {
    memset(ps1_ram, 0, 0x10000);
    for (u32 n = 0; n < 0xc0; n++) wr32(K_A0TAB + 4 * n, K_STUBS + 4 * n);
    for (u32 n = 0; n < 0x60; n++) wr32(K_B0TAB + 4 * n, K_STUBS + 0x400 + 4 * n);
    for (u32 n = 0; n < 0x20; n++) wr32(K_C0TAB + 4 * n, K_STUBS + 0x800 + 4 * n);
    /* the vectors' code as the BIOS has it (games sometimes look): li t2, 0xN0; jr t2; nop. Not run: guest_fn
       answers these addresses. */
    for (u32 v = 0xa0; v <= 0xc0; v += 0x10) { wr32(v, 0x240a0000u | v); wr32(v + 4, 0x01400008u); wr32(v + 8, 0); wr32(v + 12, 0); }
    wr32(K_SYSTAB + 0x00, K_EXCB);  wr32(K_SYSTAB + 0x04, 0x20);
    wr32(K_SYSTAB + 0x08, K_PCB);   wr32(K_SYSTAB + 0x0c, 4);
    wr32(K_SYSTAB + 0x10, K_TCB);   wr32(K_SYSTAB + 0x14, TCB_N * 0xc0);
    wr32(K_SYSTAB + 0x20, K_EVCB);  wr32(K_SYSTAB + 0x24, EVCB_N * 0x1c);
    wr32(K_PCB, K_TCB);
    wr32(K_TCB, 0x4000);                                       /* thread 0 in use */
    for (int i = 1; i < TCB_N; i++) wr32(tcb_of(i), 0x1000);   /* the others free */
    h_init(K_KHEAP, K_KHEAP_N);
    /* what the BIOS has installed when it starts a game: the root counter handlers (priority 1) and the IRQ
       verifier delivering the hardware events (priority 0 in OpenBIOS's boot order: [guess] on the retail one) */
    enqueue_rcnt_irqs(1);
    enqueue_irq_handler(0);
    irq_mask = 0;
    exc_jmpbuf = 0;
}

void bios_stats(FILE *f) {
    fprintf(f, "bios: %llu interrupts taken; calls:", (unsigned long long)n_irqs);
    for (int t = 0; t < 3; t++)
        for (int n = 0; n < 256; n++)
            if (n_calls[t][n]) fprintf(f, " %c0:%02x x%llu", "ABC"[t], n, (unsigned long long)n_calls[t][n]);
    fprintf(f, "\n");
}
