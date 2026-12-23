/* PS1 layer: the picture, the window and input. Our own code; the Vulkan presenter and the PNG writer follow the
   PS2 layer's runtime/video.c (which follows the MCLR port's vk.c, public domain).

   Every field the display area of VRAM (GP1's start, ranges and depth: gpu_display) becomes an RGBA picture
   (15-bit colour scaled to 8 bits as c << 3 | c >> 2; 24-bit read as bytes), shown in the window (scaled to
   4:3 with black bars) and/or dumped as PNG (--dump DIR, every --dump-every fields, named by field). Headless
   (--headless, or no display) keeps no window. The VRAM itself can be dumped (--dump-vram FILE at the end, as
   1024x512 PNG; ps1-tests' reference images are VRAM pictures).

   Input, once a field: every controller through runtime/pads.c (merged onto port 1; PS2_VPADS scripts virtual
   pads for tests), the keyboard (arrows D-pad, Enter Start, Backspace Select, Z/Space Cross, X Circle, A Square,
   S Triangle, Q/E L1/R1, 1/3 L2/R2) and <PREFIX>_PAD_SCRIPT ("FIELD:BUTTON[:FIELDS[:EVERY]]", comma-separated;
   EVERY repeats the press from FIELD on) go to SIO0's pads (sio.c); its rumble motors go back to pads_rumble.
   The window runs on the guest thread (the run's thread in main.c) [guess: fine for SDL3 on X11/Wayland; macOS
   would need the main thread]. */
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#define VK13_DEFINE
#include "../../runtime/vk13.h"
#include "ant_vk.h"
#include "ant_util.h"
#include "gpu.h"
#include "vk_ps1.h"
#include "game.h"
#include "../../runtime/pads.h"

void sio_pad_set(int port, int connected, u16 buttons, const u8 sticks[4]);
void sio_pad_motors(int port, u8 *small, u8 *large);

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { ps1_logf("video: %s failed: %d\n", #x, r_); exit(3); } } while (0)

static int headless = 1;
float ps1_display_aspect = 4.0f / 3.0f;
static SDL_Window *win;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence fence;
static VkSemaphore acquired;
static VkPhysicalDeviceMemoryProperties memprops;
static VkBuffer stage; static VkDeviceMemory stage_mem; static u8 *stage_map;
static VkImage frame_img; static VkDeviceMemory frame_mem; static int frame_w, frame_h;

static const char *dump_dir;
static int dump_every, dump_count;
static u8 *rgba;
static int rgba_vk_size;
static u64 n_presented, n_dumped, n_rumble, rumble_small;
static u8 rumble_max;

static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i) & 1 && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    ps1_logf("video: no Vulkan memory type %#x\n", want);
    exit(3);
}

/* the instance, device and swapchain: AntTools' ant_vk.c, with the window (its surface) or headless for the Vulkan renderer.
   Features the renderer uses are turned on where the device has them (Vulkan 1.3 dynamic rendering and synchronization2,
   push descriptors, dual-source blending, depth bounds): ant_vk asks pick_features about each device before making it.
   <PREFIX>_VK_VALIDATE adds the Khronos validation layer, <PREFIX>_VK_DEVICE=<name part> picks the device (PREFIX: the
   game's env_prefix, else PS1, as ps1_genv). The swapchain is FIFO, made again on resize, out-of-date and a lost surface. */
