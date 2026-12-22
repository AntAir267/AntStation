/* IOP kernel (HLE): threads on one interpreted CPU (a switch saves and loads the register file; no host
   fibers), the event queue in IOP cycles, interrupt delivery, guest calls from C (interrupt handlers, alarms,
   command handlers), IOP memory, and the run loop.

   Ported to C from ps2-native-recomp (runtime/src/iop/kernel.cpp: best_ready, do_switch, fault, create/start/
   delete_thread, ready, block, wake, call_guest, alloc, kernel_alloc, hle_stub, deliver_interrupts, boot, run),
   MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C with fixed tables instead of maps; memory comes from sif.c's iop_alloc (the
   toolkit's one IOP allocator, a bump allocator) with a small list of freed blocks reused by size; the
   start-routine "on_exit" closure is two thread fields; events are a binary heap of jobs (no lambdas); no save
   states. Kernel memory (HLE stubs, RPC packets) is 0x1000-0x19000 and interrupt stacks grow down from
   0x1d000; sif.c's command buffer at 0x1f000 and its allocator from 0x80000 stay clear. */
#include <ctype.h>
#include "iopcore.h"

int g_iop_switch, g_iop_nesting, g_iop_nested_done;

#define KERNEL_BASE 0x00001000u
#define KERNEL_TOP 0x00019000u
#define INTERRUPT_STACK 0x0001D000u
#define SLICE 512

/* ------------------------------------------------------------------------------- state */
#define MAX_THREADS 128
static IopThread threads[MAX_THREADS + 1];   /* by id; status 0 = free slot */
static int g_current, g_next_thread = 1;
static u64 g_order, g_switch_count;
static u64 g_now;
static u32 g_kernel_top = KERNEL_BASE;
static int g_suspended;
static u32 g_return_stub, g_exit_stub;

typedef struct Event { u64 at, seq; IopJob job; } Event;
#define MAX_EVENTS 1024
static Event heap[MAX_EVENTS];
static int n_events;
static u64 g_event_seq;
static IopJobFn jobs[IOP_JOB_COUNT];

typedef struct Interrupt { u32 handler, arg, mode; int used; } Interrupt;
static Interrupt interrupts[64];

/* ------------------------------------------------------------------------------- events */
static int ev_less(const Event *a, const Event *b) { return a->at != b->at ? a->at < b->at : a->seq < b->seq; }
void iop_register_job(u32 kind, IopJobFn fn) { if (kind < IOP_JOB_COUNT) jobs[kind] = fn; }
void iop_schedule(u64 at, IopJob job) {
    if (n_events == MAX_EVENTS) { LOG("[iop] event queue full, job %u dropped", job.kind); return; }
    int i = n_events++;
    heap[i] = (Event){ at, ++g_event_seq, job };
    while (i && ev_less(&heap[i], &heap[(i - 1) / 2])) { Event t = heap[i]; heap[i] = heap[(i - 1) / 2]; heap[(i - 1) / 2] = t; i = (i - 1) / 2; }
}
static Event ev_pop(void) {
    Event top = heap[0];
    heap[0] = heap[--n_events];
    for (int i = 0;;) {
        int l = 2 * i + 1, r = l + 1, m = i;
        if (l < n_events && ev_less(&heap[l], &heap[m])) m = l;
        if (r < n_events && ev_less(&heap[r], &heap[m])) m = r;
        if (m == i) break;
        Event t = heap[i]; heap[i] = heap[m]; heap[m] = t; i = m;
    }
    return top;
}

/* ------------------------------------------------------------------------------- threads */
IopThread *iop_current(void) { return g_current && threads[g_current].status ? &threads[g_current] : NULL; }
IopThread *iop_thread(int id) {
    if (id == 0) return iop_current();
    if (id < 0 || id > MAX_THREADS || !threads[id].status) return NULL;
    return &threads[id];
}
u64 iop_switch_count(void) { return g_switch_count; }
int iop_thread_ids(int *out, int max) {
    int n = 0;
    for (int i = 1; i <= MAX_THREADS && n < max; i++) if (threads[i].status) out[n++] = i;
    return n;
}

static IopThread *best_ready(void) {
    IopThread *best = NULL;
    for (int i = 1; i <= MAX_THREADS; i++) {
        IopThread *t = &threads[i];
        if (t->status != IOP_READY && t->status != IOP_RUN) continue;
        if (!best || t->priority < best->priority || (t->priority == best->priority && t->order < best->order)) best = t;
    }
    return best;
}

