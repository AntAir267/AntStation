/* GIF: GIF tags (NLOOP, EOP, PRE/PRIM, FLG, NREG, REGS) and their data, PACKED (0), REGLIST (1)
   and IMAGE (2, and 3 which acts as IMAGE), handed to the GS registers (gs.c) and to the current
   host -> local transfer (gs_mem.c). PATH1 reads a kicked packet out of VU1 memory; PATH2 and PATH3
   are streams whose packets may span calls. Every call runs to its end before the next one starts,
   except PATH3 while VIF1's MSKPATH3 masks it: its data waits in a queue from the next packet start
   (after an EOP) until the mask clears, so texture uploads land between the draws that use them.

   Adapted from ps2-native-recomp (runtime/src/gs/gif.cpp: Path, walk, GsSink::tag), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp). Its queue, PATH3 masking/holding, depth
   round trips, statistics and save states are left out. */
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "gif.h"
#include "gs.h"
#include "gs_rec.h"

typedef struct GifPath {
    int active, eop;
    u32 nloop, loop, nreg, reg, flg;
    u64 regs;
} GifPath;

static GifPath paths[4];
static int path3_masked;

/* PATH3 data the GIF hasn't taken yet (MSKPATH3), in qwords; at_boundary: the last packet ended */
static struct { u8 *buf; u32 len, cap, head; int at_boundary, started; } q3 = { .at_boundary = 1 };

/* A GIF tag. Q goes back to 1.0 at every tag; PRE writes PRIM (PACKED mode only, GS manual). */
static void gif_tag(GifPath *p, const u8 *qw) {
    u64 d[2];
    memcpy(d, qw, 16);
    p->nloop = (u32)d[0] & 0x7fffu;
    p->eop = (d[0] >> 15) & 1u;
    p->flg = (u32)(d[0] >> 58) & 3u;
    p->nreg = (u32)(d[0] >> 60) & 0xfu;
    if (!p->nreg) p->nreg = 16;
    p->regs = d[1];
    p->loop = p->reg = 0;
    g_gs.q = 1.0f;
    if (((d[0] >> 46) & 1u) && p->flg == 0) gs_write_reg(0x00, (d[0] >> 47) & 0x7ffu);
    p->active = p->nloop != 0;
}

/* Data of the tag under way: takes up to `avail` qwords, returns how many it used. */
static u32 gif_data(GifPath *p, const u8 *data, u32 avail) {
    u32 i = 0;
    switch (p->flg) {
    case 0:                                             /* PACKED: one register per qword */
        while (i < avail && p->active) {
            gs_write_packed((u32)(p->regs >> (p->reg * 4)) & 0xfu, data + (size_t)i * 16);
            i++;
            if (++p->reg >= p->nreg) { p->reg = 0; if (++p->loop >= p->nloop) p->active = 0; }
        }
        break;
    case 1:                                             /* REGLIST: two 64-bit registers per qword; an odd total pads the last */
        while (i < avail && p->active) {
            for (int half = 0; half < 2 && p->active; half++) {
                u64 v;
                memcpy(&v, data + (size_t)i * 16 + half * 8, 8);
                u32 desc = (u32)(p->regs >> (p->reg * 4)) & 0xfu;
                if (desc != 0xe && desc != 0xf) gs_write_reg(desc, v);   /* A+D and NOP write nothing here */
                if (++p->reg >= p->nreg) { p->reg = 0; if (++p->loop >= p->nloop) p->active = 0; }
            }
            i++;
        }
        break;
    default: {                                          /* IMAGE: NLOOP qwords of transfer data */
        u32 n = p->nloop - p->loop;
        if (n > avail) n = avail;
        gs_xfer_write(data, n * 16);
        p->loop += n;
        if (p->loop >= p->nloop) p->active = 0;
        i = n;
        break;
    }
    }
    return i;
}

static void gif_stream(GifPath *p, const u8 *data, u32 qwc) {
    u32 i = 0;
    while (i < qwc) {
        if (!p->active) { gif_tag(p, data + (size_t)i * 16); i++; continue; }
        i += gif_data(p, data + (size_t)i * 16, qwc - i);
    }
}

u64 g_gif_stats[4];                      /* PS2_GS_STATS: [1] XGKICKs, [2]/[3] qwords on PATH2/PATH3 */

