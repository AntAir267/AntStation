/* The GS on the GPU: see gs_vk.h and runtime/GSVK.md. Our own code.

   Commands are recorded in GS order and run at a sync point, in that order, as compute dispatches
   with a barrier between them. Consecutive draws into the same FRAME/ZBUF become one dispatch over
   their joint bounding box, where each invocation owns a pixel and runs the primitives in order; a
   draw that reads a texture from memory the open batch writes starts a new batch, so render-to-
   texture sees finished pixels. */
#define _GNU_SOURCE                     /* strcasestr */
#include <math.h>
#include <xmmintrin.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "kernel.h"
#include "gs.h"
#include "gs_vk.h"
#include "gsvk_spv.h"

int g_gsvk;

#define VKC(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) fatal("gsvk: %s failed (%d)", #x, (int)r_); } while (0)

enum { K_DRAW, K_WRITE, K_COPY, K_CLUT, K_TEST, K_N };
enum { B_MEM, B_SWZ, B_CLUT, B_SETUP, B_PRIM, B_DATA, B_STAGE, B_N };

#ifndef MAX_SETUPS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_SETUPS 8192u
#endif
#ifndef MAX_PRIMS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_PRIMS 65536u
#endif
#ifndef MAX_DATA                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_DATA (4u << 20)             /* transfer pixels per run */
#endif
#ifndef MAX_CMDS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_CMDS 32768u
#endif
#define SUBMIT_WORK (64ull << 20)       /* pixel x primitive tests per submission */
#define SERIAL_COST 256u               /* a serial pixel costs about this many parallel ones */
#ifndef BATCH_PRIMS
#define BATCH_PRIMS 1024u              /* primitives per draw batch (one dispatch) */
#endif

typedef struct Buf { VkBuffer b; VkDeviceMemory m; void *map; VkDeviceSize size; } Buf;
typedef struct Cmd { u32 kind, pc[16], npc, gx, gy; } Cmd;

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static u32 qfam;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool pool;
static VkCommandBuffer cb;
static VkFence fence;
static Buf bufs[B_N];
static VkDescriptorSetLayout dsl;
static VkPipelineLayout pl;
static VkDescriptorPool dpool;
static VkDescriptorSet ds;
static VkPipeline pipes[K_N];

static Cmd *cmds; static u32 ncmds;
static u64 n_gpu_draws, n_uploads;     /* draws the GPU took; uploads after the CPU drew (tests) */
static u32 nsetups, nprims, ndata;
static u32 last_setup[64]; static int have_last_setup;

/* the open draw batch */
static int batch_open;
static u32 batch_first, batch_key[5];
static int bx0, by0, bx1, by1;
static u32 bw_lo, bw_hi;                /* bytes it writes */
static u32 br_lo, br_hi;                /* bytes its textures read (br_hi 0: none) */
static u64 n_batches, n_largest;        /* batches closed, the most primitives in one (tests) */

static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i & 1) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    fatal("gsvk: no memory type %#x", (unsigned)want);
}

static void make_buf(Buf *b, VkDeviceSize size, VkBufferUsageFlags use, int host) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use };
    VKC(vkCreateBuffer(dev, &bi, NULL, &b->b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b->b, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = memtype(mr.memoryTypeBits, host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                           : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VKC(vkAllocateMemory(dev, &ma, NULL, &b->m));
    VKC(vkBindBufferMemory(dev, b->b, b->m, 0));
    b->size = size;
    if (host) VKC(vkMapMemory(dev, b->m, 0, size, 0, &b->map));
}

static VkPipeline make_pipe(const u32 *code, size_t bytes) {
    VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code };
    VkShaderModule sm; VKC(vkCreateShaderModule(dev, &si, NULL, &sm));
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl };
    VkPipeline p; VKC(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p));
    vkDestroyShaderModule(dev, sm, NULL);
    return p;
}

