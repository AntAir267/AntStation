/* SIF: the EE's link to the I/O processor, with the IOP replaced by host code (HLE).

   The EE sends commands with SifSetDma: optional data transfers into IOP memory, then a packet
   into the IOP's command buffer. Packets (Sony libsif = ps2sdk layout [verified: decompiles of
   0x10e978 init, 0x10ecd8 send, 0x10ee90 receive, 0x10f380 RPC end, 0x10f6f0 bind, 0x10f8c0 call]):
     +0 u8 psize | extra-size << 8, +4 extra dest, +8 command id, +0xc opt, then the body.
   Replies go into the EE's receive buffer (address from the init command) and raise DMAC
   channel 5, whose handler dispatches on the command id.

   RPC servers are C functions here (sif_rpc_*), one per Sony/Genki module the game binds. */
#include <string.h>
#include "kernel.h"
#include "iop.h"
#include "game.h"

#define IOP_RAM 0x200000u
#define IOP_CMDBUF 0x0001f000u                /* our IOP's command buffer (any free IOP address) */
u8 g_iop_ram[IOP_RAM];

static u32 sif_regs[8], sif_sysregs[8];
static u32 ee_recv_buf;                        /* EE address (uncached view) of its receive buffer */
static u32 iop_alloc_ptr = 0x00080000;         /* bump allocator for server buffers */

void iop_alloc_reset(void) { iop_alloc_ptr = 0x00080000; }
u32 iop_alloc_try(u32 size) {                    /* 0 when there isn't room */
    const u32 a = iop_alloc_ptr;
    if (size > IOP_RAM - a) return 0;
    const u32 end = (a + size + 63) & ~63u;
    if (end > IOP_RAM) return 0;
    iop_alloc_ptr = end;
    return a;
}
u32 iop_alloc(u32 size) {
    const u32 a = iop_alloc_try(size);
    if (!a) fatal("IOP memory full");
    return a;
}
/* Give a block back when it is the last one still held (a module file, loaded and freed); others stay taken */
void iop_free_last(u32 addr, u32 size) { if (((addr + size + 63) & ~63u) == iop_alloc_ptr) iop_alloc_ptr = addr; }

/* ------------------------------------------------------------------------- reply queue */
typedef struct Reply { u8 pkt[128]; u64 due_us; } Reply;   /* due_us: hold until then (0 = now) */
#define MAX_REPLIES 128
static Reply replies[MAX_REPLIES];
static int r_head, r_tail;
static u64 hold_us;                             /* set by an RPC server for its own reply (sif_delay_reply) */

static void reply(u32 cid, const void *body, u32 body_size) {
    if ((r_tail + 1) % MAX_REPLIES == r_head) fatal("SIF reply queue full");
    Reply *r = &replies[r_tail];
    memset(r->pkt, 0, sizeof r->pkt);
    u32 psize = 16 + body_size;
    u32 w0 = psize;
    memcpy(r->pkt, &w0, 4);
    memcpy(r->pkt + 8, &cid, 4);
    if (body_size) memcpy(r->pkt + 16, body, body_size);
    r->due_us = hold_us ? k_now_us() + hold_us : 0;
    hold_us = 0;
    r_tail = (r_tail + 1) % MAX_REPLIES;
}

/* IOP -> EE: queue a raw 32-byte command packet (a module's own message: the game's IOP modules
   fill the address and type fields themselves, e.g. F&F's IOPMAIN) */
void sif_ee_packet(const u32 pkt[8]) {
    if ((r_tail + 1) % MAX_REPLIES == r_head) fatal("SIF reply queue full");
    Reply *r = &replies[r_tail];
    memset(r->pkt, 0, sizeof r->pkt);
    memcpy(r->pkt, pkt, 32);
    r->pkt[0] = 32;
    r_tail = (r_tail + 1) % MAX_REPLIES;
}

/* Called from the kernel's event delivery: hand the next reply to the EE when its buffer is free. */
/* IOP -> EE: a packet of any size 16-128 bytes (the IOP core's RPC ends 48, IOP-side binds 36,
   calls 56); byte 0 becomes the size */