Ps1Vk ps1vk;
static int vk_made, vk_renderer_ok;
static VkPhysicalDeviceVulkan13Features e13;
static VkPhysicalDeviceFeatures2 ef2;
static int pick_features(VkPhysicalDevice p, void *ctx) {
    (void)ctx;
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13 };
    vkGetPhysicalDeviceFeatures2(p, &f2);
    e13.dynamicRendering = f13.dynamicRendering; e13.synchronization2 = f13.synchronization2;
    memset(&ef2.features, 0, sizeof ef2.features);
    ef2.features.dualSrcBlend = f2.features.dualSrcBlend; ef2.features.depthBounds = f2.features.depthBounds;
    return 1;
}
static void vk_log(const char *line) { ps1_logf("video: %s\n", line); }
static void make_vk(void) {
    e13 = (VkPhysicalDeviceVulkan13Features){ .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    ef2 = (VkPhysicalDeviceFeatures2){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &e13 };
    static const char *const opt[] = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
    AntVkDesc d = { .app_name = "antstation-ps1", .window = win, .env_prefix = g_game.env_prefix ? g_game.env_prefix : "PS1",
                    .optional_ext = opt, .optional_ext_count = 1, .features = &ef2, .accept = pick_features };
    AntVk v;
    ant_vk_log(vk_log);
    if (!ant_vk_init(&d, &v)) { ps1_logf("video: no Vulkan device\n"); exit(3); }
    dev = v.device; queue = v.queue; qfam = v.queue_family; memprops = v.mem;
    ps1vk.inst = v.instance; ps1vk.phys = v.phys; ps1vk.dev = dev; ps1vk.queue = queue; ps1vk.qfam = qfam; ps1vk.mem = memprops;
    ps1vk.props = v.props;
    ps1_logf("video: GPU %s\n", ps1vk.props.deviceName);
    const int push = ant_vk_has_ext(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    ps1vk.dual_src = ef2.features.dualSrcBlend; ps1vk.depth_bounds = ef2.features.depthBounds;
    ps1vk.push_ds = push ? (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR") : NULL;
    const char *lacks = vk13_load(dev);
    vk_renderer_ok = push && e13.dynamicRendering && e13.synchronization2 && !lacks;
    if (lacks) ps1_logf("video: the driver has no %s\n", lacks);
    if (!vk_renderer_ok) ps1_logf("video: this device lacks what the Vulkan renderer needs (1.3 dynamic rendering, synchronization2, push descriptors)\n");
    vk_made = 1;
}
static void make_present_objects(void) {
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    VKC(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VKC(vkAllocateCommandBuffers(dev, &ai, &cmd));
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VKC(vkCreateFence(dev, &fi, NULL, &fence));
    VkSemaphoreCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VKC(vkCreateSemaphore(dev, &smi, NULL, &acquired));
}
float ps1_window_aspect(void) { const AntVkSwapchain *sc = ant_vk_sc(); return (headless || !sc->height) ? 16.0f / 9.0f : (float)sc->width / (float)sc->height; }

int video_vk_context(void) {
    if (!vk_made) {
        if (!headless) return 0;
        make_vk();
    }
    return vk_renderer_ok;
}

static int window_init(void) {
    if (!SDL_Init(SDL_INIT_VIDEO)) { ps1_logf("video: SDL: %s; running headless\n", SDL_GetError()); return 0; }
    win = SDL_CreateWindow(g_game.name ? g_game.name : "AntStation PS1", 640 * 2, 480 * 2, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!win) { ps1_logf("video: SDL window: %s; running headless\n", SDL_GetError()); return 0; }
    make_vk();
    make_present_objects();
    ant_vk_swapchain(1, 0, 0);
    return 1;
}

static void frame_resources(int w, int h) {
    if (w == frame_w && h == frame_h) return;
    vkDeviceWaitIdle(dev);
    if (frame_img) { vkDestroyImage(dev, frame_img, NULL); vkFreeMemory(dev, frame_mem, NULL); }
    if (stage) { vkDestroyBuffer(dev, stage, NULL); vkFreeMemory(dev, stage_mem, NULL); }
    const VkDeviceSize size = (VkDeviceSize)w * (VkDeviceSize)h * 4;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VKC(vkCreateBuffer(dev, &bi, NULL, &stage));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, stage, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VKC(vkAllocateMemory(dev, &ma, NULL, &stage_mem));
    VKC(vkBindBufferMemory(dev, stage, stage_mem, 0));
    VKC(vkMapMemory(dev, stage_mem, 0, size, 0, (void **)&stage_map));
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { (u32)w, (u32)h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VKC(vkCreateImage(dev, &ii, NULL, &frame_img));
    vkGetImageMemoryRequirements(dev, frame_img, &mr);
    ma.allocationSize = mr.size; ma.memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKC(vkAllocateMemory(dev, &ma, NULL, &frame_mem));
    VKC(vkBindImageMemory(dev, frame_img, frame_mem, 0));
    frame_w = w; frame_h = h;
}

static void barrier(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* the swapchain image: the picture in src (TRANSFER_SRC_OPTIMAL), scaled to 4:3 with black bars */
static void blit_present(VkImage src, int w, int h, u32 idx) {
    const AntVkSwapchain *sc = ant_vk_sc();
    const u32 swap_w = sc->width, swap_h = sc->height;
    VkImage dst = sc->images[idx];
    barrier(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    int dw = (int)swap_w, dh = (int)swap_h;
    const float asp = ps1_display_aspect > 0.5f ? ps1_display_aspect : 4.0f / 3.0f;   /* a game's widescreen: wider */
    if ((float)dw > (float)dh * asp) dw = (int)((float)dh * asp + 0.5f); else dh = (int)((float)dw / asp + 0.5f);
    const int ox = ((int)swap_w - dw) / 2, oy = ((int)swap_h - dh) / 2;
    VkImageBlit blit = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { ox, oy, 0 }, { ox + dw, oy + dh, 1 } } };
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}
static void submit_present(u32 idx) {
    VKC(vkEndCommandBuffer(cmd));
    VkPipelineStageFlags stage_w = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired, .pWaitDstStageMask = &stage_w,
        .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &ant_vk_sc()->ready[idx] };
    VKC(vkQueueSubmit(queue, 1, &si, fence));
    ant_vk_present(idx);
    n_presented++;
}
void video_present_vk(VkImage src, int w, int h) {
    if (headless) return;
    VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    u32 idx;
    if (!ant_vk_acquire(acquired, &idx)) { ant_vk_present(UINT32_MAX); return; }   /* none now: made again when it can be */
    VKC(vkResetFences(dev, 1, &fence));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cmd, &bi));
    barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    blit_present(src, w, h, idx);
    submit_present(idx);
}

static void present(const u8 *px, int w, int h) {
    VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    frame_resources(w, h);
    memcpy(stage_map, px, (size_t)w * (size_t)h * 4);
    u32 idx;
    if (!ant_vk_acquire(acquired, &idx)) { ant_vk_present(UINT32_MAX); return; }   /* none now: made again when it can be */
    VKC(vkResetFences(dev, 1, &fence));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cmd, &bi));
    barrier(frame_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (u32)w, (u32)h, 1 } };
    vkCmdCopyBufferToImage(cmd, stage, frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    barrier(frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    blit_present(frame_img, w, h, idx);
    submit_present(idx);
}

/* ---------------------------------------------------------------- PNG: AntTools' ant_png_write (stored deflate blocks, filter 0,
   written atomically; the alpha byte dropped) */
void video_write_png(const char *path, const u8 *px, int w, int h) {
    if (!ant_png_write(path, px, w, h, w * 4, ANT_PX_RGBA, 0)) ps1_logf("video: can't write %s\n", path);
}

static inline void c15(u8 *o, u16 c) {
    const u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    o[0] = (u8)(r << 3 | r >> 2); o[1] = (u8)(g << 3 | g >> 2); o[2] = (u8)(b << 3 | b >> 2); o[3] = 255;
}

void video_dump_vram(const char *path) {
    u8 *p = malloc(1024 * 512 * 4);
    for (int i = 0; i < 1024 * 512; i++) c15(p + i * 4, gpu_vram[i]);
    video_write_png(path, p, 1024, 512);
    free(p);
    ps1_logf("video: VRAM written to %s\n", path);
}

/* the display area as RGBA (w x h) */
static void picture(const GpuDisplay *d) {
    for (int y = 0; y < d->h; y++) {
        const int vy = (d->y + y) & 511;
        u8 *o = rgba + (size_t)y * (size_t)d->w * 4;
        if (!d->enabled) { memset(o, 0, (size_t)d->w * 4); for (int x = 0; x < d->w; x++) o[x * 4 + 3] = 255; continue; }
        if (d->depth24) {
            const u8 *row = (const u8 *)&gpu_vram[vy * 1024];
            for (int x = 0; x < d->w; x++) {
                const u32 bo = ((u32)d->x * 2 + (u32)x * 3);
                o[x * 4] = row[bo % 2048]; o[x * 4 + 1] = row[(bo + 1) % 2048]; o[x * 4 + 2] = row[(bo + 2) % 2048]; o[x * 4 + 3] = 255;
            }
        } else {
            for (int x = 0; x < d->w; x++) c15(o + x * 4, gpu_vram[vy * 1024 + ((d->x + x) & 1023)]);
        }
    }
}

/* ---------------------------------------------------------------- input */
static u16 key_bits(SDL_Keycode k) {
    switch (k) {
    case SDLK_BACKSPACE: return 1 << 0;  case SDLK_RETURN: return 1 << 3;
    case SDLK_UP: return 1 << 4;  case SDLK_RIGHT: return 1 << 5;  case SDLK_DOWN: return 1 << 6;  case SDLK_LEFT: return 1 << 7;
    case SDLK_1: return 1 << 8;   case SDLK_3: return 1 << 9;  case SDLK_Q: return 1 << 10;  case SDLK_E: return 1 << 11;
    case SDLK_S: return 1 << 12;  case SDLK_X: return 1 << 13; case SDLK_Z: case SDLK_SPACE: return 1 << 14;  case SDLK_A: return 1 << 15;
    }
    return 0;
}

typedef struct Step { u64 at, len, every; u16 bits; } Step;
static Step script[64];
static int script_n = -1;
static u16 button_bit(const char *n) {
    static const char *names[16] = { "select", "l3", "r3", "start", "up", "right", "down", "left",
                                     "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    for (int i = 0; i < 16; i++) if (!strcmp(n, names[i])) return (u16)(1 << i);
    ps1_logf("pad script: unknown button %s\n", n);
    return 0;
}
static u16 script_bits(u64 field) {
    if (script_n < 0) {
        script_n = 0;
        const char *e = ps1_genv("PAD_SCRIPT");
        if (e) {
            char buf[4096]; snprintf(buf, sizeof buf, "%s", e);
            for (char *tok = strtok(buf, ","); tok && script_n < 64; tok = strtok(NULL, ",")) {
                char name[32] = ""; unsigned long long at = 0, len = 6, every = 0;
                if (sscanf(tok, "%llu:%31[a-z0-9]:%llu:%llu", &at, name, &len, &every) >= 2)
                    script[script_n++] = (Step){ at, len, every, button_bit(name) };
            }
            ps1_logf("pad script: %d steps\n", script_n);
        }
    }
    u16 b = 0;
    for (int i = 0; i < script_n; i++) {
        const Step *s = &script[i];
        if (field < s->at) continue;
        const u64 t = s->every ? (field - s->at) % s->every : field - s->at;
        if (t < s->len) b |= s->bits;
    }
    return b;
}

static void input(void) {
    static u16 keys;
    static u8 last_small[2], last_large[2];
    static int refresh;
    if (!headless) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) { ps1_logf("video: window closed\n"); longjmp(ps1_exit_jmp, 1); }
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && !game_key((int)e.key.key, 1)) keys |= key_bits(e.key.key);
            if (e.type == SDL_EVENT_KEY_UP) { game_key((int)e.key.key, 0); keys &= (u16)~key_bits(e.key.key); }
        }
    }
    pads_tick((uint64_t)ps1_frames);
    const u16 sc = script_bits((u64)ps1_frames);
    for (int port = 0; port < 2; port++) {
        u16 b = 0; u8 st[4] = { 128, 128, 128, 128 }, pr[12];
        const int have = pads_read(port, &b, st, pr);
        if (port == 0) b |= keys | sc;
        game_pad(port, &b, st);                    /* a game's menu or a recording (game.h) */
        sio_pad_set(port, port == 0 || have, b, st);
        u8 sm, lg;
        sio_pad_motors(port, &sm, &lg);
        if (!ps1_rumble) sm = lg = 0;
        if (sm != last_small[port] || lg != last_large[port] || ((sm || lg) && refresh == 0)) {
            pads_rumble(port, sm ? 0xffff : 0, (u16)(lg * 257), (sm || lg) ? 250 : 0);
            if (sm != last_small[port] || lg != last_large[port]) { n_rumble++; if (lg > rumble_max) rumble_max = lg; if (sm) rumble_small++; }
            last_small[port] = sm; last_large[port] = lg;
        }
    }
    refresh = (refresh + 1) % 10;
}

