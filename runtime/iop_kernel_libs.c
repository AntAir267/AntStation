/* The IOP system libraries a game's modules import, rebuilt in C: sysmem, loadcore, intrman, thbase, thsemap,
   thevent, thmsgbx, thfpool, sysclib, stdio, vblank, timrman, dmacman, heaplib, and ioman over the disc image.
   Export numbers follow ps2sdk's export tables (as the original says per library).

   Ported to C from ps2-native-recomp (runtime/src/iop/libs.cpp: install_sysmem .. install_heaplib,
   vblank_edge, the semaphore / event flag / mailbox / fixed pool / alarm / hard timer helpers), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C, fixed tables; object ids are the lowest free id (the original counts up);
   thvpool, modload, secrman and sysclib's strtok/vsprintf/look_ctype_table are not ported yet (an import of
   them is listed as missing); ioman is ours, over runtime/iofs.c (cdrom0: files of the disc image through cd.c,
   and devices layers register; the original's io.cpp has hosts and memory files we don't need yet). */
#include <ctype.h>
#include <strings.h>
#include "iopcore.h"
#include "iofs.h"

#define ERR_UNKNOWN_THREAD ((u32)-407)
#define ERR_UNKNOWN_SEMA ((u32)-408)
#define ERR_UNKNOWN_EVENT ((u32)-409)
#define ERR_UNKNOWN_MBX ((u32)-410)
#define ERR_UNKNOWN_FPL ((u32)-412)
#define ERR_WAIT_DELETE ((u32)-425)
#define ERR_SEMA_ZERO ((u32)-419)
#define ERR_EVENT_COND ((u32)-421)
#define ERR_MBX_NONE ((u32)-424)
#define ERR_NO_MEMORY ((u32)-400)

#define A(i) iop_arg(c, i)
#define DEF(lib, idx, fn) iop_register_hle(lib, idx, #fn, fn)

/* --------------------------------------------------------------------------- wait queues */
#define MAXW 64
typedef struct WaitQ { int n; int t[MAXW]; } WaitQ;
static void wq_push(WaitQ *q, int id) { if (q->n < MAXW) q->t[q->n++] = id; }
static int wq_pop(WaitQ *q) { int id = q->t[0]; memmove(q->t, q->t + 1, (size_t)(q->n - 1) * sizeof(int)); q->n--; return id; }
static void wq_remove_at(WaitQ *q, int i) { memmove(q->t + i, q->t + i + 1, (size_t)(q->n - i - 1) * sizeof(int)); q->n--; }
static void wq_remove(WaitQ *q, int id) { for (int i = 0; i < q->n; i++) if (q->t[i] == id) { wq_remove_at(q, i); i--; } }

/* ------------------------------------------------------------------------------- objects */
enum { O_FREE, O_SEMA, O_EVENT, O_MBX, O_FPL };
typedef struct Obj {
    int kind;
    u32 attr, option;
    WaitQ waiters;
    int count, max;                  /* sema */
    u32 bits;                        /* event */
    u32 msgs[64]; int n_msgs;        /* mbx */
    u32 block_size, blocks, base;    /* fpl */
    u32 free_list[256]; int n_free;
} Obj;
#define MAX_OBJ 256
static Obj objs[MAX_OBJ];

static int new_obj(int kind) {
    for (int i = 1; i < MAX_OBJ; i++) if (!objs[i].kind) { memset(&objs[i], 0, sizeof objs[i]); objs[i].kind = kind; return i; }
    LOG("[iop] out of kernel objects");
    return 0;
}
static Obj *obj(u32 id, int kind) { return id > 0 && id < MAX_OBJ && objs[id].kind == kind ? &objs[id] : NULL; }

/* ------------------------------------------------------------------------------- sysmem */
static void AllocSysMemory(IopCpu *c) { c->r[2] = iop_mem_alloc(A(1), (int)A(0), A(2)); }
static void FreeSysMemory(IopCpu *c) { iop_mem_free(A(0)); c->r[2] = 0; }
static void QueryMemSize(IopCpu *c) { c->r[2] = IOP_RAM_SIZE; }
static void QueryMaxFreeMemSize(IopCpu *c) { c->r[2] = IOP_RAM_SIZE - iop_alloc(0); }
static void QueryTotalFreeMemSize(IopCpu *c) { c->r[2] = iop_mem_free_total(); }
static void QueryBlockTopAddress(IopCpu *c) { c->r[2] = A(0); }
static void QueryBlockSize(IopCpu *c) { c->r[2] = 0; }
static void Kprintf(IopCpu *c) { char s[2048]; iop_format(c, A(0), 1, s, sizeof s); iop_tty(s); c->r[2] = 0; }

/* ------------------------------------------------------------------------------- loadcore */
static void ret0(IopCpu *c) { c->r[2] = 0; }
static void ret1(IopCpu *c) { c->r[2] = 1; }
static void RegisterLibraryEntries(IopCpu *c) {
    char name[9] = { 0 };
    memcpy(name, iop_ram_ptr(A(0) + 12), 8);
    c->r[2] = iop_register_library(name, A(0)) ? 0 : (u32)-200;    /* KE_LIBRARY_FOUND */
}
static void ReleaseLibraryEntries(IopCpu *c) {
    char name[9] = { 0 };
    if (A(0)) { memcpy(name, iop_ram_ptr(A(0) + 12), 8); iop_release_library(name, A(0)); }
    c->r[2] = 0;
}

/* ------------------------------------------------------------------------------- intrman */
static void RegisterIntrHandler(IopCpu *c) { iop_register_interrupt(A(0), A(2), A(3), A(1)); c->r[2] = 0; }
static void ReleaseIntrHandler(IopCpu *c) { iop_release_interrupt(A(0)); c->r[2] = 0; }
static void EnableIntr(IopCpu *c) { iop_hw_set_mask(A(0), 1); c->r[2] = 0; }
static void DisableIntr(IopCpu *c) { iop_hw_set_mask(A(0), 0); if (A(1)) iop_write32(A(1), A(0)); c->r[2] = 0; }
static void CpuDisableIntr(IopCpu *c) { iop_interrupt_state(1); c->r[2] = 0; }
static void CpuEnableIntr(IopCpu *c) { iop_interrupt_state(0); c->r[2] = 0; }
static void CpuSuspendIntr(IopCpu *c) {
    const int was = iop_interrupts_suspended();
    if (A(0)) iop_write32(A(0), was ? 0u : 1u);
    iop_interrupt_state(1);
    c->r[2] = was ? (u32)-102 : 0u;
}
static void CpuResumeIntr(IopCpu *c) { iop_interrupt_state(A(0) == 0); c->r[2] = 0; }
static void QueryIntrContext(IopCpu *c) { c->r[2] = iop_in_interrupt() ? 1u : 0u; }

