/* usbd, Sony's IOP USB driver library, as HLE for the game's own python2.irx (python2/DESIGN.md "usbd HLE").
   Ours (Unlicense). One device on one port: the P2IO (p2io.c), device id 1. Exports 4-11 and 13, the ones
   python2.irx imports [verified: its import table, 2026-11-30]; names, argument orders and the LDD ops layout
   are ps2sdk's usbd.h / exports.tab [guess until python2.irx's calls confirm them]:
     4 sceUsbdRegisterLdd(ops)        5 sceUsbdUnregisterLdd(ops)      6 sceUsbdScanStaticDescriptor(dev, from, type)
     7 sceUsbdSetPrivateData(dev, p)  8 sceUsbdGetPrivateData(dev)     9 sceUsbdOpenPipe(dev, endpoint descriptor)
     10 sceUsbdClosePipe(pipe)        11 sceUsbdTransferPipe(pipe, buf, len, option, done, arg)
     13 sceUsbdGetDeviceLocation(dev, path)
   LDD ops: {next, prev, name, probe, connect, disconnect, reserved[5], gp} (gp at +44).

   Driver code runs in thread context on one IOP thread this layer owns: its entry is an HLE stub that takes the
   next event (probe, connect, disconnect or a transfer's completion), points the thread at the driver's
   function with the driver's gp and the stub as the return address, and blocks (W_HLE) when nothing is due.
   [guess: real usbd calls drivers from its own thread; calling them as interrupts would forbid the thread calls
   they may make.] Transfers complete as IOP jobs at fixed IOP times, so --test runs repeat exactly: the EP3
   report 3 ms after the previous one (bInterval 3 at full speed) [guess], bulk and control 125 us after they are
   queued [guess]. Pipe ids: 0 the control pipe, else the endpoint number (1 EP1 IN, 2 EP2 OUT, 3 EP3 IN). */
#include <string.h>
#include "iopcore.h"
#include "p2.h"

#define A(i) iop_arg(c, i)
#define DEV 1
#define RC_OK 0x000
#define RC_BADDEV 0x101
#define RC_BADPIPE 0x102
#define RC_BUSY 0x121
#define EP3_US 3000
#define BULK_US 125

enum { EV_PROBE, EV_CONNECT, EV_DISCONNECT, EV_DONE };
typedef struct Ev { int kind; u32 fn, a0, a1, a2; } Ev;
typedef struct Xfer { int used, pipe; u32 buf, len, option, done, arg; } Xfer;

static struct {
    u32 ldd, gp;                         /* the registered driver's ops and gp */
    u32 desc, desc_len;                  /* the descriptor block in IOP kernel memory */
    u32 priv;
    int pipe_open[4];
    Ev ev[64]; int ev_head, ev_n;
    Xfer x[32];
    u64 ep3_last;                        /* when the last EP3 report went out (IOP cycles), 0 none */
    int thread;
    u32 loop_stub, probe_stub;
    u64 polls, callbacks;
} u;

int usbd_thread_id(void) { return u.thread; }
u64 usbd_polls(void) { return u.polls; }

static void push(int kind, u32 fn, u32 a0, u32 a1, u32 a2) {
    if (!fn) return;
    if (u.ev_n == 64) { LOG("[usbd] event queue full"); return; }
    u.ev[(u.ev_head + u.ev_n++) % 64] = (Ev){ kind, fn, a0, a1, a2 };
    IopThread *t = iop_thread(u.thread);
    if (t && t->wait == W_HLE) { iop_wake(t, 0); iop_reschedule(); }
}

/* the thread's stub: the next event, or wait */
static void next(IopCpu *c) {
    if (!u.ev_n) {
        c->pc = u.loop_stub; c->npc = u.loop_stub + 4;
        iop_block(c, W_HLE, 0);
        return;
    }
    const Ev e = u.ev[u.ev_head];
    u.ev_head = (u.ev_head + 1) % 64; u.ev_n--;
    c->r[4] = e.a0; c->r[5] = e.a1; c->r[6] = e.a2;
    c->r[28] = u.gp;
    c->r[31] = e.kind == EV_PROBE ? u.probe_stub : u.loop_stub;
    c->pc = e.fn; c->npc = e.fn + 4;
    if (e.kind == EV_DONE) u.callbacks++;
    if (g_iop_trace) LOG("[usbd] calls %08x (event %d: %08x %08x %08x)", e.fn, e.kind, e.a0, e.a1, e.a2);
}
static void loop_fn(IopCpu *c) { next(c); }
/* probe returned: non-zero accepts the device, then connect [guess: ps2sdk's usbd does the same] */
static void probe_ret(IopCpu *c) {
    if (c->r[2] && u.ldd) push(EV_CONNECT, iop_read32(u.ldd + 16), DEV, 0, 0);
    else LOG("[usbd] the driver's probe declined device %d", DEV);
    next(c);
}

