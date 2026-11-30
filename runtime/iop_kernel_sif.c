/* The IOP end of the SIF for modules that run on the IOP core: sifman (DMA to the EE, SMFLAG) and sifcmd
   (command handlers, RPC servers with their queues and loops, IOP clients of EE servers), plus the handling of
   the EE->IOP packets sif.c routes here (binds and calls for these servers, commands for these handlers, the
   ends of IOP clients' calls).

   Ported to C from ps2-native-recomp (runtime/src/iop/sif.cpp: install_iop_side, start_request,
   finish_request, rpc_loop, rpc_finish, exec_finish, bind, call, command (the 0x80000008 end case and the
   handler case), deliver_request, fill_bind_endpoint, complete_pending_bind, the IOP RPC packet ring), MIT
   licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; the EE side is the toolkit's sif.c, reached through sif_route_rpc /
   sif_route_cmd (a module's sid or cid sends its traffic here), sif_ee_send / sif_ee_write (IOP->EE packets and
   data) and guest_ptr (EE memory); no built-in (HLE) servers here, no overlap guard of EE call fields, no IOP
   bind retry while the EE server is missing (said in the log instead), no save states. */
#include "iopcore.h"

#define CMD_BUFFER 0x0001E000u          /* where a routed command packet is copied for its handler */
#define RPC_PACKETS 32u
#define RPC_PACKET_SIZE 64u

typedef struct Call {
    u32 size_word, dest, cid, opt;
    u32 record_id, packet_addr, rpc_id, client_data, rpc_number, send_size, recv, recv_size, recv_mode, server_data;
} Call;

typedef struct Server { int used; u32 sd, sid, func, buf, cfunc, cbuf, queue; } Server;
#define MAX_SERVERS 32
static Server servers[MAX_SERVERS];

typedef struct Request { Call call; u32 size, data_size; u8 *data; struct Request *next; } Request;
typedef struct Queue { u32 qd; int thread; Request *head, *tail; } Queue;
#define MAX_QUEUES 32
static Queue queues[MAX_QUEUES];

typedef struct PendingBind { int used; u32 sid; u8 pkt[48]; } PendingBind;
static PendingBind pending_binds[16];

typedef struct Taken { u32 handle; Request *req; } Taken;
static Taken taken[16];
static u32 next_handle;
static u32 exec_return[129];

typedef struct CmdHandler { u32 cid, handler, data; } CmdHandler;
static CmdHandler handlers[64];
static int n_handlers;

typedef struct IopClient { u32 client; int thread; } IopClient;
static IopClient clients[32];

static u32 sreg[32], smflag = 0x70000u;
static u32 loop_stub, finish_stub, exec_stub;
static u32 rpc_packets, next_packet, rpc_id_next = 1;
static u8 packet_busy[RPC_PACKETS];
static u32 iop_dma_id = 1;
static int routed_end;
static u32 routed_sids[MAX_SERVERS];
static int n_routed_sids;

int iop_rpc_server_count(void) { return n_routed_sids; }
u32 iop_rpc_server_sid(int i) { return routed_sids[i]; }

static void send(const void *pkt, u32 size) { sif_ee_send(pkt, size); }

static Queue *queue_of(u32 qd, int create) {
    for (int i = 0; i < MAX_QUEUES; i++) if (queues[i].qd == qd && (queues[i].qd || queues[i].thread)) return &queues[i];
    if (!create) return NULL;
    for (int i = 0; i < MAX_QUEUES; i++) if (!queues[i].qd && !queues[i].thread) { queues[i] = (Queue){ qd, 0, NULL, NULL }; return &queues[i]; }
    return NULL;
}
static Server *server_by_sd(u32 sd) { for (int i = 0; i < MAX_SERVERS; i++) if (servers[i].used && servers[i].sd == sd) return &servers[i]; return NULL; }
static Server *server_by_sid(u32 sid) { for (int i = 0; i < MAX_SERVERS; i++) if (servers[i].used && servers[i].sid == sid) return &servers[i]; return NULL; }

