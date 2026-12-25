/* The window and the Vulkan presenter. For now it shows one RGBA image per frame, scaled to fit
   with black bars (movies; later the GS renderer's output goes through the same swapchain).
   Headless (--headless, or no display) it keeps no window and can dump frames as PNG.
   The instance, device and swapchain come from AntTools' vk/ant_vk.c. */
#define _GNU_SOURCE
#include <string.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#include "ant_vk.h"
#include "ant_util.h"
#include "kernel.h"
#include "video.h"
#include "movie.h"
#include "pad.h"
#include "pads.h"
#include "game.h"

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) fatal("%s failed: %d", #x, r_); } while (0)

static int headless;
static SDL_Window *win;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence fence;
static VkSemaphore acquired;
static VkPhysicalDeviceMemoryProperties memprops;

/* the uploaded frame */
static VkBuffer stage; static VkDeviceMemory stage_mem; static u8 *stage_map; static u32 stage_size;
static VkImage frame_img; static VkDeviceMemory frame_mem; static int frame_w, frame_h;

static const char *dump_dir;
static int dump_every, dump_count;

static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i) & 1 && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    fatal("no Vulkan memory type %#x", want);
}

static void vk_log(const char *line) { LOG("%s", line); }
float g_video_aspect = 4.0f / 3.0f;

