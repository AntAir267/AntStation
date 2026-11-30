/* ACIO framing and the node bus behind a P2IO SCI port (python2/DESIGN.md "The P2IO device model"). Ours
   (Unlicense); the protocol as described there [verified: fork devices/acio.cpp, read 2026-11-30, for behaviour
   only; the game's own traffic is the final check]. */
#include <string.h>
#include "kernel.h"
#include "p2.h"

u32 acio_escape(const u8 *in, u32 n, u8 *out) {
    u32 o = 0;
    for (u32 i = 0; i < n; i++) {
        if (in[i] == 0xAA || in[i] == 0xFF) { out[o++] = 0xFF; out[o++] = (u8)~in[i]; }
        else out[o++] = in[i];
    }
    return o;
}

u32 acio_unescape(const u8 *in, u32 n, u8 *out, int *pending_ff) {
    u32 o = 0;
    int inv = pending_ff ? *pending_ff : 0;
    for (u32 i = 0; i < n; i++) {
        if (in[i] == 0xFF && !inv) { inv = 1; continue; }
        out[o++] = inv ? (u8)~in[i] : in[i];
        inv = 0;
    }
    if (pending_ff) *pending_ff = inv;
    return o;
}

u8 acio_sum(const u8 *p, u32 n) { u8 s = 0; for (u32 i = 0; i < n; i++) s = (u8)(s + p[i]); return s; }

void acio_bus_reset(AcioBus *b) { b->open = 0; b->qn = 0; b->inn = 0; }   /* the nodes stay */
void acio_bus_add(AcioBus *b, int node, AcioNodeFn fn, void *ctx) {
    if (node < 1 || node > 7) return;
    if (!b->node[node]) b->n_nodes++;
    b->node[node] = fn; b->ctx[node] = ctx;
}

static void queue(AcioBus *b, const u8 *p, u32 n) {
    if (b->qn + n > sizeof b->q) { LOG("acio: reply queue full, %u bytes dropped", n); return; }
    memcpy(b->q + b->qn, p, n); b->qn += n;
}

/* one SCI_WRITE: the bytes are one escaped packet (or sync bytes) [verified: fork, a write is one packet] */
void acio_bus_write(AcioBus *b, const u8 *escaped, u32 n) {
    if (!b->open || !n) return;
    u8 p[1024];
    if (n > sizeof p) n = sizeof p;
    const u32 len = acio_unescape(escaped, n, p, NULL);
    u32 sync = 0;
    while (sync < len && p[sync] == 0xAA) sync++;
    if (sync == len) { queue(b, p, len); return; }     /* sync bytes come back as they were */
    if (len < 7 || p[0] != 0xAA || len < 6u + p[5] + 1u) { LOG("acio: short or bad packet (%u bytes)", len); return; }
    const u32 plen = p[5];
    if (acio_sum(p + 1, 5 + plen) != p[6 + plen]) { LOG("acio: checksum %02x, packet says %02x", acio_sum(p + 1, 5 + plen), p[6 + plen]); return; }
    const u8 node = p[1];
    const u16 code = (u16)(p[2] << 8 | p[3]);
    u8 r[300];
    int rl = -1;
    if (node == 0 && code == 0x0001) { r[0] = (u8)b->n_nodes; rl = 1; }   /* the node count */
    else if (node < 8 && b->node[node]) rl = b->node[node](b->ctx[node], code, p + 6, plen, r);
    else LOG("acio: no node %u (code %04x)", node, code);
    if (rl < 0) return;
    u8 f[310], e[620];
    f[0] = (u8)(node | 0x80); f[1] = p[2]; f[2] = p[3]; f[3] = p[4]; f[4] = (u8)rl;
    memcpy(f + 5, r, (size_t)rl);
    f[5 + rl] = acio_sum(f, 5 + (u32)rl);
    e[0] = 0xAA;
    const u32 en = acio_escape(f, 6 + (u32)rl, e + 1);
    queue(b, e, en + 1);
}

u32 acio_bus_read(AcioBus *b, u8 *out, u32 max) {
    const u32 n = b->qn < max ? b->qn : max;
    memcpy(out, b->q, n);
    memmove(b->q, b->q + n, b->qn - n);
    b->qn -= n;
    return n;
}