/* ---------------------------------------------------------------- the interface */
void video_init(int want_headless, const char *dir, int every) {
    dump_dir = dir; dump_every = every > 0 ? every : 60;
    headless = want_headless || !window_init();
    if (headless) ps1_logf("video: headless%s%s\n", dump_dir ? ", frames to " : "", dump_dir ? dump_dir : "");
    rgba = malloc(1024 * 512 * 4);
    pads_init(headless);
}
int video_headless(void) { return headless; }

/* both renderers (--renderer both): at each dump field the Vulkan picture is dumped beside the software one
   (field_N_vk.png) and both VRAMs and pictures are compared pixel by pixel (scale 1) */
static u16 *cmp_vram;
static u8 *vk_rgba;
static u64 cmp_fields, cmp_same_pic, cmp_same_vram, cmp_pic_px, cmp_vram_px, cmp_max_pic;
static void compare(const GpuDisplay *d, int dump) {
    if (!cmp_vram) { cmp_vram = malloc(1024 * 512 * 2); vk_rgba = malloc((size_t)1024 * 512 * 4);   /* both: scale 1 */ }
    int w = 0, h = 0;
    gpu_vk_field(d, vk_rgba, &w, &h);
    gpu_vk_read_all(cmp_vram);
    u64 dv = 0, dp = 0;
    for (int i = 0; i < 1024 * 512; i++) dv += cmp_vram[i] != gpu_vram[i];
    if (w == d->w && h == d->h) for (int i = 0; i < w * h; i++) dp += memcmp(rgba + i * 4, vk_rgba + i * 4, 3) != 0;
    else dp = (u64)w * (u64)h;
    cmp_fields++; cmp_same_pic += !dp; cmp_same_vram += !dv; cmp_pic_px += dp; cmp_vram_px += dv;
    if (dp > cmp_max_pic) cmp_max_pic = dp;
    ps1_logf("vkcmp: field %d: picture %dx%d, %llu pixels differ (%.3f%%); VRAM %llu of 524288 halfwords differ\n", ps1_frames, d->w, d->h,
             (unsigned long long)dp, d->w * d->h ? 100.0 * (double)dp / (double)(d->w * d->h) : 0.0, (unsigned long long)dv);
    if (dump) {
        char path[1024];
        snprintf(path, sizeof path, "%s/field_%06d_vk.png", dump_dir, ps1_frames);
        video_write_png(path, vk_rgba, w, h);
    }
}

