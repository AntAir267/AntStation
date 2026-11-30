/* The window and the Vulkan presenter. For now it shows one RGBA image per frame, scaled to fit
   with black bars (movies; later the GS renderer's output goes through the same swapchain).
   Headless (--headless, or no display) it keeps no window and can dump frames as PNG.
   Instance/device/swapchain setup follows mclr-native/runtime/vk.c (public domain). */
#define _GNU_SOURCE
#include <string.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#include "kernel.h"
#include "video.h"
#include "pad.h"
#include "pads.h"
#include "game.h"

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) fatal("%s failed: %d", #x, r_); } while (0)

static int headless;
static SDL_Window *win;
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkSurfaceKHR surface;
static VkSwapchainKHR swap;
static VkImage swap_img[8];
static u32 swap_n, swap_w, swap_h;
static VkFormat swap_fmt;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence fence;
static VkSemaphore acquired, done[8];
static VkPhysicalDeviceMemoryProperties memprops;
static int need_resize;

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

static void make_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VKC(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
    VkSurfaceFormatKHR fmts[64]; u32 nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, fmts);
    swap_fmt = fmts[0].format;
    for (u32 i = 0; i < nf; i++) if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) swap_fmt = fmts[i].format;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xffffffffu) { int w, h; SDL_GetWindowSizeInPixels(win, &w, &h); ext.width = w; ext.height = h; }
    swap_w = ext.width; swap_h = ext.height;
    u32 count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkSwapchainKHR old = swap;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = count,
        .imageFormat = swap_fmt, .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE, .oldSwapchain = old };
    VKC(vkCreateSwapchainKHR(dev, &ci, NULL, &swap));
    if (old) vkDestroySwapchainKHR(dev, old, NULL);
    swap_n = 8;
    VKC(vkGetSwapchainImagesKHR(dev, swap, &swap_n, swap_img));
    VkSemaphoreCreateInfo smi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < swap_n; i++) if (!done[i]) VKC(vkCreateSemaphore(dev, &smi, NULL, &done[i]));
}