void sif_ee_send(const void *pkt, u32 size) {
    if (size > 128 || size < 16) fatal("sif_ee_send: %u bytes", size);
    if ((r_tail + 1) % MAX_REPLIES == r_head) fatal("SIF reply queue full");
    Reply *r = &replies[r_tail];
    memset(r->pkt, 0, sizeof r->pkt);
    memcpy(r->pkt, pkt, size);
    r->pkt[0] = (u8)size;
    r_tail = (r_tail + 1) % MAX_REPLIES;
}

/* sids and cids a module running on the IOP core registered: their traffic goes to the core */
static u32 routed_sid[64], routed_cid[64]; static int n_rsid, n_rcid;
void sif_route_rpc(u32 sid) { if (n_rsid < 64) routed_sid[n_rsid++] = sid; LOG("SIF: RPC server %08x runs on the IOP core", sid); }
void sif_route_cmd(u32 cid) { if (n_rcid < 64) routed_cid[n_rcid++] = cid; LOG("SIF: command %08x runs on the IOP core", cid); }
static int routed(const u32 *list, int n, u32 v) { for (int i = 0; i < n; i++) if (list[i] == v) return 1; return 0; }
static void to_core(const u8 *pkt) { iop_core_cmd(pkt, pkt[0] ? pkt[0] : 16); }

/* An RPC server may hold its call's end packet for a while, as a real device takes time: disc
   reads that finished at once let a game's CD-done callback run (inside the very syscall that
   queued the read) before the game marked the load busy. TXR0 then never saw its car model as
   loaded [verified 2026-11-18: 0x131260 sets busy after 0x12b050 queues the read, the callback
   0x1312d0 had already cleared it; PS2_WATCH on the handle]. Later replies wait behind a held
   one, so the order stays. */
void sif_delay_reply(u64 us) { hold_us = us; }
u64 sif_next_due_us(void) { return r_head != r_tail ? replies[r_head].due_us : 0; }

void sif_pump(void) {
    iop_core_run();
    if (r_head == r_tail || !ee_recv_buf) return;
    if (replies[r_head].due_us && k_now_us() < replies[r_head].due_us) return;
    u8 *buf = guest_ptr(ee_recv_buf);
    if (!buf || buf[0] != 0) return;            /* the EE handler clears byte 0 when it has the packet */
    Reply *r = &replies[r_head];
    u32 psize = r->pkt[0];
    memcpy(buf + 1, r->pkt + 1, psize - 1);
    buf[0] = r->pkt[0];
    r_head = (r_head + 1) % MAX_REPLIES;
    k_dmac_raise(5);
}

/* IOP -> EE: set one of the EE library's software registers (a module announcing itself) */
void sif_set_ee_sreg(u32 index, u32 value) { u32 b[2] = { index, value }; reply(0x80000001, b, 8); }

void sif_ee_write(u32 ee_addr, const void *src, u32 size) {
    if (!size) return;
    u8 *p = guest_ptr(ee_addr), *e = guest_ptr(ee_addr + size - 1);
    if (!p || !e) fatal("SIF write to bad EE address %08x+%x", ee_addr, size);
    memcpy(p, src, size);
}

/* ----------------------------------------------------------------------------- RPC */
typedef struct Server { u32 sid; u32 buff; u32 addr; rpc_fn fn; const char *name; } Server;
static Server servers[32];
static int n_servers;

static const struct { u32 sid; rpc_fn fn; const char *name; } known[] = {
    { 0x80000001, rpc_fileio, "FILEIO" },
    { 0x80000003, rpc_iopheap, "IOP heap" },
    { 0x80000006, rpc_loadfile, "LOADFILE" },
    { 0x80000592, rpc_cdvd_init, "CDVD init" },
    { 0x80000593, rpc_cdvd_scmd, "CDVD S-cmd" },
    { 0x80000595, rpc_cdvd_ncmd, "CDVD N-cmd" },
    { 0x80000596, rpc_cdvd_diskready, "CDVD disk ready" },
    { 0x80000597, rpc_cdvd_search, "CDVD search file" },
    { 0x80000100, rpc_pad, "PADMAN" },
    { 0x80000101, rpc_pad, "PADMAN ext" },
    { 0x80000400, rpc_mc, "MCSERV" },
};

