/* The Vulkan back end's own objects, exported for a game's render passes, pipelines and shaders (AntStation Toolkit, PSP layer,
   v0.5.0). The toolkit knows nothing of what a game does with them: MCLR's glow, scene passes (reflections, headlights, mist,
   ambient occlusion, speed blur) and second city draw are built on these in its game folder. Everything here runs on the thread
   that draws (the GE's own one while game_ge_async() says so), between frame_begin and the present. */
#pragma once
#include "../../runtime/vk13.h"
#include "kernel.h"
#include "vk.h"
#include <vulkan/vulkan.h>
#include <math.h>
#include <stdlib.h>

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { LOG("vulkan: %s = %d", #x, r_); exit(1); } } while (0)
enum { VKG_FRAMES = 2 };            /* frames in flight */

struct VkTexRef {
    VkImage img; VkImageView view; VkDeviceMemory mem; int w, h;
    int is_rt;
};
/* a frame in flight: its command buffers (cmd draws, up uploads, run first) and streams; the uniform stream (ub, mapped at up_p)
   is written from uo, which moves on in steps of vkg_ubo_align() */
typedef struct VkgFrame {
    VkCommandBuffer cmd, up;
    VkFence fence;
    VkSemaphore acquire;
    VkBuffer vb, ib, ub, sb; VkDeviceMemory vm, im, um, smem; u8 *vp, *ip, *up_p, *sp;
    u32 vo, io, uo, so;
    /* things to free once this frame's fence has signalled */
    VkImage dead_img[256]; VkImageView dead_view[256]; VkDeviceMemory dead_mem[256]; int ndead;
    int used;
} VkgFrame;
/* a PSP framebuffer address's target, at the render scale (vkg_sc). layout/dlayout are the images' current layouts: a pass that
   moves them puts the new one here. dsamp: a depth-only view for sampling, made when game_target_depth(addr) says so. */
typedef struct VkgTarget {
    u32 addr, stride, fmt;
    int w, h;                 /* PSP pixels */
    VkImage color, depth; VkImageView cview, dview, dsamp; VkDeviceMemory cmem, dmem;
    VkImageLayout layout, dlayout;
    VkTexRef tex;
    VkTexRef snap;            /* a copy, for drawing into this target while sampling it */
    u64 last_used;
} VkgTarget;

VkDevice vkg_device(void);
VkPhysicalDevice vkg_physical(void);
VkPipelineCache vkg_pipeline_cache(void);       /* saved between runs (<user>/cache/pipelines.bin) */
VkPipelineLayout vkg_ge_layout(void);           /* the GE pipelines' layout: push descriptors, 0 uniforms, 1 and 2 textures */
VkgFrame *vkg_frame(void);
int vkg_frame_index(void);                      /* 0..VKG_FRAMES-1 */
VkgTarget *vkg_target(void);                    /* the target being drawn on, or NULL */
VkgTarget *vkg_target_at(u32 addr);             /* the target at a PSP address, or NULL */
int vkg_in_pass(void);
float vkg_scale(void);                          /* render scale: PSP pixels to ours */
static inline int vkg_sc(int v) { float s = vkg_scale(); return (int)lroundf(v * s); }
VkTexRef *vkg_white(void);                      /* 1x1 white */
u32 vkg_ubo_align(void);
int vkg_aniso_ok(void);                         /* samplerAnisotropy is on */
void vkg_push_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, u32 set, u32 n, const VkWriteDescriptorSet *w);
void vkg_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to);
void vkg_make_image(int w, int h, int levels, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem, VkImageView *view);
void vkg_defer_free(VkImage img, VkImageView view, VkDeviceMemory mem);   /* once this frame is done */
void vkg_start_pass(void);                      /* the current target's rendering, if not in it */
void vkg_end_pass(void);                        /* flushes waiting draws and ends the target's rendering */
void vkg_flush_draws(void);
void vkg_state_reset(void);                     /* after a pass of the game's own: the next GE draw sets all its state again */
void vkg_room(u32 vbytes, u32 ibytes, u32 ubytes);  /* make room in the streams (submits the frame so far if they're full) */
/* ge.frag's binding 2, for a game's own ge shaders (MCLR: road detail): bound on every draw, white with the draw's sampler until
   the game sets a texture and a sampler */
extern VkTexRef *g_vk_tex2;
extern VkSampler g_vk_samp2;
