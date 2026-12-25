#include <stdlib.h>
/* GS registers: the drawing registers GIF packets write (both contexts, vertex queue and kicks,
   SIGNAL/FINISH/LABEL, transfers), the privileged registers at 0x12000000 (PMODE, SMODE, DISPFB,
   DISPLAY, BGCOLOR, CSR, IMR, SIGLBLID...), and the picture the display circuits show, built from
   local memory at every VBLANK and handed to video_present_rgba.

   Adapted from ps2-native-recomp (runtime/src/gs/gs.cpp: write, write_packed_generic, vertex,
   kick, signal, raise_finish, read/write_privileged, vblank, display, display_height,
   display_overlay), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; one thread, no GPU path, queue, trace or save states; FINISH is
   raised at once (still one event per write: a FINISH that comes while CSR.FINISH is set waits for
   the game to clear it); IMR lives in hw.c (GsPutIMR/GsGetIMR there and IMR writes here agree);
   both display circuits are merged by PMODE (ALP or circuit 1's alpha, SLBG, BGCOLOR). */
#include <string.h>
#include <time.h>
#include "kernel.h"
#include "video.h"
#include "movie.h"
#include "gs.h"
#include "gs_vk.h"
#include "gs_rec.h"

int g_gs_rec;                           /* gs_rec.h: 2 while recording */

/* ------------------------------------------------------------------- privileged registers */

static u64 pmode, smode1, smode2 = 3, srfsh, synch1, synch2, syncv;   /* SMODE2: INT, FFMD (see gs_set_crt) */
static u64 dispfb[2], display[2], extbuf, extdata, extwrite, bgcolor, busdir, siglblid;
u64 g_gs_flips, g_gs_dispfb_writes[2];  /* DISPFB1/2 changes (either), and writes to each */
/* Pictures the game showed since `from` (moved up to now), for PS2_PERF and PS2_GSVK_PROF: writes to the busier DISPFB. F&F writes both
   once a picture, TXR0 and Thrill Drive 3 only one. */
u64 gs_pictures(u64 from[2]) {
    const u64 a = g_gs_dispfb_writes[0] - from[0], b = g_gs_dispfb_writes[1] - from[1];
    from[0] = g_gs_dispfb_writes[0]; from[1] = g_gs_dispfb_writes[1];
    return a > b ? a : b;
}
#define CSR_RESET_VALUE 0x551b4000ull       /* ID 0x55, REV 0x1B, FIFO empty */
static u64 csr = CSR_RESET_VALUE;
static int odd_field;
static u32 finish_pending;                  /* FINISH events waiting for CSR.FINISH to be cleared */
static u64 primitives;

/* CSR event bit (SIGNAL 1, FINISH 2, HSINT 4, VSINT 8, EDWINT 16): set it, and interrupt (INTC
   cause 0) unless IMR masks it (IMR bit 8 + n masks CSR bit n). */
static void raise_event(u32 bit) {
    csr |= bit;
    if (!(hw_gs_imr() & (bit << 8))) k_irq_raise(0);
}

static u32 set_crt(u32 interlace, u64 ffmd) {
    smode2 = (smode2 & ~3ull) | (interlace & 1u) | ((ffmd & 1u) << 1);
    return 0;
}
void gs_set_crt(u32 interlace, u32 mode, u32 ffmd) {
    (void)mode;
    if (GS_REC_ON) { gs_rec_call(GSR_CRT, interlace, ffmd, set_crt); return; }
    set_crt(interlace, ffmd);
}

u64 gs_priv_read(u32 a) {
    switch (a & 0x1ff0u) {
    case 0x0000: return pmode;
    case 0x0010: return smode1;
    case 0x0020: return smode2;
    case 0x0030: return srfsh;
    case 0x0040: return synch1;
    case 0x0050: return synch2;
    case 0x0060: return syncv;
    case 0x0070: return dispfb[0];
    case 0x0080: return display[0];
    case 0x0090: return dispfb[1];
    case 0x00a0: return display[1];
    case 0x00b0: return extbuf;
    case 0x00c0: return extdata;
    case 0x00d0: return extwrite;
    case 0x00e0: return bgcolor;
    case 0x1000: return csr | (odd_field ? 0x2000u : 0u);
    case 0x1010: return hw_gs_imr();
    case 0x1040: return busdir;
    case 0x1080: return siglblid;
    default: return 0;
    }
}

