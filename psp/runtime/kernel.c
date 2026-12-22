/* The PSP kernel's user-visible parts: threads as fibers on one host thread, synchronisation
   objects, memory partitions, callbacks and interrupts. One guest thread runs at a time and
   switches only at these calls, exactly as a single-core PSP does between interrupts. */
#define _GNU_SOURCE
#include "kernel.h"
#include "image.h"
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ---- time */
static u64 g_start_ns, g_virtual;
static u64 mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000ull + t.tv_nsec; }
u64 k_now(void) {
    if (g_test) return g_virtual;
    return (mono_ns() - g_start_ns) / 1000;
}

/* ---- threads */
enum { TS_FREE, TS_DORMANT, TS_READY, TS_WAIT, TS_DEAD };
enum { W_NONE, W_DELAY, W_SLEEP, W_SEMA, W_EVENT, W_THREADEND, W_FPL, W_LWMUTEX, W_VBLANK, W_DEVICE, W_SUSPEND, W_MSGPIPE };

typedef struct Thread {
    CPU c;
    void *rsp;
    u8 *hstack;
    u32 uid;
    char name[32];
    int status, prio, initprio, attr;
    u32 entry, gstack, gstacksize, gp, exit_status;
    u64 readyseq;
    int wait; u32 wait_obj; u32 wait_a, wait_b, wait_c; u64 wake_at; u32 timeout_ptr;
    int wait_cb, cb_wake, suspended;
    u32 start_len, start_ptr;
    struct Callback *cbs;
    int cb_running;
    int wakeups;                 /* sceKernelWakeupThread calls not yet taken by a sleep */
    int intr_off;                /* its interrupt state, kept while other threads run */
} Thread;
#define MAX_THREADS 64
static Thread *threads[MAX_THREADS];
static Thread *cur;
static u64 ready_counter;
static int dispatch_off, intr_off;

/* ---- generic object table */
enum { O_NONE, O_THREAD, O_SEMA, O_EVENT, O_FPL, O_LWMUTEX, O_CALLBACK, O_BLOCK, O_MSGPIPE };
typedef struct Sema { char name[32]; int attr, count, max; } Sema;
typedef struct Event { char name[32]; int attr; u32 bits; } Event;
typedef struct Fpl { char name[32]; u32 base, blocksize, count; u8 *used; int attr; } Fpl;
typedef struct Lwm { u32 work; int attr; } Lwm;
typedef struct Callback { u32 uid, entry, arg, notify_count, notify_arg; Thread *t; struct Callback *next; } Callback;
#define MAX_OBJ 4096
static struct { int kind; void *p; } objs[MAX_OBJ];
static int next_obj = 1;
static u32 obj_new(int kind, void *p) {
    for (int n = 0; n < MAX_OBJ; n++) {
        int i = next_obj; next_obj = next_obj + 1 >= MAX_OBJ ? 1 : next_obj + 1;
        if (!objs[i].kind) { objs[i].kind = kind; objs[i].p = p; return (u32)i << 1 | 1; }
    }
    LOG("out of kernel objects"); exit(1);
}
static void *obj_get(u32 uid, int kind) {
    u32 i = uid >> 1;
    if (!(uid & 1) || i >= MAX_OBJ || objs[i].kind != kind) return NULL;
    return objs[i].p;
}
static void obj_del(u32 uid) { objs[uid >> 1].kind = 0; objs[uid >> 1].p = NULL; }
static void cstr(char *d, u32 g, size_t n) { if (g) { strncpy(d, (char *)HP(g), n - 1); d[n - 1] = 0; } else d[0] = 0; }

/* ---- fiber switch */
__asm__(".text\n.globl fiber_switch\n.type fiber_switch,@function\nfiber_switch:\n"
        "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "mov %rsp,(%rdi)\nmov %rsi,%rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n");
void fiber_switch(void **save, void *to);
__attribute__((used)) void thread_main(void);
__asm__(".text\n.type fiber_start,@function\nfiber_start:\nand $-16,%rsp\ncall thread_main\nud2\n");
void fiber_start(void);
static void *host_main_rsp;

static u64 next_vblank;
u64 g_vblanks;
static void wake_timeouts(u64 now);
static void events_poll(void);

static void make_ready(Thread *t, u32 ret, int setret) {
    if (setret) t->c.r[2] = ret;
    t->status = TS_READY; t->wait = W_NONE; t->timeout_ptr = 0;
    t->readyseq = ++ready_counter;
}
static Thread *pick(void) {
    Thread *best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (!t || t->status != TS_READY || t->suspended) continue;
        if (!best || t->prio < best->prio || (t->prio == best->prio && t->readyseq < best->readyseq)) best = t;
    }
    return best;
}
/* The interrupt-enable state is part of a thread's context on a PSP: a thread that blocks with interrupts suspended
   doesn't keep them off for everyone (in Rock Band Unplugged the ATRAC thread did, and timers stopped) [verified: rbu run s3 hung]. */
static void switch_to(Thread *t) {
    Thread *o = cur;
    intr_off = t->intr_off;          /* saved by schedule() on the way in */
    if (t == o) return;
    cur = t;
    fiber_switch(o ? &o->rsp : &host_main_rsp, t->rsp);
}
static u64 last_tick;      /* a tick held for a late frame (game_tick_deferrable) is due at last_tick + 16683 at the latest, so idling sleeps to that */
static u64 next_event(void) {
    u64 e = next_vblank;
    if (e <= k_now() && e < last_tick + 16683) e = last_tick + 16683;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wake_at && t->wake_at < e) e = t->wake_at;
    }
    return e;
}
static u64 g_idle_ns;
u64 k_idle_us(void) { u64 v = g_idle_ns / 1000; g_idle_ns = 0; return v; }
/* Run the best ready thread; idle until something becomes ready. */
static void schedule(void) {
    if (cur) cur->intr_off = intr_off;
    for (;;) {
        events_poll();
        Thread *t = pick();
        if (t) { switch_to(t); return; }
        /* idle: no thread runs, so interrupts are on whatever the blocked thread had */
        if (intr_off) { intr_off = 0; continue; }
        u64 e = next_event(), now = k_now();
        if (e > now) {
            if (g_test) g_virtual = e;
            else { struct timespec ts = {(e - now) / 1000000, (e - now) % 1000000 * 1000}; u64 t0 = mono_ns(); nanosleep(&ts, NULL); g_idle_ns += mono_ns() - t0; }
        }
    }
}
/* After waking someone: a higher priority thread preempts at once. */
static int in_irq;
/* Not from inside an interrupt handler: a PSP switches threads only when the handler returns. Switching inside one left
   every later thread running "in an interrupt" with timers stopped [verified: rbu run s5, GE finish callback]. */