/* ------------------------------------------------------------------------------- RPC ends */
static void make_rend(u32 *r, const Call *h, u32 command) {
    memset(r, 0, 48);
    r[0] = 48; r[1] = h->dest; r[2] = 0x80000008u;
    r[4] = h->record_id; r[5] = h->packet_addr; r[6] = h->rpc_id; r[7] = h->client_data; r[8] = command;
}
static void reply_call(const Call *call) { u32 r[12]; make_rend(r, call, 0x8000000Au); send(r, 48); }

static void deliver_request(Queue *q) {
    IopThread *th = iop_thread(q->thread);
    if (!th || !q->thread) return;
    if (th->status == IOP_WAIT && th->wait == W_RPC) { iop_wake(th, 0); iop_reschedule(); }
    else if (th->rpc_queue != q->qd) {
        /* a thread that runs its own loop (sceSifGetNextRequest) is woken as WakeupThread would */
        if (th->status == IOP_WAIT && th->wait == W_SLEEP_) { iop_wake(th, 0); iop_reschedule(); }
        else ++th->wakeups;
    }
}

static void ee_bind(const u8 *pkt) {
    Call h; memcpy(&h, pkt, sizeof h < 48 ? sizeof h : 48);
    u32 sid; memcpy(&sid, pkt + 32, 4);
    u32 r[12];
    make_rend(r, &h, 0x80000009u);
    Server *s = server_by_sid(sid);
    if (s) {
        r[9] = s->sd; r[10] = s->buf; r[11] = s->cbuf;
        if (g_iop_trace) LOG("[iop-sif] bind %08x -> server %08x buf %08x", sid, s->sd, s->buf);
        send(r, 48);
        return;
    }
    LOG("[iop-sif] bind to %08x waits for the server", sid);
    for (int i = 0; i < 16; i++) if (!pending_binds[i].used) { pending_binds[i].used = 1; pending_binds[i].sid = sid; memcpy(pending_binds[i].pkt, r, 48); return; }
}

static void ee_call(const u8 *pkt) {
    Call c; memcpy(&c, pkt, sizeof c);
    Server *s = server_by_sd(c.server_data);
    if (!s) { LOG("[iop-sif] call %u to unknown endpoint %08x", c.rpc_number, c.server_data); reply_call(&c); return; }
    Request *req = calloc(1, sizeof *req);
    req->call = c;
    req->size = c.send_size;
    if (s->buf && c.send_size) {
        u32 size = (c.send_size + 15u) & ~15u;
        const u32 from = iop_phys(s->buf) & (IOP_RAM_SIZE - 1);
        if (size > IOP_RAM_SIZE - from) size = IOP_RAM_SIZE - from;
        req->data = malloc(size);
        memcpy(req->data, g_iop_ram + from, size);
        req->data_size = size;
    }
    if (g_iop_trace) {
        u32 w[4] = { 0 };
        if (req->data) memcpy(w, req->data, req->data_size < 16 ? req->data_size : 16);
        LOG("[iop-sif] call server %08x fn %u send %u recv %u mode %u [%08x %08x %08x %08x]", s->sid, c.rpc_number, c.send_size, c.recv_size, c.recv_mode, w[0], w[1], w[2], w[3]);
    }
    req->size = c.send_size;
    Queue *q = queue_of(s->queue, 1);
    if (!q) { free(req->data); free(req); reply_call(&c); return; }
    if (q->tail) q->tail->next = req; else q->head = req;
    q->tail = req;
    deliver_request(q);
}

/* hands a request to its server: its data back into the server's buffer, then the server's function is called
   with `ret` as its return address */