static void do_switch(void) {
    g_iop_switch = 0;
    IopThread *cur = iop_current(), *next = best_ready();
    if (next == cur && cur && cur->status == IOP_RUN) return;
    ++g_switch_count;
    if (cur && cur->status != IOP_DORMANT) {
        cur->context = g_iop_cpu;
        cur->suspended = g_suspended;
        if (cur->status == IOP_RUN) cur->status = IOP_READY;
    }
    if (next) {
        next->status = IOP_RUN;
        g_current = next->id;
        g_iop_cpu = next->context;
        g_suspended = next->suspended;
    } else {
        g_current = 0;
        g_suspended = 0;
    }
}

void iop_fault(const char *reason) {
    LOG("[iop] fault: %s (pc %08x thread %d)", reason, g_iop_cpu.pc, g_current);
    IopThread *t = iop_current();
    if (t) { t->status = IOP_DORMANT; g_current = 0; }
    g_iop_switch = 1;
}

void iop_syscall(IopCpu *c, u32 pc) { LOG("[iop] syscall at %08x (v0 %#x)", pc, c->r[2]); }

u64 iop_now(void) { return g_now; }
u64 iop_usec_to_cycles(u64 usec) { return usec * 36864u / 1000u; }

int iop_create_thread(u32 entry, u32 stack_size, int priority, u32 gp, u32 attr, u32 option) {
    int id = 0;
    for (int tries = 0; tries < MAX_THREADS; tries++) {
        int cand = g_next_thread;
        g_next_thread = g_next_thread % MAX_THREADS + 1;
        if (!threads[cand].status) { id = cand; break; }
    }
    if (!id) { LOG("[iop] too many threads"); return -400; }
    IopThread *t = &threads[id];
    memset(t, 0, sizeof *t);
    t->id = id;
    t->status = IOP_DORMANT;
    t->entry = entry;
    t->stack_size = (stack_size + 0xFFu) & ~0xFFu;
    t->stack = iop_mem_alloc(t->stack_size, 1, 0);
    t->priority = t->init_priority = priority;
    t->gp = gp; t->attr = attr; t->option = option;
    if (g_iop_trace) LOG("[iop] thread %d entry %08x prio %d", id, entry, priority);
    return id;
}

int iop_delete_thread(int id) {
    IopThread *t = iop_thread(id);
    if (!t || id == 0 || t->status != IOP_DORMANT) return 0;
    /* it ended but the switch away from it is still to come (the delete job runs first): leave it now. Until 2026-12-22 this was
       refused and never tried again, so every ExitDeleteThread kept its slot and stack */
    if (id == g_current) { g_current = 0; g_suspended = 0; g_iop_switch = 1; }
    if (t->stack) iop_mem_free(t->stack);
    t->status = 0;
    return 1;
}

void iop_ready(IopThread *t) { t->status = IOP_READY; t->order = ++g_order; g_iop_switch = 1; }

void iop_start_thread(int id, u32 a0, u32 a1) {
    IopThread *t = iop_thread(id);
    if (!t) return;
    memset(&t->context, 0, sizeof t->context);
    t->context.pc = t->entry;
    t->context.npc = t->entry + 4;
    t->context.r[4] = a0;
    t->context.r[5] = a1;
    t->context.r[28] = t->gp;
    t->context.r[29] = t->stack + t->stack_size - 0x10u;
    t->context.r[31] = g_exit_stub;
    t->context.status = 0x401u;
    t->priority = t->init_priority;
    t->wakeups = 0;
    t->wait = W_NONE_;
    iop_ready(t);
}

void iop_block(IopCpu *c, int kind, int id) {
    IopThread *t = iop_current();
    if (!t || g_iop_nesting) { LOG("[iop] blocking call outside a thread (kind %d)", kind); return; }
    t->status = IOP_WAIT;
    t->wait = kind;
    t->wait_id = id;
    t->context = *c;
    g_iop_switch = 1;
}

void iop_wake(IopThread *t, u32 result) {
    if (t->status != IOP_WAIT && t->status != IOP_WAITSUSPEND) return;
    t->wait = W_NONE_;
    t->context.r[2] = result;
    if (t->status == IOP_WAITSUSPEND) t->status = IOP_SUSPEND;
    else iop_ready(t);
}

void iop_reschedule(void) { g_iop_switch = 1; }
int iop_in_interrupt(void) { return g_iop_nesting > 0; }