/* ------------------------------------------------------------------------------- thbase */
static int waiting(const IopThread *t) { return t->status == IOP_WAIT || t->status == IOP_WAITSUSPEND; }
static int sdk_wait_type(int kind) {
    switch (kind) {
    case W_NONE_: return 0; case W_SLEEP_: return 1; case W_DELAY: return 2; case W_SEMA_: return 3; case W_EVENT: return 4;
    case W_MBX: return 5; case W_VPL: return 6; case W_FPL: return 7; default: return 1;
    }
}
static void CreateThread(IopCpu *c) {
    const u32 p = A(0);
    c->r[2] = (u32)iop_create_thread(iop_read32(p + 8), iop_read32(p + 12), (int)iop_read32(p + 16), c->r[28], iop_read32(p), iop_read32(p + 4));
}
static void DeleteThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    c->r[2] = iop_delete_thread(t->id) ? 0u : (u32)-414;
}
static void StartThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    iop_start_thread(t->id, A(1), 0);
    c->r[2] = 0;
}
static void StartThreadArgs(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    iop_start_thread(t->id, A(1), A(2));
    c->r[2] = 0;
}
static void delete_job(const IopJob *j) { iop_delete_thread((int)j->a); }
static void ExitThread(IopCpu *c) { iop_thread_exit(c); }
static void ExitDeleteThread(IopCpu *c) {
    IopThread *t = iop_current();
    const int id = t ? t->id : 0;
    iop_thread_exit(c);
    if (id) iop_schedule(iop_now() + 1, (IopJob){ IOP_JOB_DELETE_THREAD, (u32)id, 0, 0, 0 });
}
static void TerminateThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (t && t != iop_current()) { t->status = IOP_DORMANT; t->wait = W_NONE_; }
    c->r[2] = t ? 0u : ERR_UNKNOWN_THREAD;
}
static void ChangeThreadPriority(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    int prio = (int)A(1);
    if (prio == 0) prio = t->init_priority;
    t->priority = prio;
    iop_reschedule();
    c->r[2] = 0;
}
static u64 rotate_order = 1ull << 40;
static void RotateThreadReadyQueue(IopCpu *c) {
    IopThread *t = iop_current();
    if (t && (A(0) == 0 || (int)A(0) == t->priority)) { t->order = ++rotate_order; iop_reschedule(); }
    c->r[2] = 0;
}
static void ReleaseWaitThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (t) {
        for (int i = 1; i < MAX_OBJ; i++) if (objs[i].kind) wq_remove(&objs[i].waiters, t->id);
        iop_wake(t, (u32)-418);
        iop_reschedule();
    }
    c->r[2] = t ? 0u : ERR_UNKNOWN_THREAD;
}
static void GetThreadId(IopCpu *c) { c->r[2] = iop_current() ? (u32)iop_current()->id : 0u; }
static void CheckThreadStack(IopCpu *c) { c->r[2] = 0x1000; }
static void ReferThreadStatus(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    const u32 p = A(1);
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    if (p) {
        iop_write32(p + 0, t->attr); iop_write32(p + 4, t->option); iop_write32(p + 8, (u32)t->status);
        iop_write32(p + 12, t->entry); iop_write32(p + 16, t->stack); iop_write32(p + 20, t->stack_size);
        iop_write32(p + 24, t->gp); iop_write32(p + 28, (u32)t->init_priority); iop_write32(p + 32, (u32)t->priority);
        iop_write32(p + 36, waiting(t) ? (u32)sdk_wait_type(t->wait) : 0u);
        iop_write32(p + 40, (u32)t->wait_id); iop_write32(p + 44, (u32)t->wakeups);
    }
    c->r[2] = 0;
}
static void SleepThread(IopCpu *c) {
    IopThread *t = iop_current();
    c->r[2] = 0;
    if (t && t->wakeups > 0) { --t->wakeups; return; }
    iop_block(c, W_SLEEP_, 0);
}
static void WakeupThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    if (waiting(t) && t->wait == W_SLEEP_) { iop_wake(t, 0); iop_reschedule(); }
    else ++t->wakeups;
    c->r[2] = 0;
}
static void CancelWakeupThread(IopCpu *c) {
    IopThread *t = iop_thread((int)A(0));
    c->r[2] = t ? (u32)t->wakeups : ERR_UNKNOWN_THREAD;
    if (t) t->wakeups = 0;
}
/* the console's behaviour (ps2sdk only has stubs): see the original's comment in libs.cpp */
static void SuspendThread(IopCpu *c) {
    const int id = (int)A(0);
    if (id == 0) { c->r[2] = (u32)-406; return; }
    IopThread *t = iop_thread(id);
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    c->r[2] = 0;
    switch (t->status) {
    case IOP_DORMANT: c->r[2] = (u32)-413; break;
    case IOP_SUSPEND: case IOP_WAITSUSPEND: c->r[2] = (u32)-1; break;
    case IOP_WAIT: t->status = IOP_WAITSUSPEND; break;
    default: t->status = IOP_SUSPEND; iop_reschedule(); break;
    }
}
static void ResumeThread(IopCpu *c) {
    const int id = (int)A(0);
    if (id == 0) { c->r[2] = (u32)-406; return; }
    IopThread *t = iop_thread(id);
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    c->r[2] = 0;
    if (t->status == IOP_SUSPEND) iop_ready(t);
    else if (t->status == IOP_WAITSUSPEND) t->status = IOP_WAIT;
    else c->r[2] = (u32)-415;
}
static void delay_wake_job(const IopJob *j) {
    IopThread *t = iop_thread((int)j->a);
    if (t && j->a && t->wait == W_DELAY) iop_wake(t, 0);
}
static void DelayThread(IopCpu *c) {
    IopThread *t = iop_current();
    c->r[2] = 0;
    if (!t) return;
    const int id = t->id;
    iop_block(c, W_DELAY, 0);
    u64 d = iop_usec_to_cycles(A(0));
    iop_schedule(iop_now() + (d ? d : 1), (IopJob){ IOP_JOB_DELAY_WAKE, (u32)id, 0, 0, 0 });
}
static void write_clock(u32 p, u64 cycles) { iop_write32(p, (u32)cycles); iop_write32(p + 4, (u32)(cycles >> 32)); }
static u64 read_clock(u32 p) { return iop_read32(p) | ((u64)iop_read32(p + 4) << 32); }
static void GetSystemTime(IopCpu *c) { write_clock(A(0), iop_now()); c->r[2] = 0; }

typedef struct Alarm { u32 handler, arg; int active; u32 key; } Alarm;
static Alarm alarms[64];
static u32 next_alarm = 1;
static void fire_alarm(const IopJob *j) {
    for (int i = 0; i < 64; i++) if (alarms[i].active && alarms[i].key == j->a) {
        const Alarm a = alarms[i];
        alarms[i].active = 0;
        const u32 again = iop_call_guest(a.handler, a.arg, 0, 0, 0);
        if (again) {
            for (int k = 0; k < 64; k++) if (!alarms[k].active) {
                alarms[k] = (Alarm){ a.handler, a.arg, 1, next_alarm++ };
                iop_schedule(iop_now() + again, (IopJob){ IOP_JOB_ALARM, alarms[k].key, 0, 0, 0 });
                break;
            }
        }
        return;
    }
}
static void SetAlarm(IopCpu *c) {
    const u64 delay = read_clock(A(0));
    for (int k = 0; k < 64; k++) if (!alarms[k].active) {
        alarms[k] = (Alarm){ A(1), A(2), 1, next_alarm++ };
        iop_schedule(iop_now() + (delay ? delay : 1), (IopJob){ IOP_JOB_ALARM, alarms[k].key, 0, 0, 0 });
        c->r[2] = 0;
        return;
    }
    c->r[2] = (u32)-1;
}
static void CancelAlarm(IopCpu *c) {
    for (int k = 0; k < 64; k++) if (alarms[k].active && alarms[k].handler == A(0) && alarms[k].arg == A(1)) alarms[k].active = 0;
    c->r[2] = 0;
}
static void USec2SysClock(IopCpu *c) { write_clock(A(1), iop_usec_to_cycles(A(0))); c->r[2] = 0; }
static void SysClock2USec(IopCpu *c) {
    const u64 usec = read_clock(A(0)) * 1000u / 36864u;
    iop_write32(A(1), (u32)(usec / 1000000u));
    iop_write32(A(2), (u32)(usec % 1000000u));
    c->r[2] = 0;
}
static void GetSystemTimeLow(IopCpu *c) { c->r[2] = (u32)iop_now(); }
static void GetThreadCurrentPriority(IopCpu *c) {
    if (iop_in_interrupt()) { c->r[2] = (u32)-100; return; }
    const IopThread *t = iop_current();
    c->r[2] = (u32)(t ? t->priority : 127);
}
static void ReferSystemStatus(IopCpu *c) {
    const u32 p = A(0), size = A(1);
    if (size < 0x40u) { c->r[2] = (u32)-1; return; }
    for (u32 i = 0; i < size; i += 4) iop_write32(p + i, 0);
    iop_write32(p + 0, iop_in_interrupt() ? 4u : (iop_interrupts_suspended() ? 3u : 0u));
    iop_write32(p + 4, 32);
    iop_write32(p + 28, (u32)iop_switch_count());
    c->r[2] = 0;
}
static void ReferThreadRunStatus(IopCpu *c) {
    if (iop_in_interrupt()) { c->r[2] = (u32)-100; return; }
    const int id = (int)A(0);
    const u32 p = A(1), size = A(2);
    IopThread *t = id < 0 ? NULL : iop_thread(id);
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    if (size < 0x2Cu) { c->r[2] = (u32)-432; return; }
    for (u32 i = 0; i < size; i += 4) iop_write32(p + i, 0);
    iop_write32(p + 0, (u32)t->status);
    iop_write32(p + 4, (u32)t->priority);
    if (waiting(t)) { iop_write32(p + 8, (u32)sdk_wait_type(t->wait)); iop_write32(p + 12, (u32)t->wait_id); }
    iop_write32(p + 16, (u32)t->wakeups);
    c->r[2] = 0;
}
static void GetThreadStackFreeSize(IopCpu *c) {
    if (iop_in_interrupt()) { c->r[2] = (u32)-100; return; }
    const int id = (int)A(0);
    IopThread *t = id < 0 ? NULL : iop_thread(id);
    if (!t) { c->r[2] = ERR_UNKNOWN_THREAD; return; }
    u32 free_bytes = t->stack_size;
    if (t->status != IOP_DORMANT) {
        const u32 sp = t == iop_current() ? c->r[29] : t->context.r[29];
        if (sp >= t->stack && sp <= t->stack + t->stack_size) free_bytes = sp - t->stack;
    }
    c->r[2] = free_bytes;
}

