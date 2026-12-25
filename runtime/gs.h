/* Software Graphics Synthesizer: the reference renderer (gs.c registers and display, gs_mem.c local
   memory and transfers, gs_raster.c drawing; gif.c feeds it). Everything runs on the caller's thread,
   synchronously and in order.

   Adapted in part from ps2-native-recomp (runtime/src/gs/gs.hpp), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp). */
#pragma once
#include <stddef.h>
#include "ee.h"

#define GS_MEM_SIZE (4u << 20)

enum {
    PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A,
    PSMT8 = 0x13, PSMT4 = 0x14, PSMT8H = 0x1B, PSMT4HL = 0x24, PSMT4HH = 0x2C,
    PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A,
};

typedef struct GsVertex {
    u32 x, y, z;                    /* X, Y: 12.4 fixed with the offset still in; Z as written */
    u8 r, g, b, a, f;
    float q, s, t;
    u32 u, v;                       /* UV: 10.4 fixed */
} GsVertex;

typedef struct GsContext {
    u64 tex0, clamp, tex1, xyoffset, miptbp1, miptbp2, scissor, alpha, test, fba, frame, zbuf;
} GsContext;

typedef struct GsState {
    u64 prim, prmode, prmodecont, rgbaq, st, uv, fog, texclut, scanmsk, texa, fogcol, dimx, dthe, colclamp, pabe;
    u64 bitbltbuf, trxpos, trxreg, trxdir;
    GsContext ctx[2];
    float q;                        /* Q of the last PACKED ST (goes into RGBAQ); 1.0 at each GIF tag */
    GsVertex queue[3];
    int count;
    /* The CLUT buffer as the GS keeps it: 512 16-bit entries. A 32-bit colour at index i is
       clut[i] | clut[256 + i] << 16 (i < 256); 16-bit colours use all 512 entries. */
    u16 clut[512];
    u32 cbp0, cbp1;                 /* CBP0/CBP1 of the CLD conditions */
} GsState;

extern GsState g_gs;
extern u8 g_gs_mem[GS_MEM_SIZE];

/* gs_mem.c: local memory */
u32 gs_bits_per_pixel(u32 psm);
void gs_page_size(u32 psm, u32 *w, u32 *h);
u32 gs_read_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y);        /* bp in 256-byte blocks, bw in 64 pixels */
void gs_write_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 value);     /* the caller says gs_touched(), once for all its pixels */
void gs_xfer_start(void);                       /* TRXDIR written: begin the transfer it names */
void gs_xfer_write(const u8 *data, u32 bytes);  /* host -> local data (IMAGE, HWREG) */
u32 gs_xfer_read(u8 *dst, u32 qwc);             /* local -> host: qwords that carried pixels */
int gs_xfer_active(void);
void gs_load_clut(u64 tex0);                    /* TEX0/TEX2 written: CLD decides whether to load */
u32 gs_clut_color(u32 cpsm, u32 index);         /* raw CLUT entry (32-bit, or 16-bit for CT16/CT16S) */
void gs_mem_reset(void);
const u32 *gs_swizzle_tables(size_t *bytes);  /* for the Vulkan GS (gs_vk.c) */

/* gs_raster.c */
void gs_draw(const GsVertex *v, int count);     /* one primitive of g_gs.prim's type */

/* A game's own touch on primitives (enhancements such as a wide picture's HUD). hook gets a copy of
   the vertices about to be drawn, which it may change; it may also change g_gs.ctx for this one
   primitive, and then done, called right after the draw, puts it back. NULL (default): nothing. Both
   the software and the Vulkan GS draw what the hook leaves. */
extern void (*g_gs_prim_hook)(GsVertex *v, int count);
extern void (*g_gs_prim_done)(void);

/* gs.c: something may have changed what GS memory shows. Every writer of it calls this: drawing, transfers, local copies, a
   reset, loading a state, gsvk_upload. A new writer must too: a picture kept from the last VBLANK is only good while this
   hasn't been called. */
extern int g_gs_touched;                        /* 1 after any call; whoever keeps a picture clears it */
void gs_touched(void);

/* gs.c: registers */
void gs_write_reg(u32 reg, u64 value);          /* A+D / REGLIST register write */
void gs_write_packed(u32 desc, const u8 *qw);   /* PACKED register descriptor 0x0-0xF */
void gs_reset(void);                            /* power-on state (memory cleared) */
/* SetGsCrt's settings, for SMODE2 when the game never writes it (the BIOS call does on hardware):
   interlace = SMODE2 INT, ffmd = SMODE2 FFMD (1: frame mode, every other line per field). */
void gs_set_crt(u32 interlace, u32 mode, u32 ffmd);
/* The picture the display circuits show now, as RGBA8 (a static buffer, valid until the next call).
   0 when nothing is shown. */
int gs_display_image(const u8 **rgba, int *w, int *h);

u64 gs_priv_read(u32 a);
void gs_priv_write(u32 a, u64 v);
void gs_vsync(void);
