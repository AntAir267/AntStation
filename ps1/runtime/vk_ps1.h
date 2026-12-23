/* PS1 layer: the Vulkan context video.c makes (windowed or headless) and the Vulkan renderer (gpu_vk.c) draws with.
   Our own code. */
#pragma once
#include <vulkan/vulkan.h>
#include "../../runtime/vk13.h"
#include "gpu.h"

typedef struct Ps1Vk {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    u32 qfam;
    VkPhysicalDeviceMemoryProperties mem;
    VkPhysicalDeviceProperties props;
    int dual_src, depth_bounds;          /* the features semi-transparency and the mask check use */
    PFN_vkCmdPushDescriptorSetKHR push_ds;
} Ps1Vk;
extern Ps1Vk ps1vk;
int video_vk_context(void);              /* the device, made when the window opens or (headless) on first use; 0 = none */
void video_present_vk(VkImage img, int w, int h);   /* the picture from gpu_vk.c (TRANSFER_SRC_OPTIMAL, RGBA8) */

/* gpu_vk.c, called by gpu.c (drawing state from gpu_env) and video.c */
int gpu_vk_init(int scale);
void gpu_vk_polygon(const u32 *w);
void gpu_vk_rect(const u32 *w);
void gpu_vk_line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int gouraud, int semi);
void gpu_vk_fill(u32 x, u32 y, u32 w, u32 h, u16 c);
void gpu_vk_upload(u32 x, u32 y, u32 w, u32 h, const u16 *px);  /* raw halfwords, mask rules applied on the GPU */
void gpu_vk_copy(u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h);
void gpu_vk_read(u32 x, u32 y, u32 w, u32 h, u16 *out);         /* VRAM -> the CPU (waits for the GPU) */
void gpu_vk_read_all(u16 *out);                                  /* the whole VRAM, native (1024 x 512) */
/* the end of a field: the display picture made; with rgba, read back into it (w x h at the render scale) */
void gpu_vk_field(const GpuDisplay *d, u8 *rgba, int *w, int *h);
extern int gpu_vk_hold_present;                                    /* 1: gpu_vk_field leaves presenting to video.c (a game menu over it) */
void gpu_vk_close(void);
void gpu_vk_stats(FILE *f);
int gpu_vk_scale(void);
