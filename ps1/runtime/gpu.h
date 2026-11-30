/* PS1 layer: what gpu.c (the command side) and gpu_sw.c (the software renderer) share. Our own code. */
#pragma once
#include "ps1.h"

/* the drawing state the GP0 environment words (E1-E6) and a textured polygon's texpage set */
typedef struct GpuEnv {
    u32 tp_x, tp_y, depth, abr;      /* texture page (x in halfwords, y in lines), colour depth 0/1/2(3), blend mode */
    int dither, tex_disable, flip_x, flip_y;
    u32 tw_mask_x, tw_mask_y, tw_off_x, tw_off_y;   /* texture window, in 8-texel steps */
    int clip_x0, clip_y0, clip_x1, clip_y1;          /* drawing area, inclusive */
    int off_x, off_y;                                /* drawing offset (signed 11 bits) */
    int mask_set, mask_check;
} GpuEnv;
extern GpuEnv gpu_env;

/* which renderer draws (--renderer, <PREFIX>_RENDERER): the software reference (the default), the Vulkan renderer
   (gpu_vk.c), or both (the Vulkan one checked against the software one, which keeps VRAM for the CPU) */
enum { GPU_SW = 1, GPU_VK = 2, GPU_BOTH = 3 };
extern int gpu_renderer;
extern int ps1_precision;            /* gpu_vk.c: 0 off (the original), 1 sub-pixel vertices, 2 + perspective-correct textures */

/* gpu_sw.c: draw one command (its words as the FIFO holds them) into gpu_vram */
void gpu_sw_polygon(const u32 *w);
void gpu_sw_rect(const u32 *w);
/* one line segment (polylines call it per segment); colours 0xBBGGRR, vertices already offset */
void gpu_sw_line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int gouraud, int semi);
void gpu_sw_texpage(u32 tpage);      /* a textured polygon's texpage halfword */
extern u64 gpu_sw_pixels;            /* pixels written (stats) */

static inline int gpu_sx11(u32 v) { return (int)((s32)(v << 21) >> 21); }   /* a signed 11-bit coordinate */

/* the display as GP1 set it up, for the picture video.c makes */
typedef struct GpuDisplay {
    int x, y, w, h;                  /* VRAM start (halfwords, lines) and the picture size in pixels */
    int depth24, enabled, interlaced, pal;
} GpuDisplay;
void gpu_display(GpuDisplay *d);