/* NULL: nobody serves sid (yet) */
static Server *server_for(u32 sid) {
    for (int i = 0; i < n_servers; i++) if (servers[i].sid == sid) return &servers[i];
    rpc_fn fn = NULL; const char *name = "unknown";
    for (unsigned i = 0; i < sizeof known / sizeof *known; i++) if (known[i].sid == sid) { fn = known[i].fn; name = known[i].name; }
    if (!fn && g_game.rpc_server) fn = g_game.rpc_server(sid, &name);   /* the game's own modules */
    if (!fn && g_game.late_servers && iop_core_on()) return NULL;           /* game.h */
    if (n_servers == 32) fatal("too many RPC servers");
    Server *s = &servers[n_servers++];
    s->sid = sid;
    s->buff = iop_alloc(0x4000);    /* 16 KB: with 64 KB each, the C servers ran IOP memory out once real modules (GNKSOUND and its banks) load */
    s->addr = iop_alloc(0x40);                 /* stands for the IOP's server struct */
    s->fn = fn; s->name = name;
    return s;
}

static Server *server_at(u32 addr) {
    for (int i = 0; i < n_servers; i++) if (servers[i].addr == addr) return &servers[i];
    return NULL;
}

static void rpc_end(const u8 *pkt, u32 req_cid, Server *s) {
    u32 body[8] = { 0 };
    memcpy(&body[0], pkt + 0x10, 4);            /* rec_id */
    memcpy(&body[1], pkt + 0x14, 4);            /* pkt_addr */
    memcpy(&body[2], pkt + 0x18, 4);            /* rpc_id */
    memcpy(&body[3], pkt + 0x1c, 4);            /* client */
    body[4] = req_cid;
    body[5] = s ? s->addr : 0;
    body[6] = s ? s->buff : 0;
    body[7] = s ? s->buff : 0;                  /* cbuff */
    reply(0x80000008, body, sizeof body);
}

static void do_bind(const u8 *pkt) {
    { u32 sid; memcpy(&sid, pkt + 0x20, 4); if (routed(routed_sid, n_rsid, sid)) { to_core(pkt); return; } }
    u32 sid; memcpy(&sid, pkt + 0x20, 4);
    Server *s = server_for(sid);
    if (!s) {
        static u32 told[16]; static int n_told;
        int known_miss = 0;
        for (int i = 0; i < n_told; i++) known_miss |= told[i] == sid;
        if (!known_miss) {
            LOG("SIF bind %08x: no server yet, answered so (the EE asks again)", sid);
            if (n_told < 16) told[n_told++] = sid;
        }
        rpc_end(pkt, 0x80000009, NULL);
        return;
    }
    LOG("SIF bind %08x (%s) -> server %08x buff %08x", sid, s->name, s->addr, s->buff);
    rpc_end(pkt, 0x80000009, s);
}

static void do_call(const u8 *pkt) {
    u32 fno, ssize, recv, rsize, rmode, saddr;
    memcpy(&fno, pkt + 0x20, 4); memcpy(&ssize, pkt + 0x24, 4); memcpy(&recv, pkt + 0x28, 4);
    memcpy(&rsize, pkt + 0x2c, 4); memcpy(&rmode, pkt + 0x30, 4); memcpy(&saddr, pkt + 0x34, 4);
    Server *s = server_at(saddr);
    if (!s && n_rsid) { to_core(pkt); return; }                 /* a server the IOP core registered */
    if (!s) { LOG("SIF call to unbound server %08x", saddr); rpc_end(pkt, 0x8000000a, NULL); return; }
    static u8 out[0x10000];
    memset(out, 0, rsize < sizeof out ? rsize : sizeof out);
    u8 *in = g_iop_ram + s->buff;
    u32 outsize = rsize;
    if (s->fn) s->fn(fno, in, ssize, out, &outsize, recv);
    else {
        u32 w[4] = { 0 }; memcpy(w, in, ssize < 16 ? ssize : 16);
        LOG("SIF call %08x (unknown) fn %u send %u [%08x %08x %08x %08x] recv %u -> %08x: zeros", s->sid, fno, ssize, w[0], w[1], w[2], w[3], rsize, recv);
    }
    if (recv && outsize) sif_ee_write(recv, out, outsize > sizeof out ? sizeof out : outsize);
    (void)rmode;
    rpc_end(pkt, 0x8000000a, s);
}