static u32 priv_write(u32 a, u64 v) {
    switch (a & 0x1ff0u) {
    case 0x0000: pmode = v; break;
    case 0x0010: smode1 = v; break;
    case 0x0020: smode2 = v; break;
    case 0x0030: srfsh = v; break;
    case 0x0040: synch1 = v; break;
    case 0x0050: synch2 = v; break;
    case 0x0060: syncv = v; break;
    case 0x0070: if (dispfb[0] != v) g_gs_flips++; g_gs_dispfb_writes[0]++; dispfb[0] = v; break;
    case 0x0080: display[0] = v; break;
    case 0x0090: if (dispfb[1] != v) g_gs_flips++; g_gs_dispfb_writes[1]++; dispfb[1] = v; break;
    case 0x00a0: display[1] = v; break;
    case 0x00b0: extbuf = v; break;
    case 0x00c0: extdata = v; break;
    case 0x00d0: extwrite = v; break;
    case 0x00e0: bgcolor = v; break;
    case 0x1000:                                        /* CSR: event bits are write-1-to-clear */
        csr &= ~(v & 0x1fu);
        if ((v & 2u) && finish_pending) { finish_pending--; raise_event(2); }
        if (v & 0x200u) {                               /* RESET: the drawing state, not the memory */
            u16 clut[512];
            memcpy(clut, g_gs.clut, sizeof clut);
            u32 cbp0 = g_gs.cbp0, cbp1 = g_gs.cbp1;
            memset(&g_gs, 0, sizeof g_gs);
            memcpy(g_gs.clut, clut, sizeof clut);
            g_gs.cbp0 = cbp0; g_gs.cbp1 = cbp1;
            g_gs.q = 1.0f;
            finish_pending = 0;
            csr = CSR_RESET_VALUE;
        }
        break;
    case 0x1010:
        hw_set_gs_imr((u32)v);
        if (csr & ~(v >> 8) & 0x1fu) k_irq_raise(0);
        break;
    case 0x1040: busdir = v; break;
    case 0x1080: siglblid = v; break;
    default: break;
    }
    return 0;
}
void gs_priv_write(u32 a, u64 v) {
    if (GS_REC_ON) { gs_rec_call(GSR_PRIV, a, v, priv_write); return; }
    priv_write(a, v);
}

/* ------------------------------------------------------------------- drawing registers */

static void signal_reg(u32 reg, u64 value) {
    u32 mask = (u32)(value >> 32), id = (u32)value;
    switch (reg) {
    case 0x60:                                          /* SIGNAL: SIGLBLID.SIGID under the mask, event */
        siglblid = (siglblid & ~(u64)mask) | (id & mask);
        raise_event(1);
        break;
    case 0x61:                                          /* FINISH: everything before it is drawn already */
        if (csr & 2u) finish_pending++;
        else raise_event(2);
        break;
    case 0x62: {                                        /* LABEL: SIGLBLID.LBLID under the mask, no event */
        u64 label = ((siglblid >> 32) & ~(u64)mask) | (id & mask);
        siglblid = (siglblid & 0xffffffffull) | (label << 32);
        break;
    }
    }
}

u64 g_gs_kicks;                          /* PS2_GS_STATS: vertex kicks that draw */
u64 g_gs_frame;                          /* VBLANKs seen by gs_vsync */
/* Test switch PS2_GS_TRACE=N: log every primitive drawn during VBLANK N (up to 6000 lines): type,
   context, FRAME, ZBUF, TEST, ALPHA, SCISSOR, TEX0 and the first vertex (offset removed, pixels). */
static void trace_draw(const GsState *s) {
    static long want = -2; static int lines;
    if (want == -2) { const char *e = getenv("PS2_GS_TRACE"); want = e ? atol(e) : -1; }
    if (want < 0 || (long)g_gs_frame != want || lines >= 6000) return;
    lines++;
    u64 pr = (s->prmodecont & 1) ? s->prim : s->prmode;
    int c = (int)((pr >> 9) & 1);
    const GsContext *x = &s->ctx[c];
    const GsVertex *v = &s->queue[0];
    int ox = (int)(x->xyoffset & 0xffff), oy = (int)((x->xyoffset >> 32) & 0xffff);
    LOG("gstrace prim %u flags %03x ctx %d frame %016llx zbuf %016llx test %016llx alpha %016llx scissor %016llx tex0 %016llx v0 %d,%d z %08x",
        (u32)(s->prim & 7), (u32)(pr >> 3) & 0xff, c, (unsigned long long)x->frame, (unsigned long long)x->zbuf,
        (unsigned long long)x->test, (unsigned long long)x->alpha, (unsigned long long)x->scissor, (unsigned long long)x->tex0,
        ((int)v->x - ox) / 16, ((int)v->y - oy) / 16, v->z);
}

