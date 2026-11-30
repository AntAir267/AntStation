/* Vulkan 1.3 back end for the GE: dynamic rendering, extended dynamic state, push descriptors.
   Each PSP framebuffer address gets a colour+depth target at the internal scale. */
#define _GNU_SOURCE
#include "kernel.h"
#include "vk.h"
#include "vk_game.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#include <stdlib.h>
#include <math.h>
#include <sys/stat.h>
#include "ge_vert.h"
#include "ge_frag.h"

static VkPipelineCache pcache;
static double pipe_ms, pipe_max_ms; static unsigned pipe_n;
enum { FRAMES = VKG_FRAMES, MAX_RT = 32, MAX_PIPES = 256, MAX_SAMP = 64 };
static const u32 STREAM_V = 48 << 20, STREAM_I = 16 << 20, STREAM_U = 16 << 20, STREAM_T = 128 << 20;

static int g_headless, g_native; static float g_scale = 2;
static inline int SC(int v) { return (int)lroundf(v * g_scale); }      /* PSP pixels to ours: the scale needn't be whole, to match the screen */
static SDL_Window *win;
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkSurfaceKHR surface;
static VkSwapchainKHR swap;
static VkImage swap_img[8];
static VkSemaphore swap_done[8];     /* one per image: presentation holds it until that image returns */
static u32 swap_n, swap_w, swap_h;
static VkFormat swap_fmt;
static VkPipelineLayout pl;
static VkDescriptorSetLayout dsl;
static VkShaderModule sm_v, sm_f;
static PFN_vkCmdPushDescriptorSetKHR push_ds;
static VkPhysicalDeviceMemoryProperties memprops;
static u32 ubo_align = 256;

typedef VkgFrame Frame;        /* vk_game.h */
static Frame frames[FRAMES];
static Frame *F;
static int frame_i;
static VkCommandPool pool;

typedef VkgTarget RT;           /* struct VkTexRef and VkgTarget: vk_game.h */
static RT rts[MAX_RT];
static RT *cur_rt;
static int in_pass;
static VkPipeline pipes[MAX_PIPES]; static PipeKey pipe_keys[MAX_PIPES]; static int npipes;
static VkSampler samplers[MAX_SAMP]; static u32 samp_keys[MAX_SAMP]; static int nsamp;
static VkSampler cur_samp;
static VkTexRef white;
static u64 frame_counter;
static const char *g_shot_path;
static int g_upload_used;
static int g_aniso = 1, g_aniso_ok;