void video_field(void) {
    input();
    const int want_dump = dump_dir && ps1_frames % dump_every == 0 && dump_count < 2000;
    GpuDisplay d;
    const int over = game_picture_wanted() && (!headless || want_dump);   /* a game's menu: shown, or in the dumps headless */
    if (gpu_renderer == GPU_VK) {                  /* the Vulkan renderer alone: its picture (presented by gpu_vk_field) */
        gpu_display(&d);
        int w = 0, h = 0;
        if (!rgba_vk_size) { rgba = realloc(rgba, (size_t)1024 * 512 * 4 * (size_t)(gpu_vk_scale() * gpu_vk_scale())); rgba_vk_size = 1; }
        gpu_vk_hold_present = over;                /* the game's menu: read back, drawn over, shown from here */
        gpu_vk_field(&d, (want_dump || over) ? rgba : NULL, &w, &h);
        gpu_vk_hold_present = 0;
        if (over) { game_picture(rgba, w, h); if (!headless) present(rgba, w, h); }
        if (want_dump) {
            char path[1024];
            snprintf(path, sizeof path, "%s/field_%06d.png", dump_dir, ps1_frames);
            video_write_png(path, rgba, w, h);
            dump_count++;
            n_dumped++;
        }
        return;
    }
    if (gpu_renderer == GPU_BOTH && !want_dump) {  /* keep the Vulkan side's frames moving */
        gpu_display(&d);
        gpu_vk_field(&d, NULL, NULL, NULL);
        return;
    }
    if (headless && !want_dump) return;
    gpu_display(&d);
    picture(&d);
    if (gpu_renderer == GPU_BOTH) compare(&d, want_dump);
    if (over) game_picture(rgba, d.w, d.h);
    if (want_dump) {
        char path[1024];
        snprintf(path, sizeof path, "%s/field_%06d.png", dump_dir, ps1_frames);
        video_write_png(path, rgba, d.w, d.h);
        dump_count++;
        n_dumped++;
    }
    if (!headless && gpu_renderer != GPU_BOTH) present(rgba, d.w, d.h);
}

void video_stats(FILE *f) {
    if (cmp_fields)
        fprintf(f, "vkcmp: %llu fields compared: pictures identical in %llu, VRAM identical in %llu; %llu picture pixels and %llu VRAM "
                   "halfwords differed in all (worst picture %llu)\n", (unsigned long long)cmp_fields, (unsigned long long)cmp_same_pic,
                (unsigned long long)cmp_same_vram, (unsigned long long)cmp_pic_px, (unsigned long long)cmp_vram_px, (unsigned long long)cmp_max_pic);
    gpu_vk_stats(f);
    GpuDisplay d;
    gpu_display(&d);
    fprintf(f, "video: display %dx%d at %d,%d%s%s%s, %llu presented, %llu dumped\n", d.w, d.h, d.x, d.y, d.depth24 ? " 24-bit" : "",
            d.interlaced ? " interlaced" : "", d.enabled ? "" : " (off)", (unsigned long long)n_presented, (unsigned long long)n_dumped);
    if (n_rumble) fprintf(f, "rumble: %llu motor changes sent to the controllers (small motor on %llu times, large up to %u)%s\n",
                          (unsigned long long)n_rumble, (unsigned long long)rumble_small, rumble_max, ps1_rumble ? "" : " (rumble off)");
}