static void preempt_check(void) {
    if (dispatch_off || in_irq) return;
    Thread *t = pick();
    if (t && t != cur && (cur->status != TS_READY || t->prio < cur->prio)) schedule();
}
static void run_callbacks(Thread *t);
/* The current thread waits; returns with its result in r2. */
static void block(int kind, u32 obj, u64 timeout_us, u32 timeout_ptr, int cb) {
    Thread *t = cur;
    t->wait = kind; t->wait_obj = obj; t->wait_cb = cb; t->timeout_ptr = timeout_ptr;
    t->wake_at = timeout_us ? k_now() + timeout_us : 0;
    for (;;) {
        if (cb) run_callbacks(t);
        t->status = TS_WAIT; t->cb_wake = 0;
        schedule();
        if (!t->cb_wake) break;
        t->cb_wake = 0;
    }
    t->wake_at = 0;
}
static void wake_timeouts(u64 now) {
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (!t || t->status != TS_WAIT || !t->wake_at || t->wake_at > now) continue;
        if (t->wait == W_DELAY || t->wait == W_DEVICE) make_ready(t, 0, 1);
        else {
            if (t->timeout_ptr) WR32(t->timeout_ptr, 0);
            make_ready(t, ERR_TIMEOUT, 1);
        }
    }
}

/* ---- interrupts: guest handlers run on the current host stack with their own registers */
static CPU irq_cpu; static u32 irq_stack;
int k_in_irq(void) { return in_irq || intr_off; }   /* not a moment a GE interrupt can arrive */
void k_after_irq(void) { preempt_check(); }          /* a thread an interrupt woke may run now */
void k_irq_call(u32 fn, u32 a0, u32 a1, u32 a2) {
    CPU saved = irq_cpu;
    CPU *c = &irq_cpu;
    u32 sp = in_irq ? saved.r[29] - 0x100 : irq_stack;
    memset(c, 0, offsetof(CPU, hi));
    c->r[26] = cur ? cur->c.r[26] : 0;
    c->r[28] = GUEST_GP; c->r[29] = sp; c->r[4] = a0; c->r[5] = a1; c->r[6] = a2;
    in_irq++;
    guest_fn(fn)(c);
    in_irq--;
    irq_cpu = saved;
}
#define MAX_SUB 32
static struct { u32 handler, arg; int enabled; } vblank_sub[MAX_SUB];
static void wake_kind(int kind) {
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wait == kind) make_ready(t, 0, 1);
    }
}
static void events_poll(void) {
    /* not from inside an interrupt handler: a vblank handler that reads the clock would poll again and nest vblanks [verified: rbu run r11 recursed] */
    if (intr_off || in_irq) return;
    u64 now = k_now();
    wake_timeouts(now);
    /* A game running faster than the PSP (MCLR's 120 Hz races): a frame running over its tick would miss it and wait a whole extra one,
       so the tick waits for it, up to a 60 Hz frame, while game_tick_deferrable() says so (default never) (from the MCLR port 1b82c92, f045e81) */
    while (now >= next_vblank) {
        { if (now < last_tick + 16683 && game_tick_deferrable()) {
              int waiting = 0;
              for (int i = 0; i < MAX_THREADS; i++) { Thread *t = threads[i]; if (t && t->status == TS_WAIT && t->wait == W_VBLANK) { waiting = 1; break; } }
              if (!waiting) break;
              next_vblank = now;
          } }
        last_tick = now;
        /* a tick missed while late is dropped, not made up in a burst */
        { extern u64 vblank_period(void); next_vblank += vblank_period(); if (next_vblank <= now) next_vblank = now + vblank_period(); }
        g_vblanks++;
        for (int i = 0; i < MAX_SUB; i++)
            if (vblank_sub[i].handler && vblank_sub[i].enabled) k_irq_call(vblank_sub[i].handler, i, vblank_sub[i].arg, 0);
        wake_kind(W_VBLANK);
        disp_vblank();
    }
    { extern void ge_deliver_callbacks(void); ge_deliver_callbacks(); }
}

/* ---- memory partition: first fit over user RAM, by address */
typedef struct Blk { u32 addr, size; int used; char name[24]; struct Blk *next; } Blk;
static Blk *mem_head;
static void mem_init(u32 start, u32 end) {
    mem_head = calloc(1, sizeof(Blk));
    mem_head->addr = start; mem_head->size = end - start;
}
static u32 mem_alloc(u32 size, int high, u32 align, u32 at, const char *name) {
    if (!align) align = 256;
    size = (size + 255) & ~255u;
    Blk *found = NULL;
    u32 pos = 0;
    for (Blk *b = mem_head; b; b = b->next) {
        if (b->used) continue;
        u32 p;
        if (at) { if (at < b->addr || at + size > b->addr + b->size) continue; p = at; }
        else if (high) { if (b->size < size) continue; p = (b->addr + b->size - size) & ~(align - 1); if (p < b->addr) continue; }
        else { p = (b->addr + align - 1) & ~(align - 1); if (p + size > b->addr + b->size) continue; }
        found = b; pos = p;
        if (!high || at) break;
    }
    if (!found) return 0;
    Blk *b = found;
    if (pos > b->addr) {
        Blk *n = calloc(1, sizeof(Blk));
        n->addr = pos; n->size = b->addr + b->size - pos; n->next = b->next;
        b->size = pos - b->addr; b->next = n; b = n;
    }
    if (b->size > size) {
        Blk *n = calloc(1, sizeof(Blk));
        n->addr = b->addr + size; n->size = b->size - size; n->next = b->next;
        b->size = size; b->next = n;
    }
    b->used = 1; snprintf(b->name, sizeof b->name, "%s", name ? name : "");
    return b->addr;
}
static int mem_free(u32 addr) {
    Blk *prev = NULL;
    for (Blk *b = mem_head; b; prev = b, b = b->next) {
        if (b->addr != addr || !b->used) continue;
        b->used = 0;
        if (b->next && !b->next->used) { Blk *n = b->next; b->size += n->size; b->next = n->next; free(n); }
        if (prev && !prev->used) { prev->size += b->size; prev->next = b->next; free(b); }
        return 0;
    }
    return -1;
}
u32 k_alloc(u32 size, int high, const char *name) { return mem_alloc(size, high, 0, 0, name); }
void k_free_addr(u32 addr) { mem_free(addr); }
u32 k_cur_uid(void) { return cur->uid; }
CPU *k_cur_cpu(void) { return &cur->c; }

