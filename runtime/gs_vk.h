#pragma once
/* The GS on the GPU (gs_vk.c): GS local memory as a Vulkan storage buffer in the PS2's
   own swizzled layout, drawn into by compute shaders ported from the software GS (gs_raster.c,
   gs_mem.c), which stays the default and the reference. Test switch PS2_GS:
     soft (default)  the software GS only
     vk              the GPU draws; the CPU's copy of local memory follows at sync points
     check           both draw; at every sync point the GPU's memory is compared with the CPU's,
                     and the first differences are logged ("gsvk check: ...")
   Not on the GPU yet (the CPU draws them, in vk mode after a sync, then uploads): points, lines,
   mipmapped textures. Design: runtime/GSVK.md. */
#include "ee.h"

extern int g_gsvk;                      /* 0 soft, 1 vk, 2 check */
void gsvk_init(void);                   /* reads PS2_GS; safe to call more than once */

/* Recording (the CPU front end calls these in the order the GS sees them) */
/* a primitive with its packed setup (64 words) and record (48 words; gs_raster.c builds both).
   frame_lo/hi: bytes the draw may write; tex_lo/hi: bytes it may read as a texture (0, 0: none). */
void gsvk_draw(const u32 setup[64], const u32 prim[48], u32 frame_key[5],
               u32 wr_lo, u32 wr_hi, u32 tex_lo, u32 tex_hi);
/* a triangle that reads its own output only up and left of each pixel, or only down and right (ahead: 1), its texture
   lying in bytes [tex_lo, tex_hi) (gs_raster.c waves_ok) */
void gsvk_draw_waves(const u32 setup[64], const u32 prim[48], int ahead, u32 tex_lo, u32 tex_hi);
extern u64 g_gsvk_waves, g_gsvk_ways[];  /* triangles drawn so, in all and by gs_vk.c's WAY_ values (tests) */
/* a sprite that reads its own output, in row bands: rows = (first, last, serial) triples, top to
   bottom; nbands 0 = one serial dispatch */
void gsvk_draw_rows(const u32 setup[64], const u32 prim[48], const u32 *rows, int nbands);
/* host -> local transfer. gsvk_write_rect, once a call: the rectangle (rrw at least 1) and which of its pixels the call
   brings, n from start on. Then gsvk_write gives them in order, in one lot or several: n pixels, packed, bits (4, 8, 16 or
   32) each, the first lowest. Each lot starts at a byte of its own. */
void gsvk_write_rect(u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay, u32 rrw, u32 start, u32 n);
void gsvk_write(const void *src, u32 n, u32 bits);
extern u32 g_gsvk_serial_most;          /* the most pixels one command of a serial upload has had (tests) */
/* local -> local transfer */
void gsvk_copy(u32 sbp, u32 sbw, u32 spsm, u32 ssax, u32 ssay, u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay,
               u32 rrw, u32 rrh, u32 dir);
/* CLUT load (after the CPU's CLD decision) */
void gsvk_clut(u32 cbp, u32 cpsm, u32 csm, u32 csa, int eight, u32 texclut);

/* gs_raster.c: texel (x, y) of buffer B is texel (x, y + *shift) of A (same swizzle and width) */
int gs_rows_related(u32 bpa, u32 psma, u32 bpb, u32 psmb, u32 bw, int *shift);

/* Sync points */
void gsvk_vblank(int n, u32 ranges[2][2]);   /* once a VBLANK: finish the frame and bring back the bytes the display
                                           circuits read (vk), or all of them; n -1: the same picture again, nothing to do */
void gsvk_sync(void);                   /* vk: run what's recorded, bring g_gs_mem and g_gs.clut up to date;
                                           check: run it and compare with the CPU's memory */
void gsvk_upload(void);                 /* after the CPU drew something itself: g_gs_mem/clut -> GPU */
int gsvk_check_each(void);              /* PS2_GS_CHECK_EACH=VBLANK: sync after each draw; 1 = it differed */
const u8 *gsvk_gpu_mem(void);           /* check mode: the GPU's memory at the last differing sync */
/* tests: draws the GPU took, uploads (about one per draw the CPU took), draw batches, the most
   primitives in one batch */
void gsvk_stats(u64 *gpu_draws, u64 *uploads, u64 *batches, u64 *largest);
/* PS2_GSVK_PROF's measurements for tests/gs_replay.c: GPU seconds per kind of command, CPU seconds copying back and building
   the shown picture; commands of each kind, primitives, pixel tests done and if tiled, draws left to the CPU */
typedef struct GsvkProf {
    double draws, waves, serial, writes, copies, cluts, download, fetch, display;
    u64 ndraws, nwaves, nserial, nwrites, ncopies, ncluts, prims, tests, tiled, cpu_drawn;
    u64 self_waves, self_serial;        /* triangles that read their own output: in waves, serially */
} GsvkProf;
int gsvk_prof_set(int on);              /* clears the sums; returns 1 when the GPU is being timed */
void gsvk_prof_get(GsvkProf *p);