/* the running thread ends (returned from its entry, or ExitThread) */
void iop_thread_exit(IopCpu *c) {
    IopThread *t = iop_current();
    if (!t) return;
    t->context = *c;
    t->status = IOP_DORMANT;
    if (t->start_module) {
        const int m = t->start_module;
        t->start_module = 0;
        iop_module_started(m, c->r[2], t->start_argv);
        iop_schedule(iop_now() + 1, (IopJob){ IOP_JOB_DELETE_THREAD, (u32)t->id, 0, 0, 0 });   /* its stack and slot */
    }
    g_iop_switch = 1;
}

static void return_stub_fn(IopCpu *c) { (void)c; g_iop_nested_done = 1; }
static void exit_stub_fn(IopCpu *c) { iop_thread_exit(c); }

/* Run guest code from C (an interrupt handler, an alarm, a SIF command handler) on its own stack, to its
   return. Nested calls get stacks 4 KB apart. */
u32 iop_call_guest(u32 address, u32 a0, u32 a1, u32 a2, u32 a3) {
    const IopCpu saved = g_iop_cpu;
    const int saved_done = g_iop_nested_done;
    ++g_iop_nesting;
    g_iop_nested_done = 0;
    g_iop_cpu.r[4] = a0; g_iop_cpu.r[5] = a1; g_iop_cpu.r[6] = a2; g_iop_cpu.r[7] = a3;
    g_iop_cpu.r[29] = INTERRUPT_STACK - (u32)(g_iop_nesting - 1) * 0x1000u;
    g_iop_cpu.r[31] = g_return_stub;
    g_iop_cpu.pc = address;
    g_iop_cpu.npc = address + 4;
    s64 guard = 50000000;
    int switch_wanted = g_iop_switch;
    g_iop_switch = 0;
    while (!g_iop_nested_done && guard > 0) {
        s64 budget = SLICE;
        iop_execute(&g_iop_cpu, &budget);
        guard -= SLICE - budget;
        switch_wanted |= g_iop_switch;
        g_iop_switch = 0;
    }
    g_iop_switch = switch_wanted;
    if (guard <= 0) LOG("[iop] guest call to %08x did not return", address);
    const u32 result = g_iop_cpu.r[2];
    g_iop_cpu = saved;
    g_iop_nested_done = saved_done;
    --g_iop_nesting;
    return result;
}

/* ------------------------------------------------------------------------------- memory */
/* sif.c's iop_alloc is a bump allocator without free; freed blocks are kept here and handed out again to a
   request they fit (first fit, no split). Modes (AllocSysMemory): 0 low, 1 high, 2 at an address; this
   allocator gives the next block for every mode, and mode 2 only when that is the address asked for. */
typedef struct FreeBlock { u32 addr, size; } FreeBlock;
static FreeBlock freed[256];
static int n_freed;
typedef struct UsedBlock { u32 addr, size; } UsedBlock;
static UsedBlock used[1024];
static int n_used;

void iop_mem_reset(void) { n_freed = n_used = 0; }
u32 iop_mem_alloc(u32 size, int mode, u32 at) {
    size = (size + 0xFFu) & ~0xFFu;
    if (!size) size = 0x100u;
    u32 a = 0;
    for (int i = 0; i < n_freed; i++) if (freed[i].size >= size) {
        a = freed[i].addr; size = freed[i].size;
        freed[i] = freed[--n_freed];
        break;
    }
    if (!a) {
        const u32 top = iop_alloc(0);
        if (top + size > IOP_RAM_SIZE) { LOG("[iop] out of memory allocating %#x", size); return 0; }
        a = iop_alloc(size);
    }
    if (mode == 2 && a != (at & ~0xFFu)) LOG("[iop] AllocSysMemory at %08x got %08x instead [guess: harmless]", at, a);
    if (n_used < 1024) used[n_used++] = (UsedBlock){ a, size };
    return a;
}

void iop_mem_free(u32 address) {
    address = iop_phys(address);
    for (int i = 0; i < n_used; i++) if (used[i].addr == address) {
        if (n_freed < 256) freed[n_freed++] = (FreeBlock){ used[i].addr, used[i].size };
        used[i] = used[--n_used];
        return;
    }
}

u32 iop_mem_free_total(void) {
    u32 f = IOP_RAM_SIZE - iop_alloc(0);
    for (int i = 0; i < n_freed; i++) f += freed[i].size;
    return f;
}

u32 iop_kernel_alloc(u32 size) {
    const u32 at = g_kernel_top;
    g_kernel_top += (size + 15u) & ~15u;
    if (g_kernel_top > KERNEL_TOP) LOG("[iop] kernel area exhausted");
    memset(iop_ram_ptr(at), 0, size);
    return at;
}