/* ---- thread life */
static Thread *thread_new(const char *name, u32 entry, int prio, u32 stacksize, int attr, u32 gp) {
    int slot = -1;
    for (int i = 0; i < MAX_THREADS; i++) if (!threads[i]) { slot = i; break; }
    if (slot < 0) { LOG("too many threads"); exit(1); }
    Thread *t = aligned_alloc(64, (sizeof(Thread) + 63) & ~63ul);
    memset(t, 0, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->entry = entry; t->prio = t->initprio = prio; t->attr = attr; t->gp = gp;
    stacksize = (stacksize + 255) & ~255u;
    t->gstacksize = stacksize;
    t->gstack = mem_alloc(stacksize, 1, 256, 0, name);
    if (!t->gstack) { LOG("no memory for stack of thread %s (%#x)", name, stacksize); exit(1); }
    t->status = TS_DORMANT;
    t->hstack = mmap(NULL, 0x200000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    t->uid = obj_new(O_THREAD, t);
    threads[slot] = t;
    return t;
}
static void thread_arm(Thread *t, u32 len, u32 ptr) {
    /* registers start clean, sp below the args at the stack top */
    memset(&t->c, 0, sizeof t->c);
    u32 sp = t->gstack + t->gstacksize - 0x100;
    u32 argp = 0;
    if (len && ptr) {
        sp = (sp - len) & ~15u;
        memcpy(HP(sp), HP(ptr), len);
        argp = sp;
    }
    sp -= 64;
    /* k0 points at a block at the stack top: the game keeps per-thread data in it */
    u32 k0 = t->gstack + t->gstacksize - 0x100;
    memset(HP(k0), 0, 0x100);
    WR32(k0, k0); WR32(k0 + 0xc0, t->uid); WR32(k0 + 0xc8, t->gstack); WR32(k0 + 0xf8, 0xffffffff); WR32(k0 + 0xfc, 0xffffffff);
    t->c.r[26] = k0;
    t->c.r[29] = sp; t->c.r[28] = t->gp; t->c.r[4] = len; t->c.r[5] = argp;
    t->c.vc[0] = 0xe4; t->c.vc[1] = 0xe4; t->c.vc[3] = 0x3f;
    t->c.fcr31 = 0x0e00;
    void **s = (void **)(t->hstack + 0x200000 - 64);
    /* fiber_switch pops six registers and returns into fiber_start */
    *--s = (void *)fiber_start;
    for (int i = 0; i < 6; i++) *--s = 0;
    t->rsp = s;
}
static void thread_finish(Thread *t, u32 status, int del) {
    t->exit_status = status;
    t->status = del ? TS_DEAD : TS_DORMANT;
    t->wait = W_NONE;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *w = threads[i];
        if (w && w->status == TS_WAIT && w->wait == W_THREADEND && w->wait_obj == t->uid) make_ready(w, status, 1);
    }
}
static Thread *reap_list[MAX_THREADS]; static int nreap;
static void thread_release(Thread *t) {
    for (int i = 0; i < MAX_THREADS; i++) if (threads[i] == t) threads[i] = NULL;
    obj_del(t->uid);
    mem_free(t->gstack);
    /* the host stack can't be unmapped while running on it */
    reap_list[nreap++] = t;
}
static void reap(void) {
    while (nreap) {
        Thread *t = reap_list[nreap - 1];
        if (t == cur) break;
        nreap--;
        munmap(t->hstack, 0x200000);
        free(t);
    }
}
__attribute__((used)) void thread_main(void) {
    Thread *t = cur;
    guest_fn(t->entry)(&t->c);
    TRACE("thread %s returned %#x", t->name, t->c.r[2]);
    thread_finish(t, t->c.r[2], 0);
    schedule();
    __builtin_trap();
}

/* ---- callbacks */
void k_call_guest(CPU *c, u32 fn, u32 a0, u32 a1, u32 a2) {
    CPU saved = *c;
    c->r[29] -= 0x40; c->r[4] = a0; c->r[5] = a1; c->r[6] = a2;
    guest_fn(fn)(c);
    *c = saved;
}
static void run_callbacks(Thread *t) {
    if (t->cb_running) return;
    t->cb_running = 1;
    for (Callback *b = t->cbs; b; b = b->next) {
        if (!b->notify_count) continue;
        u32 n = b->notify_count, a = b->notify_arg;
        b->notify_count = 0; b->notify_arg = 0;
        k_call_guest(&t->c, b->entry, n, a, b->arg);
    }
    t->cb_running = 0;
}
void k_notify(u32 uid, u32 arg) {
    Callback *b = obj_get(uid, O_CALLBACK);
    if (!b) return;
    b->notify_count++; b->notify_arg = arg;
    Thread *t = b->t;
    if (t->status == TS_WAIT && t->wait_cb) { t->cb_wake = 1; t->status = TS_READY; t->readyseq = ++ready_counter; }
}

void k_init(void) {
    g_start_ns = mono_ns();
    next_vblank = 16683;
    u32 start = (GUEST_BASE + GUEST_SIZE + 0xffff) & ~0xffffu;
    mem_init(start, 0x0a000000);
    irq_stack = mem_alloc(0x10000, 1, 256, 0, "irq") + 0x10000 - 64;
}
_Noreturn void k_run(void) {
    /* the path string the module start sees, put on a little block */
    static const char path[] = "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN";
    u32 g = mem_alloc(256, 0, 256, 0, "args");
    strcpy(HP(g), path);
    Thread *t = thread_new("user_main", GUEST_ENTRY, 0x20, 0x40000, 0, GUEST_GP);
    thread_arm(t, sizeof path, g);
    make_ready(t, 0, 0);
    schedule();
    LOG("scheduler returned"); exit(1);
}
void k_wait_device(CPU *c, int cb) { block(W_DEVICE, 0, 0, 0, cb); }
void k_delay_cur(u64 us, int cb) { block(W_DELAY, 0, us ? us : 1, 0, cb); }
void k_wake(u32 uid, u32 ret) {
    Thread *t = obj_get(uid, O_THREAD);
    if (t && t->status == TS_WAIT) { make_ready(t, ret, 1); preempt_check(); }
}
void k_yield(void) {
    cur->readyseq = ++ready_counter;
    schedule();
}
void k_vblank_wait(CPU *c, int cb, int need_start) { block(W_VBLANK, 0, 0, 0, cb); V0 = 0; }

void k_dump(void) {
    static const char *wn[] = {"none","delay","sleep","sema","event","threadend","fpl","lwmutex","vblank","device","suspend","msgpipe"};
    LOG("kernel: now %llu next vblank %llu intr_off %d in_irq %d dispatch_off %d cur %s", (unsigned long long)k_now(), (unsigned long long)next_vblank, intr_off, in_irq, dispatch_off, cur ? cur->name : "-");
    for (int i = 0; i < MAX_THREADS; i++) if (threads[i] && threads[i]->wake_at) LOG("  %s wakes at %llu (intr_off %d)", threads[i]->name, (unsigned long long)threads[i]->wake_at, threads[i]->intr_off);
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (!t) continue;
        LOG("thread %-24s uid=%#x prio=%#x status=%d wait=%s obj=%#x ra=%#x pc-ish sp=%#x", t->name, t->uid, t->prio, t->status, wn[t->wait], t->wait_obj, t->c.r[31], t->c.r[29]);
        {
            int n = 0;
            fprintf(stderr, " gst");
            for (u32 a = t->c.r[29] < t->gstack ? t->gstack + t->gstacksize : t->c.r[29]; a < t->gstack + t->gstacksize && n < 20; a += 4) {   /* a thread never started has sp 0 */
                u32 v = RD32(a);
                if (v >= guest_text_start && v < guest_text_end && !(v & 3)) { fprintf(stderr, " %08x", v); n++; }
            }
            fputc('\n', stderr);
        }
        if (t->rsp && t->hstack && t != cur) {
            extern char __executable_start, etext;
            int n = 0;
            for (void **p = t->rsp; (u8 *)p < t->hstack + 0x200000 - 64 && n < 24; p++)
                if ((char *)*p > &__executable_start && (char *)*p < &etext) { fprintf(stderr, " stk +0x%lx", (long)((char *)*p - &__executable_start)); n++; }
            fputc('\n', stderr);
        }
    }
}

