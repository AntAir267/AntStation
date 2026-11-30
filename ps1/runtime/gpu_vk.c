/* PS1 layer: the Vulkan renderer (Stage 5, ps1/DESIGN.md "Stage 5"). Our own code, in the PSP GE renderer's style
   (psp/runtime/vk.c: Vulkan 1.3 dynamic rendering, push descriptors, per-frame streams, batched draws, a saved
   pipeline cache), drawing what gpu.c parses as triangles.

   VRAM lives on the GPU as one image in the console's layout: 1024 x 512 halfwords times the render scale, format
   A1R5G5B5_UNORM_PACK16 with the channels swapped in the shaders so a texel's 16 bits are the console's halfword
   (shaders/ps1_common.glsl). Everything the console does to VRAM happens there: polygons, rectangles and lines
   (ps1.frag: texture fetch through CLUTs and the texture window, modulation, dithering, semi-transparency by
   dual-source blending, the set-mask bit), fills (clears), CPU->VRAM uploads and VRAM->VRAM copies (ps1_write.frag,
   with the mask rules), so render-to-texture, CLUTs written by the game and copies behave as on the console. A
   depth image of the same size keeps bit 15 (0 or 1) for the mask check (depth bounds 0..0.5). Shaders read
   textures from a second image, the read copy: draws that sample an area drawn to since the last copy first copy
   the changed 16x16 blocks across (a draw can't sample the image it renders to). VRAM->CPU reads and the frame
   compares read the image back (the top-left sample of each block at render scales above 1).

   Positions are shifted by half a pixel (half a console pixel / the render scale) so the hardware's first sample in
   each console pixel is on its integer position, where the console samples: Vulkan's top-left fill rule then covers the same pixels as gpu_sw.c's spans [left, right) on lines
   [top, bottom), and colours/UVs interpolated there are its planes (plus 1/2, floored, as gpu_sw.c starts them).
   Rectangles carry exact per-corner UVs; lines are drawn pixel by pixel with gpu_sw.c's stepping.

   Batching: vertices go to the frame's stream; a draw call is cut only when the pipeline (semi-transparency kind,
   mask check), the drawing area (scissor) or a texture hazard changes, or a VRAM write needs ordering. Pipelines (7)
   are all made at start from a cache saved in <share>/cache/ps1_pipelines.bin. */
#define _GNU_SOURCE
#include <math.h>
#include <stddef.h>
#include <sys/stat.h>
#include <time.h>
#include "vk_ps1.h"
#include "ps1_vk_game.h"
#include "ps1_vert.h"
#include "ps1_frag.h"
#include "ps1_quad_vert.h"
#include "ps1_write_frag.h"
#include "ps1_disp_frag.h"

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { ps1_logf("gpu_vk: %s failed: %d\n", #x, r_); exit(3); } } while (0)

enum { FRAMES = 2 };
static const u32 STREAM_V = 16u << 20, STREAM_U = 4u << 20, READBACK = 1024 * 512 * 2;
#define VFMT VK_FORMAT_A1R5G5B5_UNORM_PACK16
#define DFMT VK_FORMAT_D16_UNORM

/* pl: a triangle's planes as gpu_sw.c computes them (r, g, b, u, v: start, d/dx, d/dy in its fixed point), used at
   render scale 1 without the precision option (F_PLANE): the shader then evaluates gpu_sw.c's own sums per pixel */
typedef struct Vtx { float x, y, u, v; u32 col, tex, flags, twin; float w; u32 pl[15]; } Vtx;
enum { F_TEX = 1, F_RAW = 2, F_SEMI = 4, F_DITHER = 32, F_MASKSET = 64, F_OPAQUE_ONLY = 128, F_SEMI_ONLY = 256, F_PLANE = 512,
       F_GOURAUD = 1024, F_RECT = 2048, F_FLIPX = 4096, F_FLIPY = 8192, F_DSTREAD = 16384 };

typedef struct Frame {
    VkCommandBuffer cmd;
    VkFence fence;
    VkBuffer vb, ub; VkDeviceMemory vm, um; u8 *vp, *up;
    VkBufferView uview;
    u32 vo, uo;
    int used;
} Frame;

static Ps1Vk *V = &ps1vk;
static int ready, S = 1;
/* the shift that puts the first sample of each console pixel on its top-left corner, where the console samples */
static float HALF = 0.5f;
static Frame frames[FRAMES], *F;
static int frame_i, recording, in_pass;
static VkCommandPool pool;
static VkImage img_draw, img_read, img_depth, img_disp, img_native;
static VkDeviceMemory mem_draw, mem_read, mem_depth, mem_disp, mem_native;
static VkImageView view_draw, view_read, view_depth, view_disp;
static VkImageLayout lay_draw, lay_read, lay_disp;
static int disp_w, disp_h;
static VkBuffer rb; static VkDeviceMemory rbm; static u8 *rbp; static u32 rb_size;
static VkSampler samp, samp_lin;
static VkDescriptorSetLayout dsl;
static VkPipelineLayout pl;
static VkPipelineCache pcache;
enum { P_ADD, P_ADD_MC, P_SUB, P_SUB_MC, P_WRITE, P_WRITE_MC, P_DISP, P_LATE_ADD, P_LATE_SUB, P_COUNT };
static VkPipeline pipes[P_COUNT];
static int cur_pipe = -1;
static VkRect2D cur_sc;
static u32 batch_first, batch_n;           /* vertices of the open batch (in the frame's stream) */
static int batch_pipe = -1;
static u64 dirty[32];                      /* 16x16 blocks drawn since the last copy to the read image: 64 x 32 */
static u64 n_draws, n_batches, n_syncs, n_reads, n_tris, n_writes, n_frames, n_composites;
static char cache_path[1024];
static size_t cache_loaded;
static double pipe_ms;

/* ---------------------------------------------------------------- Vulkan helpers */
static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < V->mem.memoryTypeCount; i++)
        if ((bits >> i) & 1 && (V->mem.memoryTypes[i].propertyFlags & want) == want) return i;
    ps1_logf("gpu_vk: no memory type %#x\n", want);
    exit(3);
}
static void make_buffer(u32 size, VkBufferUsageFlags use, VkBuffer *b, VkDeviceMemory *m, u8 **map) {
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use };
    VKC(vkCreateBuffer(V->dev, &ci, NULL, b));
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V->dev, *b, &rq);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
        .memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    VKC(vkAllocateMemory(V->dev, &ai, NULL, m));
    VKC(vkBindBufferMemory(V->dev, *b, *m, 0));
    VKC(vkMapMemory(V->dev, *m, 0, size, 0, (void **)map));
}
static void make_image(int w, int h, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img,
                       VkDeviceMemory *mem, VkImageView *view) {
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = { (u32)w, (u32)h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = use, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VKC(vkCreateImage(V->dev, &ci, NULL, img));
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V->dev, *img, &rq);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
        .memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VKC(vkAllocateMemory(V->dev, &ai, NULL, mem));
    VKC(vkBindImageMemory(V->dev, *img, *mem, 0));
    if (view) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = fmt, .subresourceRange = { aspect, 0, 1, 0, 1 } };
        VKC(vkCreateImageView(V->dev, &vi, NULL, view));
    }
}
static void barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { aspect, 0, 1, 0, 1 } };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
    vkCmdPipelineBarrier2(F->cmd, &d);
}
static void layout_draw(VkImageLayout to) { if (lay_draw != to) { barrier(img_draw, VK_IMAGE_ASPECT_COLOR_BIT, lay_draw, to); lay_draw = to; } }
static void layout_read(VkImageLayout to) { if (lay_read != to) { barrier(img_read, VK_IMAGE_ASPECT_COLOR_BIT, lay_read, to); lay_read = to; } }

static VkShaderModule shader(const u32 *code, size_t size) {
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code };
    VkShaderModule m;
    VKC(vkCreateShaderModule(V->dev, &ci, NULL, &m));
    return m;
}