u32 iop_hle_stub(IopHleFn fn) {
    static int n;
    const u32 id = iop_register_hle("kernel", 0x1000u + (u32)n++, "stub", fn);
    const u32 at = iop_kernel_alloc(8);
    iop_set_ram32(at, (IOP_HLE_OP << 26) | id);
    return at;
}

/* ------------------------------------------------------------------------------- interrupts */
void iop_register_interrupt(unsigned line, u32 handler, u32 arg, u32 mode) {
    if (line >= 64) return;
    if (g_iop_trace) LOG("[iop] interrupt %u -> %08x (arg %#x)", line, handler, arg);
    interrupts[line] = (Interrupt){ handler, arg, mode, 1 };
}
void iop_release_interrupt(unsigned line) { if (line < 64) interrupts[line].used = 0; }
void iop_interrupt_state(int suspended) { g_suspended = suspended; }
int iop_interrupts_suspended(void) { return g_suspended; }

static void deliver_interrupts(void) {
    if (g_suspended || g_iop_nesting) return;
    for (unsigned guard = 0; guard < 64; ++guard) {
        const int line = iop_hw_next_pending();
        if (line < 0) return;
        iop_hw_ack((unsigned)line);
        if (line >= 64 || !interrupts[line].used || !interrupts[line].handler) continue;
        const Interrupt h = interrupts[line];
        const u32 result = iop_call_guest(h.handler, h.arg, 0, 0, 0);
        if (result == 0 && line < 32) iop_hw_set_mask((unsigned)line, 0);
    }
}

/* ------------------------------------------------------------------------------- log helpers */
void iop_trace_hle(const char *lib, const char *fn, const IopCpu *c) {
    LOG("[iop-hle] %s:%s(%08x, %08x, %08x, %08x) ra %08x thread %d", lib, fn, c->r[4], c->r[5], c->r[6], c->r[7], c->r[31], g_current);
}

void iop_tty(const char *text) {
    static char line[512];
    static u32 n;
    for (const char *p = text; *p; p++) {
        if (*p == '\n') { line[n] = 0; LOG("[iop-tty] %s", line); n = 0; }
        else if (*p != '\r' && n + 1 < sizeof line) line[n++] = *p;
    }
}

/* printf-style formatting of guest arguments starting at argument `first` */
void iop_format(const IopCpu *c, u32 fmt_address, int first, char *out, u32 n) {
    char fmt[1024];
    iop_ram_string(fmt_address, fmt, sizeof fmt);
    u32 o = 0;
    int next = first;
    out[0] = 0;
    for (u32 i = 0; fmt[i] && o + 1 < n; ++i) {
        if (fmt[i] != '%') { out[o++] = fmt[i]; out[o] = 0; continue; }
        char spec[32] = "%";
        u32 sl = 1;
        ++i;
        while (fmt[i] && strchr("-+ #0", fmt[i]) && sl < 20) spec[sl++] = fmt[i++];
        while (fmt[i] && (isdigit((unsigned char)fmt[i]) || fmt[i] == '.') && sl < 28) spec[sl++] = fmt[i++];
        while (fmt[i] == 'l' || fmt[i] == 'h') ++i;
        if (!fmt[i]) break;
        const char conv = fmt[i];
        char buf[512];
        spec[sl] = 0;
        switch (conv) {
        case 'd': case 'i': strcat(spec, "d"); snprintf(buf, sizeof buf, spec, (int)iop_arg(c, next++)); break;
        case 'u': strcat(spec, "u"); snprintf(buf, sizeof buf, spec, iop_arg(c, next++)); break;
        case 'x': case 'X': case 'o': spec[sl] = conv; spec[sl + 1] = 0; snprintf(buf, sizeof buf, spec, iop_arg(c, next++)); break;
        case 'p': snprintf(buf, sizeof buf, "%08x", iop_arg(c, next++)); break;
        case 'c': strcat(spec, "c"); snprintf(buf, sizeof buf, spec, (int)iop_arg(c, next++)); break;
        case 's': { char s[256]; iop_ram_string(iop_arg(c, next++), s, sizeof s); strcat(spec, "s"); snprintf(buf, sizeof buf, spec, s); break; }
        case '%': snprintf(buf, sizeof buf, "%%"); break;
        default: snprintf(buf, sizeof buf, "%s%c", spec, conv); break;
        }
        o += (u32)snprintf(out + o, n - o, "%s", buf);
        if (o >= n) { o = n - 1; break; }
    }
    out[o < n ? o : n - 1] = 0;
}