extern int giflog_on(void);
static void path3_flow(void);

/* returns the qwords the packet took, for the recorder (gs_rec.c) */
static u32 path1(const u8 *vu1_mem, u32 qw_addr) {
    g_gif_stats[1]++;
    if (giflog_on()) LOG("giflog PATH1 kick at %#x", qw_addr & 0x3ffu);
    path3_flow();
    GifPath *p = &paths[1];
    memset(p, 0, sizeof *p);                            /* a kick starts with a tag: the last kick's packet ended */
    u32 addr = qw_addr & 0x3ffu, seen = 0;
    while (seen < 1024) {
        if (!p->active) {
            gif_tag(p, vu1_mem + (size_t)addr * 16);
            addr = (addr + 1) & 0x3ffu;
            seen++;
        } else {
            u32 used = gif_data(p, vu1_mem + (size_t)addr * 16, 1024 - addr);   /* up to the wrap */
            addr = (addr + used) & 0x3ffu;
            seen += used;
        }
        if (!p->active && p->eop) return seen;
    }
    /* No end within one pass over VU1 memory: not a packet (vertex data read as a tag). Cut it so
       the next kick starts afresh (as the original's end_runaway_kick does). */
    static int told;
    if (!told++) LOG("gif: XGKICK at qword %#x did not end within VU1 memory; cut", qw_addr & 0x3ffu);
    p->active = 0;
    return 1024;
}
void gif_path1(const u8 *vu1_mem, u32 qw_addr) {
    if (GS_REC_ON) { gs_rec_path1(vu1_mem, qw_addr, path1); return; }
    path1(vu1_mem, qw_addr);
}

static void path2(const u8 *qw, u32 qwc) { g_gif_stats[2] += qwc; if (giflog_on()) LOG("giflog PATH2 %u qwords", qwc); path3_flow(); gif_stream(&paths[2], qw, qwc); }
void gif_path2(const u8 *qw, u32 qwc) {
    if (GS_REC_ON) { gs_rec_data(GSR_PATH2, qw, qwc, path2); return; }
    path2(qw, qwc);
}
/* PATH3 under VIF1's MSKPATH3, as ps2-native-recomp's gif.cpp models it (MIT, see the header):
   while the mask is up the GIF leaves channel 2's data waiting, and a mask raised while a packet is
   under way stops PATH3 at the packet's end (EOP). Games stream textures through a few slots of GS
   memory: the VIF1 list drops the mask and raises it again right away, which lets exactly one packet
   through; the rest goes ahead of the next GIF traffic, or when VIF1 goes idle with the mask down.
   Channel 2 finishes at once here, so its data waits in q3 until then. */
static int q3_flowing;
static void path3_pump(int only_one) {
    GifPath *p = &paths[3];
    while (q3.head < q3.len) {
        if (!p->active) {
            if (path3_masked && q3.at_boundary) break;
            if (only_one && q3.at_boundary && q3.started) break;
            gif_tag(p, q3.buf + (size_t)q3.head * 16);
            if (giflog_on()) LOG("giflog PATH3 packet from the queue (nloop %u flg %u eop %d)", p->nloop, p->flg, p->eop);
            q3.head++;
            q3.started = 1;
            q3.at_boundary = !p->active && p->eop;
            continue;
        }
        q3.head += gif_data(p, q3.buf + (size_t)q3.head * 16, q3.len - q3.head);
        if (!p->active && p->eop) q3.at_boundary = 1;
    }
    q3.started = 0;
    if (q3.head == q3.len) q3.head = q3.len = 0;
}

/* Before other GIF traffic: what the mask let flow goes first. */
static void path3_flow(void) {
    if (q3_flowing && !path3_masked) { q3_flowing = 0; path3_pump(0); }
}