static Request *in_flight[129];
static int start_request(IopCpu *c, IopThread *t, Request *req, u32 ret) {
    Server *s = server_by_sd(req->call.server_data);
    if (!s) {
        LOG("[iop-sif] queued call %u lost endpoint %08x", req->call.rpc_number, req->call.server_data);
        reply_call(&req->call); free(req->data); free(req);
        return 0;
    }
    if (s->buf && req->data) memcpy(iop_ram_ptr(s->buf), req->data, req->data_size);
    in_flight[t->id] = req;
    c->r[4] = req->call.rpc_number;
    c->r[5] = s->buf;
    c->r[6] = req->call.send_size;
    c->r[31] = ret;
    c->pc = s->func;
    c->npc = c->pc + 4;
    return 1;
}

/* the server's function returned (v0 points at its answer): the answer goes to the EE, the call ends */
static void finish_request(IopCpu *c, IopThread *t) {
    Request *req = in_flight[t->id];
    in_flight[t->id] = NULL;
    if (!req) return;
    const Call call = req->call;
    const u32 result = c->r[2];
    if (call.recv && result && call.recv_size) {
        u32 n = (call.recv_size + 3u) & ~3u;
        if (iop_phys(result) + n > IOP_RAM_SIZE) n = IOP_RAM_SIZE - iop_phys(result);
        sif_ee_write(call.recv, iop_ram_ptr(result), n);
    }
    if (g_iop_trace) LOG("[iop-sif] reply fn %u: %s", call.rpc_number, result ? "data" : "no data");
    free(req->data);
    free(req);
    reply_call(&call);
}

static void rpc_loop(IopCpu *c) {
    IopThread *t = iop_current();
    if (!t) return;
    Queue *q = queue_of(t->rpc_queue, 0);
    if (!q || !q->head) {
        c->pc = loop_stub;
        c->npc = c->pc + 4;
        iop_block(c, W_RPC, (int)t->rpc_queue);
        return;
    }
    Request *req = q->head;
    q->head = req->next;
    if (!q->head) q->tail = NULL;
    if (!start_request(c, t, req, finish_stub)) { c->pc = loop_stub; c->npc = c->pc + 4; }
}
static void rpc_finish(IopCpu *c) {
    IopThread *t = iop_current();
    if (!t) return;
    finish_request(c, t);
    c->pc = loop_stub;
    c->npc = c->pc + 4;
}
static void exec_finish(IopCpu *c) {
    IopThread *t = iop_current();
    if (!t) return;
    finish_request(c, t);
    c->r[2] = 0;
    c->pc = exec_return[t->id];
    c->npc = c->pc + 4;
}

/* ------------------------------------------------------------------------------- IOP clients */
static u32 begin_packet(u32 client) {
    for (u32 n = 0; n < RPC_PACKETS; ++n) {
        const u32 slot = (next_packet + n) % RPC_PACKETS;
        if (packet_busy[slot]) continue;
        packet_busy[slot] = 1;
        next_packet = (slot + 1) % RPC_PACKETS;
        const u32 address = rpc_packets + slot * RPC_PACKET_SIZE;
        memset(iop_ram_ptr(address), 0, RPC_PACKET_SIZE);
        const u32 record = (slot << 16) | 5u, rpc = rpc_id_next++;
        iop_write32(address + 16u, record);
        iop_write32(address + 24u, rpc);
        iop_write32(client + 0u, address);
        iop_write32(client + 4u, rpc);
        return address;
    }
    LOG("[iop-sif] no free IOP request packet");
    return 0;
}
static void release_packet_of(u32 client) {
    const u32 packet = iop_phys(iop_read32(client));
    if (packet < rpc_packets || packet >= rpc_packets + RPC_PACKETS * RPC_PACKET_SIZE) return;
    packet_busy[(packet - rpc_packets) / RPC_PACKET_SIZE] = 0;
}
static void route_end(void) { if (!routed_end) { routed_end = 1; sif_route_cmd(0x80000008u); } }
static void client_wait(IopCpu *c, u32 client) {
    if (!iop_current()) return;
    for (int i = 0; i < 32; i++) if (!clients[i].client) { clients[i] = (IopClient){ client, iop_current()->id }; break; }
    iop_block(c, W_RPC, 0);
}