/* ------------------------------------------------------------------------------- boot and run */
static void vblank_job(const IopJob *j) {
    /* NTSC: VBLANK start every 1/59.94 s of IOP time, its end about 22 lines (1.4 ms) later [guess: line count] */
    const int start = j->a == 0;
    iop_hw_raise(start ? 0u : 11u);
    iop_libs_vblank(start);
    const u64 frame = IOP_CLOCK * 1001 / 60000;
    iop_schedule(g_now + (start ? frame * 22 / 262 : frame - frame * 22 / 262), (IopJob){ IOP_JOB_VBLANK, start ? 1u : 0u, 0, 0, 0 });
}

static void (*installers[8])(void);
static int n_installers;
void iop_add_installer(void (*install)(void)) {
    for (int i = 0; i < n_installers; i++) if (installers[i] == install) return;
    if (n_installers < 8) installers[n_installers++] = install;
}

void iop_core_reset(void) {
    memset(threads, 0, sizeof threads);
    memset(interrupts, 0, sizeof interrupts);
    n_events = 0;
    g_current = 0; g_next_thread = 1;
    g_kernel_top = KERNEL_BASE;
    g_now = 0;
    g_iop_switch = g_suspended = 0;
    g_iop_nesting = 0;
    memset(&g_iop_cpu, 0, sizeof g_iop_cpu);
    g_return_stub = iop_hle_stub(return_stub_fn);
    g_exit_stub = iop_hle_stub(exit_stub_fn);
    iop_register_job(IOP_JOB_VBLANK, vblank_job);
    iop_hw_reset();
    iop_install_libraries();
    iop_install_sif();
    iop_install_cdvd();
    for (int i = 0; i < n_installers; i++) installers[i]();
    iop_schedule(IOP_CLOCK * 1001 / 60000, (IopJob){ IOP_JOB_VBLANK, 0, 0, 0, 0 });
}

int iop_core_idle(void) { return !iop_current(); }

void iop_core_run_until(u64 target) {
    static Event deferred[MAX_EVENTS];
    while (g_now < target) {
        int n_def = 0;
        const IopThread *running = iop_current();
        /* inside CpuSuspendIntr no software event or switch happens; the SPU2 and DMA still run (as the
           original: a driver that polls a voice inside a critical section must not deadlock) */
        const int deliverable = !g_suspended || !running || running->status != IOP_RUN;
        while (n_events && heap[0].at <= g_now) {
            const Event due = ev_pop();
            const int hardware = due.job.kind == IOP_JOB_SPU_TICK || due.job.kind == IOP_JOB_DMA_DONE;
            if (!deliverable && !hardware) { deferred[n_def++] = due; continue; }
            if (due.job.kind < IOP_JOB_COUNT && jobs[due.job.kind]) jobs[due.job.kind](&due.job);
        }
        for (int i = 0; i < n_def; i++) iop_schedule(deferred[i].at, deferred[i].job);
        if (deliverable) {
            deliver_interrupts();
            if (g_iop_switch) do_switch();
        }
        if (!iop_current()) {
            const u64 next = !n_events ? target : (heap[0].at < target ? heap[0].at : target);
            g_now = g_now > next ? g_now : next;
            continue;
        }
        s64 budget = (s64)(target - g_now < SLICE ? target - g_now : SLICE);
        if (n_events && heap[0].at > g_now && (s64)(heap[0].at - g_now) < budget) budget = (s64)(heap[0].at - g_now);
        if (budget <= 0) budget = 1;
        const s64 given = budget;
        iop_execute(&g_iop_cpu, &budget);
        const s64 used_ = given - (budget > 0 ? budget : 0);
        g_now += (u64)(used_ > 1 ? used_ : 1);
    }
}

/* one log line per thread: what it does or waits for, and where */
void iop_core_dump_threads(void) {
    static const char *const waits[] = { "-", "sleep", "delay", "sema", "event", "mbx", "fpl", "vblank", "rpc", "hle", "vpl" };
    for (int i = 1; i <= MAX_THREADS; i++) {
        const IopThread *t = &threads[i];
        if (!t->status) continue;
        LOG("[iop] thread %d entry %08x prio %d status %d wait %s/%d pc %08x ra %08x", i, t->entry, t->priority, t->status,
            t->wait >= 0 && t->wait <= W_VPL ? waits[t->wait] : "?", t->wait_id, i == g_current ? g_iop_cpu.pc : t->context.pc,
            i == g_current ? g_iop_cpu.r[31] : t->context.r[31]);
    }
}