static void path3(const u8 *qw, u32 qwc) {
    g_gif_stats[3] += qwc;
    path3_flow();
    if (!path3_masked && q3.head == q3.len) {           /* nothing waiting: straight through, as before */
        q3.head = q3.len = 0;
        GifPath *p = &paths[3];
        u32 i = 0;
        while (i < qwc) {
            if (!p->active) { gif_tag(p, qw + (size_t)i * 16); i++; q3.at_boundary = !p->active && p->eop; continue; }
            i += gif_data(p, qw + (size_t)i * 16, qwc - i);
            if (!p->active && p->eop) q3.at_boundary = 1;
        }
        return;
    }
    if (q3.len + qwc > q3.cap) {
        if (q3.head) { memmove(q3.buf, q3.buf + (size_t)q3.head * 16, (size_t)(q3.len - q3.head) * 16); q3.len -= q3.head; q3.head = 0; }
        if (q3.len + qwc > q3.cap) {
            u32 cap = q3.cap ? q3.cap : 4096;
            while (cap < q3.len + qwc) cap *= 2;
            u8 *nb = realloc(q3.buf, (size_t)cap * 16);
            if (!nb) fatal("gif: no memory for the PATH3 queue (%u qwords)", cap);
            q3.buf = nb; q3.cap = cap;
        }
    }
    memcpy(q3.buf + (size_t)q3.len * 16, qw, (size_t)qwc * 16);
    q3.len += qwc;
    path3_pump(0);                                      /* the part of a packet under way still goes */
}
void gif_write_path3(const u8 *qw, u32 qwc) {
    if (GS_REC_ON) { gs_rec_data(GSR_PATH3, qw, qwc, path3); return; }
    path3(qw, qwc);
}

static u32 mask_path3(u32 on, u64 v) {
    (void)v;
    if (giflog_on()) LOG("giflog MSKPATH3 %u (%u qwords queued)", on, q3.len - q3.head);
    int was = path3_masked;
    path3_masked = (int)on;
    if (was && !on && q3.head < q3.len) {               /* the packet that starts now gets through */
        path3_pump(1);
        q3_flowing = q3.head < q3.len;
    }
    return 0;
}
void gif_mask_path3(int on) {
    if (GS_REC_ON) { gs_rec_call(GSR_MASK3, (u32)on, 0, mask_path3); return; }
    mask_path3((u32)on, 0);
}

/* VIF1 went idle (its DMA ended): with the mask down, everything held goes. */
static u32 vif1_idle(u32 a, u64 v) {
    (void)a; (void)v;
    q3_flowing = 0;
    if (!path3_masked) path3_pump(0);
    return 0;
}
void gif_vif1_idle(void) {
    if (GS_REC_ON) { gs_rec_call(GSR_VIF1_IDLE, 0, 0, vif1_idle); return; }
    vif1_idle(0, 0);
}

/* GIF_STAT (0x10003020): M3P while masked, and the FIFO full (FQC 16) since channel 2's data is
   held: games wait for FQC before they touch the GS (the reference's read()). */
u32 gif_stat(void) { return path3_masked ? (2u | (16u << 24)) : 0u; }

int gif_path3_waiting(void) { return q3.head < q3.len; }   /* qwords queued behind MSKPATH3 */
u32 gif_read_local(u8 *dst, u32 qwc) {
    if (GS_REC_ON) return gs_rec_read(dst, qwc, gs_xfer_read);
    return gs_xfer_read(dst, qwc);
}

void gif_reset(void) {
    memset(paths, 0, sizeof paths);
    path3_masked = 0;
    q3.head = q3.len = 0; q3.at_boundary = 1; q3_flowing = 0;
}

/* Recorder and replayer (gs_rec.c): everything above that outlives a call, in a fixed order */
void gif_state(GsIo io) {
    for (int i = 0; i < 4; i++) {
        GifPath *p = &paths[i];
        io(&p->active, 4); io(&p->eop, 4); io(&p->nloop, 4); io(&p->loop, 4);
        io(&p->nreg, 4); io(&p->reg, 4); io(&p->flg, 4); io(&p->regs, 8);
    }
    io(&path3_masked, 4); io(&q3_flowing, 4); io(&q3.at_boundary, 4); io(&q3.started, 4);
    u32 waiting = q3.len - q3.head;
    if (q3.head) { memmove(q3.buf, q3.buf + (size_t)q3.head * 16, (size_t)waiting * 16); q3.head = 0; q3.len = waiting; }
    io(&waiting, 4);
    if (waiting > q3.cap) {                             /* only when loading */
        u8 *nb = realloc(q3.buf, (size_t)waiting * 16);
        if (!nb) fatal("gif: no memory for the PATH3 queue (%u qwords)", waiting);
        q3.buf = nb; q3.cap = waiting;
    }
    q3.len = waiting;
    if (waiting) io(q3.buf, (size_t)waiting * 16);
}