/* ------------------------------------------------------------------------------- exports */
static void plug(void) { if (u.ldd) push(EV_PROBE, iop_read32(u.ldd + 12), DEV, 0, 0); }
void usbd_replug(void) {                 /* a test switch: unplug and plug the board back in */
    if (!u.ldd) return;
    push(EV_DISCONNECT, iop_read32(u.ldd + 20), DEV, 0, 0);
    memset(u.pipe_open, 0, sizeof u.pipe_open);
    plug();
}

static void RegisterLdd(IopCpu *c) {
    char name[32] = "";
    if (A(0)) iop_ram_string(iop_read32(A(0) + 8), name, sizeof name);
    if (u.ldd) { LOG("[usbd] a second driver (%s) registered: only one is served", name); c->r[2] = RC_BUSY; return; }
    u.ldd = A(0);
    u.gp = iop_read32(A(0) + 44);
    LOG("[usbd] driver %s registered (ops %08x, gp %08x)", name, u.ldd, u.gp);
    plug();
    c->r[2] = RC_OK;
}
static void UnregisterLdd(IopCpu *c) {
    if (A(0) != u.ldd || !u.ldd) { c->r[2] = RC_BADDEV; return; }
    push(EV_DISCONNECT, iop_read32(u.ldd + 20), DEV, 0, 0);
    u.ldd = 0;
    c->r[2] = RC_OK;
}
/* (dev, from, type): the next descriptor of `type` after `from` (NULL: from the start); type 0 = any */
static void ScanStaticDescriptor(IopCpu *c) {
    c->r[2] = 0;
    if (A(0) != DEV) return;
    u32 p = A(1) ? A(1) + iop_read8(A(1)) : u.desc;
    if (A(1) && (A(1) < u.desc || A(1) >= u.desc + u.desc_len)) return;
    const u8 type = (u8)A(2);
    while (p < u.desc + u.desc_len) {
        const u8 len = iop_read8(p);
        if (!len) break;
        if (!type || iop_read8(p + 1) == type) { c->r[2] = p; return; }
        p += len;
    }
}
static void SetPrivateData(IopCpu *c) { if (A(0) != DEV) { c->r[2] = RC_BADDEV; return; } u.priv = A(1); c->r[2] = RC_OK; }
static void GetPrivateData(IopCpu *c) { c->r[2] = A(0) == DEV ? u.priv : 0; }
static void OpenPipe(IopCpu *c) {
    if (A(0) != DEV) { c->r[2] = (u32)-1; return; }
    int pipe = 0;
    if (A(1)) {
        const u8 addr = iop_read8(A(1) + 2);
        pipe = addr & 0x0F;
        if (pipe < 1 || pipe > 3) { LOG("[usbd] OpenPipe of endpoint %02x: no such endpoint", addr); c->r[2] = (u32)-1; return; }
    }
    u.pipe_open[pipe] = 1;
    c->r[2] = (u32)pipe;
}
static void ClosePipe(IopCpu *c) { const u32 p = A(0); if (p > 3 || !u.pipe_open[p]) { c->r[2] = RC_BADPIPE; return; } u.pipe_open[p] = 0; c->r[2] = RC_OK; }
static void TransferPipe(IopCpu *c) {
    const u32 pipe = A(0);
    if (pipe > 3 || !u.pipe_open[pipe]) { c->r[2] = RC_BADPIPE; return; }
    int slot = -1;
    for (int i = 0; i < 32; i++) if (!u.x[i].used) { slot = i; break; }
    if (slot < 0) { c->r[2] = RC_BUSY; return; }
    u.x[slot] = (Xfer){ 1, (int)pipe, A(1), A(2), A(3), A(4), A(5) };
    u64 at = iop_now() + iop_usec_to_cycles(BULK_US);
    if (pipe == 3) {
        const u64 next_report = u.ep3_last ? u.ep3_last + iop_usec_to_cycles(EP3_US) : iop_now() + iop_usec_to_cycles(EP3_US);
        at = next_report > iop_now() ? next_report : iop_now() + 1;
        u.ep3_last = at;
    }
    iop_schedule(at, (IopJob){ IOP_JOB_USB, (u32)slot, 0, 0, 0 });
    c->r[2] = RC_OK;
}
/* (dev, path): the port path, one byte per hub level [guess: port 1, no hubs] */
static void GetDeviceLocation(IopCpu *c) {
    if (A(0) != DEV) { c->r[2] = RC_BADDEV; return; }
    for (u32 i = 0; i < 7; i++) iop_write8(A(1) + i, i == 0 ? 1 : 0);
    c->r[2] = RC_OK;
}