/* ---------------------------------------------------------------- pipelines */
static VkPipeline make_pipe(VkShaderModule vs, VkShaderModule fs, int kind, int mask_check, VkFormat color) {
    /* ps1.frag's LATE constant: the late layer's primitives (PS1_DRAW_LATE) drawn into the picture, RGBA order */
    const VkBool32 late_c = kind >= 4;
    const VkSpecializationMapEntry sme = { 0, 0, sizeof late_c };
    const VkSpecializationInfo spi = { 1, &sme, sizeof late_c, &late_c };
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main",
          .pSpecializationInfo = kind >= 4 ? &spi : NULL } };
    VkVertexInputBindingDescription vb = { 0, sizeof(Vtx), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[12] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vtx, x) }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vtx, u) },
        { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vtx, col) }, { 3, 0, VK_FORMAT_R32_UINT, offsetof(Vtx, tex) },
        { 4, 0, VK_FORMAT_R32_UINT, offsetof(Vtx, flags) }, { 5, 0, VK_FORMAT_R32_UINT, offsetof(Vtx, twin) },
        { 6, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vtx, w) },
        { 7, 0, VK_FORMAT_R32G32B32_UINT, offsetof(Vtx, pl) }, { 8, 0, VK_FORMAT_R32G32B32_UINT, offsetof(Vtx, pl) + 12 },
        { 9, 0, VK_FORMAT_R32G32B32_UINT, offsetof(Vtx, pl) + 24 }, { 10, 0, VK_FORMAT_R32G32B32_UINT, offsetof(Vtx, pl) + 36 },
        { 11, 0, VK_FORMAT_R32G32B32_UINT, offsetof(Vtx, pl) + 48 } };
    const int late = kind >= 4, prim = kind == 0 || kind == 1 || late;
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = prim ? 1u : 0u, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = prim ? 12u : 0u, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = prim ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const int disp = kind == 3 || late;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = !disp, .depthWriteEnable = !disp, .depthCompareOp = VK_COMPARE_OP_ALWAYS,
        .depthBoundsTestEnable = mask_check && V->depth_bounds, .minDepthBounds = 0.0f, .maxDepthBounds = 0.5f };
    VkPipelineColorBlendAttachmentState cb = { .colorWriteMask = late ? 0x7u : 0xfu };   /* the picture keeps alpha 1 */
    if (prim) {
        cb.blendEnable = VK_TRUE;
        cb.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cb.dstColorBlendFactor = V->dual_src ? VK_BLEND_FACTOR_SRC1_COLOR : VK_BLEND_FACTOR_ZERO;
        cb.colorBlendOp = kind == 1 || kind == 5 ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
        cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; cb.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo bs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cb };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color, .depthAttachmentFormat = disp ? VK_FORMAT_UNDEFINED : DFMT };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs, .pDynamicState = &dy, .layout = pl };
    VkPipeline p;
    VKC(vkCreateGraphicsPipelines(V->dev, pcache, 1, &ci, NULL, &p));
    return p;
}

static void cache_load(void) {
    const char *home = getenv("HOME");
    snprintf(cache_path, sizeof cache_path, "%s/.local/share/%s/cache/ps1_pipelines.bin", home ? home : ".",
             g_game.share_dir ? g_game.share_dir : "antstation-ps1");
    void *data = NULL; size_t n = 0;
    FILE *f = fopen(cache_path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
        data = malloc(n ? n : 1);
        if (fread(data, 1, n, f) != n) n = 0;
        fclose(f);
    }
    cache_loaded = n;
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = n, .pInitialData = data };
    if (vkCreatePipelineCache(V->dev, &ci, NULL, &pcache) != VK_SUCCESS) { ci.initialDataSize = 0; VKC(vkCreatePipelineCache(V->dev, &ci, NULL, &pcache)); }
    free(data);
}
static void mkdirs(const char *path) {
    char p[1024]; snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
}
static void cache_save(void) {
    size_t n = 0;
    if (!pcache || vkGetPipelineCacheData(V->dev, pcache, &n, NULL) != VK_SUCCESS || !n) return;
    void *d = malloc(n);
    if (vkGetPipelineCacheData(V->dev, pcache, &n, d) == VK_SUCCESS) {
        /* written beside it and renamed over, so a crash mid-write never leaves a broken cache (as psp/runtime/vk.c) */
        mkdirs(cache_path);
        char tmp[sizeof cache_path + 8];
        snprintf(tmp, sizeof tmp, "%s.new", cache_path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            int ok = fwrite(d, 1, n, f) == n;
            ok = (fclose(f) == 0) && ok;
            if (!ok || rename(tmp, cache_path)) remove(tmp);
        }
    }
    free(d);
}

/* ---------------------------------------------------------------- frames */
static void begin_frame(void) {
    if (recording) return;
    F = &frames[frame_i];
    if (F->used) VKC(vkWaitForFences(V->dev, 1, &F->fence, VK_TRUE, UINT64_MAX));
    VKC(vkResetFences(V->dev, 1, &F->fence));
    F->vo = F->uo = 0;
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(F->cmd, &bi));
    F->used = 1;
    recording = 1;
    cur_pipe = -1;
    batch_n = 0; batch_pipe = -1;
}
static void flush_batch(void) {
    if (!batch_n) return;
    if (cur_pipe != batch_pipe) { vkCmdBindPipeline(F->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[batch_pipe]); cur_pipe = batch_pipe; }
    vkCmdDraw(F->cmd, batch_n, 1, batch_first, 0);
    n_batches++;
    batch_first += batch_n;
    batch_n = 0;
}
static void push_consts(int mode, int tw, int th, const int a[4], const int b[4]) {
    int pcv[12] = { S, mode, tw, th, a ? a[0] : 0, a ? a[1] : 0, a ? a[2] : 0, a ? a[3] : 0, b ? b[0] : 0, b ? b[1] : 0, b ? b[2] : 0, b ? b[3] : 0 };
    vkCmdPushConstants(F->cmd, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pcv, pcv);
}
static void bind_vram(VkImageView view) {
    VkDescriptorImageInfo ii = { samp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w[2] = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, .pTexelBufferView = &F->uview } };
    V->push_ds(F->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 2, w);
}
static void start_pass(void) {
    begin_frame();
    if (in_pass) return;
    layout_draw(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    layout_read(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view_draw,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view_depth,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { 1024u * (u32)S, 512u * (u32)S } }, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da };
    vkCmdBeginRendering(F->cmd, &ri);
    in_pass = 1;
    VkViewport vp = { 0, 0, 1024.0f * (float)S, 512.0f * (float)S, 0, 1 };
    vkCmdSetViewport(F->cmd, 0, 1, &vp);
    vkCmdSetScissor(F->cmd, 0, 1, &cur_sc);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(F->cmd, 0, 1, &F->vb, &zero);
    bind_vram(view_read);
    push_consts(0, 1024 * S, 512 * S, NULL, NULL);
    cur_pipe = -1;
    batch_first = F->vo / sizeof(Vtx);
}
static void end_pass(void) {
    if (!in_pass) return;
    flush_batch();
    vkCmdEndRendering(F->cmd);
    in_pass = 0;
}
static void submit(int wait) {
    if (!recording) return;
    end_pass();
    VKC(vkEndCommandBuffer(F->cmd));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &F->cmd };
    VKC(vkQueueSubmit(V->queue, 1, &si, F->fence));
    if (wait) VKC(vkWaitForFences(V->dev, 1, &F->fence, VK_TRUE, UINT64_MAX));
    recording = 0;
    frame_i = (frame_i + 1) % FRAMES;
}
/* room in the streams: when full, what was recorded is submitted and the next frame's streams used */
static void room(u32 vbytes, u32 ubytes) {
    begin_frame();
    if (F->vo + vbytes <= STREAM_V && F->uo + ubytes <= STREAM_U) return;
    submit(0);
    begin_frame();
}