/* EE -> IOP 0x80000008: the end of an IOP client's bind or call */
static void ee_end(const u8 *pkt) {
    u32 w[12]; memcpy(w, pkt, 48);
    const u32 client = w[7], cmd = w[8];
    release_packet_of(client);
    if (g_iop_trace) LOG("[iop-sif] EE end of IOP %s (client %08x): server %08x buff %08x", cmd == 0x80000009u ? "bind" : "call", client, w[9], w[10]);
    if (cmd == 0x80000009u) {
        if (!w[9]) LOG("[iop-sif] IOP bind (client %08x) answered with server 0: the EE server isn't there yet", client);
        iop_write32(client + 36, w[9]);
        iop_write32(client + 20, w[10]);
        iop_write32(client + 24, w[11]);
    } else if (cmd == 0x8000000Au) {
        const u32 end = iop_read32(client + 28);
        if (end) iop_call_guest(end, iop_read32(client + 32), 0, 0, 0);
    }
    iop_write32(client + 0, 0);
    for (int i = 0; i < 32; i++) if (clients[i].client == client) {
        IopThread *t = iop_thread(clients[i].thread);
        if (t && clients[i].thread) iop_wake(t, 0);
        iop_reschedule();
        clients[i].client = 0;
        break;
    }
}

/* ------------------------------------------------------------------------------- EE -> IOP */
void iop_sif_ee_command(const u8 *pkt, u32 size) {
    u32 cid; memcpy(&cid, pkt + 8, 4);
    switch (cid) {
    case 0x80000008u: ee_end(pkt); return;
    case 0x80000009u: ee_bind(pkt); return;
    case 0x8000000Au: ee_call(pkt); return;
    case 0x80000001u:
        /* SET_SREG from the EE: {header, index, value} (ps2sdk SifCmdSRegData; sif.c sends the EE's the same way).
           Ours (2026-11-18): IOPMAIN (F&F) spins in its start routine on sceSifGetSreg(31) until the EE sets it
           [verified: irx.asm 0x10db8]. */
        if (size >= 24) { u32 idx, v; memcpy(&idx, pkt + 16, 4); memcpy(&v, pkt + 20, 4); sreg[idx & 31u] = v; if (g_iop_trace) LOG("[iop-sif] EE sets sreg %u = %#x", idx & 31u, v); }
        return;
    default: break;
    }
    for (int i = 0; i < n_handlers; i++) if (handlers[i].cid == cid) {
        memcpy(iop_ram_ptr(CMD_BUFFER), pkt, size < 0x400u ? size : 0x400u);
        iop_call_guest(handlers[i].handler, CMD_BUFFER, handlers[i].data, 0, 0);
        return;
    }
    LOG("[iop-sif] command %08x has no handler on the IOP: dropped", cid);
}

/* ------------------------------------------------------------------------------- sifman */
static void sif_dma(IopCpu *c, u32 callback, u32 data) {
    const u32 list = iop_arg(c, 0), count = iop_arg(c, 1);
    for (u32 i = 0; i < count; ++i) {
        const u32 src = iop_read32(list + i * 16), dst = iop_read32(list + i * 16 + 4), size = iop_read32(list + i * 16 + 8);
        const u32 attr = iop_read32(list + i * 16 + 12);
        u32 n = size;
        if (iop_phys(src) + n > IOP_RAM_SIZE) n = IOP_RAM_SIZE - iop_phys(src);
        if (g_iop_trace) LOG("[iop-sif] iop dma %08x -> ee %08x size %#x attr %#x", src, dst, size, attr);
        sif_ee_write(dst, iop_ram_ptr(src), n);
        if (attr & 4u) { static int said; if (!said++) LOG("[iop-sif] an IOP sceSifSetDma asks for the EE's SIF0 interrupt (not raised yet)"); }
    }
    c->r[2] = iop_dma_id++;
    if (callback) iop_schedule(iop_now() + 32, (IopJob){ IOP_JOB_SIF_DMA_CALLBACK, callback, data, 0, 0 });
}
static void sif_dma_callback(const IopJob *j) { iop_call_guest(j->a, j->b, 0, 0, 0); }
static void ret0(IopCpu *c) { c->r[2] = 0; }
static void ret1(IopCpu *c) { c->r[2] = 1; }
static void retm1(IopCpu *c) { c->r[2] = (u32)-1; }
static void sceSifSetDma(IopCpu *c) { sif_dma(c, 0, 0); }
static void sceSifSetDmaIntr(IopCpu *c) { sif_dma(c, iop_arg(c, 2), iop_arg(c, 3)); }
static void sceSifGetSMFlag(IopCpu *c) { c->r[2] = smflag; }
static void sceSifSetSMFlag(IopCpu *c) { smflag |= iop_arg(c, 0); c->r[2] = 0; }