/* a transfer is due: move the bytes, then the driver's done callback on the thread */
static void xfer_job(const IopJob *j) {
    Xfer x = u.x[j->a];
    u.x[j->a].used = 0;
    u32 count = 0, result = RC_OK;
    static u8 b[4096];
    const u32 len = x.len < sizeof b ? x.len : (u32)sizeof b;
    switch (x.pipe) {
    case 0: {                                        /* control: {bmRequestType, bRequest, wValue, wIndex, wLength} */
        const u8 rt = x.option ? iop_read8(x.option) : 0, rq = x.option ? iop_read8(x.option + 1) : 0;
        const u16 value = x.option ? (u16)(iop_read8(x.option + 2) | iop_read8(x.option + 3) << 8) : 0;
        if ((rt & 0x80) && rq == 6) {                /* GET_DESCRIPTOR: the device's or the configuration's block */
            const u8 type = (u8)(value >> 8);
            u32 at = 0, n = 0;
            if (type == 1) { at = u.desc; n = 18; }
            else if (type == 2) { at = u.desc + 18; n = u.desc_len - 18; }
            n = n < len ? n : len;
            for (u32 i = 0; i < n && x.buf; i++) iop_write8(x.buf + i, iop_read8(at + i));
            count = x.buf ? n : 0;
        } else if (g_iop_trace) LOG("[usbd] control request %02x %02x %04x: done", rt, rq, value);
        break;
    }
    case 2:                                          /* bulk OUT */
        for (u32 i = 0; i < len; i++) b[i] = iop_read8(x.buf + i);
        p2io_out(b, len);
        count = len;
        break;
    case 1:                                          /* bulk IN */
        count = p2io_in(b, len);
        for (u32 i = 0; i < count; i++) iop_write8(x.buf + i, b[i]);
        break;
    case 3: {                                        /* interrupt IN: the JAMMA report */
        u8 r[12];
        p2io_report(r);
        count = len < 12 ? len : 12;
        for (u32 i = 0; i < count; i++) iop_write8(x.buf + i, r[i]);
        u.polls++;
        break;
    }
    }
    push(EV_DONE, x.done, result, count, x.arg);
}

void usbd_install(void) {
    memset(&u, 0, sizeof u);
    u32 n;
    const u8 *d = p2io_descriptors(&n);
    u.desc = iop_kernel_alloc(n);
    u.desc_len = n;
    for (u32 i = 0; i < n; i++) iop_write8(u.desc + i, d[i]);
    iop_register_job(IOP_JOB_USB, xfer_job);
    iop_register_hle_library("usbd", 0x0102);
    iop_register_hle("usbd", 4, "sceUsbdRegisterLdd", RegisterLdd);
    iop_register_hle("usbd", 5, "sceUsbdUnregisterLdd", UnregisterLdd);
    iop_register_hle("usbd", 6, "sceUsbdScanStaticDescriptor", ScanStaticDescriptor);
    iop_register_hle("usbd", 7, "sceUsbdSetPrivateData", SetPrivateData);
    iop_register_hle("usbd", 8, "sceUsbdGetPrivateData", GetPrivateData);
    iop_register_hle("usbd", 9, "sceUsbdOpenPipe", OpenPipe);
    iop_register_hle("usbd", 10, "sceUsbdClosePipe", ClosePipe);
    iop_register_hle("usbd", 11, "sceUsbdTransferPipe", TransferPipe);
    iop_register_hle("usbd", 13, "sceUsbdGetDeviceLocation", GetDeviceLocation);
    u.loop_stub = iop_hle_stub(loop_fn);
    u.probe_stub = iop_hle_stub(probe_ret);
    /* priority 16 [guess: above the game's own threads, as a driver's] */
    u.thread = iop_create_thread(u.loop_stub, 0x800, 16, 0, 0x02000000u, 0);
    iop_start_thread(u.thread, 0, 0);
}