/* ---------------------------------------------------------------- texture hazards: the read copy */
static void mark(int x0, int y0, int x1, int y1) {          /* native, inclusive; wraps */
    if (x1 < x0 || y1 < y0) return;
    if (x1 - x0 >= 1023) { x0 = 0; x1 = 1023; }
    if (y1 - y0 >= 511) { y0 = 0; y1 = 511; }
    for (int by = y0 >> 4; by <= y1 >> 4; by++)
        for (int bx = x0 >> 4; bx <= x1 >> 4; bx++) dirty[by & 31] |= 1ull << (bx & 63);
}
static int is_dirty(int x0, int y0, int x1, int y1) {
    if (x1 - x0 >= 1023) { x0 = 0; x1 = 1023; }
    if (y1 - y0 >= 511) { y0 = 0; y1 = 511; }
    for (int by = y0 >> 4; by <= y1 >> 4; by++) {
        const u64 row = dirty[by & 31];
        if (!row) continue;
        for (int bx = x0 >> 4; bx <= x1 >> 4; bx++) if ((row >> (bx & 63)) & 1) return 1;
    }
    return 0;
}
/* copies every dirty block (runs per block row) from the draw image to the read image */
static void sync_read(void) {
    int any = 0;
    for (int i = 0; i < 32; i++) any |= dirty[i] != 0;
    if (!any) return;
    end_pass();
    begin_frame();
    VkImageCopy reg[2048]; u32 n = 0;
    for (int by = 0; by < 32; by++) {
        u64 row = dirty[by];
        while (row) {
            const int b0 = __builtin_ctzll(row);
            int b1 = b0;
            while (b1 < 63 && ((row >> (b1 + 1)) & 1)) b1++;
            reg[n++] = (VkImageCopy){ { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { b0 * 16 * S, by * 16 * S, 0 },
                                      { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { b0 * 16 * S, by * 16 * S, 0 }, { (u32)((b1 - b0 + 1) * 16 * S), (u32)(16 * S), 1 } };
            row &= b1 == 63 ? 0 : ~((2ull << b1) - 1);
        }
        dirty[by] = 0;
    }
    layout_draw(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    layout_read(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(F->cmd, img_draw, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img_read, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, reg);
    n_syncs++;
}
/* a textured primitive samples page area [u0,u1]x[v0,v1] (texels) and its CLUT: copy across first if drawn to */
static void tex_check(u32 tex, int u0, int u1, int v0, int v1) {
    const GpuEnv *e = &gpu_env;
    if (e->tw_mask_x || u1 - u0 > 255 || u0 < 0 || u1 > 255) { u0 = 0; u1 = 255; }
    if (e->tw_mask_y || v1 - v0 > 255 || v0 < 0 || v1 > 255) { v0 = 0; v1 = 255; }
    const int depth = (int)((tex >> 21) & 3), tpx = (int)((tex >> 16) & 15) * 64, tpy = (int)((tex >> 20) & 1) * 256;
    const int sh = depth == 0 ? 2 : depth == 1 ? 1 : 0;
    int hit = is_dirty(tpx + (u0 >> sh), tpy + v0, tpx + (u1 >> sh), tpy + v1);
    if (depth < 2) {
        const int cx = (int)(tex & 0x3f) * 16, cy = (int)((tex >> 6) & 511);
        hit |= is_dirty(cx, cy, cx + (depth ? 255 : 15), cy);
    }
    if (hit) sync_read();
}

/* ---------------------------------------------------------------- batching */
/* B/2+F/2 on a GPU whose blend unit can't give the console's truncation (the probe at start says; NVIDIA's): the
   shader reads B from the read copy and writes the result, so the read copy must hold the area first */
static int shader_blend0;
static u32 dst_check(int x0, int y0, int x1, int y1, u32 flags) {
    if (!shader_blend0 || !(flags & F_SEMI) || gpu_env.abr != 0) return flags;
    if (is_dirty(x0, y0, x1, y1)) sync_read();
    return flags | F_DSTREAD;
}

static int clip_changed(void) {
    const GpuEnv *e = &gpu_env;
    int x0 = e->clip_x0, y0 = e->clip_y0, x1 = e->clip_x1 + 1, y1 = e->clip_y1 + 1;
    if (x1 > 1024) x1 = 1024;
    if (y1 > 512) y1 = 512;
    VkRect2D sc = { { x0 * S, y0 * S }, { (u32)(x1 > x0 ? (x1 - x0) * S : 0), (u32)(y1 > y0 ? (y1 - y0) * S : 0) } };
    if (!memcmp(&sc, &cur_sc, sizeof sc)) return 0;
    cur_sc = sc;
    return 1;
}
/* the pipeline for this primitive and its pass; opens a batch on it */
static Vtx *batch_open(int pipe, u32 nv) {
    room(nv * sizeof(Vtx), 0);
    const int newsc = clip_changed();
    start_pass();
    if (pipe != batch_pipe || newsc) {
        flush_batch();
        if (newsc) vkCmdSetScissor(F->cmd, 0, 1, &cur_sc);
        batch_pipe = pipe;
    }
    if (!batch_n) batch_first = F->vo / sizeof(Vtx);
    Vtx *v = (Vtx *)(F->vp + F->vo);
    F->vo += nv * sizeof(Vtx);
    batch_n += nv;
    n_draws++;
    return v;
}
static int pipe_for(int sub) {
    const int mc = gpu_env.mask_check;
    return sub ? (mc ? P_SUB_MC : P_SUB) : (mc ? P_ADD_MC : P_ADD);
}
static u32 tex_word(u32 clut) {
    const GpuEnv *e = &gpu_env;
    return (clut & 0xffff) | ((e->tp_x / 64) << 16) | ((e->tp_y / 256) << 20) | ((e->depth & 3) << 21);
}
static u32 twin_word(void) {
    const GpuEnv *e = &gpu_env;
    return e->tw_mask_x | (e->tw_mask_y << 5) | (e->tw_off_x << 10) | (e->tw_off_y << 15);
}
/* ---------------------------------------------------------------- the late layer (PS1_DRAW_LATE)
   Primitives a game sends here aren't drawn into VRAM: they're kept, per drawing area (a game's buffer), and drawn
   into the picture at the end of each field that buffer is shown, after the game's own passes (game_vk_composite):
   AC3's HUD over its world effects. A list closes when its buffer is shown; the next late primitive for that buffer
   starts it again. Textures come from VRAM as it is then (the read copy). */
typedef struct LateRun { int pipe; int x0, y0, x1, y1; u32 first, n; } LateRun;
typedef struct Late { int x, y, used, closed; Vtx *v; u32 nv, cap; LateRun *r; u32 nr, rcap; } Late;
enum { N_LATE = 4 };
static Late lates[N_LATE];
static Late *late_cur;                     /* the primitive being drawn goes to this list */
static u64 n_late;
/* the buffer a drawing area belongs to: the shown display area holding its corner (a game's HUD may draw with smaller
   areas inside its buffer), else the area's own corner */
static int seen_x[2] = { -1, -1 }, seen_y[2] = { -1, -1 }, seen_w, seen_h;
static Late *late_for(int x, int y) {
    for (int i = 0; i < 2; i++)
        if (seen_x[i] >= 0 && x >= seen_x[i] && x < seen_x[i] + seen_w && y >= seen_y[i] && y < seen_y[i] + seen_h) { x = seen_x[i]; y = seen_y[i]; break; }
    for (int i = 0; i < N_LATE; i++) if (lates[i].used && lates[i].x == x && lates[i].y == y) return &lates[i];
    for (int i = 0; i < N_LATE; i++) if (!lates[i].used) { lates[i].used = 1; lates[i].x = x; lates[i].y = y; return &lates[i]; }
    return &lates[0];
}
static Vtx *late_open(int pipe, u32 nv) {
    Late *L = late_cur;
    const GpuEnv *e = &gpu_env;
    if (L->nv + nv > L->cap) { L->cap = (L->nv + nv) * 2 + 1024; L->v = realloc(L->v, L->cap * sizeof(Vtx)); }
    LateRun *r = L->nr ? &L->r[L->nr - 1] : NULL;
    if (!r || r->pipe != pipe || r->x0 != e->clip_x0 || r->y0 != e->clip_y0 || r->x1 != e->clip_x1 || r->y1 != e->clip_y1) {
        if (L->nr == L->rcap) { L->rcap = L->rcap * 2 + 64; L->r = realloc(L->r, L->rcap * sizeof(LateRun)); }
        r = &L->r[L->nr++];
        *r = (LateRun){ pipe, e->clip_x0, e->clip_y0, e->clip_x1, e->clip_y1, L->nv, 0 };
    }
    Vtx *v = L->v + L->nv;
    L->nv += nv; r->n += nv;
    n_late++;
    return v;
}
static Vtx *prim_out(int pipe, u32 n) {
    if (!late_cur) return batch_open(pipe, n);
    return late_open(pipe == P_SUB || pipe == P_SUB_MC ? P_LATE_SUB : P_LATE_ADD, n);
}

/* emits n vertices (whole triangles) in the passes the primitive needs: textured B-F primitives draw their opaque
   texels in the add pipeline and their semi-transparent ones in the subtract one */
static void emit(const Vtx *src, u32 n, u32 flags) {
    const int abr2 = (flags & F_SEMI) && gpu_env.abr == 2;
    if (abr2 && (flags & F_TEX)) {
        Vtx *v = prim_out(pipe_for(0), n);
        for (u32 i = 0; i < n; i++) { v[i] = src[i]; v[i].flags |= F_OPAQUE_ONLY; }
        v = prim_out(pipe_for(1), n);
        for (u32 i = 0; i < n; i++) { v[i] = src[i]; v[i].flags |= F_SEMI_ONLY; }
    } else {
        Vtx *v = prim_out(pipe_for(abr2), n);
        memcpy(v, src, n * sizeof(Vtx));
    }
    if (late_cur) { Vtx *e = late_cur->v + late_cur->nv; for (u32 i = 0; i < (abr2 && (flags & F_TEX) ? 2 * n : n); i++) (e - 1 - i)->flags &= ~(u32)F_DSTREAD; }
    n_tris += n / 3;
}
static u32 base_flags(int tex, int raw, int semi, int dither) {
    const GpuEnv *e = &gpu_env;
    return (tex ? F_TEX : 0) | (raw ? F_RAW : 0) | (semi ? F_SEMI : 0) | ((e->abr & 3) << 3) | (dither ? F_DITHER : 0) | (e->mask_set ? F_MASKSET : 0);
}

/* ---------------------------------------------------------------- the commands */
typedef struct PV { int x, y; u32 c; int u, v; float fx, fy, w, sz; int gte; float gx, gy; } PV;
static int hook_moved;                     /* game_vk_draw moved the vertices: no exact planes for this primitive */
static int probing;                        /* the blend probe runs (no hook) */
static u32 tpage_word(void) {
    const GpuEnv *e = &gpu_env;
    return (e->tp_x / 64) | ((e->tp_y / 256) << 4) | ((e->abr & 3) << 5) | ((e->depth & 3) << 7);
}
/* the game's look at a primitive (game_vk_draw): vertices as floats; 1 = skip it. Moved vertices come back into fx/fy
   (and the whole-pixel x/y the clipping and culling use) */
static int draw_hook(int kind, u32 cmd, PV *v, int n, int tex, int semi, int raw, int gouraud, u32 tpage, u32 clut, int all3d) {
    Ps1Draw d = { .kind = kind, .cmd = cmd, .n = n, .tex = tex, .semi = semi, .raw = raw, .gouraud = gouraud, .tpage = tpage,
                  .clut = clut, .is3d = all3d, .env = &gpu_env };
    for (int i = 0; i < n; i++) d.v[i] = (Ps1DrawVtx){ v[i].fx, v[i].fy, v[i].u, v[i].v, v[i].c & 0xffffff, v[i].gte ? v[i].sz : 0, v[i].gte,
                                                       v[i].gte ? v[i].gx : v[i].fx, v[i].gte ? v[i].gy : v[i].fy };
    hook_moved = 0;
    late_cur = NULL;
    if (probing) return 0;
    const int r = game_vk_draw(&d);
    if (r == PS1_DRAW_LATE) {
        late_cur = late_for(gpu_env.clip_x0, gpu_env.clip_y0);
        if (late_cur->closed) { late_cur->closed = 0; late_cur->nv = late_cur->nr = 0; }
    }
    for (int i = 0; i < n; i++)
        if (d.v[i].x != v[i].fx || d.v[i].y != v[i].fy) {
            hook_moved = 1;
            v[i].fx = d.v[i].x; v[i].fy = d.v[i].y;
            v[i].x = (int)lroundf(d.v[i].x); v[i].y = (int)lroundf(d.v[i].y);
        }
    return r == PS1_DRAW_SKIP;
}

int gte_precise_xy(u32 word, float *x, float *y, float *z);   /* gte.c: the precision option's float position */

/* gpu_sw.c's planes for one triangle (same sort, core vertex, deltas and start; see its triangle()) */
static int planes(const PV *in[3], int gouraud, int tex, u32 pl[15]) {
    typedef struct { s32 x, y, a[5]; } T;
    T t[3], s;
    for (int i = 0; i < 3; i++) {
        t[i].x = in[i]->x; t[i].y = in[i]->y;
        t[i].a[0] = (s32)(in[i]->c & 0xff); t[i].a[1] = (s32)((in[i]->c >> 8) & 0xff); t[i].a[2] = (s32)((in[i]->c >> 16) & 0xff);
        t[i].a[3] = in[i]->u; t[i].a[4] = in[i]->v;
    }
    unsigned cv;
    if (t[1].x <= t[0].x) cv = t[2].x <= t[1].x ? 4 : 2;
    else cv = t[2].x < t[0].x ? 4 : 1;
    if (t[2].y < t[1].y) { s = t[2]; t[2] = t[1]; t[1] = s; cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1); }
    if (t[1].y < t[0].y) { s = t[1]; t[1] = t[0]; t[0] = s; cv = ((cv >> 1) & 1) | ((cv << 1) & 2) | (cv & 4); }
    if (t[2].y < t[1].y) { s = t[2]; t[2] = t[1]; t[1] = s; cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1); }
    const unsigned core = cv >> 1;
    const T *A = &t[0], *B = &t[1], *C = &t[2];
    const s64 denom = (s64)(B->x - A->x) * (C->y - B->y) - (s64)(C->x - B->x) * (B->y - A->y);
    if (!denom) return 0;
    memset(pl, 0, 15 * sizeof *pl);
    for (int k = 0; k < 5; k++) {
        if (k < 3 ? !gouraud : !tex) continue;
        const s64 cy = (s64)(B->a[k] - A->a[k]) * (C->y - B->y) - (s64)(C->a[k] - B->a[k]) * (B->y - A->y);
        const s64 cx = (s64)(B->x - A->x) * (C->a[k] - B->a[k]) - (s64)(C->x - B->x) * (B->a[k] - A->a[k]);
        const u32 dx = (u32)(s32)(cy * (1 << 12) / denom) << 12, dy = (u32)(s32)(cx * (1 << 12) / denom) << 12;
        u32 ig = (((u32)t[core].a[k] << 12) + (1u << 11)) << 12;
        ig -= dx * (u32)t[core].x + dy * (u32)t[core].y;
        pl[k * 3] = ig; pl[k * 3 + 1] = dx; pl[k * 3 + 2] = dy;
    }
    return 1;
}

static void tri(const PV *a, const PV *b, const PV *c, u32 flags, u32 tex, u32 twin) {
    const PV *p[3] = { a, b, c };
    int minx = a->x, maxx = a->x, miny = a->y, maxy = a->y;
    for (int i = 1; i < 3; i++) {
        if (p[i]->x < minx) minx = p[i]->x;
        if (p[i]->x > maxx) maxx = p[i]->x;
        if (p[i]->y < miny) miny = p[i]->y;
        if (p[i]->y > maxy) maxy = p[i]->y;
    }
    if (maxx - minx >= 1024 || maxy - miny >= 512) return;              /* culled as gpu_sw.c */
    if (flags & F_TEX) {
        int u0 = a->u, u1 = a->u, v0 = a->v, v1 = a->v;
        for (int i = 1; i < 3; i++) {
            if (p[i]->u < u0) u0 = p[i]->u;
            if (p[i]->u > u1) u1 = p[i]->u;
            if (p[i]->v < v0) v0 = p[i]->v;
            if (p[i]->v > v1) v1 = p[i]->v;
        }
        tex_check(tex, u0, u1, v0, v1);
    }
    const GpuEnv *e = &gpu_env;
    int cx0 = minx > e->clip_x0 ? minx : e->clip_x0, cx1 = maxx < e->clip_x1 ? maxx : e->clip_x1;
    int cy0 = miny > e->clip_y0 ? miny : e->clip_y0, cy1 = maxy < e->clip_y1 ? maxy : e->clip_y1;
    if (cx0 > cx1 || cy0 > cy1) return;
    flags = dst_check(cx0, cy0, cx1, cy1, flags);
    Vtx v[3];
    u32 pl[15];
    if (S == 1 && !ps1_precision && !hook_moved && planes(p, (flags & F_GOURAUD) != 0, (flags & F_TEX) != 0, pl)) flags |= F_PLANE;
    for (int i = 0; i < 3; i++) {
        v[i] = (Vtx){ p[i]->fx + HALF, p[i]->fy + HALF, (float)p[i]->u, (float)p[i]->v, p[i]->c, tex, flags, twin, p[i]->w, { 0 } };
        if (flags & F_PLANE) memcpy(v[i].pl, pl, sizeof pl);
    }
    emit(v, 3, flags);
    if (!late_cur) mark(cx0, cy0, cx1, cy1);
}

void gpu_vk_polygon(const u32 *w) {
    if (!ready) return;
    const u32 cmd = w[0];
    const int gouraud = (cmd >> 28) & 1, quad = (cmd >> 27) & 1, tex = (cmd >> 26) & 1, semi = (cmd >> 25) & 1, raw = (cmd >> 24) & 1;
    const int n = quad ? 4 : 3;
    PV v[4];
    u32 clut = 0, c = cmd & 0xffffff;
    int k = 1, precise = ps1_precision > 0, persp = ps1_precision > 1 && tex, all3d = 1;
    const int track = precise || ps1_gte_track;
    for (int i = 0; i < n; i++) {
        if (gouraud && i) c = w[k++] & 0xffffff;
        v[i].c = c | 0xff000000u;
        const u32 xy = w[k++];
        v[i].x = gpu_sx11(xy) + gpu_env.off_x;
        v[i].y = gpu_sx11(xy >> 16) + gpu_env.off_y;
        v[i].fx = (float)v[i].x; v[i].fy = (float)v[i].y; v[i].w = 1.0f; v[i].sz = 0; v[i].gte = 0;
        float fx, fy, fz;
        if (track && gte_precise_xy(xy, &fx, &fy, &fz)) {
            v[i].gte = 1; v[i].sz = fz;
            v[i].gx = fx + (float)gpu_env.off_x; v[i].gy = fy + (float)gpu_env.off_y;
            if (precise) {
                v[i].fx = fx + (float)gpu_env.off_x; v[i].fy = fy + (float)gpu_env.off_y;
                if (fz > 0) v[i].w = fz;
                else persp = 0;
            }
        } else { persp = 0; all3d = 0; }
        v[i].u = v[i].v = 0;
        if (tex) {
            const u32 uv = w[k++];
            v[i].u = (int)(uv & 0xff); v[i].v = (int)((uv >> 8) & 0xff);
            if (i == 0) clut = uv >> 16;
            else if (i == 1) gpu_sw_texpage(uv >> 16);
        }
    }
    if (!persp) for (int i = 0; i < n; i++) v[i].w = 1.0f;
    else {   /* depths to a w near 1 (the shader divides by it per pixel) */
        float m = v[0].w;
        for (int i = 1; i < n; i++) if (v[i].w > m) m = v[i].w;
        for (int i = 0; i < n; i++) v[i].w /= m;
    }
    const int d = gpu_env.dither && (gouraud || (tex && !raw));
    const u32 flags = base_flags(tex, raw, semi, d) | (gouraud ? F_GOURAUD : 0);
    const u32 tw = tex_word(clut), win = twin_word();
    if (!gouraud) for (int i = 1; i < n; i++) v[i].c = v[0].c;
    if (draw_hook(PS1_PRIM_POLY, cmd, v, n, tex, semi, raw, gouraud, tex ? tpage_word() : 0, clut, all3d)) return;
    tri(&v[0], &v[1], &v[2], flags, tw, win);
    if (quad) tri(&v[1], &v[2], &v[3], flags, tw, win);
}

void gpu_vk_rect(const u32 *w) {
    if (!ready) return;
    const u32 cmd = w[0];
    const int size = (cmd >> 27) & 3, tex = (cmd >> 26) & 1, semi = (cmd >> 25) & 1, raw = (cmd >> 24) & 1;
    const GpuEnv *e = &gpu_env;
    int k = 1;
    const u32 xy = w[k++];
    const int x0 = gpu_sx11((xy & 0xffff) + (u32)e->off_x), y0 = gpu_sx11((xy >> 16) + (u32)e->off_y);
    int u0 = 0, v0 = 0; u32 clut = 0;
    if (tex) { const u32 uv = w[k++]; u0 = (int)(uv & 0xff); v0 = (int)((uv >> 8) & 0xff); clut = uv >> 16; }
    int ww, hh;
    if (size == 0) { ww = (int)(w[k] & 0x3ff); hh = (int)((w[k] >> 16) & 0x1ff); }
    else ww = hh = size == 1 ? 1 : size == 2 ? 8 : 16;
    if (!ww || !hh) return;
    int cx0 = x0 > e->clip_x0 ? x0 : e->clip_x0, cx1 = x0 + ww - 1 < e->clip_x1 ? x0 + ww - 1 : e->clip_x1;
    int cy0 = y0 > e->clip_y0 ? y0 : e->clip_y0, cy1 = y0 + hh - 1 < e->clip_y1 ? y0 + hh - 1 : e->clip_y1;
    if (cx0 > cx1 || cy0 > cy1) return;
    /* texel at pixel (x0+dx, y0+dy): u0+dx (x flip: u0+1-dx), v0+dy (y flip: v0-dy), as gpu_sw.c */
    const float ua = e->flip_x ? (float)(u0 + 1) : (float)u0, ub = e->flip_x ? (float)(u0 + 1 - ww) : (float)(u0 + ww);
    const float va = e->flip_y ? (float)v0 : (float)v0, vb = e->flip_y ? (float)(v0 - hh) : (float)(v0 + hh);
    if (tex) {
        int umin = (int)fminf(ua, ub), umax = (int)fmaxf(ua, ub), vmin = (int)fminf(va, vb), vmax = (int)fmaxf(va, vb);
        tex_check(tex_word(clut), umin, umax, vmin, vmax);
    }
    u32 flags = base_flags(tex, raw, semi, 0) | F_RECT | (e->flip_x ? F_FLIPX : 0) | (e->flip_y ? F_FLIPY : 0), c = (cmd & 0xffffff) | 0xff000000u, tw = tex_word(clut), win = twin_word();
    flags = dst_check(cx0, cy0, cx1, cy1, flags);
    PV hv[2] = { { x0, y0, c, (int)ua, (int)va, (float)x0, (float)y0, 1, 0, 0, 0, 0 },
                 { x0 + ww, y0 + hh, c, (int)ub, (int)vb, (float)(x0 + ww), (float)(y0 + hh), 1, 0, 0, 0, 0 } };
    if (draw_hook(PS1_PRIM_RECT, cmd, hv, 2, tex, semi, raw, 0, tex ? tpage_word() : 0, clut, 0)) return;
    const float X0 = hv[0].fx + HALF, Y0 = hv[0].fy + HALF, X1 = hv[1].fx + HALF, Y1 = hv[1].fy + HALF;
    Vtx q[6] = {
        { X0, Y0, ua, va, c, tw, flags, win, 1 }, { X1, Y0, ub, va, c, tw, flags, win, 1 }, { X0, Y1, ua, vb, c, tw, flags, win, 1 },
        { X1, Y0, ub, va, c, tw, flags, win, 1 }, { X1, Y1, ub, vb, c, tw, flags, win, 1 }, { X0, Y1, ua, vb, c, tw, flags, win, 1 } };
    emit(q, 6, flags);
    if (!late_cur) mark(cx0, cy0, cx1, cy1);
}

/* one line segment, pixel by pixel with gpu_sw.c's stepping (each pixel a 1x1 quad) */
static inline s64 line_div(s32 delta, s32 k) {
    s64 d = (s64)((u64)(s64)delta << 32);
    if (d < 0) d -= k - 1;
    if (d > 0) d += k - 1;
    return d / k;
}
void gpu_vk_line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int gouraud, int semi) {
    if (!ready) return;
    const GpuEnv *e = &gpu_env;
    PV hv[2] = { { x0, y0, c0, 0, 0, (float)x0, (float)y0, 1, 0, 0, 0, 0 }, { x1, y1, c1, 0, 0, (float)x1, (float)y1, 1, 0, 0, 0, 0 } };
    if (draw_hook(PS1_PRIM_LINE, gouraud ? 0x50000000u : 0x40000000u, hv, 2, 0, semi, 0, gouraud, 0, 0, 0)) return;
    x0 = hv[0].x; y0 = hv[0].y; x1 = hv[1].x; y1 = hv[1].y;
    const int adx = abs(x1 - x0), ady = abs(y1 - y0);
    if (adx >= 1024 || ady >= 512) return;
    const int k = adx > ady ? adx : ady;
    if (x0 >= x1 && k) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; u32 c = c0; c0 = c1; c1 = c; }
    if (!gouraud) c1 = c0;
    const int r0 = (int)(c0 & 0xff), g0 = (int)((c0 >> 8) & 0xff), b0 = (int)((c0 >> 16) & 0xff);
    const int r1 = (int)(c1 & 0xff), g1 = (int)((c1 >> 8) & 0xff), b1 = (int)((c1 >> 16) & 0xff);
    s64 sx = 0, sy = 0; s32 sr = 0, sg = 0, sb = 0;
    if (k) {
        sx = line_div(x1 - x0, k); sy = line_div(y1 - y0, k);
        sr = ((r1 - r0) << 12) / k; sg = ((g1 - g0) << 12) / k; sb = ((b1 - b0) << 12) / k;
    }
    s64 cx = (s64)((u64)(s64)x0 << 32) | (1ll << 31), cy = (s64)((u64)(s64)y0 << 32) | (1ll << 31);
    cx -= 1024;
    if (sy < 0) cy -= 1024;
    s32 cr = (r0 << 12) | (1 << 11), cg = (g0 << 12) | (1 << 11), cb = (b0 << 12) | (1 << 11);
    const u32 flags = base_flags(0, 0, semi, e->dither), win = twin_word();
    for (int i = 0; i <= k; i++) {
        const int x = gpu_sx11((u32)(cx >> 32)), y = gpu_sx11((u32)(cy >> 32));
        if (x >= e->clip_x0 && x <= e->clip_x1 && y >= e->clip_y0 && y <= e->clip_y1) {
            const u32 c = (u32)(cr >> 12) | ((u32)(cg >> 12) << 8) | ((u32)(cb >> 12) << 16) | 0xff000000u;
            const float X0 = (float)x + HALF, Y0 = (float)y + HALF, X1 = X0 + 1, Y1 = Y0 + 1;
            const u32 fl = dst_check(x, y, x, y, flags);
            Vtx q[6] = { { X0, Y0, 0, 0, c, 0, fl, win, 1 }, { X1, Y0, 0, 0, c, 0, fl, win, 1 }, { X0, Y1, 0, 0, c, 0, fl, win, 1 },
                         { X1, Y0, 0, 0, c, 0, fl, win, 1 }, { X1, Y1, 0, 0, c, 0, fl, win, 1 }, { X0, Y1, 0, 0, c, 0, fl, win, 1 } };
            emit(q, 6, fl);
            if (!late_cur) mark(x, y, x, y);
        }
        cx += sx; cy += sy;
        cr += sr; cg += sg; cb += sb;
    }
}