/* ------------------------------------------------------------------------------- sifcmd */
static void sceSifGetSreg(IopCpu *c) { c->r[2] = sreg[iop_arg(c, 0) & 31u]; }
static void sceSifSetSreg(IopCpu *c) { sreg[iop_arg(c, 0) & 31u] = iop_arg(c, 1); c->r[2] = 0; }
static void sceSifAddCmdHandler(IopCpu *c) {
    const u32 cid = iop_arg(c, 0);
    int i = 0;
    while (i < n_handlers && handlers[i].cid != cid) i++;
    if (i == n_handlers && n_handlers < 64) n_handlers++;
    if (i < 64) handlers[i] = (CmdHandler){ cid, iop_arg(c, 1), iop_arg(c, 2) };
    sif_route_cmd(cid);
    c->r[2] = 0;
}
static void sceSifRemoveCmdHandler(IopCpu *c) {
    for (int i = 0; i < n_handlers; i++) if (handlers[i].cid == iop_arg(c, 0)) handlers[i--] = handlers[--n_handlers];
    c->r[2] = 0;
}
static void sceSifSendCmd(IopCpu *c) {
    const u32 cid = iop_arg(c, 0), packet = iop_arg(c, 1), psize = iop_arg(c, 2);
    const u32 src = iop_arg(c, 3), dst = iop_arg(c, 4), extra = iop_arg(c, 5);
    if (psize < 16 || psize > 128) { LOG("[iop-sif] sceSifSendCmd packet of %u bytes refused", psize); c->r[2] = 0; return; }
    if (extra) sif_ee_write(dst, iop_ram_ptr(src), extra);
    u8 bytes[128];
    memcpy(bytes, iop_ram_ptr(packet), psize);
    const u32 words[2] = { (psize & 0xFFu) | (extra << 8), dst };
    memcpy(bytes, words, 8);
    memcpy(bytes + 8, &cid, 4);
    send(bytes, psize);
    c->r[2] = 1;
}
static void sceSifSendCmdIntr(IopCpu *c) {
    const u32 callback = iop_arg(c, 6), data = iop_arg(c, 7);
    sceSifSendCmd(c);
    if (c->r[2] && callback) iop_schedule(iop_now() + 32, (IopJob){ IOP_JOB_SIF_DMA_CALLBACK, callback, data, 0, 0 });
}
static void sceSifBindRpc(IopCpu *c) {
    const u32 client = iop_arg(c, 0), server = iop_arg(c, 1), mode = iop_arg(c, 2);
    route_end();
    const u32 packet_addr = begin_packet(client);
    if (!packet_addr) { c->r[2] = (u32)-1; return; }
    iop_write32(client + 36, 0);
    iop_write32(client + 8, 0xFFFFFFFFu);
    const u32 pkt[9] = { 0x24u, 0, 0x80000009u, 0, iop_read32(packet_addr + 16), packet_addr, iop_read32(client + 4), client, server };
    if (g_iop_trace) LOG("[iop-sif] IOP client %08x binds to EE server %08x", client, server);
    send(pkt, sizeof pkt);
    c->r[2] = 0;
    if (!(mode & 1u)) client_wait(c, client);
}
static void sceSifCallRpc(IopCpu *c) {
    const u32 client = iop_arg(c, 0), fn = iop_arg(c, 1), mode = iop_arg(c, 2);
    const u32 send_ptr = iop_arg(c, 3), send_size = iop_arg(c, 4), recv = iop_arg(c, 5), recv_size = iop_arg(c, 6);
    const u32 end_function = iop_arg(c, 7);
    route_end();
    iop_write32(client + 28, end_function);
    iop_write32(client + 32, iop_arg(c, 8));
    const int nowait = (mode & 1u) != 0;
    if (nowait) iop_write32(client + 8, 0xFFFFFFFFu);
    const u32 rmode = nowait ? (u32)(end_function != 0) : 1u;
    const u32 destination = iop_read32(client + 20);
    if (send_size) {
        if (!destination) { LOG("[iop-sif] IOP call fn %u: client %08x has no EE buffer", fn, client); c->r[2] = (u32)-1; return; }
        sif_ee_write(destination, iop_ram_ptr(send_ptr), send_size);
    }
    const u32 packet_addr = begin_packet(client);
    if (!packet_addr) { c->r[2] = (u32)-1; return; }
    if (g_iop_trace) LOG("[iop-sif] IOP client %08x calls EE server %08x fn %u: %u bytes to EE %08x, recv %08x (%u), mode %u", client, iop_read32(client + 36), fn, send_size, destination, recv, recv_size, mode);
    const u32 pkt[14] = { 0x38u | (send_size << 8), destination, 0x8000000Au, 0, iop_read32(packet_addr + 16), packet_addr,
                          iop_read32(client + 4), client, fn, send_size, recv, recv_size, rmode, iop_read32(client + 36) };
    send(pkt, sizeof pkt);
    c->r[2] = 0;
    if (!nowait) client_wait(c, client);
}
static void sceSifCheckStatRpc(IopCpu *c) {
    const u32 client = iop_arg(c, 0), packet = iop_read32(client);
    if (!packet || iop_phys(packet) > IOP_RAM_SIZE - RPC_PACKET_SIZE) { c->r[2] = 0; return; }
    c->r[2] = iop_read32(client + 4u) == iop_read32(packet + 24u) && (iop_read32(packet + 16u) & 1u) ? 1u : 0u;
}
static void sceSifRegisterRpc(IopCpu *c) {
    const u32 sd = iop_arg(c, 0), sid = iop_arg(c, 1);
    Server *s = server_by_sd(sd);
    for (int i = 0; !s && i < MAX_SERVERS; i++) if (!servers[i].used) s = &servers[i];
    if (!s) { LOG("[iop-sif] too many RPC servers"); c->r[2] = 0; return; }
    *s = (Server){ 1, sd, sid, iop_arg(c, 2), iop_arg(c, 3), iop_arg(c, 4), iop_arg(c, 5), iop_arg(c, 6) };
    /* ps2sdk's SifRpcServerData_t (68 bytes): sid +0, func +4, buf +8, cfunc +16, cbuf +20, link +56, next +60, base +64 */
    iop_write32(sd + 56, 0); iop_write32(sd + 60, 0);
    iop_write32(sd + 0, sid); iop_write32(sd + 4, s->func); iop_write32(sd + 8, s->buf);
    iop_write32(sd + 16, s->cfunc); iop_write32(sd + 20, s->cbuf); iop_write32(sd + 64, s->queue);
    u32 tail = iop_read32(s->queue + 8);
    if (!tail) iop_write32(s->queue + 8, sd);
    else for (u32 n = 0; n < 256 && tail != sd; ++n) {
        const u32 next = iop_read32(tail + 56);
        if (!next) { iop_write32(tail + 56, sd); break; }
        tail = next;
    }
    LOG("[iop-sif] RPC server %08x registered (struct %08x, func %08x, buffer %08x)", sid, sd, s->func, s->buf);
    int known = 0;
    for (int i = 0; i < n_routed_sids; i++) if (routed_sids[i] == sid) known = 1;
    if (!known && n_routed_sids < MAX_SERVERS) routed_sids[n_routed_sids++] = sid;
    sif_route_rpc(sid);
    for (int i = 0; i < 16; i++) if (pending_binds[i].used && pending_binds[i].sid == sid) {
        u32 r[12]; memcpy(r, pending_binds[i].pkt, 48);
        r[9] = s->sd; r[10] = s->buf; r[11] = s->cbuf;
        send(r, 48);
        pending_binds[i].used = 0;
    }
    c->r[2] = 0;
}
static void sceSifSetRpcQueue(IopCpu *c) {
    const u32 qd = iop_arg(c, 0), thread_id = iop_arg(c, 1);
    for (u32 i = 0; i < 24; i += 4) iop_write32(qd + i, i ? 0 : thread_id);
    Queue *q = queue_of(qd, 1);
    if (q) q->thread = (int)thread_id;
    c->r[2] = 0;
}
static void sceSifGetNextRequest(IopCpu *c) {
    Queue *q = queue_of(iop_arg(c, 0), 0);
    if (!q || !q->head) { c->r[2] = 0; return; }
    Request *req = q->head;
    q->head = req->next;
    if (!q->head) q->tail = NULL;
    const u32 handle = 0x00100000u + 0x40u * (++next_handle & 0xFFFF);
    for (int i = 0; i < 16; i++) if (!taken[i].req) { taken[i] = (Taken){ handle, req }; break; }
    c->r[2] = handle;
}
static void sceSifExecRequest(IopCpu *c) {
    IopThread *t = iop_current();
    Request *req = NULL;
    for (int i = 0; i < 16; i++) if (taken[i].req && taken[i].handle == iop_arg(c, 0)) { req = taken[i].req; taken[i].req = NULL; }
    if (!t || !req) { c->r[2] = 0; return; }
    exec_return[t->id] = c->r[31];
    c->r[2] = 0;
    start_request(c, t, req, exec_stub);
}
static void sceSifRpcLoop(IopCpu *c) {
    IopThread *t = iop_current();
    if (t) t->rpc_queue = iop_arg(c, 0);
    rpc_loop(c);
}
static void sceSifGetOtherData(IopCpu *c) {
    const u32 src = iop_arg(c, 1), dst = iop_arg(c, 2), size = iop_arg(c, 3);
    const u8 *p = guest_ptr(src);
    if (p && iop_phys(dst) + size <= IOP_RAM_SIZE) memcpy(iop_ram_ptr(dst), p, size);
    else LOG("[iop-sif] sceSifGetOtherData %08x -> %08x (%u) out of range", src, dst, size);
    c->r[2] = 0;
}
static void sceSifRemoveRpc(IopCpu *c) { Server *s = server_by_sd(iop_arg(c, 0)); if (s) s->used = 0; c->r[2] = 0; }
static void sceSifRemoveRpcQueue(IopCpu *c) { Queue *q = queue_of(iop_arg(c, 0), 0); if (q) q->qd = 0, q->thread = 0; c->r[2] = 0; }