/* Test switches (F&F side, by agreement with the TXR0 side; off by default):
   PS2_GS_SKIP=MASK draws no primitive whose PRIM type bit is set (bit 0 point ... bit 6 sprite);
   PS2_GS_PROBE=X,Y:N during VBLANK N logs every primitive whose bounding box covers pixel X,Y
   (frame coordinates, offset removed): type, context, ZBUF, TEST, TEX0 and every vertex. N = auto:
   600 VBLANKs after the first triangle fan (frame numbers depend on the PC's speed). X,Y:bad logs
   (any frame, first 300) triangles/fans with a vertex of negative Q (or, in a fan, a negative Z other than -1) or a bounding box
   over 4096 pixels on a side, with the VU1 program and entry that sent them. */
static int probe_skip(const GsState *s, u32 prim, int needed) {
    static int init, skip, px, py, lines; static long pn = -1;
    if (!init) {
        init = 1;
        const char *e = getenv("PS2_GS_SKIP"); if (e) skip = (int)strtol(e, NULL, 0);
        e = getenv("PS2_GS_PROBE");
        if (e) { char w[16] = ""; if (sscanf(e, "%d,%d:%ld", &px, &py, &pn) != 3) { pn = -1; if (sscanf(e, "%d,%d:%15s", &px, &py, w) == 3) pn = !strcmp(w, "auto") ? -3 : !strcmp(w, "bad") ? -4 : -1; } }
    }
    if (pn == -4 && (prim == 3 || prim == 4 || prim == 5)) {
        u64 pr = (s->prmodecont & 1) ? s->prim : s->prmode;
        int c = (int)((pr >> 9) & 1), bad = 0;
        const GsContext *x = &s->ctx[c];
        int ox = (int)(x->xyoffset & 0xffff), oy = (int)((x->xyoffset >> 32) & 0xffff);
        int lx = 1 << 30, hx = -(1 << 30), ly = 1 << 30, hy = -(1 << 30);
        for (int i = 0; i < needed; i++) {
            const GsVertex *v = &s->queue[i];
            int vx = ((int)v->x - ox) / 16, vy = ((int)v->y - oy) / 16;
            if (vx < lx) lx = vx; if (vx > hx) hx = vx; if (vy < ly) ly = vy; if (vy > hy) hy = vy;
            if (v->q < 0 || (prim == 5 && (v->z & 0x80000000u) && v->z != 0xffffffffu)) bad = 1;
        }
        if (hx - lx > 4096 || hy - ly > 4096) bad = 1;
        if (bad) {
            extern u32 g_vu1_entry; extern u64 g_vu1_prog; extern int g_vu1_bad; extern FILE *g_vu1_trace_fp;
            void vu1_trace_arm(u64 hash, u32 entry);
            vu1_trace_arm(g_vu1_prog, g_vu1_entry); g_vu1_bad = 1;
            if (g_vu1_trace_fp) fprintf(g_vu1_trace_fp, "BAD prim %u v0 q %g z %08x\n", prim, s->queue[0].q, s->queue[0].z);
            if (lines < 1200) {
            lines += 1 + needed;
            LOG("gsbad VBLANK %ld prim %u flags %03x ctx %d zbuf %016llx test %016llx vu1 %llu@%04x", (long)g_gs_frame, prim,
                (u32)(pr >> 3) & 0xff, c, (unsigned long long)x->zbuf, (unsigned long long)x->test, (unsigned long long)g_vu1_prog, g_vu1_entry);
            for (int i = 0; i < needed; i++) {
                const GsVertex *v = &s->queue[i];
                LOG("gsbad   v%d %d,%d z %08x q %g s %g t %g rgba %u,%u,%u,%u", i, ((int)v->x - ox) / 16, ((int)v->y - oy) / 16,
                    v->z, v->q, v->s, v->t, v->r, v->g, v->b, v->a);
            }
            }
        }
    }
    if (pn == -3 && prim == 5) { pn = (long)g_gs_frame + 600; LOG("gsprobe: first triangle fan at VBLANK %ld; probing VBLANK %ld", (long)g_gs_frame, pn); }
    if (pn >= 0 && (long)g_gs_frame == pn && lines < 4000) {
        u64 pr = (s->prmodecont & 1) ? s->prim : s->prmode;
        int c = (int)((pr >> 9) & 1);
        const GsContext *x = &s->ctx[c];
        int ox = (int)(x->xyoffset & 0xffff), oy = (int)((x->xyoffset >> 32) & 0xffff);
        int lx = 1 << 30, hx = -(1 << 30), ly = 1 << 30, hy = -(1 << 30);
        for (int i = 0; i < needed; i++) {
            int vx = ((int)s->queue[i].x - ox) / 16, vy = ((int)s->queue[i].y - oy) / 16;
            if (vx < lx) lx = vx; if (vx > hx) hx = vx; if (vy < ly) ly = vy; if (vy > hy) hy = vy;
        }
        if (prim == 6 && needed == 2) { /* sprite: the box is the two corners */ }
        if (px >= lx && px <= hx && py >= ly && py <= hy) {
            lines++;
            extern u32 g_vu1_entry; extern u64 g_vu1_prog;
            LOG("gsprobe prim %u flags %03x ctx %d zbuf %016llx test %016llx tex0 %016llx frame %016llx vu1 %llu@%04x",
                prim, (u32)(pr >> 3) & 0xff, c, (unsigned long long)x->zbuf, (unsigned long long)x->test,
                (unsigned long long)x->tex0, (unsigned long long)x->frame, (unsigned long long)g_vu1_prog, g_vu1_entry);
            for (int i = 0; i < needed; i++) {
                const GsVertex *v = &s->queue[i];
                LOG("gsprobe   v%d %d,%d z %08x q %g s %g t %g rgba %u,%u,%u,%u", i, ((int)v->x - ox) / 16, ((int)v->y - oy) / 16,
                    v->z, v->q, v->s, v->t, v->r, v->g, v->b, v->a);
            }
        }
    }
    return (skip >> prim) & 1;
}