static void video_init_window(int want_headless, const char *dump, int every) {
    dump_dir = dump; dump_every = every > 0 ? every : 1;
    headless = want_headless;
    if (headless) { LOG("video: headless"); return; }
    if (!SDL_Init(SDL_INIT_VIDEO)) { LOG("SDL video: %s; running headless", SDL_GetError()); headless = 1; return; }
    win = SDL_CreateWindow(g_game.name ? g_game.name : "AntStation", 640 * 2, 448 * 2, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!win) fatal("SDL window: %s", SDL_GetError());
    u32 nx = 0; const char *const *sx = SDL_Vulkan_GetInstanceExtensions(&nx);
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "txr0", .apiVersion = VK_API_VERSION_1_3 };
    const char *layers[] = { "VK_LAYER_KHRONOS_validation" };
    int validate = getenv("TXR0_VK_VALIDATE") != NULL;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = nx,
        .ppEnabledExtensionNames = sx, .enabledLayerCount = validate, .ppEnabledLayerNames = layers };
    VKC(vkCreateInstance(&ici, NULL, &inst));
    VkPhysicalDevice pd[8]; u32 npd = 8;
    VKC(vkEnumeratePhysicalDevices(inst, &npd, pd));
    for (u32 i = 0; i < npd && !phys; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) { phys = pd[i]; LOG("GPU: %s", p.deviceName); }
    }
    if (!phys) phys = pd[0];
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    u32 nq = 16; VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    for (u32 i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    if (!SDL_Vulkan_CreateSurface(win, inst, NULL, &surface)) fatal("Vulkan surface: %s", SDL_GetError());
    float prio = 1;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfam, .queueCount = 1, .pQueuePriorities = &prio };
    const char *dx[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
        .enabledExtensionCount = 1, .ppEnabledExtensionNames = dx };
    VKC(vkCreateDevice(phys, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    VKC(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VKC(vkAllocateCommandBuffers(dev, &ai, &cmd));
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VKC(vkCreateFence(dev, &fi, NULL, &fence));
    VkSemaphoreCreateInfo smi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VKC(vkCreateSemaphore(dev, &smi, NULL, &acquired));
    make_swapchain();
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

/* PNG with stored (uncompressed) deflate blocks, as in mclr-native's vk.c */
static u32 crc_tab[256];
static u32 crc32_(u32 c, const u8 *p, size_t n) {
    if (!crc_tab[1]) for (u32 i = 0; i < 256; i++) { u32 x = i; for (int k = 0; k < 8; k++) x = x & 1 ? 0xedb88320u ^ (x >> 1) : x >> 1; crc_tab[i] = x; }
    c = ~c; while (n--) c = crc_tab[(c ^ *p++) & 255] ^ (c >> 8); return ~c;
}
static void be32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void png_chunk(FILE *f, const char *t, const u8 *d, u32 n) {
    u8 b[8]; be32(b, n); memcpy(b + 4, t, 4); fwrite(b, 1, 8, f);
    if (n) fwrite(d, 1, n, f);
    u32 c = crc32_(0, (const u8 *)t, 4); c = crc32_(c, d, n); be32(b, c); fwrite(b, 1, 4, f);
}
void video_write_png(const char *path, const u8 *rgba, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    u8 hdr[13]; be32(hdr, w); be32(hdr + 4, h); hdr[8] = 8; hdr[9] = 2; hdr[10] = hdr[11] = hdr[12] = 0;
    png_chunk(f, "IHDR", hdr, 13);
    size_t row = (size_t)w * 3 + 1, raw_n = row * h;
    u8 *raw = malloc(raw_n);
    for (int y = 0; y < h; y++) {
        raw[y * row] = 0;
        for (int x = 0; x < w; x++) memcpy(raw + y * row + 1 + x * 3, rgba + ((size_t)y * w + x) * 4, 3);
    }
    size_t nblk = (raw_n + 65534) / 65535, zn = 2 + raw_n + nblk * 5 + 4;
    u8 *z = malloc(zn), *q = z;
    *q++ = 0x78; *q++ = 0x01;
    u32 a = 1, b = 0;
    for (size_t i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    for (size_t off = 0; off < raw_n; off += 65535) {
        u32 n = raw_n - off > 65535 ? 65535 : (u32)(raw_n - off);
        *q++ = off + n >= raw_n; *q++ = n; *q++ = n >> 8; *q++ = ~n; *q++ = (~n) >> 8;
        memcpy(q, raw + off, n); q += n;
    }
    be32(q, b << 16 | a); q += 4;
    png_chunk(f, "IDAT", z, (u32)(q - z));
    png_chunk(f, "IEND", NULL, 0);
    fclose(f); free(raw); free(z);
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
    if (need_resize) { vkDeviceWaitIdle(dev); make_swapchain(); need_resize = 0; }
    VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    frame_resources(w, h);
    memcpy(stage_map, rgba, (size_t)w * h * 4);
    u32 idx;
    VkResult r = vkAcquireNextImageKHR(dev, swap, UINT64_MAX, acquired, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { need_resize = 1; return; }
    VKC(vkResetFences(dev, 1, &fence));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cmd, &bi));
    barrier(frame_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    vkCmdCopyBufferToImage(cmd, stage, frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
    barrier(frame_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImage dst = swap_img[idx];
    barrier(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    /* 4:3 picture, letterboxed or pillarboxed in the window */
    int dw = swap_w, dh = swap_h;
    if (dw * 3 > dh * 4) dw = dh * 4 / 3; else dh = dw * 3 / 4;
    int ox = ((int)swap_w - dw) / 2, oy = ((int)swap_h - dh) / 2;
    VkImageBlit blit = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { ox, oy, 0 }, { ox + dw, oy + dh, 1 } } };
    vkCmdBlitImage(cmd, frame_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VKC(vkEndCommandBuffer(cmd));
    VkPipelineStageFlags stage_w = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired, .pWaitDstStageMask = &stage_w,
        .commandBufferCount = 1, .pCommandBuffers = &cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &done[idx] };
    VKC(vkQueueSubmit(queue, 1, &si, fence));
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done[idx],
        .swapchainCount = 1, .pSwapchains = &swap, .pImageIndices = &idx };
    r = vkQueuePresentKHR(queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) need_resize = 1;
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
            if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) need_resize = 1;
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