/* --------------------------------------------------------------------------- commands */
static u64 boot_end;                            /* the clock when the IOP is up again after a reset */
static void command(const u8 *pkt) {
    u32 cid, opt;
    memcpy(&cid, pkt + 8, 4); memcpy(&opt, pkt + 12, 4);
    switch (cid) {
    case 0x80000000: { u32 a; memcpy(&a, pkt + 0x10, 4); ee_recv_buf = a; TRACE("SIF change saddr: EE buffer %08x", a); break; }
    case 0x80000001: to_core(pkt); break;       /* set SREG on the IOP: only modules on the IOP core read
                                                   them (F&F's IOPMAIN spins on sreg 31 = the EE's receive
                                                   ring); a no-op while nothing runs there */
    case 0x80000002: {                          /* init: opt 0 gives our buffer, opt 1 asks for RPC init */
        if (opt == 0) { u32 a; memcpy(&a, pkt + 0x10, 4); ee_recv_buf = a; TRACE("SIF init cmd: EE buffer %08x", a); }
        else { u32 b[2] = { 0, 1 }; reply(0x80000001, b, 8); TRACE("SIF init RPC"); }
        break;
    }
    case 0x80000003: LOG("SIF IOP reset (opt %u): %s", opt, (const char *)pkt + 0x18); n_servers = 0; n_rsid = n_rcid = 0; rpc_iop_reset(); boot_end = k_now_us() + 2000; iop_core_reboot(); break;
    case 0x80000009: do_bind(pkt); break;
    case 0x8000000a: do_call(pkt); break;
    default:
        if (routed(routed_cid, n_rcid, cid)) { to_core(pkt); break; }
        if (!(cid & 0x80000000u) && g_game.sif_user_cmd) { g_game.sif_user_cmd(cid, pkt); break; }
        LOG("SIF command %08x not handled", cid);
    }
}

u32 sif_set_dma(u32 list, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u32 src = RDF32(list + i * 16), dst = RDF32(list + i * 16 + 4), size = RDF32(list + i * 16 + 8);
        dst &= IOP_RAM - 1;
        u8 *p = guest_ptr(src);
        if (!p || dst + size > IOP_RAM) fatal("SifSetDma bad transfer %08x -> %08x (%u)", src, dst, size);
        memcpy(g_iop_ram + dst, p, size);
        if (dst == IOP_CMDBUF) command(g_iop_ram + dst);
    }
    static u32 id;
    return ++id ? id : ++id;
}

s32 sif_dma_stat(u32 id) { (void)id; return -1; }   /* transfers finish at once */

void sif_set_reg(u32 reg, u32 v) {
    TRACE("SifSetReg(%#x, %#x)", reg, v);
    if (reg & 0x80000000u) sif_sysregs[reg & 7] = v;
    else if (reg == 4) { /* EE writes clear SMFLAG bits; our IOP sets them again at once */ }
    else sif_regs[reg & 7] = v;
}

u32 sif_get_reg(u32 reg) {
    if (reg & 0x80000000u) return sif_sysregs[reg & 7];
    if (reg == 2) return IOP_CMDBUF;            /* SUBADDR: the IOP's command buffer */
    /* SMFLAG: SIF init, CMD init, boot end; all down for the 2 ms the IOP takes to boot after a reset, since a library may wait to
       see them go (ps2-native-recomp 3187796, NOTICE) */
    if (reg == 4) return k_now_us() < boot_end ? 0 : 0x70000;
    return sif_regs[reg & 7];
}
