/* PS1 layer: the Vulkan renderer's objects and hooks for a game's own render passes, pipelines and shaders (v0.6.1),
   as the PSP layer's vk_game.h (psp/README.md "v0.5.0"): the toolkit knows nothing of what a game does with them. AC3's
   world effects (tests/games/ac3/game/ac3_vk.c, ac3_fx.c, shaders/: far terrain, atmosphere, sun, clouds, ocean,
   forest, GI, fx, with its HUD over them) are built on these in its game folder. Our own code. ps1/DESIGN.md "Game renderer hooks" is the record.

   Every hook has a default (weak.c) that does nothing, so a game that defines none draws exactly as before. All of it
   runs on the emulation thread, inside the Vulkan renderer (gpu_renderer & GPU_VK); the software renderer has no hooks.

   1. Per primitive: game_vk_draw(Ps1Draw *) sees every polygon, rectangle and line before it is drawn into VRAM, with
      its vertices as floats in VRAM coordinates (drawing offset included) and whether the GTE projected them (3D) or
      not (2D: HUD, text, menus). It may move the vertices (a widescreen HUD scaled back about the screen centre), skip
      the primitive (PS1_DRAW_SKIP: the game draws something else there), send it to the late layer (PS1_DRAW_LATE:
      drawn over the picture after the game's passes) and keep a copy of it for a pass of its own (record: an ocean
      mask, a list of terrain polygons). The classification needs ps1_gte_track (or the precision
      option) on: the GTE then remembers each projection it made, keyed by the SXY word, as the precision option does.
   2. Depth for a game's passes: each GTE vertex comes with its SZ and its exact screen position (the precision
      option's table), so a game can keep the 3D primitives it wants and draw them again into targets of its own, with a
      real depth buffer (AC3: depth and a material per pixel for its world effects). VRAM's own depth image holds only
      the mask bit (0 or 1): painter's order on the console has no depth to keep.
   3. Frame end: game_vk_composite(Ps1VkFrame *) runs after the display pass made the picture (an RGBA8 image at the
      render scale, the display area's size) and before it is shown or dumped, when game_vk_composite_wanted() says
      so: the game records its passes into the frame's command buffer, reading VRAM and its own
      targets, and writes the picture.
   4. Set up: game_vk_init() once the renderer is ready (make pipelines from game/shaders/, compiled by ps1.mk into
      <build>/inc/<name>_<stage>.h, through pvk_pipeline_cache(): saved with the toolkit's); game_vk_close() at exit. */
#pragma once
#include "vk_ps1.h"
#include "game.h"

/* ---------------------------------------------------------------- per primitive */
enum { PS1_PRIM_POLY = 1, PS1_PRIM_RECT = 2, PS1_PRIM_LINE = 3 };
/* KEEP: drawn into VRAM as usual; SKIP: not drawn; LATE: not drawn into VRAM but kept (per drawing area, i.e. the
   game's buffer) and drawn into the picture at the end of each field that buffer is shown, after game_vk_composite:
   a layer over the game's own passes (AC3's HUD over its world effects). Textures as VRAM has them then. */
enum { PS1_DRAW_KEEP = 0, PS1_DRAW_SKIP = 1, PS1_DRAW_LATE = 2 };
typedef struct Ps1DrawVtx {
    float x, y;                /* VRAM position (the drawing offset added); the hook may move it */
    int u, v;                  /* texel (polygons; a rectangle's top-left / bottom-right corner texels) */
    u32 c;                     /* 0xBBGGRR */
    float z;                   /* SZ the GTE gave it (gte = 1), else 0 */
    int gte;                   /* 1: this vertex is a GTE projection's SXY word */
    float sx, sy;              /* its exact screen position before rounding (drawing offset added), gte = 1; else x, y */
} Ps1DrawVtx;
typedef struct Ps1Draw {
    int kind;                  /* PS1_PRIM_* */
    u32 cmd;                   /* the GP0 command word (0x20-0x7f) */
    int n;                     /* vertices: 3/4 polygons, 2 rectangles (corners) and line segments */
    Ps1DrawVtx v[4];
    int tex, semi, raw, gouraud;
    u32 tpage, clut;           /* texture page (x / 64, y / 256, depth as GP0 E1 bits 0-8) and CLUT word, when tex */
    int is3d;                  /* every vertex from the GTE */
    const GpuEnv *env;         /* drawing area, offset, blend mode... (read only) */
} Ps1Draw;
int game_vk_draw(Ps1Draw *d);  /* PS1_DRAW_KEEP, _SKIP or _LATE; default KEEP, untouched */
extern int ps1_gte_track;      /* 1: the GTE remembers its projections (2D/3D classification, SZ, exact positions) */

/* ---------------------------------------------------------------- frame end */
typedef struct Ps1VkFrame {
    VkCommandBuffer cmd;       /* the frame's command buffer, outside any rendering */
    VkImage img; VkImageView view; int w, h;   /* the picture: RGBA8, COLOR_ATTACHMENT_OPTIMAL; the hook leaves it so */
    VkImageView vram;          /* VRAM (A1R5G5B5, the console's halfwords: ps1_common.glsl), SHADER_READ_ONLY_OPTIMAL */
    VkImageView depth;         /* VRAM's depth (D16: the mask bit, 0 or 1), DEPTH_STENCIL_READ_ONLY_OPTIMAL */
    VkSampler nearest, linear; /* clamp-to-edge samplers */
    GpuDisplay disp;           /* the display area in VRAM (x, y, w, h native) */
    int scale;                 /* render scale: native pixels to the picture's */
    int frame;                 /* 0..PVK_FRAMES-1: this frame's slot (a game's per-frame buffers) */
} Ps1VkFrame;
enum { PVK_FRAMES = 2 };
int game_vk_composite_wanted(void);      /* default 0: no extra work, the picture as before */
void game_vk_composite(const Ps1VkFrame *f);
void game_vk_init(void);
void game_vk_close(void);

/* ---------------------------------------------------------------- the renderer's objects, for those passes */
VkPipelineCache pvk_pipeline_cache(void);
int pvk_scale(void);
VkShaderModule pvk_shader(const u32 *code, size_t size);
void pvk_make_image(int w, int h, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img,
                    VkDeviceMemory *mem, VkImageView *view);
void pvk_make_buffer(u32 size, VkBufferUsageFlags use, VkBuffer *b, VkDeviceMemory *m, u8 **map);   /* host visible, mapped */
void pvk_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);
void pvk_push_ds(VkCommandBuffer cb, VkPipelineLayout layout, u32 set, u32 n, const VkWriteDescriptorSet *w);
/* the vertex/fragment pipeline most passes want: a full-screen or vertex-buffer pass into one colour format, dynamic
   viewport and scissor, optional blend (src * one + dst * blend_dst), no depth; vertex input as given (may be none) */
typedef struct PvkPipe {
    VkShaderModule vs, fs;
    VkPipelineLayout layout;
    VkFormat color;
    int blend;                 /* 0 none; 1 alpha (src_alpha, 1 - src_alpha); 2 add (one, one) */
    VkPrimitiveTopology topo;  /* 0 = triangle strip */
    u32 vstride, nattr;
    const VkVertexInputAttributeDescription *attr;
    VkFormat depth;            /* 0: no depth attachment; else tested with depth_op and written */
    VkCompareOp depth_op;
    VkFormat color2;           /* 0: one colour attachment; else a second one (no blend) */
    u32 istride;               /* 0: no instance data; else binding 1 is per instance (attributes with .binding = 1) */
} PvkPipe;
VkPipeline pvk_pipeline(const PvkPipe *p);