static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    LOG("no vulkan memory type"); exit(1);
}
static void make_buffer(u32 size, VkBufferUsageFlags use, VkBuffer *b, VkDeviceMemory *m, u8 **map) {
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use};
    VKC(vkCreateBuffer(dev, &ci, NULL, b));
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, *b, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
        .memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VKC(vkAllocateMemory(dev, &ai, NULL, m));
    VKC(vkBindBufferMemory(dev, *b, *m, 0));
    VKC(vkMapMemory(dev, *m, 0, size, 0, (void **)map));
}
static void make_image(int w, int h, int levels, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem, VkImageView *view) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = {w, h, 1}, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = use, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VKC(vkCreateImage(dev, &ci, NULL, img));
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(dev, *img, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
        .memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VKC(vkAllocateMemory(dev, &ai, NULL, mem));
    VKC(vkBindImageMemory(dev, *img, *mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = {aspect, 0, levels, 0, 1}};
    VKC(vkCreateImageView(dev, &vi, NULL, view));
}
static void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .image = img, .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}
static void begin_cmd(VkCommandBuffer c) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VKC(vkBeginCommandBuffer(c, &bi));
}
static void last_valid_reset(void);
static void frame_begin(void) {
    F = &frames[frame_i];
    { extern double t_now(void), t_fence; double t0 = t_now(); if (F->used) VKC(vkWaitForFences(dev, 1, &F->fence, VK_TRUE, UINT64_MAX)); t_fence += t_now() - t0; }
    VKC(vkResetFences(dev, 1, &F->fence));
    for (int i = 0; i < F->ndead; i++) {
        if (F->dead_view[i]) vkDestroyImageView(dev, F->dead_view[i], NULL);
        if (F->dead_img[i]) vkDestroyImage(dev, F->dead_img[i], NULL);
        if (F->dead_mem[i]) vkFreeMemory(dev, F->dead_mem[i], NULL);
    }
    F->ndead = 0;
    F->vo = F->io = F->uo = F->so = 0;
    begin_cmd(F->up); begin_cmd(F->cmd);
    g_upload_used = 0;
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(F->cmd, 0, 1, &F->vb, &zero);
    vkCmdBindIndexBuffer(F->cmd, F->ib, 0, VK_INDEX_TYPE_UINT32);
    F->used = 1;
    in_pass = 0;
    last_valid_reset();
}
static void flush_draws(void);
static void end_pass(void) {
    if (in_pass) { flush_draws(); vkCmdEndRendering(F->cmd); in_pass = 0; }
}
static void rt_to_attach(RT *r) {
    if (r->layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        barrier(F->cmd, r->color, VK_IMAGE_ASPECT_COLOR_BIT, r->layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        r->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    if (r->dlayout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
        barrier(F->cmd, r->depth, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, r->dlayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        r->dlayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }
}
static void start_pass(void) {
    if (in_pass || !cur_rt) return;
    RT *r = cur_rt;
    rt_to_attach(r);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = r->cview,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingAttachmentInfo da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = r->dview,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {SC(r->w), SC(r->h)}}, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da, .pStencilAttachment = &da};
    vkCmdBeginRendering(F->cmd, &ri);
    in_pass = 1;
    VkViewport vp = {0, 0, (float)SC(r->w), (float)SC(r->h), 0, 1};
    vkCmdSetViewport(F->cmd, 0, 1, &vp);
    VkRect2D sc = {{0, 0}, {SC(r->w), SC(r->h)}};
    vkCmdSetScissor(F->cmd, 0, 1, &sc);
}

static void defer_free(VkImage img, VkImageView view, VkDeviceMemory mem);
/* ---- targets */
static RT *rt_find(u32 addr) {
    addr &= 0x3fffffff;
    for (int i = 0; i < MAX_RT; i++) if (rts[i].color && rts[i].addr == addr) return &rts[i];
    return NULL;
}
static void rt_create(RT *r, u32 addr, u32 stride, u32 fmt, int w, int h) {
    int sampled = game_target_depth(addr);     /* a game samples this one's depth in its own passes (MCLR: the scene) */
    r->addr = addr; r->stride = stride; r->fmt = fmt; r->w = w; r->h = h;
    make_image(SC(w), SC(h), 1, VK_FORMAT_R8G8B8A8_UNORM,
               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, &r->color, &r->cmem, &r->cview);
    make_image(SC(w), SC(h), 1, VK_FORMAT_D32_SFLOAT_S8_UINT,
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),   /* sampling can cost a target its depth compression */
               VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, &r->depth, &r->dmem, &r->dview);
    r->dsamp = VK_NULL_HANDLE;
    if (sampled) { VkImageViewCreateInfo dv = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = r->depth, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_D32_SFLOAT_S8_UINT, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
      VKC(vkCreateImageView(dev, &dv, NULL, &r->dsamp)); }
    r->layout = r->dlayout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* a fresh target starts black, far */
    rt_to_attach(r);
    VkClearValue cv = {0};
    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier(F->cmd, r->color, VK_IMAGE_ASPECT_COLOR_BIT, r->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(F->cmd, r->color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv.color, 1, &rng);
    r->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    r->tex.img = r->color; r->tex.view = r->cview; r->tex.w = w; r->tex.h = h; r->tex.is_rt = 1;
    TRACE("target %#x stride %d fmt %d size %dx%d", addr, stride, fmt, w, h);
}
static void defer_free(VkImage img, VkImageView view, VkDeviceMemory mem) {
    if (F->ndead >= 256) return;
    F->dead_img[F->ndead] = img; F->dead_view[F->ndead] = view; F->dead_mem[F->ndead] = mem; F->ndead++;
}
void vk_set_target(u32 fb, u32 stride, u32 fmt, int need_w, int need_h) {
    fb &= 0x3fffffff;
    RT *r = rt_find(fb);
    int w = need_w, h = need_h;
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (r && r->w >= w && r->h >= h) {
        if (r != cur_rt) { end_pass(); cur_rt = r; }
        r->stride = stride; r->fmt = fmt;
        r->last_used = frame_counter;
        return;
    }
    end_pass();
    if (r) {
        /* grow, keeping what was drawn */
        RT old = *r;
        int nw = old.w > w ? old.w : w, nh = old.h > h ? old.h : h;
        rt_create(r, fb, stride, fmt, nw, nh);
        barrier(F->cmd, old.color, VK_IMAGE_ASPECT_COLOR_BIT, old.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {SC(old.w), SC(old.h), 1}};
        vkCmdCopyImage(F->cmd, old.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        defer_free(old.color, old.cview, old.cmem);
        defer_free(old.depth, old.dview, old.dmem); if (old.dsamp) defer_free(VK_NULL_HANDLE, old.dsamp, VK_NULL_HANDLE);
    } else {
        for (int i = 0; i < MAX_RT && !r; i++) if (!rts[i].color) r = &rts[i];
        if (!r) {
            r = &rts[0];
            for (int i = 1; i < MAX_RT; i++) if (rts[i].last_used < r->last_used) r = &rts[i];
            defer_free(r->color, r->cview, r->cmem);
            defer_free(r->depth, r->dview, r->dmem); if (r->dsamp) defer_free(VK_NULL_HANDLE, r->dsamp, VK_NULL_HANDLE);
        }
        rt_create(r, fb, stride, fmt, w, h);
    }
    r->last_used = frame_counter;
    cur_rt = r;
}
#define OVERLAY_ADDR 0x04ff0000u
u32 vk_overlay_begin(u32 addr, u32 stride, u32 fmt) {
    addr &= 0x3fffffff;
    RT *src = rt_find(addr);
    if (!src) return addr;
    int w = src->w, h = src->h;
    end_pass();
    vk_set_target(OVERLAY_ADDR, stride, fmt, w, h);
    RT *dst = cur_rt;
    barrier(F->cmd, src->color, VK_IMAGE_ASPECT_COLOR_BIT, src->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    src->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier(F->cmd, dst->color, VK_IMAGE_ASPECT_COLOR_BIT, dst->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    dst->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {SC(w), SC(h), 1}};
    vkCmdCopyImage(F->cmd, src->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    return OVERLAY_ADDR;
}
void vk_rt_forget(u32 addr, u32 bytes) {
    addr &= 0x3fffffff;
    for (int i = 0; i < MAX_RT; i++) {
        RT *r = &rts[i];
        if (!r->color || r->addr < addr || r->addr >= addr + bytes) continue;
        end_pass();
        if (r == cur_rt) cur_rt = NULL;
        defer_free(r->color, r->cview, r->cmem);
        defer_free(r->depth, r->dview, r->dmem); if (r->dsamp) defer_free(VK_NULL_HANDLE, r->dsamp, VK_NULL_HANDLE);
        if (r->snap.img) defer_free(r->snap.img, r->snap.view, r->snap.mem);
        memset(r, 0, sizeof *r);
    }
}
void vk_rt_size(float *w, float *h) { *w = cur_rt ? cur_rt->w : 480; *h = cur_rt ? cur_rt->h : 272; }
int vk_rt_at(u32 addr) { return rt_find(addr) != NULL; }
VkTexRef *vk_rt_texture(u32 addr, int texw, int texh, float *uvmul) {
    RT *r = rt_find(addr);
    if (!r) return NULL;
    uvmul[0] = (float)texw / r->w; uvmul[1] = (float)texh / r->h;
    r->last_used = frame_counter;
    end_pass();
    if (r == cur_rt) {
        /* the GE reads the old pixels here; Vulkan can't sample an attachment, so sample a copy */
        int iw = SC(r->w), ih = SC(r->h);
        if (!r->snap.img || r->snap.w != r->w || r->snap.h != r->h) {
            if (r->snap.img) defer_free(r->snap.img, r->snap.view, r->snap.mem);
            make_image(iw, ih, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &r->snap.img, &r->snap.mem, &r->snap.view);
            r->snap.w = r->w; r->snap.h = r->h;
            barrier(F->cmd, r->snap.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        barrier(F->cmd, r->color, VK_IMAGE_ASPECT_COLOR_BIT, r->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        r->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier(F->cmd, r->snap.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {iw, ih, 1}};
        vkCmdCopyImage(F->cmd, r->color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->snap.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        barrier(F->cmd, r->snap.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return &r->snap;
    }
    if (r->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        barrier(F->cmd, r->color, VK_IMAGE_ASPECT_COLOR_BIT, r->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        r->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    return &r->tex;
}

/* ---- textures */
int vk_tex_w(const VkTexRef *t) { return t->w; }
int vk_upload_room(u32 bytes) { return F->so + bytes <= STREAM_T; }
VkTexRef *vk_tex_new(int w, int h, int levels, u8 *const *rgba) {
    VkTexRef *t = calloc(1, sizeof *t);
    t->w = w; t->h = h;
    make_image(w, h, levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, &t->img, &t->mem, &t->view);
    barrier(F->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    g_upload_used = 1;
    int lw = w, lh = h;
    for (int l = 0; l < levels; l++) {
        u32 size = lw * lh * 4;
        if (F->so + size > STREAM_T) { LOG("upload stream full"); break; }
        memcpy(F->sp + F->so, rgba[l], size);
        VkBufferImageCopy c = {.bufferOffset = F->so, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1}, .imageExtent = {lw, lh, 1}};
        vkCmdCopyBufferToImage(F->up, F->sb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        F->so += size;
        if (lw > 1) lw /= 2;
        if (lh > 1) lh /= 2;
    }
    barrier(F->up, t->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return t;
}
void vk_tex_free(VkTexRef *t) { defer_free(t->img, t->view, t->mem); free(t); }
void vk_sampler(int minf, int magf, int mip, int clampu, int clampv) {
    u32 key = (u32)minf | magf << 1 | mip << 2 | clampu << 4 | clampv << 5;
    for (int i = 0; i < nsamp; i++) if (samp_keys[i] == key) { cur_samp = samplers[i]; return; }
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = magf ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .minFilter = minf ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = (mip & 2) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = clampu ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeV = clampv ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = (mip & 1) ? 16.0f : 0.0f,
        .anisotropyEnable = g_aniso_ok && g_aniso > 1 && minf, .maxAnisotropy = (float)g_aniso};
    VKC(vkCreateSampler(dev, &ci, NULL, &cur_samp));
    if (nsamp < MAX_SAMP) { samp_keys[nsamp] = key; samplers[nsamp++] = cur_samp; }
}

/* ---- pipelines */
static VkPipeline get_pipe(const PipeKey *k) {
    for (int i = 0; i < npipes; i++) if (!memcmp(&pipe_keys[i], k, sizeof *k)) return pipes[i];
    if (npipes >= MAX_PIPES) { LOG("too many pipelines"); exit(1); }
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = sm_v, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = sm_f, .pName = "main"}};
    VkBool32 kill = k->kill; VkSpecializationMapEntry sme = {0, 0, sizeof kill};
    VkSpecializationInfo spi = {1, &sme, sizeof kill, &kill};
    st[1].pSpecializationInfo = &spi;
    VkVertexInputBindingDescription b = {0, sizeof(GeVert), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription at[4] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GeVert, x)}, {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GeVert, u)},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GeVert, color)}, {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(GeVert, nx)}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &b, .vertexAttributeDescriptionCount = 4, .pVertexAttributeDescriptions = at};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = k->topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : k->topo == 2 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = VK_TRUE, .polygonMode = VK_POLYGON_MODE_FILL, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba = {.blendEnable = k->blend, .srcColorBlendFactor = k->src, .dstColorBlendFactor = k->dst, .colorBlendOp = k->eq,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = k->mask};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = sizeof dyn / sizeof *dyn, .pDynamicStates = dyn};
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ren = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf,
        .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT, .stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT};
    VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ren, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pl};
    { u64 t0 = SDL_GetTicksNS(); VKC(vkCreateGraphicsPipelines(dev, pcache, 1, &ci, NULL, &pipes[npipes])); double ms = (SDL_GetTicksNS() - t0) / 1e6; pipe_ms += ms; if (ms > pipe_max_ms) pipe_max_ms = ms; pipe_n++; }
    pipe_keys[npipes] = *k;
    return pipes[npipes++];
}

static void flush_frame_if_full(u32 vb, u32 ib, u32 ub);
static void last_valid_reset(void);
/* draws waiting to go out as one: same state, consecutive vertices */
static u32 pend_voff, pend_ioff, pend_n, pend_vnext;
static void flush_draws(void) {
    if (pend_n) vkCmdDrawIndexed(F->cmd, pend_n, 1, pend_ioff / 4, pend_voff / sizeof(GeVert), 0);
    pend_n = 0;
}
static DrawState last_d; static VkPipeline last_pipe; static int last_valid;
static void last_valid_reset(void) { last_valid = 0; pend_n = 0; }
static VkSampler last_samp; static VkTexRef *last_tex;
static int draw_skip;           /* the current state's scissor is empty */
void vk_draw(const DrawState *d, const void *ubo, int ubosize, VkTexRef *tex, const GeVert *v, int nv, const u32 *idx, int ni) {
    if (!cur_rt || !ni) return;
    if (d) { flush_draws(); flush_frame_if_full(nv * sizeof(GeVert), ni * 4, ubosize + ubo_align); }
    else {
        /* more of the same */
        if (!in_pass || F->vo + nv * sizeof(GeVert) > STREAM_V || F->io + ni * 4 > STREAM_I) { LOG("merge without state"); return; }
        if (draw_skip) return;
        u32 base = (F->vo - pend_voff) / sizeof(GeVert);
        memcpy(F->vp + F->vo, v, nv * sizeof(GeVert)); F->vo += nv * sizeof(GeVert);
        u32 *o = (u32 *)(F->ip + F->io);
        for (int i = 0; i < ni; i++) o[i] = idx[i] + base;
        F->io += ni * 4;
        pend_n += ni;
        return;
    }
    u32 voff = F->vo, ioff = F->io;
    memcpy(F->vp + F->vo, v, nv * sizeof(GeVert)); F->vo += nv * sizeof(GeVert);
    memcpy(F->ip + F->io, idx, ni * 4); F->io += ni * 4;
    u32 uoff = F->uo;
    memcpy(F->up_p + uoff, ubo, ubosize);
    F->uo = (uoff + ubosize + ubo_align - 1) & ~(ubo_align - 1);
    if (!in_pass) start_pass();
    VkCommandBuffer c = F->cmd;
    VkPipeline pipe = get_pipe(&d->key);
    if (!last_valid || pipe != last_pipe) { vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); last_pipe = pipe; }
#define CHG(f) (!last_valid || last_d.f != d->f)
    if (CHG(cull)) vkCmdSetCullMode(c, d->cull == 0 ? VK_CULL_MODE_NONE : d->cull == 1 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT);
    int zte = d->ztest || d->zwrite, zop = d->ztest ? d->zfunc : VK_COMPARE_OP_ALWAYS;
    int lzte = last_d.ztest || last_d.zwrite, lzop = last_d.ztest ? last_d.zfunc : VK_COMPARE_OP_ALWAYS;
    if (!last_valid || zte != lzte) vkCmdSetDepthTestEnable(c, zte);
    if (CHG(zwrite)) vkCmdSetDepthWriteEnable(c, d->zwrite);
    if (!last_valid || zop != lzop) vkCmdSetDepthCompareOp(c, zop);
    if (CHG(stest)) vkCmdSetStencilTestEnable(c, d->stest);
    if (d->stest) {
        vkCmdSetStencilOp(c, VK_STENCIL_FACE_FRONT_AND_BACK, d->sfail, d->spass, d->szfail, d->sfunc);
        vkCmdSetStencilCompareMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, d->smask);
        vkCmdSetStencilWriteMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, d->swrite);
        vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, d->sref);
    }
    if (!last_valid || memcmp(last_d.blend_const, d->blend_const, sizeof d->blend_const)) vkCmdSetBlendConstants(c, d->blend_const);
    int x1 = SC(d->sc_x1), y1 = SC(d->sc_y1), x2 = SC((d->sc_x2 + 1)), y2 = SC((d->sc_y2 + 1));
    if (x2 > SC(cur_rt->w)) x2 = SC(cur_rt->w);
    if (y2 > SC(cur_rt->h)) y2 = SC(cur_rt->h);
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    last_d = *d; last_valid = 1;
    draw_skip = x2 <= x1 || y2 <= y1;
    if (draw_skip) return;
    VkRect2D sc = {{x1, y1}, {(u32)(x2 - x1), (u32)(y2 - y1)}};
    vkCmdSetScissor(c, 0, 1, &sc);
    VkTexRef *t = tex ? tex : &white;
    VkDescriptorBufferInfo bi = {F->ub, uoff, ubosize};
    VkDescriptorImageInfo ii = {cur_samp, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo i2 = {g_vk_samp2 ? g_vk_samp2 : cur_samp, (g_vk_tex2 ? g_vk_tex2 : &white)->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &i2}};
    push_ds(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 3, w);
    pend_voff = voff; pend_ioff = ioff; pend_n = ni;
}

