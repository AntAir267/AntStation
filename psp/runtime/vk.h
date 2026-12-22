#pragma once
#include "cpu.h"
typedef struct GeVert { float x, y, z, u, v; u32 color; float nx, ny, nz; } GeVert;
typedef struct VkTexRef VkTexRef;
typedef struct PipeKey {
    u8 topo;                /* 0 tris, 1 lines, 2 points */
    u8 blend, eq, src, dst; /* Vulkan factors */
    u8 mask;                /* colour write bits */
    u8 kill;                /* the shader may discard (an alpha test) */
    u8 logic;               /* a logic operation: VkLogicOp + 1, 0 none */
} PipeKey;
typedef struct DrawState {
    PipeKey key;
    int cull;               /* 0 none, 1 front, 2 back (Vulkan sense) */
    int ztest, zwrite, zfunc;
    int stest, sfunc, sfail, szfail, spass; u32 sref, smask, swrite;
    float blend_const[4];
    int sc_x1, sc_y1, sc_x2, sc_y2;
} DrawState;
void vk_init(int headless, int scale);
void vk_set_target(u32 fb, u32 stride, u32 fmt, int need_w, int need_h);
void vk_rt_size(float *w, float *h);
/* returns an opaque texture for level data (RGBA8), tightly packed, level 0 first */
VkTexRef *vk_tex_new(int w, int h, int levels, u8 *const *rgba);
int vk_tex_w(const VkTexRef *t);
int vk_upload_room(u32 bytes);
void vk_tex_free(VkTexRef *t);
/* a render target usable as a texture, or NULL. uvmul scales from pow2 texture space to the image */
VkTexRef *vk_rt_texture(u32 addr, int texw, int texh, float *uvmul);
int vk_rt_at(u32 addr);
void vk_sampler(int minf, int magf, int mip, int clampu, int clampv);
void vk_draw(const DrawState *d, const void *ubo, int ubosize, VkTexRef *tex,
             const GeVert *v, int nv, const u32 *idx, int ni);
void vk_present(u32 addr, u32 stride, u32 fmt);
void vk_shot(const char *path);
void vk_png(const char *path, const u8 *rgba, int w, int h);
void vk_rt_copy(u32 src, u32 sstride, int sx, int sy, u32 dst, u32 dstride, int dx, int dy, int w, int h, int bpp);
/* the CPU wrote guest VRAM here: a target at that address no longer holds the picture */
void vk_rt_forget(u32 addr, u32 bytes);
void vk_toggle_fullscreen(void);
/* Draw over a copy of a finished frame, so a screen shown for several vblanks never builds up on the
   game's own target. Returns the address to present, or the frame's own address if it has no target. */
u32 vk_overlay_begin(u32 addr, u32 stride, u32 fmt);
void vk_set_scale(float s);
void vk_set_native(int on);           /* render at the window's own size (a scale that needn't be whole) */
int vk_render_w(void);
int vk_render_h(void);
void vk_set_aniso(int level);
void vk_set_fullscreen(int on);
void vk_dump_rgba(const char *path, const u8 *rgba, int w, int h);