/* ---------------------------------------------------------------- VRAM writes */
/* a native rectangle split where it wraps past x 1024 / y 512 */
typedef struct Piece { int x, y, w, h, ox, oy; } Piece;
static int pieces(int x, int y, int w, int h, Piece *p) {
    int n = 0;
    const int w0 = x + w > 1024 ? 1024 - x : w, h0 = y + h > 512 ? 512 - y : h;
    p[n++] = (Piece){ x, y, w0, h0, 0, 0 };
    if (w0 < w) p[n++] = (Piece){ 0, y, w - w0, h0, w0, 0 };
    if (h0 < h) p[n++] = (Piece){ x, 0, w0, h - h0, 0, h0 };
    if (w0 < w && h0 < h) p[n++] = (Piece){ 0, 0, w - w0, h - h0, w0, h0 };
    return n;
}

void gpu_vk_fill(u32 x, u32 y, u32 w, u32 h, u16 c) {
    if (!ready || !w || !h) return;
    begin_frame();
    flush_batch();
    start_pass();
    const u32 v = c;
    VkClearAttachment ca[2] = {
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, { .color = { .float32 = { (float)((v >> 10) & 31) / 31.0f, (float)((v >> 5) & 31) / 31.0f, (float)(v & 31) / 31.0f, 0 } } } },
        { VK_IMAGE_ASPECT_DEPTH_BIT, 0, { .depthStencil = { 0.0f, 0 } } } };
    Piece p[4];
    const int n = pieces((int)x, (int)y, (int)w, (int)h, p);
    VkClearRect r[4];
    for (int i = 0; i < n; i++) {
        r[i] = (VkClearRect){ { { p[i].x * S, p[i].y * S }, { (u32)(p[i].w * S), (u32)(p[i].h * S) } }, 0, 1 };
        mark(p[i].x, p[i].y, p[i].x + p[i].w - 1, p[i].y + p[i].h - 1);
    }
    vkCmdClearAttachments(F->cmd, 2, ca, (u32)n, r);
    n_writes++;
}