/* ------------------------------------------------------------------------------- thsemap */
static void signal_sema(IopCpu *c, u32 id, int from_interrupt) {
    Obj *s = obj(id, O_SEMA);
    if (!s) { c->r[2] = ERR_UNKNOWN_SEMA; return; }
    c->r[2] = 0;
    if (s->waiters.n) {
        IopThread *t = iop_thread(wq_pop(&s->waiters));
        if (t) iop_wake(t, 0);
        if (!from_interrupt) iop_reschedule();
    } else if (s->count < s->max || s->max <= 0) ++s->count;
}
static void CreateSema(IopCpu *c) {
    const u32 p = A(0);
    const int id = new_obj(O_SEMA);
    if (!id) { c->r[2] = ERR_NO_MEMORY; return; }
    Obj *s = &objs[id];
    s->attr = iop_read32(p); s->option = iop_read32(p + 4);
    s->count = (int)iop_read32(p + 8); s->max = (int)iop_read32(p + 12);
    c->r[2] = (u32)id;
}
static void DeleteSema(IopCpu *c) {
    Obj *s = obj(A(0), O_SEMA);
    if (!s) { c->r[2] = ERR_UNKNOWN_SEMA; return; }
    for (int i = 0; i < s->waiters.n; i++) { IopThread *t = iop_thread(s->waiters.t[i]); if (t) iop_wake(t, ERR_WAIT_DELETE); }
    s->kind = O_FREE;
    iop_reschedule();
    c->r[2] = 0;
}
static void SignalSema(IopCpu *c) { signal_sema(c, A(0), 0); }
static void iSignalSema(IopCpu *c) { signal_sema(c, A(0), 1); }
static void WaitSema(IopCpu *c) {
    Obj *s = obj(A(0), O_SEMA);
    if (!s) { c->r[2] = ERR_UNKNOWN_SEMA; return; }
    c->r[2] = 0;
    if (s->count > 0) { --s->count; return; }
    wq_push(&s->waiters, iop_current() ? iop_current()->id : 0);
    iop_block(c, W_SEMA_, (int)A(0));
}
static void PollSema(IopCpu *c) {
    Obj *s = obj(A(0), O_SEMA);
    if (!s) { c->r[2] = ERR_UNKNOWN_SEMA; return; }
    if (s->count > 0) { --s->count; c->r[2] = 0; } else c->r[2] = ERR_SEMA_ZERO;
}
static void ReferSemaStatus(IopCpu *c) {
    Obj *s = obj(A(0), O_SEMA);
    if (!s) { c->r[2] = ERR_UNKNOWN_SEMA; return; }
    const u32 p = A(1);
    iop_write32(p + 0, s->attr); iop_write32(p + 4, s->option); iop_write32(p + 8, 0);
    iop_write32(p + 12, (u32)s->max); iop_write32(p + 16, (u32)s->count); iop_write32(p + 20, (u32)s->waiters.n);
    c->r[2] = 0;
}