/* one-off GPU work outside a run: record into cb, submit, wait */
static void begin(void) {
    VKC(vkResetFences(dev, 1, &fence));
    VKC(vkResetCommandBuffer(cb, 0));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cb, &bi));
}
static void end_wait(void) {
    VKC(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    VKC(vkQueueSubmit(queue, 1, &si, fence));
    VKC(vkWaitForFences(dev, 1, &fence, VK_TRUE, ~0ull));
}
/* transfer results (download copies) or shader results (self-test) -> the CPU reading the mapped
   buffer after the fence: a fence makes the work done, this makes its writes visible to the host */
static void barrier_host_read(void) {
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        0, 1, &mb, 0, NULL, 0, NULL);
}
static void barrier_all(void) {
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

/* g_gs_mem and the CPU's CLUT -> the GPU */
void gsvk_upload(void) {
    if (!g_gsvk) return;
    n_uploads++;
    u8 *st = bufs[B_STAGE].map;
    memcpy(st, g_gs_mem, GS_MEM_SIZE);
    memcpy(st + GS_MEM_SIZE, g_gs.clut, sizeof g_gs.clut);
    begin();
    VkBufferCopy c1 = { 0, 0, GS_MEM_SIZE }, c2 = { GS_MEM_SIZE, 0, sizeof g_gs.clut };
    vkCmdCopyBuffer(cb, bufs[B_STAGE].b, bufs[B_MEM].b, 1, &c1);
    vkCmdCopyBuffer(cb, bufs[B_STAGE].b, bufs[B_CLUT].b, 1, &c2);
    barrier_all();                      /* the copies before any later dispatch reads them (submission order
                                           alone orders execution, not memory) */
    end_wait();
}

/* Start-up self-test (gs_selftest.comp): the GPU's ddiv, fma and unfused a*b+c on edge cases and
   random operands, against the CPU's correctly rounded answers. Exact drawing depends on ddiv and
   unfused a*b+c (fma is reported, not used), so a difference there leaves the GS to the CPU
   (PS2_GSVK_FORCE=1 overrides, for diagnosis).
   [verified 2026-12-21: TXR0's VBLANK 633 text sprite differs on RADV (RDNA 3.5, R7 200) by a texel
   that one ulp of ddiv(3936, 7311) decides; NVIDIA matched] */
static u64 st_rng = 0x9e3779b97f4a7c15ull;
static u64 st_next(void) { st_rng ^= st_rng << 13; st_rng ^= st_rng >> 7; st_rng ^= st_rng << 17; return st_rng; }
static double st_val(void) {             /* GS-like magnitudes: small integers, 1/16 steps, wide floats */
    u64 r = st_next();
    switch (r & 3) {
    case 0: return (double)(s64)((r >> 8) % 65536) - 32768.0;
    case 1: return (double)((r >> 8) % 1048576) / 16.0;
    case 2: { double v; u64 b = (r >> 2) & 0x800fffffffffffffull; b |= (u64)(1023 - 40 + (int)((r >> 52) % 80)) << 52; memcpy(&v, &b, 8); return v; }
    default: return (double)((r >> 8) % 8192) + 0.5;
    }
}
static int selftest(void) {
    enum { N = 8192 };
    u32 *d = (u32 *)bufs[B_DATA].map;
    double fixed[][3] = { { 3936, 7311, 48 }, { 1, 3, 0 }, { 2, 3, 0 }, { 7311, 3936, 0 }, { 4464, 7311, 48 } };
    for (u32 k = 0; k < N; k++) {
        double v[3];
        if (k < sizeof fixed / sizeof fixed[0]) memcpy(v, fixed[k], sizeof v);
        else { v[0] = st_val(); do v[1] = st_val(); while (v[1] == 0); v[2] = st_val(); }
        memcpy(d + k * 12, v, 24);
    }
    begin();
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[K_TEST]);
    u32 pc[16] = { N };
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, pc);
    vkCmdDispatch(cb, (N + 63) / 64, 1, 1);
    barrier_host_read();
    end_wait();
    unsigned csr = _mm_getcsr();
    _mm_setcsr(csr & ~0x6000u);         /* the CPU's answers round to nearest, whatever the EE set */
    int bad[3] = { 0, 0, 0 };
    const char *what[3] = { "ddiv", "fma", "a*b+c" };
    for (u32 k = 0; k < N; k++) {
        double v[6]; memcpy(v, d + k * 12, 48);
        volatile double m = v[0] * v[1];
        double want[3] = { v[0] / v[1], fma(v[0], v[1], v[2]), m + v[2] };
        for (int t = 0; t < 3; t++) {
            if (!memcmp(&v[3 + t], &want[t], 8) || (want[t] != want[t] && v[3 + t] != v[3 + t])) continue;
            if (!bad[t]++) LOG("gsvk self-test: %s(%a, %a%s%a) gpu %a cpu %a", what[t], v[0], v[1], t ? ", " : "", t ? v[2] : 0.0, v[3 + t], want[t]);
        }
    }
    _mm_setcsr(csr);
    /* fma isn't used by the drawing (gs_math.glsl), so its count is only reported */
    LOG("gsvk self-test: %d ddiv, %d a*b+c of %d differ from the CPU%s (fma: %d differ, not used)", bad[0], bad[2], N,
        bad[0] || bad[2] ? "" : ": exact", bad[1]);
    return !bad[0] && !bad[2];
}