/* ---- HLE: threads */
void hle_sceKernelCreateThread(CPU *c) {
    char n[32]; cstr(n, A0, sizeof n);
    Thread *t = thread_new(n, A1, (int)A2, A3, (int)A4, c->r[28]);
    TRACE("CreateThread %s entry=%#x prio=%#x stack=%#x -> %#x", n, A1, A2, A3, t->uid);
    V0 = t->uid;
}
void hle_sceKernelStartThread(CPU *c) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    thread_arm(t, A1, A2);
    make_ready(t, 0, 0);
    V0 = 0;
    preempt_check();
    reap();
}
static void thread_exit_common(CPU *c, u32 status, int del) {
    Thread *t = cur;
    thread_finish(t, status, del);
    if (del) thread_release(t);
    schedule();
    __builtin_trap();
}
void hle_sceKernelExitThread(CPU *c) { thread_exit_common(c, A0, 0); }
void hle_sceKernelExitDeleteThread(CPU *c) { thread_exit_common(c, A0, 1); }
void hle_sceKernelDeleteThread(CPU *c) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    thread_release(t); V0 = 0;
}
void hle_sceKernelTerminateDeleteThread(CPU *c) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    if (t == cur) thread_exit_common(c, 0, 1);
    thread_finish(t, 0x800201ac, 1);
    thread_release(t); V0 = 0;
    preempt_check();
}
void hle_sceKernelGetThreadId(CPU *c) { V0 = cur->uid; }
void hle_sceKernelChangeCurrentThreadAttr(CPU *c) { V0 = 0; }
void hle_sceKernelChangeThreadPriority(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    t->prio = A1 ? (int)A1 : t->initprio; V0 = 0;
    preempt_check();
}
void hle_sceKernelRotateThreadReadyQueue(CPU *c) { V0 = 0; k_yield(); c->r[2] = 0; }
void hle_sceKernelDelayThread(CPU *c) { u32 us = A0; TRACE("delay %s %u ra=%#x t=%llu", cur->name, us, c->r[31], (unsigned long long)k_now()); V0 = 0; k_delay_cur(us < 200 ? 200 : us, 0); }
void hle_sceKernelDelayThreadCB(CPU *c) { u32 us = A0; TRACE("delay %s %u ra=%#x t=%llu", cur->name, us, c->r[31], (unsigned long long)k_now()); V0 = 0; k_delay_cur(us < 200 ? 200 : us, 1); }
/* Sleep takes one pending wakeup if there is one, else waits for the next */
static void sleep_common(CPU *c, int cb) {
    if (cur->wakeups) { cur->wakeups--; V0 = 0; return; }
    V0 = 0; block(W_SLEEP, 0, 0, 0, cb);
}
void hle_sceKernelSleepThreadCB(CPU *c) { sleep_common(c, 1); }
void hle_sceKernelSleepThread(CPU *c) { sleep_common(c, 0); }
void hle_sceKernelWakeupThread(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    if (t->status == TS_WAIT && t->wait == W_SLEEP) make_ready(t, 0, 1);
    else t->wakeups++;
    V0 = 0;
    preempt_check();
}
static void wait_end(CPU *c, int cb) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    if (t->status == TS_DORMANT || t->status == TS_DEAD) { V0 = t->exit_status; return; }
    u32 tp = A1;
    block(W_THREADEND, A0, tp ? RD32(tp) : 0, tp, cb);
}
void hle_sceKernelWaitThreadEnd(CPU *c) { wait_end(c, 0); }
void hle_sceKernelWaitThreadEndCB(CPU *c) { wait_end(c, 1); }
void hle_sceKernelSuspendThread(CPU *c) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    t->suspended = 1; V0 = 0;
    if (t == cur) schedule();
}
void hle_sceKernelSuspendDispatchThread(CPU *c) { V0 = !dispatch_off; dispatch_off = 1; }
void hle_sceKernelResumeDispatchThread(CPU *c) { dispatch_off = !A0; V0 = 0; if (!dispatch_off) preempt_check(); }
/* A thread polling in a loop never reaches the scheduler, but on a PSP the interrupts still come and
   higher priority threads still wake: the calls such loops make give them their chance. */
void k_poll(void) {
    if (g_test) g_virtual += 4;
    events_poll();
    if (!dispatch_off) { Thread *t = pick(); if (t && t != cur && t->prio < cur->prio) schedule(); }
}
/* LOOP_HOOK's safe point (LOOP_POLL in cpu.h): what a PSP does to a thread spinning in a loop with no calls in it.
   Due interrupts run (vblank, timers that wake threads, GE callbacks) and a higher-priority thread that is now ready
   runs at once; not inside an interrupt handler or with interrupts or dispatch off, where a PSP doesn't switch either.
   Unlike k_poll it doesn't move test time on, so a --test run takes the same course with the hook on as off
   (where nothing comes due, nothing happens). guest_loop_every comes from the game's gen/dispatch.c. */
__attribute__((weak)) extern const u32 guest_loop_every;
u32 g_loop_left = 4096;
void k_loop_poll(CPU *c) {
    (void)c;
    g_loop_left = &guest_loop_every && guest_loop_every ? guest_loop_every : 4096;
    if (in_irq || intr_off || !cur) return;
    events_poll();
    if (!dispatch_off) { Thread *t = pick(); if (t && t != cur && t->prio < cur->prio) schedule(); }
}
void hle_sceKernelCheckCallback(CPU *c) { k_poll(); run_callbacks(cur); c->r[2] = 0; }
void hle_sceKernelCreateCallback(CPU *c) {
    Callback *b = calloc(1, sizeof *b);
    b->entry = A1; b->arg = A2; b->t = cur; b->next = cur->cbs; cur->cbs = b;
    b->uid = obj_new(O_CALLBACK, b);
    V0 = b->uid;
}