static void video_init_window(int want_headless, const char *dump, int every) {
    dump_dir = dump; dump_every = every > 0 ? every : 1;
    headless = want_headless;
    if (headless) { LOG("video: headless"); return; }
    if (!SDL_Init(SDL_INIT_VIDEO)) { LOG("SDL video: %s; running headless", SDL_GetError()); headless = 1; return; }
    /* PS2_WINDOW=WIDTHxHEIGHT (320x240 to 7680x4320); PS2_FULLSCREEN=1 */
    int ww = 640 * 2, wh = 448 * 2, aw, ah;
    const char *ws = getenv("PS2_WINDOW"), *fs = getenv("PS2_FULLSCREEN");
    if (ws && sscanf(ws, "%dx%d", &aw, &ah) == 2 && aw >= 320 && aw <= 7680 && ah >= 240 && ah <= 4320) { ww = aw; wh = ah; }
    win = SDL_CreateWindow(g_game.name ? g_game.name : "AntStation", ww, wh,
        SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | (fs && fs[0] == '1' ? SDL_WINDOW_FULLSCREEN : 0));
    if (!win) fatal("SDL window: %s", SDL_GetError());
    /* PS2_VK_VALIDATE / PS2_VK_DEVICE=<name part>; TXR0_VK_VALIDATE, the old name, still works */
    const char *tv = getenv("TXR0_VK_VALIDATE");
    AntVkDesc d = { .app_name = g_game.name ? g_game.name : "AntStation", .api_version = VK_API_VERSION_1_1, .window = win,
                    .env_prefix = "PS2", .validation = tv != NULL };
    AntVk v;
    ant_vk_log(vk_log);
    if (!ant_vk_init(&d, &v)) fatal("no Vulkan device for the window");
    dev = v.device; queue = v.queue; qfam = v.queue_family; memprops = v.mem;
    LOG("GPU: %s", v.props.deviceName);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    VKC(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VKC(vkAllocateCommandBuffers(dev, &ai, &cmd));
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VKC(vkCreateFence(dev, &fi, NULL, &fence));
    VkSemaphoreCreateInfo smi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VKC(vkCreateSemaphore(dev, &smi, NULL, &acquired));
    /* Not plain FIFO: a game shows 59.94 pictures a second, so on a 60 Hz screen a full queue
       takes about 17 s to give back one place, and every present until then blocks the game. */
    ant_vk_swapchain(ANT_VK_MAILBOX_ELSE_FIFO, 0, 0);
}

static void frame_resources(int w, int h) {
    if (w == frame_w && h == frame_h) return;
    vkDeviceWaitIdle(dev);
    if (frame_img) { vkDestroyImage(dev, frame_img, NULL); vkFreeMemory(dev, frame_mem, NULL); }
    if (stage) { vkDestroyBuffer(dev, stage, NULL); vkFreeMemory(dev, stage_mem, NULL); }
    stage_size = (u32)w * h * 4;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = stage_size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VKC(vkCreateBuffer(dev, &bi, NULL, &stage));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, stage, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VKC(vkAllocateMemory(dev, &ma, NULL, &stage_mem));
    VKC(vkBindBufferMemory(dev, stage, stage_mem, 0));
    VKC(vkMapMemory(dev, stage_mem, 0, stage_size, 0, (void **)&stage_map));
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VKC(vkCreateImage(dev, &ii, NULL, &frame_img));
    vkGetImageMemoryRequirements(dev, frame_img, &mr);
    ma.allocationSize = mr.size; ma.memoryTypeIndex = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VKC(vkAllocateMemory(dev, &ma, NULL, &frame_mem));
    VKC(vkBindImageMemory(dev, frame_img, frame_mem, 0));
    frame_w = w; frame_h = h;
}

void video_init(int want_headless, const char *dump, int every) {
    video_init_window(want_headless, dump, every);
    pads_init(headless);                /* controllers (pads.c): after SDL is up, or headless */
}

static void barrier(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* PNG of an RGBA picture (alpha dropped): AntTools' ant_png_write (stored deflate blocks, filter 0, written atomically) */
void video_write_png(const char *path, const u8 *rgba, int w, int h) {
    if (!ant_png_write(path, rgba, w, h, w * 4, ANT_PX_RGBA, 0)) LOG("video: can't write %s", path);
}

/* Show an RGBA image (w x h, 4:3 picture) this frame. */
void video_present_rgba(const u8 *rgba, int w, int h) {
    static u64 n;
    n++;
    if (dump_dir && n % dump_every == 0 && dump_count < 1000) {
        char path[1024]; snprintf(path, sizeof path, "%s/frame_%05llu.png", dump_dir, (unsigned long long)n);
        video_write_png(path, rgba, w, h); dump_count++;
    }
    if (headless) return;
    VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    frame_resources(w, h);
    memcpy(stage_map, rgba, (size_t)w * h * 4);
    u32 idx;
    if (!ant_vk_acquire(acquired, &idx)) { ant_vk_present(UINT32_MAX); return; }   /* none now: made again when it can be */
    const AntVkSwapchain *sc = ant_vk_sc();
    const u32 swap_w = sc->width, swap_h = sc->height;
    VKC(vkResetFences(dev, 1, &fence));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cmd, &bi));
    barrier(frame_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    vkCmdCopyBufferToImage(cmd, stage, frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    barrier(frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImage dst = sc->images[idx];
    barrier(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    /* the picture in its own shape (4:3 unless the game says otherwise), letterboxed or pillarboxed */
    float aspect = movie_active() || !(g_video_aspect > 0.5f && g_video_aspect < 8.0f) ? 4.0f / 3.0f : g_video_aspect;
    int dw = swap_w, dh = swap_h;
    if ((float)dw > (float)dh * aspect) dw = (int)((float)dh * aspect + 0.5f); else dh = (int)((float)dw / aspect + 0.5f);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int ox = ((int)swap_w - dw) / 2, oy = ((int)swap_h - dh) / 2;
    VkImageBlit blit = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { ox, oy, 0 }, { ox + dw, oy + dh, 1 } } };
    vkCmdBlitImage(cmd, frame_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VKC(vkEndCommandBuffer(cmd));
    VkPipelineStageFlags stage_w = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired, .pWaitDstStageMask = &stage_w,
        .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &sc->ready[idx] };
    VKC(vkQueueSubmit(queue, 1, &si, fence));
    ant_vk_present(idx);                /* (the window's size checked here: Wayland reports no resize) */
}

/* Keyboard for now (controllers come with the shared pad code): arrows = D-pad, Enter = Start,
   Backspace = Select, Z/Space = Cross, X = Circle, A = Square, S = Triangle, Q/E = L1/R1,
   1/3 = L2/R2. Bits as in pad.h. */
static u16 key_bits(SDL_Keycode k) {
    switch (k) {
    case SDLK_BACKSPACE: return 1 << 0;  case SDLK_RETURN: return 1 << 3;
    case SDLK_UP: return 1 << 4;  case SDLK_RIGHT: return 1 << 5;  case SDLK_DOWN: return 1 << 6;  case SDLK_LEFT: return 1 << 7;
    case SDLK_1: return 1 << 8;   case SDLK_3: return 1 << 9;  case SDLK_Q: return 1 << 10;  case SDLK_E: return 1 << 11;
    case SDLK_S: return 1 << 12;  case SDLK_X: return 1 << 13; case SDLK_Z: case SDLK_SPACE: return 1 << 14;  case SDLK_A: return 1 << 15;
    }
    return 0;
}

/* Scripted pad for tests: PS2_PAD_SCRIPT="FRAME:BUTTON[:FRAMES],..." holds BUTTON (start, select,
   cross, circle, square, triangle, up, down, left, right, l1, r1, l2, r2, l3, r3) from VBLANK
   FRAME for FRAMES (default 6) VBLANKs, on top of the keyboard; works headless too. */
typedef struct ScriptStep { u64 at, len; u16 bits; } ScriptStep;
static ScriptStep script[64];
static int script_n = -1;
static u64 vblanks;

static u16 button_bit(const char *n) {
    static const char *names[16] = { "select", "l3", "r3", "start", "up", "right", "down", "left",
                                     "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square" };
    for (int i = 0; i < 16; i++) if (!strcmp(n, names[i])) return (u16)(1 << i);
    LOG("PS2_PAD_SCRIPT: unknown button %s", n);
    return 0;
}

static void load_script(void) {
    script_n = 0;
    const char *e = getenv("PS2_PAD_SCRIPT");
    if (!e) return;
    char buf[2048]; snprintf(buf, sizeof buf, "%s", e);
    for (char *tok = strtok(buf, ","); tok && script_n < 64; tok = strtok(NULL, ",")) {
        char name[32] = ""; unsigned long long at = 0, len = 6;
        if (sscanf(tok, "%llu:%31[a-z0-9]:%llu", &at, name, &len) >= 2)
            script[script_n++] = (ScriptStep){ at, len, button_bit(name) };
    }
    LOG("pad script: %d steps", script_n);
}

static u16 script_bits(void) {
    if (script_n < 0) load_script();
    u16 b = 0;
    for (int i = 0; i < script_n; i++)
        if (vblanks >= script[i].at && vblanks < script[i].at + script[i].len) b |= script[i].bits;
    return b;
}

/* Test switch PS2_WATCH="ADDR[,ADDR...]" (hex): log each watched 32-bit guest word when it changes,
   with the VBLANK number. */
static void watch(void) {
    static int n = -1; static u32 addr[16], last[16];
    if (n < 0) {
        n = 0;
        const char *e = getenv("PS2_WATCH");
        for (const char *p = e; p && *p && n < 16; ) { addr[n] = (u32)strtoul(p, (char **)&p, 16); last[n] = ~0u - 1; n++; if (*p == ',') p++; else break; }
    }
    for (int i = 0; i < n; i++) {
        u32 *p = guest_ptr(addr[i]);
        if (p && *p != last[i]) { LOG("watch %llu: [%08x] = %08x", (unsigned long long)vblanks, addr[i], *p); last[i] = *p; }
    }
}

/* Test switch PS2_RAMDUMP="FRAME,FRAME..." (+ PS2_RAMDUMP_DIR, default work): write the 32 MB of EE
   RAM to DIR/ram_FRAME.bin at those VBLANKs, to diff game state between moments. */
static void ramdump(void) {
    const char *e = getenv("PS2_RAMDUMP");
    if (!e) return;
    for (const char *p = e; *p; ) {
        unsigned long long f = strtoull(p, (char **)&p, 10);
        if (f == vblanks) {
            const char *dir = getenv("PS2_RAMDUMP_DIR"); if (!dir) dir = "work";
            char path[1024]; snprintf(path, sizeof path, "%s/ram_%llu.bin", dir, f);
            FILE *fp = fopen(path, "wb");
            if (fp) { fwrite(g_ram, 1, RAM_SIZE, fp); fclose(fp); LOG("RAM dumped to %s", path); }
        }
        if (*p != ',') break;
        p++;
    }
}

/* Main thread, every frame: window events, the keyboard and the test script. */
void video_pump(void) {
    static u16 keys;
    vblanks++;
    watch();
    ramdump();
    if (!headless) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) { LOG("window closed"); exit(0); }
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) keys |= key_bits(e.key.key);
            if (e.type == SDL_EVENT_KEY_UP) keys &= ~key_bits(e.key.key);
        }
    }
    /* controllers (pads.c), with the keyboard and the test script merged onto port 0 */
    pads_tick(vblanks);
    static const signed char pi[16] = { -1, -1, -1, -1, 2, 0, 3, 1, 10, 11, 8, 9, 4, 5, 6, 7 };
    for (int port = 0; port < 2; port++) {
        u16 pb = 0; u8 st[4] = { 128, 128, 128, 128 }, pr[12] = { 0 };
        int have = pads_read(port, &pb, st, pr);
        u16 b = pb | (port == 0 ? (u16)(keys | script_bits()) : 0);
        PadState p = { port == 0 || have, b, st[2], st[3], st[0], st[1], { 0 } };
        memcpy(p.pressure, pr, 12);
        if (port == 0) for (int i = 0; i < 16; i++) if ((keys | script_bits()) >> i & 1 && pi[i] >= 0) p.pressure[(int)pi[i]] = 255;
        pad_set_state(port, &p);
    }
}

int video_headless(void) { return headless; }
int video_window_size(int *w, int *h) {
    if (headless || !win) return 0;
    return SDL_GetWindowSizeInPixels(win, w, h);
}