/* ---- submit and present */
static void submit_frame(VkSemaphore wait, VkSemaphore signal) {
    end_pass();
    VKC(vkEndCommandBuffer(F->up));
    VKC(vkEndCommandBuffer(F->cmd));
    VkCommandBuffer cbs[2] = {F->up, F->cmd};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 2, .pCommandBuffers = cbs,
        .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = &wait, .pWaitDstStageMask = &stage,
        .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = &signal};
    VKC(vkQueueSubmit(queue, 1, &si, F->fence));
    frame_i = (frame_i + 1) % FRAMES;
}
static void flush_frame_if_full(u32 vb, u32 ib, u32 ub) {
    if (F->vo + vb <= STREAM_V && F->io + ib <= STREAM_I && F->uo + ub <= STREAM_U) return;
    LOG("stream buffers full: flushing mid-frame");
    submit_frame(VK_NULL_HANDLE, VK_NULL_HANDLE);
    frame_begin();
}
static void make_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VKC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
    u32 n = 8;
    VkSurfaceFormatKHR fmts[256]; u32 nf = 0;
    VKC(vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, NULL));
    if (nf > 256) nf = 256;
    { VkResult fr = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, fmts); if (fr != VK_SUCCESS && fr != VK_INCOMPLETE) { LOG("surface formats: %d", fr); exit(1); } }
    swap_fmt = fmts[0].format;
    for (u32 i = 0; i < nf; i++) if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) swap_fmt = fmts[i].format;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xffffffffu) { int w, h; SDL_GetWindowSizeInPixels(win, &w, &h); ext.width = w; ext.height = h; }
    swap_w = ext.width; swap_h = ext.height;
    u32 count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkPresentModeKHR modes[16]; u32 nm = 16, mode = VK_PRESENT_MODE_FIFO_KHR;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &nm, modes);
    for (u32 i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
    VkSwapchainKHR old = swap;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = count,
        .imageFormat = swap_fmt, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE, .oldSwapchain = old};
    VKC(vkCreateSwapchainKHR(dev, &ci, NULL, &swap));
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    swap_n = n;
    VKC(vkGetSwapchainImagesKHR(dev, swap, &swap_n, swap_img));
    VkSemaphoreCreateInfo smi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (u32 i = 0; i < swap_n; i++) if (!swap_done[i]) VKC(vkCreateSemaphore(dev, &smi, NULL, &swap_done[i]));
}
/* PNG with stored (uncompressed) blocks: enough for test shots */
static u32 crc_tab[256];
static u32 crc32_(u32 c, const u8 *p, size_t n) {
    if (!crc_tab[1]) for (u32 i = 0; i < 256; i++) { u32 x = i; for (int k = 0; k < 8; k++) x = x & 1 ? 0xedb88320u ^ (x >> 1) : x >> 1; crc_tab[i] = x; }
    c = ~c; while (n--) c = crc_tab[(c ^ *p++) & 255] ^ (c >> 8); return ~c;
}
static void be32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void png_chunk(FILE *f, const char *t, const u8 *d, u32 n) {
    u8 b[8]; be32(b, n); memcpy(b + 4, t, 4); fwrite(b, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    u32 c = crc32_(0, (const u8 *)t, 4); c = ~c;
    for (u32 i = 0; i < n; i++) c = crc_tab[(c ^ d[i]) & 255] ^ (c >> 8);
    be32(b, ~c); fwrite(b, 1, 4, f);
}
static void write_png(const char *path, const u8 *rgba, int w, int h, int stride, int bgr) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    static const u8 sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    u8 hdr[13]; be32(hdr, w); be32(hdr + 4, h); hdr[8] = 8; hdr[9] = 2; hdr[10] = hdr[11] = hdr[12] = 0;
    png_chunk(f, "IHDR", hdr, 13);
    size_t rowb = 1 + w * 3, total = rowb * h;
    size_t blocks = total / 65535 + 1;
    u8 *z = malloc(2 + total + blocks * 5 + 4), *o = z;
    *o++ = 0x78; *o++ = 1;
    u8 *raw = malloc(total);
    for (int y = 0; y < h; y++) {
        u8 *r = raw + y * rowb; *r++ = 0;
        const u8 *s = rgba + y * stride;
        for (int x = 0; x < w; x++, s += 4, r += 3) { r[0] = bgr ? s[2] : s[0]; r[1] = s[1]; r[2] = bgr ? s[0] : s[2]; }
    }
    u32 a = 1, b = 0;
    for (size_t i = 0; i < total; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < total; off += 65535) {
        size_t n = total - off < 65535 ? total - off : 65535;
        *o++ = off + n >= total; *o++ = n; *o++ = n >> 8; *o++ = ~n; *o++ = (~n) >> 8;
        memcpy(o, raw + off, n); o += n;
    }
    be32(o, (b << 16) | a); o += 4;
    png_chunk(f, "IDAT", z, (u32)(o - z));
    png_chunk(f, "IEND", NULL, 0);
    fclose(f); free(z); free(raw);
}
/* a texture over mid grey, for looking at atlases */
void vk_dump_rgba(const char *path, const u8 *rgba, int w, int h) {
    u8 *t = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h; i++) { int a = rgba[i * 4 + 3]; for (int k = 0; k < 3; k++) t[i * 4 + k] = (u8)((rgba[i * 4 + k] * a + 96 * (255 - a)) / 255); }
    write_png(path, t, w, h, w * 4, 0);
    free(t);
}
void vk_set_fullscreen(int on) { if (win) SDL_SetWindowFullscreen(win, on); }
/* A new scale needs new targets: the frame after this one redraws them. */
void vk_set_native(int on) { g_native = on; }
int vk_render_w(void) { return SC(480); }
int vk_render_h(void) { return SC(272); }
void vk_set_scale(float sc) {
    if (sc == g_scale || genv("SCALEF")) return;
    end_pass();
    for (int i = 0; i < MAX_RT; i++) {
        RT *r = &rts[i];
        if (!r->color) continue;
        defer_free(r->color, r->cview, r->cmem);
        defer_free(r->depth, r->dview, r->dmem); if (r->dsamp) defer_free(VK_NULL_HANDLE, r->dsamp, VK_NULL_HANDLE);
        if (r->snap.img) defer_free(r->snap.img, r->snap.view, r->snap.mem);
        memset(r, 0, sizeof *r);
    }
    cur_rt = NULL;
    g_scale = sc;
}
void vk_set_aniso(int level) {
    if (level == g_aniso) return;
    g_aniso = level;
    nsamp = 0;                /* old samplers stay valid for frames in flight; they're few, and kept */
}
void vk_toggle_fullscreen(void) {
    if (win) SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
}
void vk_shot(const char *path) { g_shot_path = path; }
/* A frame not backed by a target (video, CPU drawing): copy from guest VRAM to a temp image */
static VkImage vram_img; static VkImageView vram_view; static VkDeviceMemory vram_mem; static VkImageLayout vram_layout;
static void upload_vram(u32 addr, u32 stride, u32 fmt) {
    if (!vram_img) {
        make_image(512, 272, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &vram_img, &vram_mem, &vram_view);
        vram_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    u32 size = 512 * 272 * 4;
    if (F->so + size > STREAM_T) return;
    u32 *dst = (u32 *)(F->sp + F->so);
    const u8 *src = HP(addr);
    int bpp = fmt == 3 ? 4 : 2;
    for (int y = 0; y < 272; y++) {
        const u8 *s = src + y * stride * bpp;
        for (int x = 0; x < 512; x++) {
            u32 o;
            if (x >= (int)stride) o = 0xff000000u;
            else if (bpp == 4) { memcpy(&o, s + x * 4, 4); o |= 0xff000000u; }
            else {
                u16 p; memcpy(&p, s + x * 2, 2);
                u32 r, g, b;
                if (fmt == 0) { r = p & 31; g = (p >> 5) & 63; b = p >> 11; r = r * 255 / 31; g = g * 255 / 63; b = b * 255 / 31; }
                else if (fmt == 1) { r = (p & 31) * 255 / 31; g = ((p >> 5) & 31) * 255 / 31; b = ((p >> 10) & 31) * 255 / 31; }
                else { r = (p & 15) * 17; g = ((p >> 4) & 15) * 17; b = ((p >> 8) & 15) * 17; }
                o = r | g << 8 | b << 16 | 0xff000000u;
            }
            dst[y * 512 + x] = o;
        }
    }
    barrier(F->up, vram_img, VK_IMAGE_ASPECT_COLOR_BIT, vram_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c = {.bufferOffset = F->so, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {512, 272, 1}};
    vkCmdCopyBufferToImage(F->up, F->sb, vram_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    barrier(F->up, vram_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vram_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    F->so += size;
}
void vk_png(const char *path, const u8 *rgba, int w, int h) { write_png(path, rgba, w, h, w * 4, 0); }
void vk_present(u32 addr, u32 stride, u32 fmt) {
    game_present();             /* MCLR: its watchers' frame end */
    if (g_native && !g_headless && swap_w) {
        float want = (float)swap_w / 480; if (want > (float)swap_h / 272) want = (float)swap_h / 272;
        if (fabsf(want - g_scale) > 0.001f) vk_set_scale(want);
    }
    addr &= 0x3fffffff;
    RT *r = rt_find(addr);
    end_pass();
    VkImage src; int sw, sh;
    if (r) {
        barrier(F->cmd, r->color, VK_IMAGE_ASPECT_COLOR_BIT, r->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        r->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        src = r->color; sw = SC(480); sh = SC(272);
        if (SC(r->w) < sw) sw = SC(r->w);
        if (SC(r->h) < sh) sh = SC(r->h);
    } else {
        upload_vram(addr, stride, fmt);
        if (!vram_img) return;
        src = vram_img; sw = 480; sh = 272;
    }
    /* test shot: read the frame back */
    static VkBuffer shot_buf; static VkDeviceMemory shot_mem; static u8 *shot_p;
    const char *shot = g_shot_path;
    int game_read = game_frame_wanted();        /* a game's own look at the frame (MCLR's image watcher) */
    if (shot || game_read) {
        if (!shot_buf) make_buffer(2880 * 1632 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &shot_buf, &shot_mem, &shot_p);
        VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {sw, sh, 1}};
        vkCmdCopyImageToBuffer(F->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_buf, 1, &c);
        g_shot_path = NULL;
    }
    u32 si = 0;
    VkResult ar = VK_ERROR_OUT_OF_DATE_KHR;
    if (!g_headless) {
        ar = vkAcquireNextImageKHR(dev, swap, UINT64_MAX, F->acquire, VK_NULL_HANDLE, &si);
        if (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR) {
            VkImage dst = swap_img[si];
            barrier(F->cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue black = {{0, 0, 0, 1}};
            VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(F->cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
            /* fit 480:272, centred */
            int dw = swap_w, dh = swap_w * 272 / 480;
            if (dh > (int)swap_h) { dh = swap_h; dw = swap_h * 480 / 272; }
            int dx = (swap_w - dw) / 2, dy = (swap_h - dh) / 2;
            VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {sw, sh, 1}},
                             {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
            /* at the screen's own size nothing is resampled, so nothing softens */
            vkCmdBlitImage(F->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, sw == dw && sh == dh ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
            barrier(F->cmd, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        }
    }
    int ok = ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR;
    Frame *done = F;
    submit_frame(ok ? done->acquire : VK_NULL_HANDLE, ok ? swap_done[si] : VK_NULL_HANDLE);
    if (ok) {
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &swap_done[si], .swapchainCount = 1, .pSwapchains = &swap, .pImageIndices = &si};
        VkResult pr = vkQueuePresentKHR(queue, &pi);
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) { vkQueueWaitIdle(queue); make_swapchain(); }
    } else if (!g_headless) { vkQueueWaitIdle(queue); make_swapchain(); }
    if (shot || game_read) {
        { extern double t_now(void), t_fence; double t0 = t_now(); VKC(vkWaitForFences(dev, 1, &done->fence, VK_TRUE, UINT64_MAX)); t_fence += t_now() - t0; }
        if (shot) write_png(shot, shot_p, sw, sh, sw * 4, 0);
        if (game_read) game_frame(shot_p, sw, sh);
    }
    frame_counter++;
    frame_begin();
}

/* Compiled pipelines stay in <user>/cache/pipelines.bin from run to run. The cache's header names the device and driver, and Vulkan ignores one from another. */
char g_vk_cache_dir[1024];
static size_t pcache_loaded;
void vk_pcache_save(void) {
    if (!pcache) return;
    LOG("vk: %u pipelines made, %.1f ms in all (slowest %.1f ms); the cache had %lu bytes at start", pipe_n, pipe_ms, pipe_max_ms, (unsigned long)pcache_loaded);
    size_t n = 0;
    if (vkGetPipelineCacheData(dev, pcache, &n, NULL) != VK_SUCCESS || !n) return;
    void *d = malloc(n);
    char p[1100], tmp[1110];
    snprintf(p, sizeof p, "%s/pipelines.bin", g_vk_cache_dir); snprintf(tmp, sizeof tmp, "%s.new", p);
    FILE *f = d && vkGetPipelineCacheData(dev, pcache, &n, d) == VK_SUCCESS ? fopen(tmp, "wb") : NULL;
    if (f) { int ok = fwrite(d, 1, n, f) == n; if (fclose(f) == 0 && ok) rename(tmp, p); }
    free(d);
}
static void pcache_open(void) {
    void *d = NULL; char p[1100];
    if (!g_vk_cache_dir[0]) return;
    mkdir(g_vk_cache_dir, 0755);
    snprintf(p, sizeof p, "%s/pipelines.bin", g_vk_cache_dir);
    FILE *f = fopen(p, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 0 && (d = malloc((size_t)n)) && fread(d, 1, (size_t)n, f) == (size_t)n) pcache_loaded = (size_t)n;
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = pcache_loaded, .pInitialData = pcache_loaded ? d : NULL};
    if (vkCreatePipelineCache(dev, &ci, NULL, &pcache) != VK_SUCCESS) {
        pcache_loaded = 0; ci.initialDataSize = 0; ci.pInitialData = NULL;
        if (vkCreatePipelineCache(dev, &ci, NULL, &pcache) != VK_SUCCESS) pcache = VK_NULL_HANDLE;
    }
    free(d);
}
void vk_init(int headless, int scale) {
    g_headless = headless; g_scale = scale; { const char *e = genv("SCALEF"); if (e) g_scale = atof(e); }
    u32 nx = 0; const char *const *sx = NULL;
    if (!headless) {
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "");
        if (!SDL_Init(SDL_INIT_VIDEO)) { LOG("SDL video: %s", SDL_GetError()); exit(1); }
        win = SDL_CreateWindow(g_game.name, 480 * 3, 272 * 3, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!win) { LOG("SDL window: %s", SDL_GetError()); exit(1); }
        sx = SDL_Vulkan_GetInstanceExtensions(&nx);
    }
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = g_game.app_id, .apiVersion = VK_API_VERSION_1_3};
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    int validate = genv("VK_VALIDATE") != NULL;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = nx, .ppEnabledExtensionNames = sx,
        .enabledLayerCount = validate, .ppEnabledLayerNames = layers};
    VKC(vkCreateInstance(&ici, NULL, &inst));
    VkPhysicalDevice pd[8]; u32 npd = 8;
    VKC(vkEnumeratePhysicalDevices(inst, &npd, pd));
    int software = genv("VK_SOFTWARE") != NULL;
    phys = VK_NULL_HANDLE;
    for (u32 i = 0; i < npd; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
        int cpu = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        if (software ? cpu : !cpu) { phys = pd[i]; LOG("GPU: %s", p.deviceName); ubo_align = (u32)p.limits.minUniformBufferOffsetAlignment; break; }
    }
    if (!phys) { LOG("no Vulkan device"); exit(1); }
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    u32 nq = 16; VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    for (u32 i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    if (!headless && !SDL_Vulkan_CreateSurface(win, inst, NULL, &surface)) { LOG("surface: %s", SDL_GetError()); exit(1); }
    float prio = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfam, .queueCount = 1, .pQueuePriorities = &prio};
    const char *dx[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
    f2.features.depthClamp = VK_TRUE;
    { VkPhysicalDeviceFeatures have; vkGetPhysicalDeviceFeatures(phys, &have); g_aniso_ok = have.samplerAnisotropy; f2.features.samplerAnisotropy = have.samplerAnisotropy; }
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = headless ? 1 : 2, .ppEnabledExtensionNames = dx};
    VKC(vkCreateDevice(phys, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    pcache_open();
    push_ds = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
    VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof ge_vert, .pCode = ge_vert};
    VKC(vkCreateShaderModule(dev, &si, NULL, &sm_v));
    si.codeSize = sizeof ge_frag; si.pCode = ge_frag;
    VKC(vkCreateShaderModule(dev, &si, NULL, &sm_f));
    /* binding 2: a second texture for a game's own ge shaders (vk_game.h g_vk_tex2); the toolkit's never read it */
    VkDescriptorSetLayoutBinding bs[3] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = bs};
    VKC(vkCreateDescriptorSetLayout(dev, &dl, NULL, &dsl));
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
    VKC(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam};
    VKC(vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    VkSemaphoreCreateInfo smi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (int i = 0; i < FRAMES; i++) {
        Frame *f = &frames[i];
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
        VkCommandBuffer cb[2]; VKC(vkAllocateCommandBuffers(dev, &ai, cb));
        f->cmd = cb[0]; f->up = cb[1];
        VKC(vkCreateFence(dev, &fi, NULL, &f->fence));
        VKC(vkCreateSemaphore(dev, &smi, NULL, &f->acquire));
        make_buffer(STREAM_V, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &f->vb, &f->vm, &f->vp);
        make_buffer(STREAM_I, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &f->ib, &f->im, &f->ip);
        make_buffer(STREAM_U, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &f->ub, &f->um, &f->up_p);
        make_buffer(STREAM_T, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &f->sb, &f->smem, &f->sp);
    }
    if (!headless) make_swapchain();
    frame_begin();
    static u8 whitepx[4] = {255, 255, 255, 255};
    u8 *const lv[1] = {whitepx};
    VkTexRef *w = vk_tex_new(1, 1, 1, lv);
    white = *w; free(w);
    vk_sampler(1, 1, 0, 1, 1);
}

/* ---- exported to a game's own passes (vk_game.h) */
VkTexRef *g_vk_tex2; VkSampler g_vk_samp2;
VkDevice vkg_device(void) { return dev; }
VkPhysicalDevice vkg_physical(void) { return phys; }
VkPipelineCache vkg_pipeline_cache(void) { return pcache; }
VkPipelineLayout vkg_ge_layout(void) { return pl; }
VkgFrame *vkg_frame(void) { return F; }
int vkg_frame_index(void) { return frame_i; }
VkgTarget *vkg_target(void) { return cur_rt; }
VkgTarget *vkg_target_at(u32 addr) { return rt_find(addr); }
int vkg_in_pass(void) { return in_pass; }
float vkg_scale(void) { return g_scale; }
VkTexRef *vkg_white(void) { return &white; }
u32 vkg_ubo_align(void) { return ubo_align; }
int vkg_aniso_ok(void) { return g_aniso_ok; }
void vkg_push_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, u32 set, u32 n, const VkWriteDescriptorSet *w) { push_ds(cb, bp, layout, set, n, w); }
void vkg_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) { barrier(cb, img, aspect, from, to); }
void vkg_make_image(int w, int h, int levels, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem, VkImageView *view) { make_image(w, h, levels, fmt, use, aspect, img, mem, view); }
void vkg_defer_free(VkImage img, VkImageView view, VkDeviceMemory mem) { defer_free(img, view, mem); }
void vkg_start_pass(void) { start_pass(); }
void vkg_end_pass(void) { end_pass(); }
void vkg_flush_draws(void) { flush_draws(); }
void vkg_state_reset(void) { last_valid_reset(); }
void vkg_room(u32 vbytes, u32 ibytes, u32 ubytes) { flush_frame_if_full(vbytes, ibytes, ubytes); }