void (*g_gs_prim_hook)(GsVertex *v, int count);
void (*g_gs_prim_done)(void);

static inline void kick(int draw) {
    if (draw) g_gs_kicks++;
    GsState *s = &g_gs;
    u32 prim = (u32)s->prim & 7u;
    int needed = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : prim == 7 ? 1 : 3;
    if (s->count < needed) return;
    if (draw && !probe_skip(s, prim, needed)) {
        trace_draw(s);
        if (g_gs_prim_hook) {
            GsVertex v[3];
            memcpy(v, s->queue, (size_t)needed * sizeof *v);
            g_gs_prim_hook(v, needed);
            gs_draw(v, needed);
            if (g_gs_prim_done) g_gs_prim_done();
        } else gs_draw(s->queue, needed);
        primitives++;
    }
    switch (prim) {
    case 2: s->queue[0] = s->queue[1]; s->count = 1; break;                             /* line strip */
    case 4: s->queue[0] = s->queue[1]; s->queue[1] = s->queue[2]; s->count = 2; break; /* triangle strip */
    case 5: s->queue[1] = s->queue[2]; s->count = 2; break;                             /* triangle fan */
    default: s->count = 0; break;
    }
}

/* A PS2 float as a C one: exponent 255 is no infinity or NaN there, only huge (a VU divide by 0 gives 0x7fffffff),
   and subnormals are 0. Every other value stays as it is. */