/* a write pass (upload or copy) over the destination pieces */
static void write_pass(int mode, u32 dx, u32 dy, u32 w, u32 h, int a2, int a3) {
    start_pass();
    flush_batch();
    const int pipe = gpu_env.mask_check ? P_WRITE_MC : P_WRITE;
    vkCmdBindPipeline(F->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[pipe]);
    cur_pipe = pipe;
    const VkRect2D full = { { 0, 0 }, { 1024u * (u32)S, 512u * (u32)S } };
    vkCmdSetScissor(F->cmd, 0, 1, &full);
    Piece p[4];
    const int n = pieces((int)dx, (int)dy, (int)w, (int)h, p);
    const int a[4] = { (int)dx, (int)dy, a2, a3 };
    for (int i = 0; i < n; i++) {
        const int b[4] = { p[i].x * S, p[i].y * S, (p[i].x + p[i].w) * S, (p[i].y + p[i].h) * S };
        push_consts(mode | (gpu_env.mask_set ? 2 : 0), 1024 * S, 512 * S, a, b);
        vkCmdDraw(F->cmd, 4, 1, 0, 0);
        mark(p[i].x, p[i].y, p[i].x + p[i].w - 1, p[i].y + p[i].h - 1);
    }
    push_consts(0, 1024 * S, 512 * S, NULL, NULL);
    vkCmdSetScissor(F->cmd, 0, 1, &cur_sc);
    batch_first = F->vo / sizeof(Vtx);
    n_writes++;
}