/* ---- time */
/* <prefix>TIME_CALLERS: which game code asks for the time (from vblank 2900, during a Rock Band Unplugged song), once per caller */
static void time_caller(CPU *c, const char *what) {
    static int on = -1; static u32 seen[64]; static int n;
    if (on < 0) on = genv("TIME_CALLERS") != NULL;
    if (!on || g_vblanks < 2900) return;
    for (int i = 0; i < n; i++) if (seen[i] == c->r[31]) return;
    if (n < 64) seen[n++] = c->r[31];
    LOG("time caller %s ra %#x thread %s", what, c->r[31], cur->name);
}
void hle_sceKernelGetSystemTime_(CPU *c);
void hle_sceKernelGetSystemTimeLow_(CPU *c);
void hle_sceKernelGetSystemTime(CPU *c) { time_caller(c, "GetSystemTime"); hle_sceKernelGetSystemTime_(c); }
void hle_sceKernelGetSystemTimeLow(CPU *c) { time_caller(c, "GetSystemTimeLow"); hle_sceKernelGetSystemTimeLow_(c); }
void hle_sceKernelGetSystemTime_(CPU *c) { u32 a = A0; k_poll(); A0 = a; WR32(A0, (u32)k_now()); WR32(A0 + 4, (u32)(k_now() >> 32)); V0 = 0; }
void hle_sceKernelGetSystemTimeLow_(CPU *c) { k_poll(); c->r[2] = (u32)k_now(); }
void hle_sceKernelSysClock2USec(CPU *c) {
    u64 t = (u64)RD32(A0) | (u64)RD32(A0 + 4) << 32;
    if (A1) WR32(A1, (u32)(t / 1000000));
    if (A2) WR32(A2, (u32)(t % 1000000));
    V0 = 0;
}
void hle_sceKernelLibcClock(CPU *c) { V0 = (u32)k_now(); }
void hle_sceKernelLibcTime(CPU *c) { time_t t = time(NULL); if (A0) WR32(A0, (u32)t); V0 = (u32)t; }
void hle_sceKernelLibcGettimeofday(CPU *c) {
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    if (A0) { WR32(A0, (u32)t.tv_sec); WR32(A0 + 4, (u32)(t.tv_nsec / 1000)); }
    V0 = 0;
}
void hle_sceKernelDcacheWritebackAll(CPU *c) { V0 = 0; }
void hle_sceKernelPowerTick(CPU *c) { V0 = 0; }
void hle_sceRtcGetWin32FileTime(CPU *c) {
    u64 t = RD32(A0) | (u64)RD32(A0 + 4) << 32;
    WR32(A1, (u32)(t * 10)); WR32(A1 + 4, (u32)((t * 10) >> 32)); V0 = 0;
}

/* ---- semaphores */
void hle_sceKernelCreateSema(CPU *c) {
    Sema *s = calloc(1, sizeof *s);
    cstr(s->name, A0, sizeof s->name);
    s->attr = A1; s->count = A2; s->max = A3;
    V0 = obj_new(O_SEMA, s);
    TRACE("CreateSema %s %d/%d -> %#x", s->name, s->count, s->max, V0);
}
static void sema_wake(u32 uid, Sema *s) {
    for (;;) {
        Thread *best = NULL;
        for (int i = 0; i < MAX_THREADS; i++) {
            Thread *t = threads[i];
            if (t && t->status == TS_WAIT && t->wait == W_SEMA && t->wait_obj == uid && (int)t->wait_a <= s->count)
                if (!best || t->readyseq < best->readyseq) best = t;
        }
        if (!best) return;
        s->count -= best->wait_a;
        make_ready(best, 0, 1);
    }
}
static void sema_wait(CPU *c, int cb) {
    Sema *s = obj_get(A0, O_SEMA);
    if (!s) { V0 = ERR_UNKNOWN_UID; return; }
    if (s->count >= (int)A1) { s->count -= A1; V0 = 0; return; }
    cur->wait_a = A1;
    u32 tp = A2;
    block(W_SEMA, A0, tp ? RD32(tp) : 0, tp, cb);
}
void hle_sceKernelWaitSema(CPU *c) { sema_wait(c, 0); }
void hle_sceKernelWaitSemaCB(CPU *c) { sema_wait(c, 1); }
void hle_sceKernelPollSema(CPU *c) {
    Sema *s = obj_get(A0, O_SEMA);
    if (!s) { V0 = ERR_UNKNOWN_UID; return; }
    if (s->count >= (int)A1) { s->count -= A1; V0 = 0; } else V0 = 0x800201ad;
}
void hle_sceKernelSignalSema(CPU *c) {
    Sema *s = obj_get(A0, O_SEMA);
    if (!s) { V0 = ERR_UNKNOWN_UID; return; }
    s->count += (int)A1;
    if (s->max > 0 && s->count > s->max) s->count = s->max;
    sema_wake(A0, s); V0 = 0;
    preempt_check();
}
void hle_sceKernelDeleteSema(CPU *c) {
    if (!obj_get(A0, O_SEMA)) { V0 = ERR_UNKNOWN_UID; return; }
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wait == W_SEMA && t->wait_obj == A0) make_ready(t, 0x800201b5, 1);
    }
    free(objs[A0 >> 1].p); obj_del(A0); V0 = 0;
}

/* ---- event flags */
void hle_sceKernelCreateEventFlag(CPU *c) {
    Event *e = calloc(1, sizeof *e);
    cstr(e->name, A0, sizeof e->name);
    e->attr = A1; e->bits = A2;
    V0 = obj_new(O_EVENT, e);
}
static int event_test(Event *e, u32 bits, u32 mode) {
    int ok = (mode & 1) ? (e->bits & bits) != 0 : (e->bits & bits) == bits;
    return ok;
}
static void event_take(Event *e, u32 bits, u32 mode, u32 out) {
    if (out) WR32(out, e->bits);
    if (mode & 0x20) e->bits = 0;
    else if (mode & 0x10) e->bits &= ~bits;
}
static void event_wait(CPU *c, int cb) {
    Event *e = obj_get(A0, O_EVENT);
    if (!e) { V0 = ERR_UNKNOWN_UID; return; }
    if (event_test(e, A1, A2)) { event_take(e, A1, A2, A3); V0 = 0; return; }
    cur->wait_a = A1; cur->wait_b = A2; cur->wait_c = A3;
    u32 tp = A4;
    block(W_EVENT, A0, tp ? RD32(tp) : 0, tp, cb);
}
void hle_sceKernelWaitEventFlag(CPU *c) { event_wait(c, 0); }
void hle_sceKernelSetEventFlag(CPU *c) {
    Event *e = obj_get(A0, O_EVENT);
    if (!e) { V0 = ERR_UNKNOWN_UID; return; }
    e->bits |= A1;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wait == W_EVENT && t->wait_obj == A0 && event_test(e, t->wait_a, t->wait_b)) {
            event_take(e, t->wait_a, t->wait_b, t->wait_c);
            make_ready(t, 0, 1);
        }
    }
    V0 = 0;
    preempt_check();
}
void hle_sceKernelDeleteEventFlag(CPU *c) {
    if (!obj_get(A0, O_EVENT)) { V0 = ERR_UNKNOWN_UID; return; }
    free(objs[A0 >> 1].p); obj_del(A0); V0 = 0;
}