static float ps2_float(u32 bits) {
    u32 m = bits & 0x7fffffffu;
    if (m > 0x7f7fffffu) m = 0x7f7fffffu;                   /* the largest a C float holds */
    if (m < 0x00800000u) m = 0;
    bits = (bits & 0x80000000u) | m;
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

/* XYZ2/XYZF2 kick (draw), XYZ3/XYZF3 only queue the vertex (the strip/fan still advances). */
static void vertex(u32 x, u32 y, u32 z, u8 f, int draw) {
    GsState *s = &g_gs;
    if (s->count >= 3) s->count = 2;
    GsVertex *v = &s->queue[s->count++];
    v->x = x; v->y = y; v->z = z; v->f = f;
    v->r = (u8)s->rgbaq; v->g = (u8)(s->rgbaq >> 8); v->b = (u8)(s->rgbaq >> 16); v->a = (u8)(s->rgbaq >> 24);
    u32 qb = (u32)(s->rgbaq >> 32), sb = (u32)s->st, tb = (u32)(s->st >> 32);
    v->q = ps2_float(qb); v->s = ps2_float(sb); v->t = ps2_float(tb);
    v->u = (u32)s->uv & 0x3fffu;
    v->v = (u32)(s->uv >> 16) & 0x3fffu;
    kick(draw);
}

void gs_write_reg(u32 reg, u64 value) {
    GsState *s = &g_gs;
    switch (reg) {
    case 0x00: s->prim = value & 0x7ffu; s->count = 0; break;
    case 0x01: s->rgbaq = value; break;
    case 0x02: s->st = value; break;
    case 0x03: s->uv = value & 0x3fff3fffull; break;
    case 0x04: vertex((u32)value & 0xffffu, (u32)(value >> 16) & 0xffffu, (u32)(value >> 32) & 0xffffffu, (u8)(value >> 56), 1); break;
    case 0x05: vertex((u32)value & 0xffffu, (u32)(value >> 16) & 0xffffu, (u32)(value >> 32), (u8)(s->fog >> 56), 1); break;
    case 0x06: case 0x07: s->ctx[reg - 6].tex0 = value; gs_load_clut(value); break;
    case 0x08: case 0x09: s->ctx[reg - 8].clamp = value; break;
    case 0x0a: s->fog = value; break;
    case 0x0c: vertex((u32)value & 0xffffu, (u32)(value >> 16) & 0xffffu, (u32)(value >> 32) & 0xffffffu, (u8)(value >> 56), 0); break;
    case 0x0d: vertex((u32)value & 0xffffu, (u32)(value >> 16) & 0xffffu, (u32)(value >> 32), (u8)(s->fog >> 56), 0); break;
    case 0x14: case 0x15: s->ctx[reg - 0x14].tex1 = value; break;
    case 0x16: case 0x17: {                             /* TEX2: PSM and the CLUT fields of TEX0 */
        GsContext *c = &s->ctx[reg - 0x16];
        const u64 mask = 0xffffffe003f00000ull;
        c->tex0 = (c->tex0 & ~mask) | (value & mask);
        gs_load_clut(c->tex0);
        break;
    }
    case 0x18: case 0x19: s->ctx[reg - 0x18].xyoffset = value; break;
    case 0x1a: s->prmodecont = value; break;
    case 0x1b: s->prmode = value; break;
    case 0x1c: s->texclut = value; break;
    case 0x22: s->scanmsk = value; break;
    case 0x34: case 0x35: s->ctx[reg - 0x34].miptbp1 = value; break;
    case 0x36: case 0x37: s->ctx[reg - 0x36].miptbp2 = value; break;
    case 0x3b: s->texa = value; break;
    case 0x3d: s->fogcol = value; break;
    case 0x3f: break;                                   /* TEXFLUSH: nothing cached here */
    case 0x40: case 0x41: s->ctx[reg - 0x40].scissor = value; break;
    case 0x42: case 0x43: s->ctx[reg - 0x42].alpha = value; break;
    case 0x44: s->dimx = value; break;
    case 0x45: s->dthe = value; break;
    case 0x46: s->colclamp = value; break;
    case 0x47: case 0x48: s->ctx[reg - 0x47].test = value; break;
    case 0x49: s->pabe = value; break;
    case 0x4a: case 0x4b: s->ctx[reg - 0x4a].fba = value; break;
    case 0x4c: case 0x4d: s->ctx[reg - 0x4c].frame = value; break;
    case 0x4e: case 0x4f: s->ctx[reg - 0x4e].zbuf = value; break;
    case 0x50: s->bitbltbuf = value; break;
    case 0x51: s->trxpos = value; break;
    case 0x52: s->trxreg = value; break;
    case 0x53: s->trxdir = value; gs_xfer_start(); break;
    case 0x54: gs_xfer_write((const u8 *)&value, 8); break;   /* HWREG: transfer data, 64 bits */
    case 0x60: case 0x61: case 0x62: signal_reg(reg, value); break;
    default: break;
    }
}

/* PACKED mode: descriptor and the 128-bit qword (GS manual, GIF PACKED formats). */
void gs_write_packed(u32 desc, const u8 *qw) {
    GsState *s = &g_gs;
    u32 w[4];
    u64 d[2];
    memcpy(w, qw, 16);
    memcpy(d, qw, 16);
    switch (desc) {
    case 0x0: gs_write_reg(0x00, d[0] & 0x7ffu); break;
    case 0x1: {                                         /* RGBAQ: Q from the last ST */
        u32 qb;
        memcpy(&qb, &s->q, 4);
        s->rgbaq = (w[0] & 0xffu) | ((w[1] & 0xffu) << 8) | ((w[2] & 0xffu) << 16) | ((u64)(w[3] & 0xffu) << 24) | ((u64)qb << 32);
        break;
    }
    case 0x2: s->st = d[0]; memcpy(&s->q, &w[2], 4); break;
    case 0x3: s->uv = (w[0] & 0x3fffu) | ((u64)(w[1] & 0x3fffu) << 16); break;
    case 0x4: {                                         /* XYZF2, ADC (bit 111) makes it XYZF3 */
        int adc = (d[1] >> 47) & 1u;
        vertex(w[0] & 0xffffu, w[1] & 0xffffu, (w[2] >> 4) & 0xffffffu, (u8)((w[3] >> 4) & 0xffu), !adc);
        break;
    }
    case 0x5: {                                         /* XYZ2 / XYZ3 */
        int adc = (d[1] >> 47) & 1u;
        vertex(w[0] & 0xffffu, w[1] & 0xffffu, w[2], (u8)(s->fog >> 56), !adc);
        break;
    }
    case 0xa: s->fog = (u64)((w[3] >> 4) & 0xffu) << 56; break;
    case 0xc: vertex(w[0] & 0xffffu, w[1] & 0xffffu, (w[2] >> 4) & 0xffffffu, (u8)((w[3] >> 4) & 0xffu), 0); break;
    case 0xd: vertex(w[0] & 0xffffu, w[1] & 0xffffu, w[2], (u8)(s->fog >> 56), 0); break;
    case 0xe: gs_write_reg((u32)(d[1] & 0xffu), d[0]); break;   /* A+D */
    case 0xf: case 0xb: break;                          /* NOP; 0xB is reserved */
    default: gs_write_reg(desc, d[0]); break;           /* 0x6-0x9: TEX0_1/2, CLAMP_1/2 as they are */
    }
}

void gs_reset(void) {
    memset(&g_gs, 0, sizeof g_gs);
    g_gs.q = 1.0f;
    g_gs.cbp0 = g_gs.cbp1 = ~0u;
    gs_mem_reset();
    csr = CSR_RESET_VALUE;
    finish_pending = 0;
    primitives = 0;
}

/* ------------------------------------------------------------------- display */

/* One display circuit (0 or 1): where it reads and how big its picture is. */
typedef struct Circuit {
    u32 fbp, fbw, psm, dbx, dby;    /* DISPFB: fbp in blocks */
    int dx, dy;                     /* DISPLAY position, in picture pixels (DX / (MAGH+1), DY / (MAGV+1)) */
    u32 w, h;                       /* picture size in pixels */
    int halved;                     /* interlaced frame mode: each memory line shows twice */
} Circuit;

static int circuit(int n, Circuit *c) {
    u64 fb = dispfb[n], d = display[n];
    u32 magh = ((u32)(d >> 23) & 0xfu) + 1, magv = ((u32)(d >> 27) & 3u) + 1;
    u32 dw = ((u32)(d >> 32) & 0xfffu) + 1, dh = ((u32)(d >> 44) & 0x7ffu) + 1;
    /* Interlaced field mode (INT=1, FFMD=0) with more than 576 lines counts both fields (the
       original's Silent Hill 2 note: 896 for a 448-line picture). */
    if ((smode2 & 3u) == 1u && dh / magv > 576) dh /= 2;
    c->fbp = ((u32)fb & 0x1ffu) * 32;
    c->fbw = (u32)(fb >> 9) & 0x3fu;
    c->psm = (u32)(fb >> 15) & 0x1fu;
    c->dbx = (u32)(fb >> 32) & 0x7ffu;
    c->dby = (u32)(fb >> 43) & 0x7ffu;
    c->dx = (int)((u32)d & 0xfffu) / (int)magh;
    c->dy = (int)((u32)(d >> 12) & 0x7ffu) / (int)magv;
    c->w = dw / magh;
    c->h = dh / magv;
    c->halved = (smode2 & 3u) == 3u;
    return c->w && c->h && c->w <= 2048 && c->h <= 2048;
}

/* The pixel (x, y) of a circuit's picture as 0xAABBGGRR (16-bit: alpha bit as 0x80, 24-bit: 0x80
   [guess: the circuit reads no alpha from a 24-bit buffer]) */
static u32 circuit_pixel(const Circuit *c, u32 x, u32 y) {
    u32 v = gs_read_pixel(c->psm, c->fbp, c->fbw, c->dbx + x, c->dby + (c->halved ? y / 2 : y));
    if (c->psm == PSMCT16 || c->psm == PSMCT16S)
        return ((v & 0x1fu) << 3) | ((v & 0x3e0u) << 6) | ((v & 0x7c00u) << 9) | ((v & 0x8000u) ? 0x80000000u : 0u);
    if (c->psm == PSMCT24) return (v & 0xffffffu) | 0x80000000u;
    return v;
}

int g_gs_touched = 1;                   /* gs.h */
void gs_touched(void) { g_gs_touched = 1; }

static u8 *frame_buf;
static size_t frame_cap;
/* The picture frame_buf holds, for a VBLANK at which nothing changed: its size (kept_w 0: none) and the registers it was built from */
static int kept_w, kept_h;
static u64 kept_regs[7];

/* PMODE: EN1 (bit 0), EN2 (1), MMOD (5: 1 = blend by ALP, 0 = by circuit 1's alpha), AMOD (6),
   SLBG (7: 1 = blend circuit 1 over BGCOLOR instead of circuit 2), ALP (8-15).
   With both circuits on, the picture is circuit 2's size and circuit 1 is blended over its own
   rectangle, placed by the DISPLAY positions. One circuit alone is shown as it is [guess: the
   hardware blends a lone circuit 1 against black by ALP; games show single circuits with ALP 0xFF].
   A pixel alpha of 0x80 counts as fully circuit 1 [guess: the PCRTC's alpha scale]. */
int gs_display_image(const u8 **rgba, int *w, int *h) {
    kept_w = 0;                         /* frame_buf is about to change; vsync keeps the picture it asked for */
    int en1 = pmode & 1u, en2 = (pmode >> 1) & 1u;
    Circuit c1, c2;
    int ok1 = en1 && circuit(0, &c1), ok2 = en2 && circuit(1, &c2);
    if (!ok1 && !ok2) return 0;
    int slbg = (pmode >> 7) & 1u, mmod = (pmode >> 5) & 1u;
    u32 alp = (u32)(pmode >> 8) & 0xffu;
    const Circuit *base = ok2 ? &c2 : &c1;
    u32 W = base->w, H = base->h;
    size_t need = (size_t)W * H * 4;
    if (need > frame_cap) { free(frame_buf); frame_buf = malloc(need); frame_cap = frame_buf ? need : 0; if (!frame_buf) return 0; }
    u32 *out = (u32 *)frame_buf;
    u32 bg = (u32)bgcolor & 0xffffffu;
    if (ok2 && !(ok1 && slbg)) {
        for (u32 y = 0; y < H; y++)
            for (u32 x = 0; x < W; x++) out[(size_t)y * W + x] = circuit_pixel(&c2, x, y) | 0xff000000u;
    } else if (ok1 && ok2) {
        for (size_t i = 0; i < (size_t)W * H; i++) out[i] = bg | 0xff000000u;
    }
    if (ok1 && !ok2) {
        for (u32 y = 0; y < H; y++)
            for (u32 x = 0; x < W; x++) out[(size_t)y * W + x] = circuit_pixel(&c1, x, y) | 0xff000000u;
    } else if (ok1 && ok2) {
        int ox = c1.dx - c2.dx, oy = c1.dy - c2.dy;
        for (u32 y = 0; y < c1.h; y++) {
            int py = oy + (int)y;
            if (py < 0 || py >= (int)H) continue;
            for (u32 x = 0; x < c1.w; x++) {
                int px = ox + (int)x;
                if (px < 0 || px >= (int)W) continue;
                u32 p = circuit_pixel(&c1, x, y), *o = &out[(size_t)py * W + (u32)px];
                u32 al = mmod ? alp * 256 / 255 : ((p >> 24) >= 0x80 ? 256 : (p >> 24) * 2);   /* 0..256 */
                u32 r = 0;
                for (int ch = 0; ch < 24; ch += 8) {
                    u32 a = (p >> ch) & 0xffu, b = (*o >> ch) & 0xffu;
                    r |= ((a * al + b * (256 - al)) >> 8) << ch;
                }
                *o = r | 0xff000000u;
            }
        }
    }
    *rgba = frame_buf; *w = (int)W; *h = (int)H;
    return 1;
}

/* Test switch PS2_GS_STATS: every 300 VBLANKs log the GIF traffic per path and the drawing kicks. */
static void gs_stats(void) {
    static int on = -1; static u64 n, last[4], lastk;
    extern u64 g_gif_stats[4];
    if (on < 0) on = getenv("PS2_GS_STATS") != NULL;
    if (!on || ++n % 300) return;
    LOG("gs stats @%llu: PATH1 kicks %llu, PATH2 qw %llu, PATH3 qw %llu, draw kicks %llu (last 300 VBLANKs)",
        (unsigned long long)n, (unsigned long long)(g_gif_stats[1] - last[1]), (unsigned long long)(g_gif_stats[2] - last[2]),
        (unsigned long long)(g_gif_stats[3] - last[3]), (unsigned long long)(g_gs_kicks - lastk));
    memcpy(last, g_gif_stats, sizeof last); lastk = g_gs_kicks;
}

static u32 vsync(u32 a, u64 v) {
    (void)a; (void)v;
    g_gs_frame++;
    gs_stats();
    if (smode2 & 1u) odd_field ^= 1;
    raise_event(8);                                     /* VSINT */
    gsvk_init();                                        /* PS2_GS_CHECK_FROM: check mode may start here */
    /* Everything gs_display_image reads besides GS memory (not the field: both show the same picture). When all of it and the
       memory are as they were, the kept picture is shown again. Check mode compares at every VBLANK, so it never skips. */
    const u64 regs[7] = { pmode, smode2, dispfb[0], dispfb[1], display[0], display[1], bgcolor };
    if (movie_active()) kept_w = 0;
    if (kept_w && !g_gs_touched && g_gsvk != 2 && !memcmp(regs, kept_regs, sizeof regs)) {
        gsvk_vblank(-1, NULL);
        video_present_rgba(frame_buf, kept_w, kept_h);
        return 0;
    }
    u32 seen[2][2]; int nseen = 0;
    for (int i = 0; i < 2 && g_gsvk == 1; i++) {
        Circuit c;
        if (!(pmode >> i & 1u) || !circuit(i, &c)) continue;
        u32 pw, ph;
        gs_page_size(c.psm, &pw, &ph);
        u32 per_row = c.fbw * 64 / pw;
        if (!per_row) { nseen = 0; break; }
        const u32 rows = c.dby + c.h + (c.dbx + c.w - 1) / (per_row * pw) * ph;       /* columns past the width are rows further down */
        seen[nseen][0] = c.fbp * 256; seen[nseen][1] = c.fbp * 256 + (rows + ph - 1) / ph * per_row * 8192; nseen++;
    }
    gsvk_vblank(nseen, seen);                                      /* the Vulkan GS: run the frame's work (check: compare) */
    if (movie_active()) return 0;
    const u8 *rgba;
    int w, h;
    extern double g_gsvk_display;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int shown = gs_display_image(&rgba, &w, &h);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_gsvk_display += (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
    if (!shown) return 0;                               /* g_gs_touched stays set until there is a picture */
    g_gs_touched = 0;
    kept_w = w; kept_h = h; memcpy(kept_regs, regs, sizeof regs);
    video_present_rgba(rgba, w, h);
    return 0;
}
void gs_vsync(void) {
    static int armed = -1;                              /* PS2_GS_RECORD (gs_rec.h) */
    if (armed < 0) armed = gs_rec_vblank ? gs_rec_arm() : 0;
    if (!armed) { vsync(0, 0); return; }
    if (GS_REC_ON) gs_rec_call(GSR_VBLANK, (u32)movie_active(), 0, vsync); else vsync(0, 0);
    armed = gs_rec_vblank();                            /* starts and ends the recording; 0 when it's done */
}

/* Recorder and replayer (gs_rec.c): registers, privileged and drawing, field by field in a fixed order */
void gs_state(GsIo io) {
    u64 *priv[] = { &pmode, &smode1, &smode2, &srfsh, &synch1, &synch2, &syncv, &dispfb[0], &dispfb[1], &display[0], &display[1],
                    &extbuf, &extdata, &extwrite, &bgcolor, &busdir, &siglblid, &csr, &g_gs_frame };
    for (size_t i = 0; i < sizeof priv / sizeof *priv; i++) io(priv[i], 8);
    io(&odd_field, 4); io(&finish_pending, 4);
    u32 imr = hw_gs_imr();
    io(&imr, 4); hw_set_gs_imr(imr);
    GsState *s = &g_gs;
    u64 *regs[] = { &s->prim, &s->prmode, &s->prmodecont, &s->rgbaq, &s->st, &s->uv, &s->fog, &s->texclut, &s->scanmsk, &s->texa, &s->fogcol,
                    &s->dimx, &s->dthe, &s->colclamp, &s->pabe, &s->bitbltbuf, &s->trxpos, &s->trxreg, &s->trxdir };
    for (size_t i = 0; i < sizeof regs / sizeof *regs; i++) io(regs[i], 8);
    for (int c = 0; c < 2; c++) {
        GsContext *x = &s->ctx[c];
        u64 *r[] = { &x->tex0, &x->clamp, &x->tex1, &x->xyoffset, &x->miptbp1, &x->miptbp2, &x->scissor, &x->alpha, &x->test, &x->fba, &x->frame, &x->zbuf };
        for (size_t i = 0; i < sizeof r / sizeof *r; i++) io(r[i], 8);
    }
    io(&s->q, 4); io(&s->count, 4);
    for (int i = 0; i < 3; i++) {
        GsVertex *v = &s->queue[i];
        io(&v->x, 4); io(&v->y, 4); io(&v->z, 4); io(&v->r, 1); io(&v->g, 1); io(&v->b, 1); io(&v->a, 1); io(&v->f, 1);
        io(&v->q, 4); io(&v->s, 4); io(&v->t, 4); io(&v->u, 4); io(&v->v, 4);
    }
    io(s->clut, sizeof s->clut); io(&s->cbp0, 4); io(&s->cbp1, 4);
}