/* ------------------------------------------------------------------------------- thevent */
static int event_matches(const Obj *e, u32 bits, u32 mode) { return (mode & 1u) ? (e->bits & bits) != 0 : (e->bits & bits) == bits; }
static void event_take(Obj *e, u32 bits, u32 mode, u32 result_ptr) {
    if (result_ptr) iop_write32(result_ptr, e->bits);
    if (mode & 0x10u) e->bits &= ~bits;
    if (mode & 0x20u) e->bits = 0;
}
static void set_event(IopCpu *c, u32 id, u32 bits, int from_interrupt) {
    Obj *e = obj(id, O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    e->bits |= bits;
    c->r[2] = 0;
    for (int i = 0; i < e->waiters.n;) {
        IopThread *t = iop_thread(e->waiters.t[i]);
        if (t && event_matches(e, t->event_bits, t->event_mode)) {
            event_take(e, t->event_bits, t->event_mode, t->event_result);
            iop_wake(t, 0);
            wq_remove_at(&e->waiters, i);
            if (!from_interrupt) iop_reschedule();
        } else i++;
    }
}
static void CreateEventFlag(IopCpu *c) {
    const u32 p = A(0);
    const int id = new_obj(O_EVENT);
    if (!id) { c->r[2] = ERR_NO_MEMORY; return; }
    objs[id].bits = iop_read32(p + 8); objs[id].attr = iop_read32(p); objs[id].option = iop_read32(p + 4);
    c->r[2] = (u32)id;
}
static void DeleteEventFlag(IopCpu *c) {
    Obj *e = obj(A(0), O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    for (int i = 0; i < e->waiters.n; i++) { IopThread *t = iop_thread(e->waiters.t[i]); if (t) iop_wake(t, ERR_WAIT_DELETE); }
    e->kind = O_FREE;
    c->r[2] = 0;
}
static void SetEventFlag(IopCpu *c) { set_event(c, A(0), A(1), 0); }
static void iSetEventFlag(IopCpu *c) { set_event(c, A(0), A(1), 1); }
static void ClearEventFlag(IopCpu *c) {
    Obj *e = obj(A(0), O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    e->bits &= A(1);
    c->r[2] = 0;
}
static void WaitEventFlag(IopCpu *c) {
    Obj *e = obj(A(0), O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    c->r[2] = 0;
    if (event_matches(e, A(1), A(2))) { event_take(e, A(1), A(2), A(3)); return; }
    IopThread *t = iop_current();
    if (!t) return;
    t->event_bits = A(1); t->event_mode = A(2); t->event_result = A(3);
    wq_push(&e->waiters, t->id);
    iop_block(c, W_EVENT, (int)A(0));
}
static void PollEventFlag(IopCpu *c) {
    Obj *e = obj(A(0), O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    if (event_matches(e, A(1), A(2))) { event_take(e, A(1), A(2), A(3)); c->r[2] = 0; }
    else c->r[2] = ERR_EVENT_COND;
}
static void ReferEventFlagStatus(IopCpu *c) {
    Obj *e = obj(A(0), O_EVENT);
    if (!e) { c->r[2] = ERR_UNKNOWN_EVENT; return; }
    const u32 p = A(1);
    iop_write32(p + 0, e->attr); iop_write32(p + 4, e->option); iop_write32(p + 8, 0);
    iop_write32(p + 12, e->bits); iop_write32(p + 16, (u32)e->waiters.n);
    c->r[2] = 0;
}

/* ------------------------------------------------------------------------------- thmsgbx */
static void send_mbx(IopCpu *c, u32 id, u32 message, int from_interrupt) {
    Obj *m = obj(id, O_MBX);
    if (!m) { c->r[2] = ERR_UNKNOWN_MBX; return; }
    c->r[2] = 0;
    if (m->waiters.n) {
        IopThread *t = iop_thread(wq_pop(&m->waiters));
        if (t) { if (t->message_out) iop_write32(t->message_out, message); iop_wake(t, 0); }
        if (!from_interrupt) iop_reschedule();
    } else if (m->n_msgs < 64) m->msgs[m->n_msgs++] = message;
}
static void CreateMbx(IopCpu *c) {
    const int id = new_obj(O_MBX);
    if (!id) { c->r[2] = ERR_NO_MEMORY; return; }
    objs[id].attr = iop_read32(A(0)); objs[id].option = iop_read32(A(0) + 4);
    c->r[2] = (u32)id;
}
static void DeleteMbx(IopCpu *c) { Obj *m = obj(A(0), O_MBX); if (m) m->kind = O_FREE; c->r[2] = 0; }
static void SendMbx(IopCpu *c) { send_mbx(c, A(0), A(1), 0); }
static void iSendMbx(IopCpu *c) { send_mbx(c, A(0), A(1), 1); }
static u32 mbx_take(Obj *m) { u32 v = m->msgs[0]; memmove(m->msgs, m->msgs + 1, (size_t)(m->n_msgs - 1) * 4); m->n_msgs--; return v; }
static void ReceiveMbx(IopCpu *c) {
    Obj *m = obj(A(1), O_MBX);
    if (!m) { c->r[2] = ERR_UNKNOWN_MBX; return; }
    c->r[2] = 0;
    if (m->n_msgs) { iop_write32(A(0), mbx_take(m)); return; }
    IopThread *t = iop_current();
    if (!t) return;
    t->message_out = A(0);
    wq_push(&m->waiters, t->id);
    iop_block(c, W_MBX, (int)A(1));
}
static void PollMbx(IopCpu *c) {
    Obj *m = obj(A(1), O_MBX);
    if (!m) { c->r[2] = ERR_UNKNOWN_MBX; return; }
    if (!m->n_msgs) { c->r[2] = ERR_MBX_NONE; return; }
    iop_write32(A(0), mbx_take(m));
    c->r[2] = 0;
}

/* ------------------------------------------------------------------------------- thfpool */
static void CreateFpl(IopCpu *c) {
    const u32 p = A(0);
    const u32 bs = (iop_read32(p + 8) + 3u) & ~3u, n = iop_read32(p + 12);
    const u32 base = iop_mem_alloc(bs * n, 0, 0);
    if (!base || n > 256) { c->r[2] = ERR_NO_MEMORY; return; }
    const int id = new_obj(O_FPL);
    if (!id) { c->r[2] = ERR_NO_MEMORY; return; }
    Obj *f = &objs[id];
    f->attr = iop_read32(p); f->option = iop_read32(p + 4); f->block_size = bs; f->blocks = n; f->base = base;
    for (u32 i = n; i-- > 0;) f->free_list[f->n_free++] = base + i * bs;
    c->r[2] = (u32)id;
}
static void DeleteFpl(IopCpu *c) { Obj *f = obj(A(0), O_FPL); if (f) { iop_mem_free(f->base); f->kind = O_FREE; } c->r[2] = 0; }
static void AllocateFpl(IopCpu *c) {
    Obj *f = obj(A(0), O_FPL);
    if (!f) { c->r[2] = ERR_UNKNOWN_FPL; return; }
    if (f->n_free) { c->r[2] = f->free_list[--f->n_free]; return; }
    wq_push(&f->waiters, iop_current() ? iop_current()->id : 0);
    iop_block(c, W_FPL, (int)A(0));
}
static void pAllocateFpl(IopCpu *c) {
    Obj *f = obj(A(0), O_FPL);
    if (!f) { c->r[2] = ERR_UNKNOWN_FPL; return; }
    c->r[2] = f->n_free ? f->free_list[--f->n_free] : 0;
}
static void FreeFpl(IopCpu *c) {
    Obj *f = obj(A(0), O_FPL);
    if (!f) { c->r[2] = ERR_UNKNOWN_FPL; return; }
    if (f->waiters.n) { IopThread *t = iop_thread(wq_pop(&f->waiters)); if (t) iop_wake(t, A(1)); iop_reschedule(); }
    else if (f->n_free < 256) f->free_list[f->n_free++] = A(1);
    c->r[2] = 0;
}

/* ------------------------------------------------------------------------------- sysclib */
static void setjmp_(IopCpu *c) {
    static const int regs[12] = { 31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28 };
    for (int i = 0; i < 12; ++i) iop_write32(A(0) + 4u * (u32)i, c->r[regs[i]]);
    c->r[2] = 0;
}
static void longjmp_(IopCpu *c) {
    static const int regs[12] = { 31, 29, 30, 16, 17, 18, 19, 20, 21, 22, 23, 28 };
    const u32 p = A(0), value = A(1);
    for (int i = 0; i < 12; ++i) c->r[regs[i]] = iop_read32(p + 4u * (u32)i);
    c->pc = c->r[31];
    c->npc = c->pc + 4;
    c->r[2] = value ? value : 1u;
}
static void toupper_(IopCpu *c) { c->r[2] = (u32)toupper((int)(A(0) & 0xFF)); }
static void tolower_(IopCpu *c) { c->r[2] = (u32)tolower((int)(A(0) & 0xFF)); }
static void look_ctype_table(IopCpu *c) {
    const int ch = (int)(A(0) & 0xFF);
    u32 t = 0;
    if (isupper(ch)) t |= 1; if (islower(ch)) t |= 2; if (isdigit(ch)) t |= 4; if (isspace(ch)) t |= 8;
    if (ispunct(ch)) t |= 16; if (iscntrl(ch)) t |= 32; if (isxdigit(ch)) t |= 64;
    c->r[2] = t;
}
static void memchr_(IopCpu *c) {
    for (u32 i = 0; i < A(2); ++i) if (iop_read8(A(0) + i) == (A(1) & 0xFF)) { c->r[2] = A(0) + i; return; }
    c->r[2] = 0;
}
static void memcmp_(IopCpu *c) {
    for (u32 i = 0; i < A(2); ++i) { const int d = iop_read8(A(0) + i) - iop_read8(A(1) + i); if (d) { c->r[2] = (u32)d; return; } }
    c->r[2] = 0;
}
static void copy(u32 dst, u32 src, u32 n) {
    if ((u64)iop_phys(dst) + n <= IOP_RAM_SIZE && (u64)iop_phys(src) + n <= IOP_RAM_SIZE) { memmove(iop_ram_ptr(dst), iop_ram_ptr(src), n); return; }
    if (n > IOP_RAM_SIZE) n = IOP_RAM_SIZE;
    if (dst < src) for (u32 i = 0; i < n; ++i) iop_write8(dst + i, iop_read8(src + i));
    else for (u32 i = n; i-- > 0;) iop_write8(dst + i, iop_read8(src + i));
}
static void memcpy_(IopCpu *c) { copy(A(0), A(1), A(2)); c->r[2] = A(0); }
static void bcopy_(IopCpu *c) { copy(A(1), A(0), A(2)); }
static void memset_(IopCpu *c) {
    u32 n = A(2);
    if ((u64)iop_phys(A(0)) + n <= IOP_RAM_SIZE) memset(iop_ram_ptr(A(0)), (int)(A(1) & 0xFF), n);
    else { if (n > IOP_RAM_SIZE) n = IOP_RAM_SIZE; for (u32 i = 0; i < n; ++i) iop_write8(A(0) + i, (u8)A(1)); }
    c->r[2] = A(0);
}
static void bzero_(IopCpu *c) { u32 n = A(1); if (n > IOP_RAM_SIZE) n = IOP_RAM_SIZE; for (u32 i = 0; i < n; ++i) iop_write8(A(0) + i, 0); }
static void bcmp_(IopCpu *c) { for (u32 i = 0; i < A(2) && i < IOP_RAM_SIZE; ++i) if (iop_read8(A(0) + i) != iop_read8(A(1) + i)) { c->r[2] = 1; return; } c->r[2] = 0; }
static void put_str(u32 dst, const char *s) { for (u32 i = 0;; i++) { iop_write8(dst + i, (u8)s[i]); if (!s[i]) break; } }
static void sprintf_(IopCpu *c) { char s[2048]; iop_format(c, A(1), 2, s, sizeof s); put_str(A(0), s); c->r[2] = (u32)strlen(s); }
static void strcat_(IopCpu *c) { char a[4096], b[4096]; iop_ram_string(A(0), a, sizeof a); iop_ram_string(A(1), b, sizeof b); put_str(A(0) + (u32)strlen(a), b); c->r[2] = A(0); }
static void strchr_(IopCpu *c) {
    for (u32 p = A(0);; ++p) { const u8 ch = iop_read8(p); if (ch == (A(1) & 0xFF)) { c->r[2] = p; return; } if (!ch) { c->r[2] = 0; return; } }
}
static void strcmp_(IopCpu *c) { char a[4096], b[4096]; iop_ram_string(A(0), a, sizeof a); iop_ram_string(A(1), b, sizeof b); int r = strcmp(a, b); c->r[2] = (u32)(r < 0 ? -1 : r > 0); }
static void strcpy_(IopCpu *c) { char s[4096]; iop_ram_string(A(1), s, sizeof s); put_str(A(0), s); c->r[2] = A(0); }
static void strlen_(IopCpu *c) { u32 n = 0; while (n < 65536 && iop_read8(A(0) + n)) n++; c->r[2] = n; }
static void strncat_(IopCpu *c) {
    char a[4096], b[4096]; iop_ram_string(A(0), a, sizeof a); iop_ram_string(A(1), b, sizeof b);
    if (A(2) < sizeof b) b[A(2)] = 0;
    put_str(A(0) + (u32)strlen(a), b); c->r[2] = A(0);
}
static void strncmp_(IopCpu *c) { char a[4096], b[4096]; iop_ram_string(A(0), a, sizeof a); iop_ram_string(A(1), b, sizeof b); int r = strncmp(a, b, A(2)); c->r[2] = (u32)(r < 0 ? -1 : r > 0); }
static void strncpy_(IopCpu *c) {
    char s[4096]; iop_ram_string(A(1), s, sizeof s);
    u32 n = A(2) > IOP_RAM_SIZE ? IOP_RAM_SIZE : A(2), len = (u32)strlen(s);
    for (u32 i = 0; i < n; ++i) iop_write8(A(0) + i, i < len ? (u8)s[i] : 0);
    c->r[2] = A(0);
}
static void strrchr_(IopCpu *c) { char s[4096]; iop_ram_string(A(0), s, sizeof s); char *p = strrchr(s, (int)(A(1) & 0xFF)); c->r[2] = p && (A(1) & 0xFF) ? A(0) + (u32)(p - s) : 0u; }
static void index_(IopCpu *c) { char s[4096]; iop_ram_string(A(0), s, sizeof s); char *p = strchr(s, (int)(A(1) & 0xFF)); c->r[2] = p && (A(1) & 0xFF) ? A(0) + (u32)(p - s) : 0u; }
static void strstr_(IopCpu *c) { char s[4096], n[4096]; iop_ram_string(A(0), s, sizeof s); iop_ram_string(A(1), n, sizeof n); char *p = strstr(s, n); c->r[2] = p ? A(0) + (u32)(p - s) : 0u; }
static void strtol_(IopCpu *c) {
    char s[256]; iop_ram_string(A(0), s, sizeof s);
    char *end; const long long v = strtoll(s, &end, (int)A(2));
    if (A(1)) iop_write32(A(1), A(0) + (u32)(end - s));
    c->r[2] = (u32)v;
}
static void strtoul_(IopCpu *c) {
    char s[256]; iop_ram_string(A(0), s, sizeof s);
    char *end; const unsigned long long v = strtoull(s, &end, (int)A(2));
    if (A(1)) iop_write32(A(1), A(0) + (u32)(end - s));
    c->r[2] = (u32)v;
}
static void wmemcopy_(IopCpu *c) { copy(A(0), A(1), A(2)); c->r[2] = A(0); }
static void wmemset_(IopCpu *c) { for (u32 i = 0; i < A(2); i += 4) iop_write32(A(0) + i, A(1)); c->r[2] = A(0); }

/* ------------------------------------------------------------------------------- stdio */
static void printf_(IopCpu *c) { char s[2048]; iop_format(c, A(0), 1, s, sizeof s); iop_tty(s); c->r[2] = (u32)strlen(s); }
static void putchar_(IopCpu *c) { char s[2] = { (char)A(0), 0 }; iop_tty(s); c->r[2] = A(0); }
static void puts_(IopCpu *c) { char s[4096]; iop_ram_string(A(0), s, sizeof s - 1); strcat(s, "\n"); iop_tty(s); c->r[2] = 0; }

/* ------------------------------------------------------------------------------- vblank */
typedef struct VblankHandler { int edge; u32 handler, arg; } VblankHandler;
static VblankHandler vb_handlers[16];
static int n_vb_handlers;
static WaitQ vb_start, vb_end;
static void WaitVblankStart(IopCpu *c) { c->r[2] = 0; if (!iop_current()) return; wq_push(&vb_start, iop_current()->id); iop_block(c, W_VBLANK, 0); }
static void WaitVblankEnd(IopCpu *c) { c->r[2] = 0; if (!iop_current()) return; wq_push(&vb_end, iop_current()->id); iop_block(c, W_VBLANK, 1); }
static void RegisterVblankHandler(IopCpu *c) { if (n_vb_handlers < 16) vb_handlers[n_vb_handlers++] = (VblankHandler){ (int)A(0), A(2), A(3) }; c->r[2] = 0; }
static void ReleaseVblankHandler(IopCpu *c) {
    for (int i = 0; i < n_vb_handlers; i++) if (vb_handlers[i].edge == (int)A(0) && vb_handlers[i].handler == A(1)) { vb_handlers[i--] = vb_handlers[--n_vb_handlers]; }
    c->r[2] = 0;
}
void iop_libs_vblank(int start) {
    WaitQ *q = start ? &vb_start : &vb_end;
    for (int i = 0; i < q->n; i++) { IopThread *t = iop_thread(q->t[i]); if (t && q->t[i]) iop_wake(t, 0); }
    if (q->n) iop_reschedule();
    q->n = 0;
    VblankHandler h[16];
    const int n = n_vb_handlers;
    memcpy(h, vb_handlers, sizeof h);
    for (int i = 0; i < n; i++) if ((h[i].edge == 0) == start) iop_call_guest(h[i].handler, h[i].arg, 0, 0, 0);
}

/* ------------------------------------------------------------------------------- timrman */
/* A timer set up with the low-level calls (AllocHardTimer, SetTimerCompare, SetTimerMode, then an interrupt
   handler on the timer's line) raises its interrupt when the count reaches the compare value (mode bit 4),
   again with the repeat bit (6). Lines: 16-bit timers 4-6, 32-bit ones 14-16. Mode bits from ps2sdk's timrman.h. */
typedef struct IrqTimer { u32 compare, mode, source, prescale, line, reached; u64 generation, start; int used; } IrqTimer;
static IrqTimer timers[8];
static u32 timers16, timers32;
static void arm_irq_timer(u32 id) {
    IrqTimer *t = &timers[id];
    const u64 gen = ++t->generation;
    if (!(t->mode & 0x10u) || !t->compare) return;
    const u64 per_tick = (t->source & 4u) ? 2343u : (t->prescale ? t->prescale : 1u);
    iop_schedule(iop_now() + (u64)t->compare * per_tick, (IopJob){ IOP_JOB_HARD_TIMER, id, (u32)gen, (u32)(gen >> 32), 0 });
}
static void fire_timer(const IopJob *j) {
    if (j->a >= 8) return;
    IrqTimer *t = &timers[j->a];
    if (!t->used || t->generation != (j->b | ((u64)j->c << 32))) return;
    t->reached |= 0x800u;
    iop_hw_raise(t->line);
    if (t->mode & 0x40u) arm_irq_timer(j->a);
}
static void AllocHardTimer(IopCpu *c) {
    for (u32 id = 1; id < 8; id++) if (!timers[id].used) {
        IrqTimer *t = &timers[id];
        memset(t, 0, sizeof *t);
        t->used = 1;
        t->source = A(0); t->prescale = A(2);
        t->line = A(1) == 16 ? 4 + (timers16++ % 3) : 14 + (timers32++ % 3);
        c->r[2] = id;
        return;
    }
    c->r[2] = 0;
}
static void FreeHardTimer(IopCpu *c) { if (A(0) < 8) { timers[A(0)].used = 0; timers[A(0)].generation++; } c->r[2] = 0; }
static void SetTimerMode(IopCpu *c) { if (A(0) < 8 && timers[A(0)].used) { timers[A(0)].mode = A(1); timers[A(0)].start = iop_now(); arm_irq_timer(A(0)); } c->r[2] = 0; }
static void GetTimerStatus(IopCpu *c) {
    if (A(0) >= 8 || !timers[A(0)].used) { c->r[2] = 0; return; }
    c->r[2] = timers[A(0)].mode | timers[A(0)].reached;
    timers[A(0)].reached = 0;
}
static void SetTimerCompare(IopCpu *c) { if (A(0) < 8 && timers[A(0)].used) { timers[A(0)].compare = A(1); arm_irq_timer(A(0)); } c->r[2] = 0; }
static void GetTimerCounter(IopCpu *c) {
    if (A(0) >= 8 || !timers[A(0)].used) { c->r[2] = 0; return; }
    const IrqTimer *t = &timers[A(0)];
    const u64 per_tick = (t->source & 4u) ? 2343u : (t->prescale ? t->prescale : 1u);
    c->r[2] = (u32)((iop_now() - t->start) / per_tick);
}
static void GetHardTimerIntrCode(IopCpu *c) { c->r[2] = A(0) < 8 && timers[A(0)].used ? timers[A(0)].line : 14u; }

/* ------------------------------------------------------------------------------- dmacman */
static u32 dma_direction[16];
static u32 dma_register(u32 ch, u32 reg) { return (ch < 7 ? 0x1F801080u + ch * 0x10u : 0x1F801500u + (ch - 7) * 0x10u) + reg * 4u; }
static void sceSetSliceDMA(IopCpu *c) {
    const u32 ch = A(0) & 15u;
    iop_write32(dma_register(ch, 0), A(1));
    iop_write32(dma_register(ch, 1), (A(3) << 16) | (A(2) & 0xFFFFu));
    dma_direction[ch] = A(4);
    c->r[2] = 1;
}
static void sceStartDMA(IopCpu *c) { const u32 ch = A(0) & 15u; iop_write32(dma_register(ch, 2), 0x01000200u | (dma_direction[ch] & 1u)); c->r[2] = 1; }

/* ------------------------------------------------------------------------------- heaplib */
static void CreateHeap(IopCpu *c) { c->r[2] = iop_kernel_alloc(16); }
static void AllocHeapMemory(IopCpu *c) { c->r[2] = iop_mem_alloc(A(1), 0, 0); }
static void FreeHeapMemory(IopCpu *c) { iop_mem_free(A(1)); c->r[2] = 0; }

/* ------------------------------------------------------------------------------- ioman */
/* Through runtime/iofs.c, the fd table the C FILEIO server shares: cdrom0: (the disc image, as before) and any
   device a layer registers (python2's hdd0: and pfsN:). Exports as ps2sdk's ioman 1.4 table (iomanX's legacy
   ioman hook): the old io_stat_t / io_dirent_t layouts for getstat and dread. Each call is logged under
   PS2_IOP_TRACE; a failed open always. */
static void from_iop(u32 a, void *dst, u32 n) { u8 *d = dst; for (u32 i = 0; i < n; i++) d[i] = iop_read8(a + i); }
static void to_iop(u32 a, const void *src, u32 n) {
    const u32 p = iop_phys(a);
    if (p < IOP_RAM_SIZE && p + n <= IOP_RAM_SIZE) { memcpy(g_iop_ram + p, src, n); return; }
    const u8 *s = src;
    for (u32 i = 0; i < n; i++) iop_write8(a + i, s[i]);
}
static void io_path(u32 a, char *out) { iop_ram_string(a, out, 256); }
static void io_log(int r, const char *what, const char *path) {
    if (g_iop_trace || (r < 0 && r != IOFS_ENOENT)) LOG("[iop] ioman %s %s -> %d", what, path, r);
}
static void open_(IopCpu *c) {
    char path[256];
    io_path(A(0), path);
    const int r = iofs_open(path, (int)A(1), 0);
    if (r == IOFS_ENODEV) LOG("[iop] ioman open %s: device not supported", path);
    else if (r == IOFS_ENOENT) LOG("[iop] ioman open %s: not found", path);
    else io_log(r, "open", path);
    c->r[2] = (u32)r;
}
static void close_(IopCpu *c) { c->r[2] = (u32)iofs_close((int)A(0)); }
static void read_(IopCpu *c) {
    u32 n = A(2);
    if (n > IOP_RAM_SIZE) n = IOP_RAM_SIZE;
    static u8 buf[IOP_RAM_SIZE];
    const int r = iofs_read((int)A(0), buf, n);
    if (r > 0) to_iop(A(1), buf, (u32)r);
    c->r[2] = (u32)r;
}
static void write_(IopCpu *c) {
    if (A(0) == 1 || A(0) == 2) { char s[1024]; u32 n = A(2) < sizeof s - 1 ? A(2) : (u32)sizeof s - 1; for (u32 i = 0; i < n; i++) s[i] = (char)iop_read8(A(1) + i); s[n] = 0; iop_tty(s); c->r[2] = A(2); return; }
    u32 n = A(2);
    if (n > IOP_RAM_SIZE) n = IOP_RAM_SIZE;
    static u8 buf[IOP_RAM_SIZE];
    from_iop(A(1), buf, n);
    c->r[2] = (u32)iofs_write((int)A(0), buf, n);
}
static void lseek_(IopCpu *c) { c->r[2] = (u32)iofs_lseek((int)A(0), (s32)A(1), (int)A(2)); }
static void lseek64_(IopCpu *c) {          /* (fd, s64 offset in a2:a3, whence on the stack) [guess: o32 pairs] */
    const s64 r = iofs_lseek((int)A(0), (s64)((u64)A(2) | (u64)A(3) << 32), (int)A(4));
    c->r[2] = (u32)r; c->r[3] = (u32)((u64)r >> 32);
}
static void ioctl_(IopCpu *c) {
    u8 data[1024];
    if (A(2)) from_iop(A(2), data, sizeof data); else memset(data, 0, sizeof data);
    const int r = iofs_ioctl((int)A(0), A(1), data);
    if (A(2)) to_iop(A(2), data, sizeof data);
    if (g_iop_trace || r < 0) LOG("[iop] ioman ioctl fd %d req %#x -> %d", (int)A(0), A(1), r);
    c->r[2] = (u32)r;
}
static void remove_(IopCpu *c) { char p[256]; io_path(A(0), p); int r = iofs_remove(p); io_log(r, "remove", p); c->r[2] = (u32)r; }
static void mkdir_(IopCpu *c) { char p[256]; io_path(A(0), p); int r = iofs_mkdir(p, 0777); io_log(r, "mkdir", p); c->r[2] = (u32)r; }
static void rmdir_(IopCpu *c) { char p[256]; io_path(A(0), p); int r = iofs_rmdir(p); io_log(r, "rmdir", p); c->r[2] = (u32)r; }
static void dopen_(IopCpu *c) { char p[256]; io_path(A(0), p); int r = iofs_dopen(p); io_log(r, "dopen", p); c->r[2] = (u32)r; }
/* (fd, io_dirent_t *): {io_stat_t, name[256], unknown}; > 0 (the name's length) an entry, 0 the end [guess] */
static void dread_(IopCpu *c) {
    IofsDirent d;
    const int r = iofs_dread((int)A(0), &d);
    if (r > 0) {
        u8 out[300] = { 0 };
        iofs_stat_legacy(&d.st, out);
        memcpy(out + 40, d.name, 255);
        to_iop(A(1), out, sizeof out);
        c->r[2] = (u32)strlen(d.name);
        return;
    }
    c->r[2] = (u32)r;
}
static void getstat_(IopCpu *c) {
    char p[256]; io_path(A(0), p);
    IofsStat st;
    const int r = iofs_getstat(p, &st);
    if (r >= 0) { u8 out[40]; iofs_stat_legacy(&st, out); to_iop(A(1), out, 40); }
    io_log(r, "getstat", p);
    c->r[2] = (u32)r;
}
static void chstat_(IopCpu *c) {
    char p[256]; io_path(A(0), p);
    u8 in[40]; from_iop(A(1), in, 40);
    IofsStat st = { 0 };
    memcpy(&st.mode, in, 4); memcpy(&st.attr, in + 4, 4);
    memcpy(st.ctime, in + 12, 8); memcpy(st.atime, in + 20, 8); memcpy(st.mtime, in + 28, 8);
    const int r = iofs_chstat(p, &st, A(2));
    io_log(r, "chstat", p);
    c->r[2] = (u32)r;
}
static void format_(IopCpu *c) {
    char p[256], b[256] = ""; io_path(A(0), p); if (A(1)) io_path(A(1), b);
    u8 arg[256] = { 0 }; const u32 n = A(3) < sizeof arg ? A(3) : (u32)sizeof arg; if (A(2)) from_iop(A(2), arg, n);
    const int r = iofs_format(p, b, arg, n);
    LOG("[iop] ioman format %s %s -> %d", p, b, r);
    c->r[2] = (u32)r;
}
static void rename_(IopCpu *c) { char a[256], b[256]; io_path(A(0), a); io_path(A(1), b); int r = iofs_rename(a, b); io_log(r, "rename", a); c->r[2] = (u32)r; }
static void chdir_(IopCpu *c) { char p[256]; io_path(A(0), p); LOG("[iop] ioman chdir %s: ignored [guess: nothing relies on it]", p); c->r[2] = 0; }
static void sync_(IopCpu *c) { if (g_iop_trace) { char p[256]; io_path(A(0), p); LOG("[iop] ioman sync %s", p); } c->r[2] = 0; }
/* (fs "pfs0:", block device "hdd0:PART", flag, arg, arglen) */
static void mount_(IopCpu *c) {
    char fs[256], dev[256]; io_path(A(0), fs); io_path(A(1), dev);
    const int r = iofs_mount(fs, dev, (int)A(2));
    LOG("[iop] ioman mount %s on %s -> %d", dev, fs, r);
    c->r[2] = (u32)r;
}
static void umount_(IopCpu *c) { char p[256]; io_path(A(0), p); int r = iofs_umount(p); LOG("[iop] ioman umount %s -> %d", p, r); c->r[2] = (u32)r; }
#define IO_BUF_MAX 0x10000u
/* devctl(name, cmd, arg, arglen, buf, buflen) and ioctl2(fd, cmd, arg, arglen, buf, buflen) */
static void devctl_(IopCpu *c) {
    char p[256]; io_path(A(0), p);
    static u8 arg[IO_BUF_MAX], buf[IO_BUF_MAX];
    const u32 al = A(3) < IO_BUF_MAX ? A(3) : IO_BUF_MAX, bl = A(5) < IO_BUF_MAX ? A(5) : IO_BUF_MAX;
    if (A(2) && al) from_iop(A(2), arg, al);
    memset(buf, 0, bl);
    const int r = iofs_devctl(p, (int)A(1), arg, al, buf, bl);
    if (A(4) && bl) to_iop(A(4), buf, bl);
    c->r[2] = (u32)r;
}
static void ioctl2_(IopCpu *c) {
    static u8 arg[IO_BUF_MAX], buf[IO_BUF_MAX];
    const u32 al = A(3) < IO_BUF_MAX ? A(3) : IO_BUF_MAX, bl = A(5) < IO_BUF_MAX ? A(5) : IO_BUF_MAX;
    if (A(2) && al) from_iop(A(2), arg, al);
    memset(buf, 0, bl);
    const int r = iofs_ioctl2((int)A(0), (int)A(1), arg, al, buf, bl);
    if (A(4) && bl) to_iop(A(4), buf, bl);
    c->r[2] = (u32)r;
}

/* ------------------------------------------------------------------------------- install */
void iop_install_libraries(void) {
    memset(objs, 0, sizeof objs);
    memset(alarms, 0, sizeof alarms);
    memset(timers, 0, sizeof timers);
    iofs_close_all();
    n_vb_handlers = 0; vb_start.n = vb_end.n = 0;
    timers16 = timers32 = 0;
    rotate_order = 1ull << 40;
    iop_register_job(IOP_JOB_HARD_TIMER, fire_timer);
    iop_register_job(IOP_JOB_ALARM, fire_alarm);
    iop_register_job(IOP_JOB_DELAY_WAKE, delay_wake_job);
    iop_register_job(IOP_JOB_DELETE_THREAD, delete_job);

    iop_register_hle_library("sysmem", 0x0101);
    DEF("sysmem", 4, AllocSysMemory); DEF("sysmem", 5, FreeSysMemory); DEF("sysmem", 6, QueryMemSize);
    DEF("sysmem", 7, QueryMaxFreeMemSize); DEF("sysmem", 8, QueryTotalFreeMemSize); DEF("sysmem", 9, QueryBlockTopAddress);
    DEF("sysmem", 10, QueryBlockSize); DEF("sysmem", 14, Kprintf);

    iop_register_hle_library("loadcore", 0x0101);
    iop_register_hle("loadcore", 4, "FlushIcache", ret0); iop_register_hle("loadcore", 5, "FlushDcache", ret0);
    DEF("loadcore", 6, RegisterLibraryEntries); DEF("loadcore", 7, ReleaseLibraryEntries);
    iop_register_hle("loadcore", 12, "QueryBootMode", ret0); iop_register_hle("loadcore", 27, "SetRebootTimeLibraryHandlingMode", ret0);

    iop_register_hle_library("intrman", 0x0102);
    DEF("intrman", 4, RegisterIntrHandler); DEF("intrman", 5, ReleaseIntrHandler); DEF("intrman", 6, EnableIntr);
    DEF("intrman", 7, DisableIntr); DEF("intrman", 8, CpuDisableIntr); DEF("intrman", 9, CpuEnableIntr);
    DEF("intrman", 17, CpuSuspendIntr); DEF("intrman", 18, CpuResumeIntr); DEF("intrman", 23, QueryIntrContext);

    iop_register_hle_library("thbase", 0x0101);
    DEF("thbase", 4, CreateThread); DEF("thbase", 5, DeleteThread); DEF("thbase", 6, StartThread);
    DEF("thbase", 7, StartThreadArgs); DEF("thbase", 8, ExitThread); DEF("thbase", 9, ExitDeleteThread);
    DEF("thbase", 10, TerminateThread); iop_register_hle("thbase", 11, "iTerminateThread", TerminateThread);
    iop_register_hle("thbase", 12, "DisableDispatchThread", ret0); iop_register_hle("thbase", 13, "EnableDispatchThread", ret0);
    DEF("thbase", 14, ChangeThreadPriority); iop_register_hle("thbase", 15, "iChangeThreadPriority", ChangeThreadPriority);
    DEF("thbase", 16, RotateThreadReadyQueue); iop_register_hle("thbase", 17, "iRotateThreadReadyQueue", RotateThreadReadyQueue);
    DEF("thbase", 18, ReleaseWaitThread); iop_register_hle("thbase", 19, "iReleaseWaitThread", ReleaseWaitThread);
    DEF("thbase", 20, GetThreadId); DEF("thbase", 21, CheckThreadStack);
    DEF("thbase", 22, ReferThreadStatus); iop_register_hle("thbase", 23, "iReferThreadStatus", ReferThreadStatus);
    DEF("thbase", 24, SleepThread); DEF("thbase", 25, WakeupThread); iop_register_hle("thbase", 26, "iWakeupThread", WakeupThread);
    DEF("thbase", 27, CancelWakeupThread); iop_register_hle("thbase", 28, "iCancelWakeupThread", CancelWakeupThread);
    DEF("thbase", 29, SuspendThread); iop_register_hle("thbase", 30, "iSuspendThread", SuspendThread);
    DEF("thbase", 31, ResumeThread); iop_register_hle("thbase", 32, "iResumeThread", ResumeThread);
    DEF("thbase", 33, DelayThread); DEF("thbase", 34, GetSystemTime);
    DEF("thbase", 35, SetAlarm); iop_register_hle("thbase", 36, "iSetAlarm", SetAlarm);
    DEF("thbase", 37, CancelAlarm); iop_register_hle("thbase", 38, "iCancelAlarm", CancelAlarm);
    DEF("thbase", 39, USec2SysClock); DEF("thbase", 40, SysClock2USec);
    iop_register_hle("thbase", 41, "GetSystemStatusFlag", ret0);
    DEF("thbase", 42, GetThreadCurrentPriority); DEF("thbase", 43, GetSystemTimeLow); DEF("thbase", 44, ReferSystemStatus);
    DEF("thbase", 45, ReferThreadRunStatus); DEF("thbase", 46, GetThreadStackFreeSize);

    iop_register_hle_library("thsemap", 0x0101);
    DEF("thsemap", 4, CreateSema); DEF("thsemap", 5, DeleteSema); DEF("thsemap", 6, SignalSema); DEF("thsemap", 7, iSignalSema);
    DEF("thsemap", 8, WaitSema); DEF("thsemap", 9, PollSema); DEF("thsemap", 11, ReferSemaStatus);
    iop_register_hle("thsemap", 12, "iReferSemaStatus", ReferSemaStatus);

    iop_register_hle_library("thevent", 0x0101);
    DEF("thevent", 4, CreateEventFlag); DEF("thevent", 5, DeleteEventFlag); DEF("thevent", 6, SetEventFlag);
    DEF("thevent", 7, iSetEventFlag); DEF("thevent", 8, ClearEventFlag); iop_register_hle("thevent", 9, "iClearEventFlag", ClearEventFlag);
    DEF("thevent", 10, WaitEventFlag); DEF("thevent", 11, PollEventFlag); iop_register_hle("thevent", 12, "iPollEventFlag", PollEventFlag);
    DEF("thevent", 13, ReferEventFlagStatus); iop_register_hle("thevent", 14, "iReferEventFlagStatus", ReferEventFlagStatus);

    iop_register_hle_library("thmsgbx", 0x0101);
    DEF("thmsgbx", 4, CreateMbx); DEF("thmsgbx", 5, DeleteMbx); DEF("thmsgbx", 6, SendMbx); DEF("thmsgbx", 7, iSendMbx);
    DEF("thmsgbx", 8, ReceiveMbx); DEF("thmsgbx", 9, PollMbx);

    iop_register_hle_library("thfpool", 0x0101);
    DEF("thfpool", 4, CreateFpl); DEF("thfpool", 5, DeleteFpl); DEF("thfpool", 6, AllocateFpl);
    DEF("thfpool", 7, pAllocateFpl); iop_register_hle("thfpool", 8, "ipAllocateFpl", pAllocateFpl); DEF("thfpool", 9, FreeFpl);

    iop_register_hle_library("sysclib", 0x0103);
    iop_register_hle("sysclib", 4, "setjmp", setjmp_); iop_register_hle("sysclib", 5, "longjmp", longjmp_);
    iop_register_hle("sysclib", 6, "_toupper", toupper_); iop_register_hle("sysclib", 7, "_tolower", tolower_);
    DEF("sysclib", 8, look_ctype_table);
    iop_register_hle("sysclib", 10, "memchr", memchr_); iop_register_hle("sysclib", 11, "memcmp", memcmp_);
    iop_register_hle("sysclib", 12, "memcpy", memcpy_); iop_register_hle("sysclib", 13, "memmove", memcpy_);
    iop_register_hle("sysclib", 14, "memset", memset_); iop_register_hle("sysclib", 15, "bcmp", bcmp_);
    iop_register_hle("sysclib", 16, "bcopy", bcopy_); iop_register_hle("sysclib", 17, "bzero", bzero_);
    iop_register_hle("sysclib", 19, "sprintf", sprintf_); iop_register_hle("sysclib", 20, "strcat", strcat_);
    iop_register_hle("sysclib", 21, "strchr", strchr_); iop_register_hle("sysclib", 22, "strcmp", strcmp_);
    iop_register_hle("sysclib", 23, "strcpy", strcpy_); iop_register_hle("sysclib", 25, "index", index_);
    iop_register_hle("sysclib", 27, "strlen", strlen_); iop_register_hle("sysclib", 28, "strncat", strncat_);
    iop_register_hle("sysclib", 29, "strncmp", strncmp_); iop_register_hle("sysclib", 30, "strncpy", strncpy_);
    iop_register_hle("sysclib", 32, "strrchr", strrchr_); iop_register_hle("sysclib", 34, "strstr", strstr_);
    iop_register_hle("sysclib", 36, "strtol", strtol_); iop_register_hle("sysclib", 38, "strtoul", strtoul_);
    iop_register_hle("sysclib", 40, "_wmemcopy", wmemcopy_); iop_register_hle("sysclib", 41, "_wmemset", wmemset_);

    iop_register_hle_library("stdio", 0x0102);
    iop_register_hle("stdio", 4, "printf", printf_); iop_register_hle("stdio", 6, "putchar", putchar_); iop_register_hle("stdio", 7, "puts", puts_);

    iop_register_hle_library("vblank", 0x0101);
    DEF("vblank", 4, WaitVblankStart); DEF("vblank", 5, WaitVblankEnd);
    iop_register_hle("vblank", 6, "WaitVblank", WaitVblankStart); iop_register_hle("vblank", 7, "WaitNonVblank", WaitVblankEnd);
    DEF("vblank", 8, RegisterVblankHandler); DEF("vblank", 9, ReleaseVblankHandler);

    iop_register_hle_library("timrman", 0x0101);
    DEF("timrman", 4, AllocHardTimer); iop_register_hle("timrman", 5, "ReferHardTimer", ret1); DEF("timrman", 6, FreeHardTimer);
    DEF("timrman", 7, SetTimerMode); DEF("timrman", 8, GetTimerStatus); DEF("timrman", 10, GetTimerCounter);
    DEF("timrman", 11, SetTimerCompare); DEF("timrman", 16, GetHardTimerIntrCode);

    iop_register_hle_library("dmacman", 0x0101);
    iop_register_hle("dmacman", 16, "dmac_set_dpcr2", ret0); iop_register_hle("dmacman", 17, "dmac_get_dpcr2", ret0);
    DEF("dmacman", 28, sceSetSliceDMA); DEF("dmacman", 32, sceStartDMA);
    iop_register_hle("dmacman", 33, "sceSetDMAPriority", ret1); iop_register_hle("dmacman", 34, "sceEnableDMAChannel", ret1);
    iop_register_hle("dmacman", 35, "sceDisableDMAChannel", ret1);

    iop_register_hle_library("heaplib", 0x0101);
    DEF("heaplib", 4, CreateHeap); iop_register_hle("heaplib", 5, "DeleteHeap", ret0);
    DEF("heaplib", 6, AllocHeapMemory); DEF("heaplib", 7, FreeHeapMemory);

    iop_register_hle_library("ioman", 0x0104);
    iop_register_hle("ioman", 4, "open", open_); iop_register_hle("ioman", 5, "close", close_);
    iop_register_hle("ioman", 6, "read", read_); iop_register_hle("ioman", 7, "write", write_);
    iop_register_hle("ioman", 8, "lseek", lseek_); iop_register_hle("ioman", 9, "ioctl", ioctl_);
    iop_register_hle("ioman", 10, "remove", remove_); iop_register_hle("ioman", 11, "mkdir", mkdir_);
    iop_register_hle("ioman", 12, "rmdir", rmdir_); iop_register_hle("ioman", 13, "dopen", dopen_);
    iop_register_hle("ioman", 14, "dclose", close_); iop_register_hle("ioman", 15, "dread", dread_);
    iop_register_hle("ioman", 16, "getstat", getstat_); iop_register_hle("ioman", 17, "chstat", chstat_);
    iop_register_hle("ioman", 18, "format", format_);
    iop_register_hle("ioman", 25, "rename", rename_); iop_register_hle("ioman", 26, "chdir", chdir_);
    iop_register_hle("ioman", 27, "sync", sync_); iop_register_hle("ioman", 28, "mount", mount_);
    iop_register_hle("ioman", 29, "umount", umount_); iop_register_hle("ioman", 30, "lseek64", lseek64_);
    iop_register_hle("ioman", 31, "devctl", devctl_); iop_register_hle("ioman", 34, "ioctl2", ioctl2_);
}