/* ---- fixed pools */
void hle_sceKernelCreateFpl(CPU *c) {
    Fpl *f = calloc(1, sizeof *f);
    cstr(f->name, A0, sizeof f->name);
    /* (name, part, attr, size, count, opt) */
    f->attr = A2; f->blocksize = (A3 + 3) & ~3u; f->count = A4;
    f->base = mem_alloc(f->blocksize * f->count, 0, 64, 0, f->name);
    f->used = calloc(1, f->count);
    if (!f->base) { V0 = ERR_NOMEM; return; }
    V0 = obj_new(O_FPL, f);
}
void hle_sceKernelAllocateFpl(CPU *c) {
    Fpl *f = obj_get(A0, O_FPL);
    if (!f) { V0 = ERR_UNKNOWN_UID; return; }
    for (u32 i = 0; i < f->count; i++) if (!f->used[i]) {
        f->used[i] = 1; WR32(A1, f->base + i * f->blocksize); V0 = 0; return;
    }
    LOG("Fpl %s is full and FreeFpl isn't imported", f->name);
    V0 = 0x800201b1;
}

/* ---- lightweight mutexes: workarea { count, thread, attr, waiters, uid } */
void hle_sceKernelCreateLwMutex(CPU *c) {
    u32 w = A0;
    WR32(w, A3); WR32(w + 4, A3 ? cur->uid : 0); WR32(w + 8, A2); WR32(w + 12, 0);
    WR32(w + 16, obj_new(O_LWMUTEX, HP(w)));
    V0 = 0;
}
void hle_sceKernelDeleteLwMutex(CPU *c) { obj_del(RD32(A0 + 16)); V0 = 0; }
void hle_sceKernelLockLwMutexCB(CPU *c) {
    u32 w = A0;
    u32 owner = RD32(w + 4);
    if (RD32(w) == 0) { WR32(w, A1); WR32(w + 4, cur->uid); V0 = 0; return; }
    if (owner == cur->uid && (RD32(w + 8) & 0x200)) { WR32(w, RD32(w) + A1); V0 = 0; return; }
    cur->wait_a = A1;
    WR32(w + 12, RD32(w + 12) + 1);
    u32 tp = A2;
    block(W_LWMUTEX, w, tp ? RD32(tp) : 0, tp, 1);
}
void hle_sceKernelUnlockLwMutex(CPU *c) {
    u32 w = A0;
    s32 n = (s32)RD32(w) - (s32)A1;
    if (n > 0) { WR32(w, n); V0 = 0; return; }
    WR32(w, 0); WR32(w + 4, 0);
    Thread *best = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wait == W_LWMUTEX && t->wait_obj == w)
            if (!best || t->prio < best->prio) best = t;
    }
    V0 = 0;
    if (best) {
        WR32(w, best->wait_a); WR32(w + 4, best->uid); WR32(w + 12, RD32(w + 12) - 1);
        make_ready(best, 0, 1);
        preempt_check();
    }
}

/* ---- interrupts */
void hle_sceKernelCpuSuspendIntr(CPU *c) { V0 = !intr_off; intr_off = 1; }
void hle_sceKernelCpuResumeIntr(CPU *c) { intr_off = !A0; V0 = 0; if (!intr_off) { extern void ge_deliver_callbacks(void); ge_deliver_callbacks(); c->r[2] = 0; } }
void hle_sceKernelIsCpuIntrEnable(CPU *c) { V0 = !intr_off; }
void hle_sceKernelRegisterSubIntrHandler(CPU *c) {
    TRACE("RegisterSubIntr %d/%d %#x %#x", A0, A1, A2, A3);
    if (A0 == 30 && A1 < MAX_SUB) { vblank_sub[A1].handler = A2; vblank_sub[A1].arg = A3; }
    V0 = 0;
}
void hle_sceKernelReleaseSubIntrHandler(CPU *c) { if (A0 == 30 && A1 < MAX_SUB) vblank_sub[A1].handler = 0; V0 = 0; }
void hle_sceKernelEnableSubIntr(CPU *c) { if (A0 == 30 && A1 < MAX_SUB) vblank_sub[A1].enabled = 1; V0 = 0; }

/* ---- memory */
void hle_sceKernelAllocPartitionMemory(CPU *c) {
    /* (partition, name, type, size, addr) */
    char n[24]; cstr(n, A1, sizeof n);
    u32 align = 0, at = 0, type = A2;
    if (type == 2) at = A4;
    else if (type == 3 || type == 4) align = A4;
    u32 a = mem_alloc(A3, type == 1 || type == 4, align, at, n);
    TRACE("AllocPartition %s size=%#x type=%d -> %#x", n, A3, type, a);
    if (!a) { LOG("AllocPartitionMemory %s size %#x failed", n, A3); V0 = 0x800200d9; return; }
    Blk *b = mem_head; while (b && b->addr != a) b = b->next;
    V0 = obj_new(O_BLOCK, b);
}
void hle_sceKernelGetBlockHeadAddr(CPU *c) { Blk *b = obj_get(A0, O_BLOCK); V0 = b ? b->addr : 0; }
void hle_sceKernelFreePartitionMemory(CPU *c) {
    Blk *b = obj_get(A0, O_BLOCK);
    if (!b) { V0 = ERR_UNKNOWN_UID; return; }
    mem_free(b->addr); obj_del(A0); V0 = 0;
}
void hle_sceKernelVolatileMemTryLock(CPU *c) {
    if (A1) WR32(A1, 0x08400000); if (A2) WR32(A2, 0x00400000); V0 = 0;
}
void hle_sceKernelVolatileMemUnlock(CPU *c) { V0 = 0; }
void hle_sceKernelSetCompilerVersion(CPU *c) { V0 = 0; }
void hle_sceKernelPrintf(CPU *c) { TRACE("guest: %s", (char *)HP(A0)); V0 = 0; }

/* ---- modules and exit */
void hle_sceKernelExitGame(CPU *c) { LOG("game exit"); k_at_exit(); fflush(NULL); _exit(0); }
static u32 exit_cb;
void hle_sceKernelRegisterExitCallback(CPU *c) { exit_cb = A0; V0 = 0; }
void hle_sceKernelGetModuleId(CPU *c) { V0 = 1; }
void hle_sceKernelGetModuleIdByAddress(CPU *c) { V0 = 1; }
void hle_sceKernelStdin(CPU *c) { V0 = 0; }
void hle_sceKernelStdout(CPU *c) { V0 = 1; }
void hle_sceKernelStderr(CPU *c) { V0 = 2; }
/* Free memory: the largest free block and the sum of all of them. Rock Band Unplugged sizes its heap from these at start
   (a 0 answer left it with no heap and a crash at guest address 0x360) [verified: run r3]. */