void iop_sif_reset(void) {
    for (int i = 0; i < MAX_QUEUES; i++) {
        for (Request *r = queues[i].head; r;) { Request *n = r->next; free(r->data); free(r); r = n; }
    }
    memset(servers, 0, sizeof servers);
    memset(queues, 0, sizeof queues);
    memset(pending_binds, 0, sizeof pending_binds);
    memset(taken, 0, sizeof taken);
    memset(clients, 0, sizeof clients);
    memset(packet_busy, 0, sizeof packet_busy);
    memset(in_flight, 0, sizeof in_flight);
    memset(sreg, 0, sizeof sreg);
    n_handlers = 0;
    smflag = 0x70000u;
}

void iop_install_sif(void) {
    iop_sif_reset();
    iop_register_job(IOP_JOB_SIF_DMA_CALLBACK, sif_dma_callback);
    loop_stub = iop_hle_stub(rpc_loop);
    finish_stub = iop_hle_stub(rpc_finish);
    exec_stub = iop_hle_stub(exec_finish);
    rpc_packets = iop_kernel_alloc(RPC_PACKETS * RPC_PACKET_SIZE);
    next_packet = 0;

    iop_register_hle_library("sifman", 0x0101);
    iop_register_hle("sifman", 4, "sceSifDma2Init", ret0);
    iop_register_hle("sifman", 5, "sceSifInit", ret0);
    iop_register_hle("sifman", 6, "sceSifSetDChain", ret0);
    iop_register_hle("sifman", 7, "sceSifSetDma", sceSifSetDma);
    iop_register_hle("sifman", 8, "sceSifDmaStat", retm1);
    iop_register_hle("sifman", 23, "sceSifGetSMFlag", sceSifGetSMFlag);
    iop_register_hle("sifman", 24, "sceSifSetSMFlag", sceSifSetSMFlag);
    iop_register_hle("sifman", 29, "sceSifCheckInit", ret1);
    iop_register_hle("sifman", 32, "sceSifSetDmaIntr", sceSifSetDmaIntr);

    iop_register_hle_library("sifcmd", 0x0101);
    iop_register_hle("sifcmd", 4, "sceSifInitCmd", ret0);
    iop_register_hle("sifcmd", 6, "sceSifGetSreg", sceSifGetSreg);
    iop_register_hle("sifcmd", 7, "sceSifSetSreg", sceSifSetSreg);
    iop_register_hle("sifcmd", 8, "sceSifSetCmdBuffer", ret0);
    iop_register_hle("sifcmd", 10, "sceSifAddCmdHandler", sceSifAddCmdHandler);
    iop_register_hle("sifcmd", 11, "sceSifRemoveCmdHandler", sceSifRemoveCmdHandler);
    iop_register_hle("sifcmd", 12, "sceSifSendCmd", sceSifSendCmd);
    iop_register_hle("sifcmd", 13, "isceSifSendCmd", sceSifSendCmd);
    iop_register_hle("sifcmd", 14, "sceSifInitRpc", ret0);
    iop_register_hle("sifcmd", 15, "sceSifBindRpc", sceSifBindRpc);
    iop_register_hle("sifcmd", 16, "sceSifCallRpc", sceSifCallRpc);
    iop_register_hle("sifcmd", 17, "sceSifRegisterRpc", sceSifRegisterRpc);
    iop_register_hle("sifcmd", 18, "sceSifCheckStatRpc", sceSifCheckStatRpc);
    iop_register_hle("sifcmd", 19, "sceSifSetRpcQueue", sceSifSetRpcQueue);
    iop_register_hle("sifcmd", 20, "sceSifGetNextRequest", sceSifGetNextRequest);
    iop_register_hle("sifcmd", 21, "sceSifExecRequest", sceSifExecRequest);
    iop_register_hle("sifcmd", 22, "sceSifRpcLoop", sceSifRpcLoop);
    iop_register_hle("sifcmd", 23, "sceSifGetOtherData", sceSifGetOtherData);
    iop_register_hle("sifcmd", 24, "sceSifRemoveRpc", sceSifRemoveRpc);
    iop_register_hle("sifcmd", 25, "sceSifRemoveRpcQueue", sceSifRemoveRpcQueue);
    iop_register_hle("sifcmd", 28, "sceSifSendCmdIntr", sceSifSendCmdIntr);
    iop_register_hle("sifcmd", 29, "isceSifSendCmdIntr", sceSifSendCmdIntr);
}