void gpu_vk_upload(u32 x, u32 y, u32 w, u32 h, const u16 *px) {
    if (!ready || !w || !h) return;
    const u32 bytes = w * h * 2;
    if (bytes > STREAM_U) return;
    room(0, bytes + 64);
    const u32 off = (F->uo + 15) & ~15u;
    memcpy(F->up + off, px, bytes);
    F->uo = off + bytes;
    write_pass(0, x, y, w, h, (int)w, (int)(off / 2));
}

void gpu_vk_copy(u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h) {
    if (!ready || !w || !h) return;
    begin_frame();
    if (is_dirty((int)sx, (int)sy, (int)(sx + w - 1), (int)(sy + h - 1))) sync_read();
    write_pass(1, dx, dy, w, h, (int)sx, (int)sy);
}

/* ---------------------------------------------------------------- read back */
/* the whole VRAM into the readback buffer at native size (a nearest blit first at scales above 1) */
static void readback(void) {
    begin_frame();
    end_pass();
    layout_draw(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImage src = img_draw;
    if (S > 1) {
        barrier(img_native, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit bl = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { 1024 * S, 512 * S, 1 } },
                           { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { 1024, 512, 1 } } };
        vkCmdBlitImage(F->cmd, img_draw, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img_native, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        barrier(img_native, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        src = img_native;
    }
    VkBufferImageCopy bc = { .bufferOffset = 0, .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 1024, 512, 1 } };
    vkCmdCopyImageToBuffer(F->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bc);
    submit(1);
    n_reads++;
}
void gpu_vk_read(u32 x, u32 y, u32 w, u32 h, u16 *out) {
    if (!ready) return;
    readback();
    const u16 *v = (const u16 *)rbp;
    for (u32 j = 0; j < h; j++) for (u32 i = 0; i < w; i++) out[j * w + i] = v[((y + j) & 511) * 1024 + ((x + i) & 1023)];
}
void gpu_vk_read_all(u16 *out) {
    if (!ready) return;
    readback();
    memcpy(out, rbp, READBACK);
}

/* ---------------------------------------------------------------- the field: the display picture */
static void disp_image(int w, int h) {
    if (w == disp_w && h == disp_h) return;
    if (img_disp) { vkDeviceWaitIdle(V->dev); vkDestroyImageView(V->dev, view_disp, NULL); vkDestroyImage(V->dev, img_disp, NULL); vkFreeMemory(V->dev, mem_disp, NULL); }
    make_image(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, &img_disp, &mem_disp, &view_disp);
    lay_disp = VK_IMAGE_LAYOUT_UNDEFINED;
    disp_w = w; disp_h = h;
}

/* the late layer of the buffer being shown (PS1_DRAW_LATE), or NULL; it closes */
static Late *late_shown(const GpuDisplay *d) {
    if ((d->x != seen_x[0] || d->y != seen_y[0]) && (d->x != seen_x[1] || d->y != seen_y[1])) {
        seen_x[1] = seen_x[0]; seen_y[1] = seen_y[0]; seen_x[0] = d->x; seen_y[0] = d->y;
    }
    seen_w = d->w; seen_h = d->h;
    for (int i = 0; i < N_LATE; i++) {
        Late *L = &lates[i];
        if (L->used && L->nv && abs(d->x - L->x) < 8 && abs(d->y - L->y) < 8) { L->closed = 1; return L; }
    }
    return NULL;
}
/* draws it into the picture (COLOR_ATTACHMENT_OPTIMAL), VRAM's drawing area mapped onto the display area */
static void late_draw(const Late *L, const GpuDisplay *d, int w, int h) {
    room(L->nv * (u32)sizeof(Vtx), 0);
    const u32 base = F->vo / (u32)sizeof(Vtx);
    memcpy(F->vp + F->vo, L->v, L->nv * sizeof(Vtx));
    F->vo += L->nv * (u32)sizeof(Vtx);
    layout_read(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view_disp,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { (u32)w, (u32)h } }, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &ca };
    vkCmdBeginRendering(F->cmd, &ri);
    VkViewport vp = { (float)(-d->x * S), (float)(-d->y * S), 1024.0f * (float)S, 512.0f * (float)S, 0, 1 };
    vkCmdSetViewport(F->cmd, 0, 1, &vp);
    VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(F->cmd, 0, 1, &F->vb, &zero);
    bind_vram(view_read);
    const int off[4] = { d->x, d->y, 0, 0 };
    push_consts(0, 1024 * S, 512 * S, NULL, off);
    int bound = -1;
    for (u32 i = 0; i < L->nr; i++) {
        const LateRun *r = &L->r[i];
        int x0 = (r->x0 - d->x) * S, y0 = (r->y0 - d->y) * S, x1 = (r->x1 + 1 - d->x) * S, y1 = (r->y1 + 1 - d->y) * S;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        if (x1 <= x0 || y1 <= y0 || !r->n) continue;
        if (bound != r->pipe) { vkCmdBindPipeline(F->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[r->pipe]); bound = r->pipe; }
        const VkRect2D sc = { { x0, y0 }, { (u32)(x1 - x0), (u32)(y1 - y0) } };
        vkCmdSetScissor(F->cmd, 0, 1, &sc);
        vkCmdDraw(F->cmd, r->n, 1, base + r->first, 0);
    }
    vkCmdEndRendering(F->cmd);
    cur_pipe = -1;
}