void hle_sceKernelMaxFreeMemSize(CPU *c) {
    u32 m = 0;
    for (Blk *b = mem_head; b; b = b->next) if (!b->used && b->size > m) m = b->size;
    V0 = m;
}
void hle_sceKernelTotalFreeMemSize(CPU *c) {
    u32 t = 0;
    for (Blk *b = mem_head; b; b = b->next) if (!b->used) t += b->size;
    V0 = t;
}
/* SceKernelModuleInfo for the game's own module (the only one there is): its one segment, entry and gp */
void hle_sceKernelQueryModuleInfo(CPU *c) {
    u32 p = A1;
    if (!p) { V0 = 0x80020001; return; }
    u32 size = RD32(p) ? RD32(p) : 96;
    for (u32 i = 4; i < size && i < 96; i++) WR8(p + i, 0);
    WR8(p + 4, 1);                                  /* nsegment */
    WR32(p + 8, GUEST_BASE); WR32(p + 24, GUEST_SIZE);
    WR32(p + 40, GUEST_ENTRY); WR32(p + 44, GUEST_GP);
    WR32(p + 48, GUEST_BASE); WR32(p + 52, GUEST_FILE_SIZE);
    if (size >= 96 && g_game.module_name) { const char *n = g_game.module_name; for (int i = 0; n[i]; i++) WR8(p + 68 + i, n[i]); }
    V0 = 0;
}
void hle_sceKernelPowerLock(CPU *c) { V0 = 0; }
void hle_sceKernelPowerUnlock(CPU *c) { V0 = 0; }

/* ---- added for Rock Band Unplugged (the RBU port): event flag, thread queries, message pipes, odds and ends */
void hle_sceKernelWaitEventFlagCB(CPU *c) { event_wait(c, 1); }
void hle_sceKernelClearEventFlag(CPU *c) {
    Event *e = obj_get(A0, O_EVENT);
    if (!e) { V0 = ERR_UNKNOWN_UID; return; }
    e->bits &= A1; V0 = 0;
}
void hle_sceKernelPollEventFlag(CPU *c) {
    Event *e = obj_get(A0, O_EVENT);
    if (!e) { V0 = ERR_UNKNOWN_UID; return; }
    if (event_test(e, A1, A2)) { event_take(e, A1, A2, A3); V0 = 0; return; }
    if (A3) WR32(A3, e->bits);
    V0 = 0x800201af;                /* SCE_KERNEL_ERROR_EVF_COND */
}
void hle_sceKernelDeleteCallback(CPU *c) {
    Callback *b = obj_get(A0, O_CALLBACK);
    if (!b) { V0 = ERR_UNKNOWN_UID; return; }
    for (Callback **p = &b->t->cbs; *p; p = &(*p)->next) if (*p == b) { *p = b->next; break; }
    obj_del(A0); free(b); V0 = 0;
}
void hle_sceKernelDeleteFpl(CPU *c) {
    Fpl *f = obj_get(A0, O_FPL);
    if (!f) { V0 = ERR_UNKNOWN_UID; return; }
    mem_free(f->base); free(f->used); free(f); obj_del(A0); V0 = 0;
}
void hle_sceKernelGetThreadStackFreeSize(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    u32 sp = t == cur ? c->r[29] : t->c.r[29];
    V0 = sp > t->gstack ? sp - t->gstack : 0;
}
static u32 thread_status_bits(Thread *t) {
    if (t == cur) return 1;
    switch (t->status) { case TS_READY: return 2; case TS_WAIT: return t->suspended ? 12 : 4; case TS_DORMANT: return 16; default: return 32; }
}
void hle_sceKernelReferThreadStatus(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    u32 p = A1, size = RD32(p);
    u8 buf[104] = {0};
    #define P32(o, v) do { u32 _v = (v); memcpy(buf + (o), &_v, 4); } while (0)
    P32(0, size); memcpy(buf + 4, t->name, 31);
    P32(36, t->attr); P32(40, thread_status_bits(t)); P32(44, t->entry); P32(48, t->gstack); P32(52, t->gstacksize);
    P32(56, t->gp); P32(60, t->initprio); P32(64, t->prio); P32(68, t->status == TS_WAIT ? t->wait : 0); P32(72, t->wait_obj);
    P32(76, t->wakeups); P32(80, t->exit_status);
    for (u32 i = 4; i < size && i < sizeof buf; i++) WR8(p + i, buf[i]);
    V0 = 0;
}
void hle_sceKernelReferThreadRunStatus(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    u32 p = A1, size = RD32(p);
    u8 buf[44] = {0};
    P32(0, size); P32(4, thread_status_bits(t)); P32(8, t->prio); P32(12, t->status == TS_WAIT ? t->wait : 0); P32(16, t->wait_obj); P32(20, t->wakeups);
    #undef P32
    for (u32 i = 4; i < size && i < sizeof buf; i++) WR8(p + i, buf[i]);
    V0 = 0;
}
void hle_sceKernelTerminateThread(CPU *c) {
    Thread *t = obj_get(A0, O_THREAD);
    if (!t || t == cur) { V0 = ERR_UNKNOWN_UID; return; }
    thread_finish(t, 0x800201ac, 0); V0 = 0;
}
void hle_sceKernelGetThreadmanIdList(CPU *c) {
    u32 type = A0, buf = A1, max = A2, n = 0;
    if (type == 1)                  /* SCE_KERNEL_TMID_Thread */
        for (int i = 0; i < MAX_THREADS; i++) if (threads[i]) { if (n < max) WR32(buf + n * 4, threads[i]->uid); n++; }
    if (A3) WR32(A3, n);
    V0 = 0;
}

/* Message pipes: a ring buffer; senders and receivers that can't go on wait and retry when the other side moves.
   wait mode 0 moves all of it or nothing, 1 as much as fits (at least one byte). */