static int init_vulkan(void) {
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "antstation-gs", .apiVersion = VK_API_VERSION_1_2 };
    const char *layers[] = { "VK_LAYER_KHRONOS_validation" };
    int validate = getenv("PS2_GS_VALIDATE") != NULL;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledLayerCount = validate, .ppEnabledLayerNames = layers };
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { LOG("gsvk: no Vulkan instance%s", validate ? " (is the validation layer installed?)" : ""); return 0; }
    if (validate) LOG("gsvk: Vulkan validation layer on");
    VkPhysicalDevice pd[8]; u32 npd = 8;
    if (vkEnumeratePhysicalDevices(inst, &npd, pd) < 0 || !npd) { LOG("gsvk: no Vulkan device"); return 0; }
    VkPhysicalDeviceFeatures f = { 0 };
    /* the window's GPU: PS2_VK_DEVICE=<name part> picks it as it does for the window (video.c) */
    const char *want = getenv("PS2_VK_DEVICE");
    if (want && !*want) want = NULL;
    for (u32 i = 0; i < npd && !phys; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p);
        VkPhysicalDeviceFeatures pf; vkGetPhysicalDeviceFeatures(pd[i], &pf);
        if (!pf.shaderInt64 || !pf.shaderFloat64) { LOG("gsvk: %s lacks 64-bit integers or doubles in shaders", p.deviceName); continue; }
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && npd > 1 && !want) continue;
        if (want && !strcasestr(p.deviceName, want)) continue;
        phys = pd[i]; LOG("gsvk: GS on %s", p.deviceName);
    }
    if (!phys) { LOG("gsvk: no suitable GPU%s%s; the software GS draws", want ? " matching PS2_VK_DEVICE=" : "", want ? want : ""); return 0; }
    f.shaderInt64 = VK_TRUE; f.shaderFloat64 = VK_TRUE;
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    u32 nq = 16; VkQueueFamilyProperties qp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    qfam = ~0u;
    for (u32 i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfam = i; break; }
    float prio = 1;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfam, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .pEnabledFeatures = &f };
    VKC(vkCreateDevice(phys, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    VKC(vkCreateCommandPool(dev, &pci, NULL, &pool));
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VKC(vkAllocateCommandBuffers(dev, &ai, &cb));
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VKC(vkCreateFence(dev, &fi, NULL, &fence));

    VkBufferUsageFlags sto = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    size_t swz_bytes;
    const u32 *swz = gs_swizzle_tables(&swz_bytes);
    make_buf(&bufs[B_MEM], GS_MEM_SIZE, sto, 0);
    make_buf(&bufs[B_SWZ], swz_bytes, sto, 1);
    memcpy(bufs[B_SWZ].map, swz, swz_bytes);
    make_buf(&bufs[B_CLUT], sizeof g_gs.clut, sto, 0);
    make_buf(&bufs[B_SETUP], MAX_SETUPS * 256u, sto, 1);
    make_buf(&bufs[B_PRIM], MAX_PRIMS * 192u, sto, 1);
    make_buf(&bufs[B_DATA], (MAX_DATA > 8192u * 12u ? MAX_DATA : 8192u * 12u) * 4u, sto, 1);   /* also the self-test's 8192 cases */
    make_buf(&bufs[B_STAGE], GS_MEM_SIZE + sizeof g_gs.clut, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1);

    VkDescriptorSetLayoutBinding lb[6];
    for (u32 i = 0; i < 6; i++) lb[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = lb };
    VKC(vkCreateDescriptorSetLayout(dev, &dli, NULL, &dsl));
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VKC(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VKC(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VKC(vkAllocateDescriptorSets(dev, &dai, &ds));
    VkDescriptorBufferInfo dbi[6]; VkWriteDescriptorSet w[6];
    for (u32 i = 0; i < 6; i++) {
        dbi[i] = (VkDescriptorBufferInfo){ bufs[i].b, 0, VK_WHOLE_SIZE };
        w[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
    }
    vkUpdateDescriptorSets(dev, 6, w, 0, NULL);
    pipes[K_DRAW] = make_pipe(spv_gs_draw, sizeof spv_gs_draw);
    pipes[K_WRITE] = make_pipe(spv_gs_write, sizeof spv_gs_write);
    pipes[K_COPY] = make_pipe(spv_gs_copy, sizeof spv_gs_copy);
    pipes[K_CLUT] = make_pipe(spv_gs_clut, sizeof spv_gs_clut);
    pipes[K_TEST] = make_pipe(spv_gs_selftest, sizeof spv_gs_selftest);
    cmds = calloc(MAX_CMDS, sizeof *cmds);
    if (!cmds) fatal("gsvk: out of memory");
    return 1;
}

extern u64 g_gs_frame;                  /* gs.c: VBLANKs */
/* PS2_GS_CHECK_FROM=VBLANK (check mode): the software GS alone until that VBLANK, then the GPU takes
   the CPU's memory and both draw from there, so a long route can be checked in short pieces */
void gsvk_init(void) {
    static int done, want = -1;
    static long from;
    if (done) return;
    if (want < 0) {
        const char *e = getenv("PS2_GS");
        want = !e ? 0 : !strcmp(e, "vk") ? 1 : !strcmp(e, "check") ? 2 : 0;
        const char *f = getenv("PS2_GS_CHECK_FROM");
        from = want == 2 && f ? atol(f) : 0;
    }
    if (want == 2 && (long)g_gs_frame < from) return;
    done = 1;
    if (!want) return;
    if (!init_vulkan()) return;
    if (!selftest() && !getenv("PS2_GSVK_FORCE")) {
        LOG("gsvk: this GPU's double arithmetic isn't exact enough; the software GS draws (PS2_GSVK_FORCE=1 to use it anyway)");
        return;
    }
    g_gsvk = want;
    gsvk_upload();
    LOG("gsvk: %s (from VBLANK %llu)", want == 1 ? "the GPU draws (PS2_GS=vk)" : "both draw, GS memory compared at every sync (PS2_GS=check)", (unsigned long long)g_gs_frame);
}

/* ------------------------------------------------------------------------------- recording */
static void run_cmds(int download);

/* Room. Every recording call reserves what it will add (commands, primitives, setups, transfer
   words) BEFORE it adds anything, running what's recorded when it doesn't fit: a run resets all four
   arrays, so a command must never be added after a run that dropped what it points at. One command
   stays reserved for the open draw batch, which run_cmds closes first. Batches are never serial
   (self-texturing draws go out at once), so closing one is always exactly one command. */
static u64 fills[4];                    /* runs started because an array was full: commands, primitives, setups, words */
static void reserve(u32 ncmd, u32 nprim, u32 nsetup, u32 nword) {
    int full[4] = { ncmds + ncmd + 1 > MAX_CMDS, nprims + nprim > MAX_PRIMS, nsetups + nsetup > MAX_SETUPS, ndata + nword > MAX_DATA };
    if (full[0] || full[1] || full[2] || full[3]) {
        for (int i = 0; i < 4; i++) fills[i] += full[i];
        run_cmds(0);
    }
    if (ncmds + ncmd + 1 > MAX_CMDS || nprims + nprim > MAX_PRIMS || nsetups + nsetup > MAX_SETUPS || ndata + nword > MAX_DATA)
        fatal("gsvk: one recording needs more room than a whole run has");
}
static Cmd *put_cmd(u32 kind) {         /* room was reserved */
    if (ncmds >= MAX_CMDS) fatal("gsvk: command array overrun");
    Cmd *c = &cmds[ncmds++];
    memset(c, 0, sizeof *c);
    c->kind = kind;
    return c;
}
/* a 1D dispatch of n invocations (64 a group) within the 65,535 groups a dimension is guaranteed:
   the shaders take their index as y * (groups in x) * 64 + x */
static void groups_for(Cmd *c, u32 n) {
    u32 g = (n + 63) / 64;
    if (!g) g = 1;
    c->gx = g < 4096 ? g : 4096;
    c->gy = (g + c->gx - 1) / c->gx;
}
static void put_draw(u32 first, u32 count, u32 x0, u32 y0, u32 w, u32 h, u32 serial) {
    static int reverse = -1;            /* PS2_GSVK_REVERSE=1: parallel draws run a group at a time, last first (tests) */
    if (reverse < 0) reverse = getenv("PS2_GSVK_REVERSE") != NULL;
    Cmd *c = put_cmd(K_DRAW);
    c->pc[0] = first; c->pc[1] = count; c->pc[2] = x0; c->pc[3] = y0; c->pc[4] = w; c->pc[5] = h;
    c->pc[6] = serial | (!serial && reverse ? 2u : 0u);
    c->npc = 7; c->gx = serial ? 1 : (w + 7) / 8; c->gy = serial ? 1 : (h + 7) / 8;
}
static u32 run_no;                      /* counts runs: a primitive added in an older run is gone */
static void close_batch(void) {
    if (!batch_open) return;
    batch_open = 0;
    n_batches++;
    if (nprims - batch_first > n_largest) n_largest = nprims - batch_first;
    put_draw(batch_first, nprims - batch_first, (u32)bx0, (u32)by0, (u32)(bx1 - bx0 + 1), (u32)(by1 - by0 + 1), 0);
}
/* a primitive and its setup into the run's arrays (room reserved); returns its index */
static u32 add_prim(const u32 setup[64], const u32 prim[48]) {
    if (!have_last_setup || memcmp(setup, last_setup, sizeof last_setup)) {
        memcpy((u32 *)bufs[B_SETUP].map + nsetups * 64u, setup, 256);
        memcpy(last_setup, setup, sizeof last_setup);
        have_last_setup = 1;
        nsetups++;
    }
    u32 *p = (u32 *)bufs[B_PRIM].map + nprims * 48u;
    memcpy(p, prim, 192);
    p[1] = nsetups - 1;
    return nprims++;
}
/* One primitive drawn piece by piece in row order: bands (rows[3i..3i+2] = first row, last row,
   serial; nbands 0 = the whole primitive serially). A parallel band is one dispatch; a serial band
   is one command per row (each row one invocation in the CPU's pixel order, so the same result, and
   no invocation runs long enough for a GPU timeout). Pieces run in order with barriers between, so
   a run between two of them changes nothing; the primitive is added again after one. */
static void draw_pieces(const u32 setup[64], const u32 prim[48], const u32 *rows, int nbands) {
    u32 x0 = prim[2], w = prim[3] - prim[2] + 1, at = ~0u, first = 0;
    u32 chunk = MAX_CMDS / 2;
    for (int i = 0; i < (nbands ? nbands : 1); i++) {
        u32 y0 = nbands ? rows[3 * i] : prim[4], y1 = nbands ? rows[3 * i + 1] : prim[5], serial = nbands ? rows[3 * i + 2] : 1;
        for (u32 y = y0; y <= y1; ) {
            u32 n = serial ? (y1 - y + 1 < chunk ? y1 - y + 1 : chunk) : 1;
            reserve(n, 1, 1, 0);
            if (at != run_no) { first = add_prim(setup, prim); at = run_no; }
            if (!serial) { put_draw(first, 1, x0, y0, w, y1 - y0 + 1, 0); break; }
            for (u32 j = 0; j < n; j++) put_draw(first, 1, x0, y + j, w, 1, 1);
            y += n;
        }
    }
}

/* Byte ranges of GS memory, [lo, hi). Addresses wrap at 4 MB (get32 and write_pixel mask them), so
   a range running past the end really continues at 0: count it as meeting everything (rare, safe). */
static int overlaps(u32 a_lo, u32 a_hi, u32 b_lo, u32 b_hi) {
    if (a_hi > GS_MEM_SIZE || b_hi > GS_MEM_SIZE) return 1;
    return a_lo < b_hi && b_lo < a_hi;
}


void gsvk_stats(u64 *gpu_draws, u64 *uploads, u64 *batches, u64 *largest) {
    *gpu_draws = n_gpu_draws; *uploads = n_uploads; *batches = n_batches; *largest = n_largest;
}
void gsvk_draw(const u32 setup[64], const u32 prim[48], u32 key[5], u32 wr_lo, u32 wr_hi, u32 tex_lo, u32 tex_hi) {
    n_gpu_draws++;
    int self = tex_hi > tex_lo && overlaps(tex_lo, tex_hi, wr_lo, wr_hi);   /* reads what it writes */
    int x0 = (int)prim[2], x1 = (int)prim[3], y0 = (int)prim[4], y1 = (int)prim[5];
    /* a new batch when this draw's texture meets what the batch writes, or its writes meet what the
       batch's textures read: one dispatch runs them all at once, pixel by pixel */
    if (batch_open && (self || nprims - batch_first >= BATCH_PRIMS || memcmp(key, batch_key, sizeof batch_key) ||
                       (tex_hi > tex_lo && overlaps(tex_lo, tex_hi, bw_lo, bw_hi)) || (br_hi > br_lo && overlaps(wr_lo, wr_hi, br_lo, br_hi))))
        close_batch();
    if (self) { draw_pieces(setup, prim, NULL, 0); return; }   /* on its own, serially, a row a command */
    reserve(0, 1, 1, 0);                /* may run (closing the open batch first) */
    u32 first = add_prim(setup, prim);
    if (!batch_open) {
        batch_open = 1; batch_first = first; memcpy(batch_key, key, sizeof batch_key);
        bx0 = x0; bx1 = x1; by0 = y0; by1 = y1; bw_lo = wr_lo; bw_hi = wr_hi; br_lo = tex_lo; br_hi = tex_hi;
    } else {
        if (tex_hi > tex_lo) {
            if (br_hi <= br_lo) { br_lo = tex_lo; br_hi = tex_hi; }
            else { if (tex_lo < br_lo) br_lo = tex_lo; if (tex_hi > br_hi) br_hi = tex_hi; }
        }
        if (x0 < bx0) bx0 = x0;
        if (x1 > bx1) bx1 = x1;
        if (y0 < by0) by0 = y0;
        if (y1 > by1) by1 = y1;
        if (wr_lo < bw_lo) bw_lo = wr_lo;
        if (wr_hi > bw_hi) bw_hi = wr_hi;
    }
}

/* a self-texturing sprite in the row bands gs_raster.c decides (draw_pieces) */
void gsvk_draw_rows(const u32 setup[64], const u32 prim[48], const u32 *rows, int nbands) {
    n_gpu_draws++;
    close_batch();
    draw_pieces(setup, prim, rows, nbands);
}

/* Two pixels of one transfer rectangle land on the same word when it is wider than its buffer
   (x past the buffer's pages reaches the next page row) or wraps the 2048-pixel coordinate space; the
   CPU's last write wins there, so such transfers run in one invocation in the CPU's order */
static int rect_aliases(u32 bw, u32 psm, u32 sax, u32 say, u32 rrw, u32 rrh) {
    u32 bits = gs_bits_per_pixel(psm);
    u32 pw = bits <= 8 ? 128 : 64;
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    return sax + rrw > per_row * pw || sax + rrw > 2048 || say + rrh > 2048;
}

void gsvk_write(u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay, u32 rrw, u32 start, const u32 *vals, u32 n) {
    close_batch();
    if (!rrw) return;
    u32 serial = rect_aliases(dbw, dpsm, dsax, dsay, rrw, (start + n + rrw - 1) / rrw);
    while (n) {
        u32 want = n < MAX_DATA ? n : MAX_DATA;
        reserve(1, 0, 0, want);         /* room for the words and their command before copying */
        u32 k = MAX_DATA - ndata < n ? MAX_DATA - ndata : n;
        memcpy((u32 *)bufs[B_DATA].map + ndata, vals, k * 4u);
        Cmd *c = put_cmd(K_WRITE);
        u32 pc[10] = { dbp, dbw, dpsm, dsax, dsay, rrw, start, k, ndata, serial };
        memcpy(c->pc, pc, sizeof pc); c->npc = 10;
        if (serial) { c->gx = 1; c->gy = 1; } else groups_for(c, k);
        ndata += k; vals += k; start += k; n -= k;
    }
}

/* the bytes a PSM's w x h rectangle at bp/bw can touch, whole pages */
static void span(u32 bp, u32 bw, u32 psm, u32 h, u32 *lo, u32 *hi) {
    u32 bits = gs_bits_per_pixel(psm);
    u32 pw = bits == 4 ? 128 : bits == 8 ? 128 : 64, ph = bits == 4 ? 128 : bits == 8 ? 64 : bits == 16 ? 64 : 32;
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    *lo = bp * 256; *hi = *lo + ((h + ph - 1) / ph) * per_row * 8192;
}

void gsvk_copy(u32 sbp, u32 sbw, u32 spsm, u32 ssax, u32 ssay, u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay,
               u32 rrw, u32 rrh, u32 dir) {
    close_batch();
    u32 slo, shi, dlo, dhi;
    span(sbp, sbw, spsm, ssay + rrh, &slo, &shi);
    span(dbp, dbw, dpsm, dsay + rrh, &dlo, &dhi);
    /* serial when source and destination can meet, or either rectangle wraps or outruns its buffer
       (the source then reads rows outside its span) */
    int serial = overlaps(slo, shi, dlo, dhi) || rect_aliases(dbw, dpsm, dsax, dsay, rrw, rrh) || rect_aliases(sbw, spsm, ssax, ssay, rrw, rrh);
    reserve(1, 0, 0, 0);
    Cmd *c = put_cmd(K_COPY);
    u32 pc[14] = { sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, dir, (u32)serial };
    memcpy(c->pc, pc, sizeof pc); c->npc = 14;
    if (serial) { c->gx = 1; c->gy = 1; } else groups_for(c, rrw * rrh);
}

void gsvk_clut(u32 cbp, u32 cpsm, u32 csm, u32 csa, int eight, u32 texclut) {
    close_batch();
    reserve(1, 0, 0, 0);
    Cmd *c = put_cmd(K_CLUT);
    u32 pc[6] = { cbp, cpsm, csm, csa, (u32)eight, texclut };
    memcpy(c->pc, pc, sizeof pc); c->npc = 6; c->gx = 1; c->gy = 1;
}

/* ------------------------------------------------------------------------------- running */


/* PS2_GSVK_TIMELOG=1: each submission's commands and its heaviest one, logged before it is
   submitted (so a submission the kernel kills is the last one named), then its time */
#include <time.h>
static double tl_t0;
static double tl_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void tl_submit(u32 a, u32 b, u32 h, u64 hw) {
    const Cmd *c = &cmds[h];
    LOG("gsvk time: submit cmds %u-%u, heaviest #%u kind %u work %llu pc %u %u %u %u %u %u %u", a, b, h, c->kind,
        (unsigned long long)hw, c->pc[0], c->pc[1], c->pc[2], c->pc[3], c->pc[4], c->pc[5], c->pc[6]);
    tl_t0 = tl_now();
}
/* commands per submission, adapted to measured time: about half a second each, far under the
   kernel's ~10 s GPU timeout on any card [verified 2026-12-21: an R7 200 summed 74 commands of
   up to 0.14 s each past the timeout; one per submission ran clean] */
static u32 submit_cap = 16;
static void adapt_cap(double secs) {
    if (secs > 0.5 && submit_cap > 1) submit_cap /= 2;
    else if (secs < 0.1 && submit_cap < MAX_CMDS) submit_cap *= 2;
}
static void tl_done(void) { double d = tl_now() - tl_t0; if (d > 0.05) LOG("gsvk time: %.3f s", d); }

/* a command's cost in pixel tests, a serial one weighted for running in one invocation */
static u64 cmd_work(const Cmd *c) {
    switch (c->kind) {
    case K_DRAW: return (u64)c->pc[4] * c->pc[5] * c->pc[1] * (c->pc[6] & 1u ? SERIAL_COST : 1);
    case K_WRITE: return (u64)c->pc[7] * (c->pc[9] ? SERIAL_COST : 1);
    case K_COPY: return (u64)c->pc[10] * c->pc[11] * (c->pc[13] ? SERIAL_COST : 1);
    default: return (u64)c->gx * c->gy * 64u;
    }
}
static void run_cmds(int download) {
    close_batch();
    if (!ncmds && !download) return;
    begin();
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    /* in pieces of about SUBMIT_WORK pixel-primitive tests per submission, so no one submission runs
       long enough for the kernel's GPU timeout on a slow card (amdgpu resets a job after ~10 s;
       an R7 200's double rate is 1/16) [verified 2026-12-21: "context is lost" after 49 s on it] */
    u64 work = 0;
    static int timelog = -1;
    if (timelog < 0) timelog = getenv("PS2_GSVK_TIMELOG") != NULL;
    static int each = -1;                /* PS2_GSVK_SUBMIT_EACH=1: one command per submission (diagnosis) */
    if (each < 0) each = getenv("PS2_GSVK_SUBMIT_EACH") != NULL;
    u32 seg0 = 0, heavy = 0; u64 heavyw = 0;
    for (u32 i = 0; i < ncmds; i++) {
        const Cmd *c = &cmds[i];
        if (timelog) {
            u64 w = cmd_work(c);
            if (w >= heavyw) { heavyw = w; heavy = i; }
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[c->kind]);
        if (c->kind == K_DRAW && (c->pc[6] & 2u)) {       /* PS2_GSVK_REVERSE: a group a dispatch, last first */
            u32 pc[9]; memcpy(pc, c->pc, 7 * 4);
            for (u32 gy = c->gy; gy-- > 0; )
                for (u32 gx = c->gx; gx-- > 0; ) {
                    pc[7] = gx; pc[8] = gy;
                    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
                    vkCmdDispatch(cb, 1, 1, 1);
                    barrier_all();
                }
        } else {
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, c->npc * 4, c->pc);
            vkCmdDispatch(cb, c->gx, c->gy, 1);
            barrier_all();
        }
        work += cmd_work(c);
        if ((work >= SUBMIT_WORK || each || i + 1 - seg0 >= submit_cap) && i + 1 < ncmds) {
            if (timelog) tl_submit(seg0, i + 1, heavy, heavyw);
            seg0 = i + 1; heavyw = 0;
            double t0 = tl_now();
            end_wait();
            adapt_cap(tl_now() - t0);
            if (timelog) tl_done();
            begin();
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            work = 0;
        }
    }
    if (download) {
        VkBufferCopy c1 = { 0, 0, GS_MEM_SIZE }, c2 = { 0, GS_MEM_SIZE, sizeof g_gs.clut };
        vkCmdCopyBuffer(cb, bufs[B_MEM].b, bufs[B_STAGE].b, 1, &c1);
        vkCmdCopyBuffer(cb, bufs[B_CLUT].b, bufs[B_STAGE].b, 1, &c2);
        barrier_host_read();
    }
    if (timelog) tl_submit(seg0, ncmds, heavy, heavyw);
    double t0 = tl_now();
    end_wait();
    if (ncmds - seg0 >= submit_cap / 2) adapt_cap(tl_now() - t0);
    if (timelog) tl_done();
    ncmds = nsetups = nprims = ndata = 0;
    run_no++;
    have_last_setup = 0;
}

/* check mode: the first differing pixels, by word (address -> page/block for the log) */
extern u64 g_gs_frame;                  /* gs.c: VBLANKs, for the log */
static u64 checks, bad_checks;
static u32 last_ndiff;
static const u8 *gpu_mem_kept;
const u8 *gsvk_gpu_mem(void) { return gpu_mem_kept; }
static void compare(void) {
    const u8 *g = bufs[B_STAGE].map;
    u32 ndiff = 0, first = ~0u;
    for (u32 i = 0; i < GS_MEM_SIZE; i += 4) {
        u32 a, b; memcpy(&a, g + i, 4); memcpy(&b, g_gs_mem + i, 4);
        if (a != b) { if (first == ~0u) first = i; ndiff++; }
    }
    int clut_bad = memcmp(g + GS_MEM_SIZE, g_gs.clut, sizeof g_gs.clut) != 0;
    last_ndiff = ndiff + (u32)clut_bad;
    checks++;
    if (ndiff || clut_bad) {
        if (bad_checks++ < 40) {
            u32 a = 0, b = 0;
            if (first != ~0u) { memcpy(&a, g + first, 4); memcpy(&b, g_gs_mem + first, 4); }
            LOG("gsvk check %llu (VBLANK %llu): %u words differ, first at %#x (block %u) gpu %08x cpu %08x%s",
                (unsigned long long)checks, (unsigned long long)g_gs_frame, ndiff, first, first / 256u, a, b, clut_bad ? "; CLUT differs" : "");
        }
        if (bad_checks <= 12) {         /* where: up to 8 runs of differing words */
            int runs = 0;
            for (u32 i = 0; i < GS_MEM_SIZE && runs < 8; ) {
                u32 a, b; memcpy(&a, g + i, 4); memcpy(&b, g_gs_mem + i, 4);
                if (a == b) { i += 4; continue; }
                u32 j = i, n = 0;
                while (j < GS_MEM_SIZE) { memcpy(&a, g + j, 4); memcpy(&b, g_gs_mem + j, 4); if (a == b) break; n++; j += 4; }
                LOG("gsvk check:   differs from %#x (block %u): %u words", i, i / 256u, n);
                runs++; i = j;
            }
        }
        static u8 *keep;                /* the GPU's memory, for gsvk_gpu_mem (PS2_GS_CHECK_EACH diagnosis) */
        if (!keep) keep = malloc(GS_MEM_SIZE);
        if (keep) { memcpy(keep, g, GS_MEM_SIZE); gpu_mem_kept = keep; }
        gsvk_upload();                  /* go on from the CPU's state, so one difference isn't counted again */
    } else if ((checks & (checks - 1)) == 0) {
        LOG("gsvk check: %llu syncs match", (unsigned long long)checks);
        LOG("gsvk fills: commands %llu, primitives %llu, setups %llu, transfer words %llu", (unsigned long long)fills[0],
            (unsigned long long)fills[1], (unsigned long long)fills[2], (unsigned long long)fills[3]);
    }
}

void gsvk_sync(void) {
    if (!g_gsvk) return;
    run_cmds(1);
    if (g_gsvk == 1) {
        memcpy(g_gs_mem, bufs[B_STAGE].map, GS_MEM_SIZE);
        memcpy(g_gs.clut, (u8 *)bufs[B_STAGE].map + GS_MEM_SIZE, sizeof g_gs.clut);
    } else compare();
}

/* Test switch PS2_GS_CHECK_EACH=VBLANK (check mode): from that VBLANK on, sync after every primitive
   (gs_raster.c), so the first one that differs is named. Returns 1 when that draw left a difference. */
int gsvk_check_each(void) {
    static long from = -2;
    if (from == -2) { const char *e = getenv("PS2_GS_CHECK_EACH"); from = e ? atol(e) : -1; }
    if (g_gsvk != 2 || from < 0 || (long)g_gs_frame < from) return 0;
    gsvk_sync();
    return last_ndiff != 0;
}