int gpu_vk_hold_present;
void gpu_vk_field(const GpuDisplay *d, u8 *rgba, int *ow, int *oh) {
    if (!ready) return;
    const int w = d->w * S, h = d->h * S;
    begin_frame();
    end_pass();
    Late *late = !d->depth24 ? late_shown(d) : NULL;
    if (!d->enabled) late = NULL;
    if (late) sync_read();                   /* its textures as VRAM has them now */
    disp_image(w, h);
    layout_draw(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    barrier(img_disp, VK_IMAGE_ASPECT_COLOR_BIT, lay_disp, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view_disp,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue = { .color = { .float32 = { 0, 0, 0, 1 } } } };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { (u32)w, (u32)h } }, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &ca };
    vkCmdBeginRendering(F->cmd, &ri);
    if (d->enabled) {
        VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
        VkRect2D sc = { { 0, 0 }, { (u32)w, (u32)h } };
        vkCmdSetViewport(F->cmd, 0, 1, &vp);
        vkCmdSetScissor(F->cmd, 0, 1, &sc);
        vkCmdBindPipeline(F->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[P_DISP]);
        bind_vram(view_draw);
        const int a[4] = { d->x, d->y, d->w, d->h }, b[4] = { 0, 0, w, h };
        push_consts(d->depth24, w, h, a, b);
        vkCmdDraw(F->cmd, 4, 1, 0, 0);
    }
    vkCmdEndRendering(F->cmd);
    cur_pipe = -1;
    if (d->enabled && game_vk_composite_wanted()) {   /* a game's passes over the picture (ps1_vk_game.h) */
        barrier(img_depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        const Ps1VkFrame fr = { F->cmd, img_disp, view_disp, w, h, view_draw, view_depth, samp, samp_lin, *d, S, frame_i };
        game_vk_composite(&fr);
        barrier(img_depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        n_composites++;
    }
    if (late) late_draw(late, d, w, h);
    barrier(img_disp, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    lay_disp = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (rgba) {
        VkBufferImageCopy bc = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { (u32)w, (u32)h, 1 } };
        if ((u32)(w * h * 4) <= rb_size) {
            vkCmdCopyImageToBuffer(F->cmd, img_disp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bc);
            submit(1);
            memcpy(rgba, rbp, (size_t)w * (size_t)h * 4);
        } else submit(0);
    } else submit(0);
    if (ow) *ow = w;
    if (oh) *oh = h;
    n_frames++;
    if (!ps1_headless && !gpu_vk_hold_present) video_present_vk(img_disp, w, h);
}

/* ---------------------------------------------------------------- set up */
int gpu_vk_scale(void) { return S; }

static void blend_probe(void);

int gpu_vk_init(int scale) {
    if (ready) return 1;
    if (!video_vk_context()) { ps1_logf("gpu_vk: no Vulkan device; the software renderer draws\n"); return 0; }
    S = scale < 1 ? 1 : scale > 8 ? 8 : scale;
    HALF = 0.5f / (float)S;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(V->phys, VFMT, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((fp.optimalTilingFeatures & need) != need) { ps1_logf("gpu_vk: A1R5G5B5 can't be drawn to and sampled here; the software renderer draws\n"); return 0; }
    if (!V->dual_src) ps1_logf("gpu_vk: no dual-source blending: semi-transparency is drawn opaque\n");
    if (!V->depth_bounds) ps1_logf("gpu_vk: no depth bounds test: the mask check is off\n");
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V->qfam };
    VKC(vkCreateCommandPool(V->dev, &pci, NULL, &pool));
    for (int i = 0; i < FRAMES; i++) {
        Frame *f = &frames[i];
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        VKC(vkAllocateCommandBuffers(V->dev, &ai, &f->cmd));
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VKC(vkCreateFence(V->dev, &fi, NULL, &f->fence));
        make_buffer(STREAM_V, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &f->vb, &f->vm, &f->vp);
        make_buffer(STREAM_U, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, &f->ub, &f->um, &f->up);
        VkBufferViewCreateInfo bv = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = f->ub, .format = VK_FORMAT_R16_UINT, .range = VK_WHOLE_SIZE };
        VKC(vkCreateBufferView(V->dev, &bv, NULL, &f->uview));
    }
    rb_size = READBACK * 2 * (u32)(S * S);                       /* a 1024 x 512 RGBA picture at the render scale */
    make_buffer(rb_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rb, &rbm, &rbp);
    const VkImageUsageFlags cu = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    make_image(1024 * S, 512 * S, VFMT, cu, VK_IMAGE_ASPECT_COLOR_BIT, &img_draw, &mem_draw, &view_draw);
    make_image(1024 * S, 512 * S, VFMT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &img_read, &mem_read, &view_read);
    make_image(1024 * S, 512 * S, DFMT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, &img_depth, &mem_depth, &view_depth);
    if (S > 1) make_image(1024, 512, VFMT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &img_native, &mem_native, NULL);
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    VKC(vkCreateSampler(V->dev, &si, NULL, &samp));
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    VKC(vkCreateSampler(V->dev, &si, NULL, &samp_lin));
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 2, .pBindings = b };
    VKC(vkCreateDescriptorSetLayout(V->dev, &dci, NULL, &dsl));
    VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48 };
    VkPipelineLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    VKC(vkCreatePipelineLayout(V->dev, &lci, NULL, &pl));
    cache_load();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    VkShaderModule vs = shader(ps1_vert, sizeof ps1_vert), fs = shader(ps1_frag, sizeof ps1_frag);
    VkShaderModule qs = shader(ps1_quad_vert, sizeof ps1_quad_vert), ws = shader(ps1_write_frag, sizeof ps1_write_frag);
    VkShaderModule ds = shader(ps1_disp_frag, sizeof ps1_disp_frag);
    pipes[P_ADD] = make_pipe(vs, fs, 0, 0, VFMT);
    pipes[P_ADD_MC] = make_pipe(vs, fs, 0, 1, VFMT);
    pipes[P_SUB] = make_pipe(vs, fs, 1, 0, VFMT);
    pipes[P_SUB_MC] = make_pipe(vs, fs, 1, 1, VFMT);
    pipes[P_WRITE] = make_pipe(qs, ws, 2, 0, VFMT);
    pipes[P_WRITE_MC] = make_pipe(qs, ws, 2, 1, VFMT);
    pipes[P_DISP] = make_pipe(qs, ds, 3, 0, VK_FORMAT_R8G8B8A8_UNORM);
    pipes[P_LATE_ADD] = make_pipe(vs, fs, 4, 0, VK_FORMAT_R8G8B8A8_UNORM);
    pipes[P_LATE_SUB] = make_pipe(vs, fs, 5, 0, VK_FORMAT_R8G8B8A8_UNORM);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    pipe_ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    vkDestroyShaderModule(V->dev, vs, NULL); vkDestroyShaderModule(V->dev, fs, NULL);
    vkDestroyShaderModule(V->dev, qs, NULL); vkDestroyShaderModule(V->dev, ws, NULL); vkDestroyShaderModule(V->dev, ds, NULL);
    /* VRAM starts black, every mask bit clear (as gpu_vram) */
    begin_frame();
    VkClearColorValue black = { { 0, 0, 0, 0 } };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, dr = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    barrier(img_draw, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    barrier(img_read, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    barrier(img_depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(F->cmd, img_draw, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &cr);
    vkCmdClearColorImage(F->cmd, img_read, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &cr);
    VkClearDepthStencilValue z = { 0, 0 };
    vkCmdClearDepthStencilImage(F->cmd, img_depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &dr);
    barrier(img_depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    lay_draw = lay_read = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    cur_sc = (VkRect2D){ { 0, 0 }, { 1024u * (u32)S, 512u * (u32)S } };
    submit(1);
    ready = 1;
    blend_probe();
    game_vk_init();
    ps1_logf("gpu_vk: Vulkan renderer on %s, render scale %d, precision %d; %d pipelines made in %.1f ms (saved cache: %zu bytes)\n",
             V->props.deviceName, S, ps1_precision, P_COUNT, pipe_ms, cache_loaded);
    return 1;
}

/* the blend probe, at start: every 5-bit F x B pair through each semi-transparency mode (1x1 flat rectangles over
   uploaded backgrounds), read back and checked against the console's integer rules. If B/2+F/2 comes out wrong
   (NVIDIA: its blend rounding at 5 bits isn't the one the factors rely on), that mode is drawn in the shader from
   the read copy instead (F_DSTREAD) and probed again. VRAM is cleared after, as at start. */
static void blend_probe(void) {
    static u16 bg[32 * 32];
    probing = 1;
    u16 *rd = malloc(1024 * 512 * 2);
    const GpuEnv saved = gpu_env;
    memset(&gpu_env, 0, sizeof gpu_env);
    gpu_env.clip_x1 = 1023; gpu_env.clip_y1 = 511;
    for (int b = 0; b < 32; b++) for (int f = 0; f < 32; f++) bg[b * 32 + f] = (u16)(b | (b << 5) | (b << 10));
    for (int m = 0; m < 4; m++) {
        gpu_vk_upload((u32)(m * 32), 0, 32, 32, bg);
        gpu_env.abr = (u32)m;
        for (int b = 0; b < 32; b++) for (int f = 0; f < 32; f++) {
            const u32 c = (u32)(f * 8) * 0x010101u;
            const u32 w[2] = { 0x6a000000u | c, ((u32)b << 16) | (u32)(m * 32 + f) };   /* 1x1 semi rectangle */
            gpu_vk_rect(w);
        }
    }
    gpu_vk_read_all(rd);
    int bad[4] = { 0 };
    for (int m = 0; m < 4; m++) for (int b = 0; b < 32; b++) for (int f = 0; f < 32; f++) {
        int want = m == 0 ? (b + f) >> 1 : m == 1 ? b + f : m == 2 ? b - f : b + (f >> 2);
        want = want < 0 ? 0 : want > 31 ? 31 : want;
        const int got = rd[b * 1024 + m * 32 + f] & 31;
        if (got != want) { if (bad[m]++ < 4) ps1_logf("gpu_vk: blend probe mode %d: F %d B %d gives %d, the console %d\n", m, f, b, got, want); }
    }
    ps1_logf("gpu_vk: blend probe (1,024 pairs a mode): wrong in mode 0 %d, mode 1 %d, mode 2 %d, mode 3 %d%s\n", bad[0], bad[1], bad[2], bad[3],
             shader_blend0 ? " (with B/2+F/2 in the shader)" : "");
    if (bad[0] && !shader_blend0) { shader_blend0 = 1; ps1_logf("gpu_vk: B/2+F/2 drawn in the shader on this GPU; probing again\n"); free(rd); gpu_env = saved; blend_probe(); return; }
    static const u16 zero[128 * 32];
    gpu_vk_upload(0, 0, 128, 32, zero);
    gpu_env = saved;
    free(rd);
    probing = 0;
}

void gpu_vk_close(void) {
    if (!ready) return;
    submit(1);
    vkDeviceWaitIdle(V->dev);
    game_vk_close();
    cache_save();
}

void gpu_vk_stats(FILE *f) {
    if (!ready) return;
    fprintf(f, "gpu_vk: scale %d; %llu primitives (%llu triangles) in %llu draw calls; %llu VRAM writes, %llu texture copies, "
               "%llu read-backs, %llu fields\n", S, (unsigned long long)n_draws, (unsigned long long)n_tris, (unsigned long long)n_batches,
            (unsigned long long)n_writes, (unsigned long long)n_syncs, (unsigned long long)n_reads, (unsigned long long)n_frames);
    if (n_late) fprintf(f, "gpu_vk: %llu primitives drawn late (a game's layer over its passes)\n", (unsigned long long)n_late);
    if (n_composites) fprintf(f, "gpu_vk: a game's frame-end passes on %llu fields\n", (unsigned long long)n_composites);
}

/* ---------------------------------------------------------------- a game's own passes (ps1_vk_game.h) */
VkPipelineCache pvk_pipeline_cache(void) { return pcache; }
int pvk_scale(void) { return S; }
VkShaderModule pvk_shader(const u32 *code, size_t size) { return shader(code, size); }
void pvk_make_image(int w, int h, VkFormat fmt, VkImageUsageFlags use, VkImageAspectFlags aspect, VkImage *img, VkDeviceMemory *mem,
                    VkImageView *view) { make_image(w, h, fmt, use, aspect, img, mem, view); }
void pvk_make_buffer(u32 size, VkBufferUsageFlags use, VkBuffer *b, VkDeviceMemory *m, u8 **map) { make_buffer(size, use, b, m, map); }
void pvk_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { aspect, 0, 1, 0, 1 } };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
    vkCmdPipelineBarrier2(cb, &d);
}
void pvk_push_ds(VkCommandBuffer cb, VkPipelineLayout layout, u32 set, u32 n, const VkWriteDescriptorSet *w) {
    V->push_ds(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, set, n, w);
}
VkPipeline pvk_pipeline(const PvkPipe *p) {
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = p->vs, .pName = "main" },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = p->fs, .pName = "main" } };
    VkVertexInputBindingDescription vb[2] = { { 0, p->vstride, VK_VERTEX_INPUT_RATE_VERTEX }, { 1, p->istride, VK_VERTEX_INPUT_RATE_INSTANCE } };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = p->nattr ? (p->istride ? 2u : 1u) : 0u, .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = p->nattr, .pVertexAttributeDescriptions = p->attr };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = p->topo ? p->topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1 };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = p->depth != 0, .depthWriteEnable = p->depth != 0, .depthCompareOp = p->depth_op };
    VkPipelineColorBlendAttachmentState cb[2] = { { .colorWriteMask = 0xf, .blendEnable = p->blend != 0,
        .srcColorBlendFactor = p->blend == 1 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = p->blend == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .alphaBlendOp = VK_BLEND_OP_ADD },
        { .colorWriteMask = 0xf } };
    const u32 ncol = p->color2 ? 2u : 1u;
    const VkFormat cf[2] = { p->color, p->color2 };
    VkPipelineColorBlendStateCreateInfo bs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = ncol, .pAttachments = cb };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = ncol, .pColorAttachmentFormats = cf,
        .depthAttachmentFormat = p->depth };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs, .pDynamicState = &dy, .layout = p->layout };
    VkPipeline pp;
    VKC(vkCreateGraphicsPipelines(V->dev, pcache, 1, &ci, NULL, &pp));
    return pp;
}