typedef struct MsgPipe { char name[32]; u32 attr, size, head, used; u8 *buf; } MsgPipe;
void hle_sceKernelCreateMsgPipe(CPU *c) {
    MsgPipe *m = calloc(1, sizeof *m);
    cstr(m->name, A0, sizeof m->name);
    m->attr = A2; m->size = A3; m->buf = malloc(m->size ? m->size : 1);
    V0 = obj_new(O_MSGPIPE, m);
}
static void pipe_wake(u32 uid) {
    for (int i = 0; i < MAX_THREADS; i++) {
        Thread *t = threads[i];
        if (t && t->status == TS_WAIT && t->wait == W_MSGPIPE && t->wait_obj == uid) make_ready(t, 0, 1);
    }
}
static void pipe_xfer(CPU *c, int send, int cb) {
    u32 uid = A0, msg = A1, len = A2, mode = A3, resp = A4, tp = A5;
    MsgPipe *m = obj_get(uid, O_MSGPIPE);
    if (!m) { V0 = ERR_UNKNOWN_UID; return; }
    if (m->size == 0) { LOG("message pipe %s has no buffer (direct transfer) and isn't supported", m->name); V0 = 0x800201bc; return; }
    if (len > m->size) { V0 = 0x800201bd; return; }
    for (;;) {
        u32 room = send ? m->size - m->used : m->used, n = len < room ? len : room;
        if (n == len || (mode == 1 && n > 0)) {
            for (u32 i = 0; i < n; i++) {
                if (send) m->buf[(m->head + m->used + i) % m->size] = RD8(msg + i);
                else WR8(msg + i, m->buf[(m->head + i) % m->size]);
            }
            if (send) m->used += n; else { m->head = (m->head + n) % m->size; m->used -= n; }
            if (resp) WR32(resp, n);
            pipe_wake(uid);
            V0 = 0;
            preempt_check();
            return;
        }
        block(W_MSGPIPE, uid, tp ? RD32(tp) : 0, tp, cb);
        if (c->r[2] != 0) return;        /* timed out or deleted */
        if (!obj_get(uid, O_MSGPIPE)) { V0 = 0x800201b5; return; }
        u32 save_a[6] = {uid, msg, len, mode, resp, tp};
        A0 = save_a[0]; A1 = save_a[1]; A2 = save_a[2]; A3 = save_a[3]; A4 = save_a[4]; A5 = save_a[5];
    }
}
void hle_sceKernelSendMsgPipe(CPU *c) { pipe_xfer(c, 1, 0); }
void hle_sceKernelSendMsgPipeCB(CPU *c) { pipe_xfer(c, 1, 1); }
void hle_sceKernelReceiveMsgPipe(CPU *c) { pipe_xfer(c, 0, 0); }
void hle_sceKernelReceiveMsgPipeCB(CPU *c) { pipe_xfer(c, 0, 1); }
void hle_sceKernelReferMsgPipeStatus(CPU *c) {
    MsgPipe *m = obj_get(A0, O_MSGPIPE);
    if (!m) { V0 = ERR_UNKNOWN_UID; return; }
    u32 p = A1, ns = 0, nr = 0;
    for (int i = 0; i < MAX_THREADS; i++) { Thread *t = threads[i]; if (t && t->status == TS_WAIT && t->wait == W_MSGPIPE && t->wait_obj == A0) nr++; }
    for (int i = 0; i < 32; i++) WR8(p + 4 + i, m->name[i]);
    WR32(p + 36, m->attr); WR32(p + 40, m->size); WR32(p + 44, m->size - m->used); WR32(p + 48, ns); WR32(p + 52, nr);
    V0 = 0;
}
void hle_sceKernelCpuResumeIntrWithSync(CPU *c) { hle_sceKernelCpuResumeIntr(c); }
void hle_sceKernelDcacheWritebackRange(CPU *c) { V0 = 0; }
void hle_sceKernelDcacheInvalidateRange(CPU *c) { V0 = 0; }
void hle_sceKernelDcacheWritebackInvalidateAll(CPU *c) { V0 = 0; }
void hle_sceKernelGetGPI(CPU *c) { V0 = 0; }
void hle_sceKernelSetGPO(CPU *c) { V0 = 0; }
/* The PSP-2000's extra 4 MB at 0x08400000, below the game; nothing else here uses it */
void hle_sceKernelVolatileMemLock(CPU *c) { if (A1) WR32(A1, 0x08400000); if (A2) WR32(A2, 0x00400000); V0 = 0; }
void hle_sceDmacMemcpy(CPU *c) { if (A2) memmove(HP(A0), HP(A1), A2); V0 = 0; }
/* ticks are microseconds since 0001-01-01 */
void hle_sceRtcGetCurrentTick(CPU *c) {
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    u64 v = (u64)t.tv_sec * 1000000 + t.tv_nsec / 1000 + 62135596800000000ull;
    WR32(A0, (u32)v); WR32(A0 + 4, (u32)(v >> 32)); V0 = 0;
}
void hle_scePowerGetCpuClockFrequencyInt(CPU *c) { V0 = 333; }
void hle_sceUmdCheckMedium(CPU *c) { V0 = 1; }
void hle_sceImposeGetLanguageMode(CPU *c) { if (A0) WR32(A0, 1); if (A1) WR32(A1, 1); V0 = 0; }

/* ---- added for Burnout Legends (2026-11-18), general to any game */
/* Exit status of a finished thread; a thread still running has none [guess: the SDK's "not dormant" error]. */
void hle_sceKernelGetThreadExitStatus(CPU *c) {
    Thread *t = A0 ? obj_get(A0, O_THREAD) : cur;
    if (!t) { V0 = ERR_UNKNOWN_UID; return; }
    V0 = (t->status == TS_DORMANT || t->status == TS_DEAD) ? t->exit_status : 0x800201a4u;
}
/* the system clock as one 64-bit value, in v0 (low) and v1 (high) */
void hle_sceKernelGetSystemTimeWide(CPU *c) { k_poll(); u64 t = k_now(); V0 = (u32)t; V1 = (u32)(t >> 32); }
/* Sony's own modules on the disc (ATRAC3+, MPEG, SAS, network) are built into the runtime, so loading one only
   hands back an id, and starting it succeeds without running anything. */
static u32 next_module_uid = 0x5000;
void hle_sceKernelLoadModule(CPU *c) { LOG("LoadModule %s: built in, not loaded", A0 ? (char *)HP(A0) : "?"); V0 = next_module_uid++; }
void hle_sceKernelLoadModuleBufferUsbWlan(CPU *c) { LOG("LoadModuleBufferUsbWlan: built in, not loaded"); V0 = next_module_uid++; }
void hle_sceKernelStartModule(CPU *c) { if (A3) WR32(A3, 0); V0 = A0; }
void hle_sceKernelSelfStopUnloadModule(CPU *c) { LOG("SelfStopUnloadModule: game exit"); k_at_exit(); fflush(NULL); _exit(0); }
void hle_sceIoChangeAsyncPriority(CPU *c) { V0 = 0; }
/* tick (microseconds since 0001-01-01, UTC) as "Wed, 18 Nov 2026 12:00:00 -0700" in local time */
void hle_sceRtcFormatRFC2822LocalTime(CPU *c) {
    u32 out = A0; u64 tick = A1 ? (u64)RD32(A1) | (u64)RD32(A1 + 4) << 32 : 0;
    if (!A1) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); tick = (u64)ts.tv_sec * 1000000 + 62135596800000000ull; }
    time_t s = (time_t)((s64)(tick / 1000000) - 62135596800ll);
    struct tm tm; localtime_r(&s, &tm);
    char buf[64]; strftime(buf, sizeof buf, "%a, %d %b %Y %H:%M:%S %z", &tm);
    strcpy(HP(out), buf); V0 = 0;
}
void hle_sceUmdGetErrorStat(CPU *c) { V0 = 0; }
