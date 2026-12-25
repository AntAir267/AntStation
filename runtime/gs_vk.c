/* The GS on the GPU: see gs_vk.h and runtime/GSVK.md. Our own code.

   Commands are recorded in GS order and run at a sync point, in that order, as compute dispatches
   with a barrier between them. Consecutive draws into the same FRAME/ZBUF become one dispatch over
   their joint bounding box, where each invocation owns a pixel and runs the primitives in order; a
   draw that reads a texture from memory the open batch writes starts a new batch, so render-to-
   texture sees finished pixels. Uploads and CLUT loads that touch nothing of the open batch go in front
   of it, so they don't end it. */
#define _GNU_SOURCE                     /* strcasestr */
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

enum { K_DRAW, K_WAVE, K_WRITE, K_COPY, K_CLUT, K_N };
enum { B_MEM, B_SWZ, B_CLUT, B_SETUP, B_PRIM, B_DATA, B_BINS, B_SNAP, B_BOUND, B_STAGE = B_BOUND, B_N };   /* up to B_BOUND: the shaders' bindings, in this order */

#ifndef MAX_SETUPS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_SETUPS 8192u
#endif
#ifndef MAX_PRIMS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_PRIMS 16384u
#endif
#ifndef MAX_DATA                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_DATA (1u << 20)             /* words of transfer data per run */
#endif
#ifndef MAX_CMDS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_CMDS 32768u
#endif
#define SUBMIT_WORK (64ull << 20)       /* pixel x primitive tests per submission */
enum { WAY_WAVES, WAY_COPY, WAY_SELF, WAY_N };          /* a K_WAVE command's way to draw: gs_wave.comp's WAY */
#define WAVES_CMD 16u                   /* waves of tiles a command (gsvk_draw_waves) */
#define DISPATCH_COST 16384u           /* PS2_GSVK_REVERSE: a dispatch and its barrier, in the same measure as SUBMIT_WORK */
#define SERIAL_COST 256u               /* a serial pixel costs about this many parallel ones */
/* the same for serial draws, on a slow card: at 256 one submission of 427 rows took 2.0 s on a laptop's Radeon (RDNA 3.5), where some kernels
   reset the GPU after about 2 s ("ring gfx timeout") [measured 2026-12-24]; so it is about 0.25 s */
#define SERIAL_DRAW_COST 2048u
#define SERIAL_PIXELS 4096u            /* the most a serial upload puts in one command: submissions end only between commands */
#ifndef MAX_BINS                         /* smaller in the tests' fill build (GSVK_SMALL) */
#define MAX_BINS (1u << 20)             /* words of tile lists per run */
#endif
#ifndef BATCH_PRIMS
#define BATCH_PRIMS 16384u             /* primitives per draw batch */
#endif
#ifndef WHOLE_PRIMS                      /* smaller in a test build, with a small MAX_BINS */
#define WHOLE_PRIMS 1024u              /* primitives per dispatch of a batch drawn without tiles */
#endif
#ifndef HOIST_CMDS
#define HOIST_CMDS 64u                 /* commands waiting before an open batch stops taking uploads and CLUT loads in front of it */
#endif
#ifndef CLUT_VERS                        /* smaller in the tests' fill build (GSVK_SMALL) */
#define CLUT_VERS 256u                 /* CLUTs kept, 1 KB each; a power of two */
#endif
_Static_assert(CLUT_VERS >= 4 && !(CLUT_VERS & (CLUT_VERS - 1)), "clut_ver wraps by its low bits");
#define CLOSE_CMDS ((BATCH_PRIMS + WHOLE_PRIMS - 1) / WHOLE_PRIMS)   /* the most commands closing a batch adds */
_Static_assert(MAX_CMDS >= 2 * CLOSE_CMDS, "closing a batch must fit beside draw_pieces' half of the commands");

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
static VkPipeline pipes[K_N], wave_pipes[WAY_N];

static Cmd *cmds; static u32 ncmds;
static int prof = -1; static double ts_ns;   /* PS2_GSVK_PROF */
static int prof_quiet;                  /* gsvk_prof_set: sums only, no lines in the log */
static u64 n_gpu_draws, n_uploads;     /* draws the GPU took; uploads after the CPU drew (tests) */
static u32 nsetups, nprims, ndata, nbins;
typedef struct PInfo { int X[3], Y[3]; u16 x0, x1, y0, y1; u8 tri; } PInfo;   /* what binning needs of a primitive */
static PInfo *pinfo;
static u32 last_setup[64]; static int have_last_setup;

/* the open draw batch */
static int batch_open;
static u32 batch_first, batch_key[5];
static int bx0, by0, bx1, by1;
static u32 bw_lo, bw_hi;                /* bytes it writes */
#define BLOCKS (GS_MEM_SIZE / 256u)
static u64 rd_bits[BLOCKS / 64];        /* the 256-byte blocks its textures read; none of them is in bw_lo..bw_hi */
static int rd_any, rd_all;              /* some block is set; count every block as read */
static u32 batch_bins;                  /* tiles its primitives' boxes touch, summed */
static u32 clut_ver, batch_ver;         /* CLUT loads so far; the same when the batch began */
static const u32 *swizzle;              /* gs_swizzle_tables */
static u64 n_batches, n_largest;        /* batches closed, the most primitives in one (tests) */

static u32 memtype(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i & 1) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    fatal("gsvk: no memory type %#x", (unsigned)want);
}

/* memory the CPU reads back: cached, or each read goes over the bus on its own */
#define CACHED (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
static int has_cached(u32 bits) {
    for (u32 i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits >> i & 1) && (memprops.memoryTypes[i].propertyFlags & CACHED) == CACHED) return 1;
    return 0;
}
/* host: 0 the GPU's own, 1 the CPU writes it, 2 the CPU reads it */
static void make_buf(Buf *b, VkDeviceSize size, VkBufferUsageFlags use, int host) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use };
    VKC(vkCreateBuffer(dev, &bi, NULL, &b->b));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, b->b, &mr);
    VkMemoryAllocateInfo ma = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
        .memoryTypeIndex = memtype(mr.memoryTypeBits, host == 2 && has_cached(mr.memoryTypeBits) ? CACHED : host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                           : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    VKC(vkAllocateMemory(dev, &ma, NULL, &b->m));
    VKC(vkBindBufferMemory(dev, b->b, b->m, 0));
    b->size = size;
    if (host) VKC(vkMapMemory(dev, b->m, 0, size, 0, &b->map));
}

/* spec: the shader's specialization constants, constant_id 0 to nspec - 1, 32 bits each */
static VkPipeline make_pipe(const u32 *code, size_t bytes, const u32 *spec, u32 nspec) {
    VkSpecializationMapEntry me[8];
    if (nspec > sizeof me / sizeof me[0]) fatal("gsvk: %u specialization constants", nspec);
    for (u32 i = 0; i < nspec; i++) me[i] = (VkSpecializationMapEntry){ i, i * 4, 4 };
    const VkSpecializationInfo sp = { nspec, me, nspec * 4, spec };
    VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code };
    VkShaderModule sm; VKC(vkCreateShaderModule(dev, &si, NULL, &sm));
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main", .pSpecializationInfo = nspec ? &sp : NULL },
        .layout = pl };
    VkPipeline p; VKC(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p));
    vkDestroyShaderModule(dev, sm, NULL);
    return p;
}

/* one-off GPU work outside a run: record into cb, submit, wait */
/* ---- Slots. The CPU records a frame while the GPU draws what's already recorded: every FLUSH_CMDS
   commands go off as a run of their own, without waiting. Each run owns a slot (its command buffer,
   its fence, and the arrays its shaders read), and the next one is recorded into the next slot, waiting
   only if the GPU still has it. Runs reach one queue in order, and each starts with a barrier on all
   that came before, so they are as ordered as one long run. A sync waits for the last. */
#define SLOTS 4
#define PROF_Q 8192u
#ifndef FLUSH_CMDS
#define FLUSH_CMDS 32u
#endif
static struct Slot { Buf b[4]; VkCommandBuffer cb; VkFence fence; VkDescriptorSet ds; VkQueryPool q; u32 nq; u8 qkind[PROF_Q]; int busy; } slots[SLOTS], *cur = slots;
static void prof_collect(struct Slot *s, double waited);
static double tl_now(void);
static void use_slot(struct Slot *s) {
    if (s->busy) {
        double t0 = tl_now();
        VKC(vkWaitForFences(dev, 1, &s->fence, VK_TRUE, ~0ull));
        s->busy = 0;
        prof_collect(s, tl_now() - t0);
    }
    cur = s; cb = s->cb; fence = s->fence; ds = s->ds;
    for (int i = 0; i < 4; i++) bufs[B_SETUP + i] = s->b[i];
}
static void barrier_all(void);
static void begin(void) {
    VKC(vkResetFences(dev, 1, &fence));
    VKC(vkResetCommandBuffer(cb, 0));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkBeginCommandBuffer(cb, &bi));
    barrier_all();                      /* after everything submitted before it */
}
static void end_submit(void) {
    VKC(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    VKC(vkQueueSubmit(queue, 1, &si, fence));
}
static void end_wait(void) {
    end_submit();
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

/* Every CLUT load writes a whole new CLUT behind the last (gs_clut.comp), and a draw names the one it uses in its setup:
   so a load can go in front of an open batch whose draws use older ones. B_CLUT is a ring of CLUT_VERS of them. */
static u32 clut_slot(u32 ver) { return ver % CLUT_VERS; }
/* where in B_CLUT the CLUT as it is now starts, in bytes */
static u32 clut_off(void) { return clut_slot(clut_ver) * (u32)sizeof g_gs.clut; }

/* g_gs_mem and the CPU's CLUT -> the GPU */
void gsvk_upload(void) {
    gs_touched();
    if (!g_gsvk) return;
    n_uploads++;
    u8 *st = bufs[B_STAGE].map;
    memcpy(st, g_gs_mem, GS_MEM_SIZE);
    memcpy(st + GS_MEM_SIZE, g_gs.clut, sizeof g_gs.clut);
    begin();
    VkBufferCopy c1 = { 0, 0, GS_MEM_SIZE }, c2 = { GS_MEM_SIZE, clut_off(), sizeof g_gs.clut };
    vkCmdCopyBuffer(cb, bufs[B_STAGE].b, bufs[B_MEM].b, 1, &c1);
    vkCmdCopyBuffer(cb, bufs[B_STAGE].b, bufs[B_CLUT].b, 1, &c2);
    barrier_all();                      /* the copies before any later dispatch reads them (submission order
                                           alone orders execution, not memory) */
    end_wait();
}

/* Start-up self-test (gs_selftest.comp): the GPU's ddiv and unfused a*b+c on edge cases and random operands, against the
   CPU's correctly rounded answers. Exact drawing depends on both. gs_math.glsl has three versions of ddiv; the drawing gets the
   fastest that is right in every case here (pick_divide), tried anew at each start, since a driver may change. With none,
   or with a fused a*b+c, the GS is left to the CPU (PS2_GSVK_FORCE=1 overrides, for diagnosis).
   [verified 2026-12-21: TXR0's VBLANK 633 text sprite differs on RADV (RDNA 3.5, R7 200) by a texel
   that one ulp of ddiv(3936, 7311) decides; NVIDIA matched] */
enum { DIV_GPU, DIV_PROVEN, DIV_SEARCH, DIV_N };        /* as in gs_math.glsl */
#define DATA_WORDS (MAX_DATA > 8192u * 14u + 4u ? MAX_DATA : 8192u * 14u + 4u)   /* B_DATA: a run's transfer words, or this test's cases */
static u64 st_rng;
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
static double st_pow2(int e) { double v; u64 b = (u64)(1023 + e) << 52; memcpy(&v, &b, 8); return v; }
/* v[0] / v[1] and v[2] / v[1] lie next to a halfway point between two doubles, where a divide goes wrong first:
   v[0] is the divisor times such a point, rounded; v[2] comes as near as a double can, the remainder half a divisor and
   half a unit. Among the divisors: mantissas of all ones or nearly (a triangle with one Q has 1 - 2^-53), floats, and
   some past the 2^+-120 where ddiv scales. */
static void st_hard_case(double v[3]) {
    const u64 r = st_next(), one = 1ull << 52;
    u64 n = st_next() & (one - 1), m = st_next() & (one - 1);
    if (!(r & 15)) n = one - 1 - ((r >> 8) & 3);
    if ((r & 0xf00) == 0x100) n &= ~0x1fffffffull;                          /* a float */
    if ((r & 0xf0) == 0x10) m = (r >> 12) & 7;                              /* a quotient just over a power of two, or just under */
    if ((r & 0xf0) == 0x20) m = one - 1 - ((r >> 12) & 7);
    int eb = (int)((r >> 20) % 60) - 30;
    const int eq = (int)((r >> 32) % 60) - 30;
    if ((r & 0xf000) == 0) eb = eb < 0 ? eb - 90 : eb + 91;                 /* 2^-120 and down, 2^91 and up */
    if ((r & 0xf000) == 0x1000) eb = eb < 0 ? eb * 8 - 120 : eb * 8 + 120;
    const u64 B = n | one;
    const double b = (double)B * st_pow2(eb - 52);
    v[1] = (r >> 60) & 1 ? -b : b;
    v[0] = (double)((long double)((m | one) * 2 + 1) * st_pow2(eq - 53) * b);
    if (!(B & 1)) { v[2] = v[0] * 3.0; return; }
    /* x = 2^-54 mod B, so x * 2^53 / B leaves (B + 1) / 2; B - x leaves (B - 1) / 2. The larger has a 53-bit quotient */
    u64 inv = B;
    for (int i = 0; i < 5; i++) inv *= 2 - B * inv;                         /* 1 / B mod 2^64 */
    u64 x = (u64)(((unsigned __int128)B * (-inv & ((1ull << 54) - 1)) + 1) >> 54);
    if (x < B - x) x = B - x;
    v[2] = (double)x * st_pow2(eb - 52 + eq);
    if ((r >> 61) & 1) v[2] = -v[2];
}
static int selftest(u32 div) {
    enum { N = (DATA_WORDS - 4) / 14, ROUNDS = 1600000 / N + 2 };           /* 1.6 million hard cases, after a round of st_val's */
    static const char *const name[DIV_N] = { "the GPU's own divide", "the divide with a proof", "the divide with a search" };
    static const double fixed[][3] = { { 3936, 7311, 48 }, { 1, 3, 0 }, { 2, 3, 0 }, { 7311, 3936, 0 }, { 4464, 7311, 48 } };
    u32 *head = bufs[B_DATA].map, *d = head + 4;
    VkPipeline pipe = make_pipe(spv_gs_selftest, sizeof spv_gs_selftest, &div, 1);
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(0x1f80);                 /* the CPU's answers round to nearest, whatever the EE set */
    int ok = 1;
    st_rng = 0x9e3779b97f4a7c15ull;
    for (u32 round = 0; round < ROUNDS && ok; round++) {
        for (u32 k = 0; k < N; k++) {
            double v[7];
            if (round) st_hard_case(v);
            else if (k < sizeof fixed / sizeof fixed[0]) memcpy(v, fixed[k], sizeof fixed[k]);
            else { v[0] = st_val(); do v[1] = st_val(); while (v[1] == 0); v[2] = st_val(); }
            volatile double m = v[0] * v[1];
            v[3] = v[0] / v[1]; v[4] = v[2] / v[1]; v[5] = m + v[2]; v[6] = 1.0 / v[1];
            memcpy(d + k * 14, v, sizeof v);
        }
        head[0] = head[1] = 0; head[2] = head[3] = ~0u;
        begin();
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        const u32 n = N;
        vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &n);
        vkCmdDispatch(cb, (N + 63) / 64, 1, 1);
        barrier_host_read();
        end_wait();
        for (int t = 0; t < 2; t++) {   /* the divides; a*b+c */
            if (!head[t]) continue;
            ok = 0;
            double v[7]; memcpy(v, d + head[2 + t] * 14, sizeof v);         /* the GPU's answers from v[3] on */
            LOG("gsvk self-test: %s: %u of %u cases of %s wrong in round %u, e.g. a %a b %a c %a: gpu %a %a %a, cpu %a %a %a", name[div], head[t], n,
                t ? "a*b+c" : "a/b, c/b, 1/b", round, v[0], v[1], v[2], t ? v[5] : v[3], t ? 0.0 : v[4], t ? 0.0 : v[6],
                t ? v[0] * v[1] + v[2] : v[0] / v[1], t ? 0.0 : v[2] / v[1], t ? 0.0 : 1.0 / v[1]);
        }
    }
    _mm_setcsr(csr);
    vkDestroyPipeline(dev, pipe, NULL);
    if (ok) LOG("gsvk self-test: %s is exact in %u cases, and so is a*b+c", name[div], (u32)ROUNDS * N);
    return ok;
}
/* the fastest divide this GPU gets right, or -1 */
static int pick_divide(void) {
    for (u32 div = 0; div < DIV_N; div++) if (selftest(div)) return (int)div;
    return -1;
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
        if (p.limits.maxPerStageDescriptorStorageBuffers < B_BOUND) { LOG("gsvk: %s takes only %u buffers in a shader", p.deviceName, p.limits.maxPerStageDescriptorStorageBuffers); continue; }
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
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

    VkBufferUsageFlags sto = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    size_t swz_bytes;
    const u32 *swz = swizzle = gs_swizzle_tables(&swz_bytes);
    make_buf(&bufs[B_MEM], GS_MEM_SIZE, sto, 0);
    make_buf(&bufs[B_SWZ], swz_bytes, sto, 1);
    memcpy(bufs[B_SWZ].map, swz, swz_bytes);
    make_buf(&bufs[B_CLUT], CLUT_VERS * sizeof g_gs.clut, sto, 0);
    make_buf(&bufs[B_SNAP], GS_MEM_SIZE, sto, 0);           /* a copy of GS memory (record_waves) */
    for (int i = 0; i < SLOTS; i++) {
        struct Slot *s = &slots[i];
        VKC(vkAllocateCommandBuffers(dev, &ai, &s->cb));
        VKC(vkCreateFence(dev, &fi, NULL, &s->fence));
        make_buf(&s->b[0], MAX_SETUPS * 256u, sto, 1);
        make_buf(&s->b[1], MAX_PRIMS * 192u, sto, 1);
        make_buf(&s->b[2], DATA_WORDS * 4u, sto, 1);
        make_buf(&s->b[3], MAX_BINS * 4u, sto, 1);
    }
    make_buf(&bufs[B_STAGE], GS_MEM_SIZE + sizeof g_gs.clut, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 2);

    VkDescriptorSetLayoutBinding lb[B_BOUND];
    for (u32 i = 0; i < B_BOUND; i++) lb[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo dli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = B_BOUND, .pBindings = lb };
    VKC(vkCreateDescriptorSetLayout(dev, &dli, NULL, &dsl));
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VKC(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, B_BOUND * SLOTS };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = SLOTS, .poolSizeCount = 1, .pPoolSizes = &ps };
    VKC(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    for (int k = 0; k < SLOTS; k++) {
    VKC(vkAllocateDescriptorSets(dev, &dai, &slots[k].ds));
    use_slot(&slots[k]);
    VkDescriptorBufferInfo dbi[B_BOUND]; VkWriteDescriptorSet w[B_BOUND];
    for (u32 i = 0; i < B_BOUND; i++) {
        dbi[i] = (VkDescriptorBufferInfo){ bufs[i].b, 0, VK_WHOLE_SIZE };
        w[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[i] };
    }
    vkUpdateDescriptorSets(dev, B_BOUND, w, 0, NULL);
    }
    use_slot(&slots[0]);
    pipes[K_WRITE] = make_pipe(spv_gs_write, sizeof spv_gs_write, NULL, 0);
    pipes[K_COPY] = make_pipe(spv_gs_copy, sizeof spv_gs_copy, NULL, 0);
    pipes[K_CLUT] = make_pipe(spv_gs_clut, sizeof spv_gs_clut, NULL, 0);
    cmds = calloc(MAX_CMDS, sizeof *cmds);
    pinfo = calloc(MAX_PRIMS, sizeof *pinfo);
    if (!pinfo) return 0;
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
        from = want && f ? atol(f) : 0;
    }
    if (want && (long)g_gs_frame < from) return;
    done = 1;
    if (!want) return;
    if (!init_vulkan()) return;
    const int picked = pick_divide();
    if (picked < 0 && !getenv("PS2_GSVK_FORCE")) {
        LOG("gsvk: this GPU's double arithmetic isn't exact enough; the software GS draws (PS2_GSVK_FORCE=1 to use it anyway)");
        return;
    }
    const u32 div = picked < 0 ? DIV_SEARCH : (u32)picked;      /* gs_math.glsl's DIV: the shaders that draw get the divide that passed */
    pipes[K_DRAW] = make_pipe(spv_gs_draw, sizeof spv_gs_draw, &div, 1);
    for (u32 way = 0; way < WAY_N; way++) wave_pipes[way] = make_pipe(spv_gs_wave, sizeof spv_gs_wave, (const u32[]){ div, way }, 2);
    pipes[K_WAVE] = wave_pipes[WAY_WAVES];
    {   /* PS2_GSVK_PROF */
        const char *e = getenv("PS2_GSVK_PROF");
        prof = e ? atoi(e) : 0;
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(phys, &p); ts_ns = p.limits.timestampPeriod;
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 8192 };
        if (prof > 0 && !p.limits.timestampComputeAndGraphics) { LOG("gsvk: no GPU timestamps here"); prof = 0; }
        for (int i = 0; i < SLOTS && prof > 0; i++) VKC(vkCreateQueryPool(dev, &qi, NULL, &slots[i].q));
    }
    g_gsvk = want;
    gsvk_upload();
    LOG("gsvk: %s (from VBLANK %llu)", want == 1 ? "the GPU draws (PS2_GS=vk)" : "both draw, GS memory compared at every sync (PS2_GS=check)", (unsigned long long)g_gs_frame);
}

/* ------------------------------------------------------------------------------- recording */
static void run_cmds(int download);

/* Room. Every recording call reserves what it will add (commands, primitives, setups, transfer
   words) BEFORE it adds anything, running what's recorded when it doesn't fit: a run resets all four
   arrays, so a command must never be added after a run that dropped what it points at. CLOSE_CMDS
   commands stay reserved for the open draw batch, which run_cmds closes first: as tiles it is one
   command, without room for its tile lists one per WHOLE_PRIMS primitives. */
static u64 fills[4];                    /* runs started because an array was full: commands, primitives, setups, words */
static void reserve(u32 ncmd, u32 nprim, u32 nsetup, u32 nword) {
    if (!batch_open && ncmds >= FLUSH_CMDS) run_cmds(0);        /* the GPU can start on these */
    int full[4] = { ncmds + ncmd + CLOSE_CMDS > MAX_CMDS, nprims + nprim > MAX_PRIMS, nsetups + nsetup > MAX_SETUPS, ndata + nword > MAX_DATA };
    if (full[0] || full[1] || full[2] || full[3]) {
        for (int i = 0; i < 4; i++) fills[i] += full[i];
        run_cmds(0);
    }
    if (ncmds + ncmd + CLOSE_CMDS > MAX_CMDS || nprims + nprim > MAX_PRIMS || nsetups + nsetup > MAX_SETUPS || ndata + nword > MAX_DATA)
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
static u64 n_prims_seen, n_tiled;       /* for PS2_GSVK_PROF */
/* ---- Tiles. A batch of more than one primitive is cut into 8x8-pixel tiles (one workgroup each):
   the CPU lists the primitives whose box touches a tile, in their order, leaving out triangles that lie
   wholly outside it, and only tiles with a list are dispatched. A pixel then tests its own tile's few
   primitives instead of the whole batch. The list is a superset of what draws there and the shader
   still does every exact test, so it can't change the picture. */
typedef struct Edges { s64 e0[3], gx[3], gy[3]; int all, none; } Edges;
static Edges edges_of(const PInfo *q) {
    Edges E = { .all = 1 };
    if (!q->tri || (q->x0 >> 3 == q->x1 >> 3 && q->y0 >> 3 == q->y1 >> 3)) return E;
    const s64 X[3] = { q->X[0], q->X[1], q->X[2] }, Y[3] = { q->Y[0], q->Y[1], q->Y[2] };
    s64 area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]), sg = area > 0 ? 1 : -1;
    E.all = 0; E.none = area == 0;
    for (int k = 0; k < 3; k++) {       /* gs_raster.c triangle()'s edges: value at pixel (0, 0), steps per pixel */
        int b = (k + 1) % 3, c = (k + 2) % 3;
        E.e0[k] = (X[b] * Y[c] - X[c] * Y[b]) * sg;
        E.gx[k] = (Y[b] - Y[c]) * sg * 16; E.gy[k] = (X[c] - X[b]) * sg * 16;
    }
    return E;
}
static inline int tile_hit(const Edges *E, int tx, int ty) {
    if (E->all) return 1;
    if (E->none) return 0;
    for (int k = 0; k < 3; k++)          /* the edge's largest value over the tile's 64 pixels */
        if (E->e0[k] + E->gx[k] * (tx * 8 + (E->gx[k] > 0 ? 7 : 0)) + E->gy[k] * (ty * 8 + (E->gy[k] > 0 ? 7 : 0)) < 0) return 0;
    return 1;
}
static u32 box_tiles(int x0, int y0, int x1, int y1) { return (u32)(((x1 >> 3) - (x0 >> 3) + 1) * ((y1 >> 3) - (y0 >> 3) + 1)); }
/* the most words put_tiles needs for boxes that touch `sum` tiles in all, inside a box of `box` tiles */
static u32 list_words(u32 sum, u32 box) { return sum + 3 * (sum < box ? sum : box); }
/* 1: the batch went out as tiles (or touches none); 0: no room for its lists, draw it whole */
static int put_tiles(u32 first, u32 count) {
    static u32 cnt[256 * 256], at[256 * 256];
    const int tx0 = bx0 >> 3, ty0 = by0 >> 3, tw = (bx1 >> 3) - tx0 + 1, th = (by1 >> 3) - ty0 + 1;
    memset(cnt, 0, (size_t)(tw * th) * sizeof *cnt);
    u32 total = 0, tiles = 0;
    for (u32 i = 0; i < count; i++) {
        const PInfo *q = &pinfo[first + i];
        const Edges E = edges_of(q);
        for (int y = q->y0 >> 3; y <= q->y1 >> 3; y++)
            for (int x = q->x0 >> 3; x <= q->x1 >> 3; x++)
                if (tile_hit(&E, x, y)) { cnt[(y - ty0) * tw + x - tx0]++; total++; }
    }
    for (int i = 0; i < tw * th; i++) tiles += cnt[i] != 0;
    if (!tiles) return 1;
    if (tiles > 65535 || total + tiles * 3 > MAX_BINS - nbins) return 0;
    u32 *b = (u32 *)bufs[B_BINS].map, head = nbins, next = nbins + tiles * 3;
    for (int i = 0; i < tw * th; i++) {
        if (!cnt[i]) continue;
        b[head] = (u32)(tx0 + i % tw) | (u32)(ty0 + i / tw) << 16; b[head + 1] = next; b[head + 2] = cnt[i];
        head += 3; at[i] = next; next += cnt[i];
    }
    for (u32 i = 0; i < count; i++) {
        const PInfo *q = &pinfo[first + i];
        const Edges E = edges_of(q);
        for (int y = q->y0 >> 3; y <= q->y1 >> 3; y++)
            for (int x = q->x0 >> 3; x <= q->x1 >> 3; x++)
                if (tile_hit(&E, x, y)) b[at[(y - ty0) * tw + x - tx0]++] = i;
    }
    Cmd *c = put_cmd(K_DRAW);
    static int reverse = -1;
    if (reverse < 0) reverse = getenv("PS2_GSVK_REVERSE") != NULL;
    c->pc[0] = first; c->pc[1] = nbins; c->pc[6] = 4u | (reverse ? 2u : 0u);   /* pc[1]: the tile heads */
    c->pc[4] = total * 8; c->pc[5] = 8;                                        /* the pixel tests, for cmd_work */
    c->npc = 7; c->gx = tiles; c->gy = 1;
    nbins = next;
    return 1;
}
static u32 run_no;                      /* counts runs: a primitive added in an older run is gone */
u64 g_gsvk_whole;                       /* batches of several primitives drawn without tiles (tests) */
static void close_batch(void) {
    if (!batch_open) return;
    batch_open = 0;
    if (rd_any) memset(rd_bits, 0, sizeof rd_bits);
    rd_any = rd_all = 0; batch_bins = 0;
    n_batches++;
    if (nprims - batch_first > n_largest) n_largest = nprims - batch_first;
    static int tiled = -1;               /* PS2_GSVK_NOTILES=1: whole batches, as before (comparison) */
    if (tiled < 0) tiled = getenv("PS2_GSVK_NOTILES") == NULL;
    if (tiled && nprims - batch_first > 1 && put_tiles(batch_first, nprims - batch_first)) return;
    g_gsvk_whole += nprims - batch_first > 1;
    /* whole, in order, in pieces: every pixel tests every primitive, and one huge dispatch could reach a GPU timeout
       (run_cmds can only split submissions between commands) */
    for (u32 i = batch_first; i < nprims; i += WHOLE_PRIMS)
        put_draw(i, nprims - i < WHOLE_PRIMS ? nprims - i : WHOLE_PRIMS, (u32)bx0, (u32)by0, (u32)(bx1 - bx0 + 1), (u32)(by1 - by0 + 1), 0);
}
/* a primitive and its setup into the run's arrays (room reserved); returns its index */
static u32 add_prim(const u32 setup[64], const u32 prim[48]) {
    u32 su[64];
    memcpy(su, setup, sizeof su);
    su[43] |= clut_slot(clut_ver) << 8;  /* beside CSA: the CLUT as it is now */
    if (!have_last_setup || memcmp(su, last_setup, sizeof last_setup)) {
        memcpy((u32 *)bufs[B_SETUP].map + nsetups * 64u, su, sizeof su);
        memcpy(last_setup, su, sizeof last_setup);
        have_last_setup = 1;
        nsetups++;
    }
    u32 *p = (u32 *)bufs[B_PRIM].map + nprims * 48u;
    memcpy(p, prim, 192);
    n_prims_seen++; n_tiled += (u64)((prim[3] >> 3) - (prim[2] >> 3) + 1) * ((prim[5] >> 3) - (prim[4] >> 3) + 1) * 64u;
    p[1] = nsetups - 1;
    PInfo *q = &pinfo[nprims];
    q->x0 = (u16)prim[2]; q->x1 = (u16)prim[3]; q->y0 = (u16)prim[4]; q->y1 = (u16)prim[5];
    q->tri = prim[0] == 2;
    if (q->tri) for (int i = 0; i < 3; i++) { q->X[i] = (int)prim[8 + 13 * i] - (int)setup[35]; q->Y[i] = (int)prim[9 + 13 * i] - (int)setup[36]; }   /* less OFX, OFY */
    return nprims++;
}
/* One primitive drawn piece by piece in row order: bands (rows[3i..3i+2] = first row, last row,
   serial; nbands 0 = the whole primitive serially). A parallel band is one dispatch; a serial band
   is one command per row (each row one invocation in the CPU's pixel order, so the same result, and
   no invocation runs long enough for a GPU timeout). Pieces run in order with barriers between, so
   a run between two of them changes nothing; the primitive is added again after one. */
static void draw_pieces(const u32 setup[64], const u32 prim[48], const u32 *rows, int nbands) {
    u32 x0 = prim[2], w = prim[3] - prim[2] + 1, at = 0, first = 0; int have = 0;
    u32 chunk = MAX_CMDS / 2;
    for (int i = 0; i < (nbands ? nbands : 1); i++) {
        u32 y0 = nbands ? rows[3 * i] : prim[4], y1 = nbands ? rows[3 * i + 1] : prim[5], serial = nbands ? rows[3 * i + 2] : 1;
        for (u32 y = y0; y <= y1; ) {
            u32 n = serial ? (y1 - y + 1 < chunk ? y1 - y + 1 : chunk) : 1;
            reserve(n, 1, 1, 0);
            if (!have || at != run_no) { first = add_prim(setup, prim); at = run_no; have = 1; }
            if (!serial) { put_draw(first, 1, x0, y0, w, y1 - y0 + 1, 0); break; }
            for (u32 j = 0; j < n; j++) put_draw(first, 1, x0, y + j, w, 1, 1);
            y += n;
        }
    }
}

/* A triangle that reads its own output, as 8x8 tiles in waves: all tiles with the same tx + ty in one dispatch, the sums
   in rising order with a barrier between, and each tile's pixels by x + y in the same way. Exact when every read is
   at or before its pixel in both x and y (it wants the new value, and the tiles up and left are done), or at or after
   it in both (the old value, and the tiles down and right come later). A read up and right, or down and left, can
   lie in a tile of the wrong wave: gs_raster.c's waves_ok leaves those serial.
   The second case (ahead) needs no order: every value it wants is there before the triangle, so its texture's bytes are
   copied and all its pixels drawn at once, reading the copy (WAY_COPY). A copy for each triangle, since the next may read
   what this one drew; and one command for copy and drawing, so nothing comes between them.
   In the first case a 32- or 24-bit frame read as itself, which is what a glow does, has a quicker way (WAY_SELF).
   gs_wave.comp counts on a command being one triangle without mipmaps (waves_ok refuses them).
   A K_WAVE command: pc[0-5] as a draw's; pc[11] its way; pc[9], pc[10] its first and last wave, or the bytes to copy. */
u64 g_gsvk_waves, g_gsvk_ways[WAY_N];
static u64 n_self_serial;               /* triangles that read their own output and went serially (PS2_GSVK_PROF) */
static void put_wave(u32 first, const u32 prim[48], u32 way, u32 a, u32 b) {
    Cmd *c = put_cmd(K_WAVE);
    c->pc[0] = first; c->pc[1] = 1; c->pc[2] = prim[2]; c->pc[3] = prim[4]; c->pc[4] = prim[3] - prim[2] + 1; c->pc[5] = prim[5] - prim[4] + 1;
    c->pc[9] = a; c->pc[10] = b; c->pc[11] = way;
}
void gsvk_draw_waves(const u32 setup[64], const u32 prim[48], int ahead, u32 tex_lo, u32 tex_hi) {
    n_gpu_draws++; g_gsvk_waves++;
    close_batch();
    if (ahead) {
        if (tex_lo >= tex_hi || tex_hi > GS_MEM_SIZE) fatal("gsvk: a copy of bytes %#x-%#x", tex_lo, tex_hi);     /* to_gpu keeps wrapping ones out */
        g_gsvk_ways[WAY_COPY]++;
        reserve(1, 1, 1, 0);
        put_wave(add_prim(setup, prim), prim, WAY_COPY, tex_lo, tex_hi);
        return;
    }
    const u32 way = setup[7] <= PSMCT24 && setup[39] <= PSMCT24 && setup[37] == setup[5] && setup[38] == setup[6] ? WAY_SELF : WAY_WAVES;   /* FPSM, TPSM, TBP = FBP, TBW = FBW */
    g_gsvk_ways[way]++;
    /* WAVES_CMD waves a command, so that a submission can end between them (run_cmds) */
    const u32 w0 = (prim[2] >> 3) + (prim[4] >> 3), w1 = (prim[3] >> 3) + (prim[5] >> 3);
    u32 first = 0, at = 0; int have = 0;
    for (u32 w = w0; w <= w1; w += WAVES_CMD) {
        reserve(1, 1, 1, 0);
        if (!have || at != run_no) { first = add_prim(setup, prim); at = run_no; have = 1; }
        put_wave(first, prim, way, w, w1 - w < WAVES_CMD ? w1 : w + WAVES_CMD - 1);
    }
}

/* Byte ranges of GS memory, [lo, hi). Addresses wrap at 4 MB (get32 and write_pixel mask them), so
   a range running past the end really continues at 0: count it as meeting everything (rare, safe). */
static int overlaps(u32 a_lo, u32 a_hi, u32 b_lo, u32 b_hi) {
    if (a_hi > GS_MEM_SIZE || b_hi > GS_MEM_SIZE) return 1;
    return a_lo < b_hi && b_lo < a_hi;
}

/* ---- What an open batch touches. Its command is put when it closes, so whatever is put while it is open runs before
   it. That is right for an upload that touches nothing the batch has drawn or read, and for a CLUT load that reads nothing
   it has drawn. What it drew (frame and Z) is one byte range, what its textures read is kept by 256-byte block. */
/* the blocks a rectangle of pixels lies in, corners included. 0: can't say (too many, or past the end of memory) */
typedef struct Blocks { u32 n; u16 b[4096]; } Blocks;
static int blocks_of(Blocks *o, u32 psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 x1, u32 y1) {
    u32 pw, ph, w = 8, h = 8, tab = 0;  /* a block in pixels, and where the format's table starts (gs_common.glsl OFF32...) */
    gs_page_size(psm, &pw, &ph);
    switch (psm) {
    case PSMZ32: case PSMZ24: tab = 2048; break;
    case PSMCT16: tab = 4096; w = 16; break;
    case PSMCT16S: tab = 8192; w = 16; break;
    case PSMZ16: tab = 12288; w = 16; break;
    case PSMZ16S: tab = 16384; w = 16; break;
    case PSMT8: tab = 20480; w = h = 16; break;
    case PSMT4: tab = 28672; w = 32; h = 16; break;
    default: break;                     /* 32-bit layout */
    }
    if (x1 > 2047 || y1 > 2047 || (x1 / w - x0 / w + 1) * (y1 / h - y0 / h + 1) > sizeof o->b / sizeof o->b[0]) return 0;
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    o->n = 0;
    for (u32 y = y0 / h * h; y <= y1; y += h)
        for (u32 x = x0 / w * w; x <= x1; x += w) {
            const u32 in = swizzle[tab + y % ph * pw + x % pw] / (psm == PSMT4 ? 512u : 256u);      /* PSMT4's table counts nibbles */
            const u32 b = bp + (x / pw + y / ph * per_row) * 32u + in;
            if (b >= BLOCKS) return 0;
            o->b[o->n++] = (u16)b;
        }
    return 1;
}
static int batch_drew(const Blocks *k) {
    for (u32 i = 0; i < k->n; i++) if (overlaps(k->b[i] * 256u, k->b[i] * 256u + 256u, bw_lo, bw_hi)) return 1;
    return 0;
}
static int batch_read(const Blocks *k) {
    if (rd_all) return 1;
    for (u32 i = 0; i < k->n; i++) if (rd_bits[k->b[i] >> 6] >> (k->b[i] & 63) & 1) return 1;
    return 0;
}
static int batch_read_range(u32 lo, u32 hi) {
    if (!rd_any && !rd_all) return 0;
    if (rd_all || hi > GS_MEM_SIZE) return 1;
    for (u32 b = lo / 256u, e = (hi + 255u) / 256u; b < e; b++) {
        if (!(b & 63) && b + 64 <= e && !rd_bits[b >> 6]) { b += 63; continue; }
        if (rd_bits[b >> 6] >> (b & 63) & 1) return 1;
    }
    return 0;
}
/* A draw reads [lo, hi) as its texture. Repeated or clamped it stays inside its TW x TH texels, so only their blocks count;
   the region modes and the mipmap levels leave them, so there it's all of the range. */
static void batch_reads(const u32 su[64], u32 lo, u32 hi) {
    static u32 last[9];
    static Blocks k;
    if (hi <= lo || rd_all) return;
    const u32 now[9] = { su[37], su[38], su[39], su[40], su[41], su[46] << 4 | su[47], su[48], lo, hi };
    if (rd_any && !memcmp(now, last, sizeof last)) return;
    memcpy(last, now, sizeof last);
    if (hi > GS_MEM_SIZE) { rd_all = 1; return; }
    rd_any = 1;
    const u32 b0 = lo / 256u, b1 = (hi + 255u) / 256u;
    if (su[46] < 2 && su[47] < 2 && !su[48] && su[40] < 11 && su[41] < 11 && blocks_of(&k, su[39], su[37], su[38], 0, 0, (1u << su[40]) - 1, (1u << su[41]) - 1)) {
        for (u32 i = 0; i < k.n; i++) if (k.b[i] >= b0 && k.b[i] < b1) rd_bits[k.b[i] >> 6] |= 1ull << (k.b[i] & 63);
    } else for (u32 b = b0; b < b1; b++) rd_bits[b >> 6] |= 1ull << (b & 63);
}

void gsvk_stats(u64 *gpu_draws, u64 *uploads, u64 *batches, u64 *largest) {
    *gpu_draws = n_gpu_draws; *uploads = n_uploads; *batches = n_batches; *largest = n_largest;
}
void gsvk_draw(const u32 setup[64], const u32 prim[48], u32 key[5], u32 wr_lo, u32 wr_hi, u32 tex_lo, u32 tex_hi) {
    n_gpu_draws++;
    int self = tex_hi > tex_lo && overlaps(tex_lo, tex_hi, wr_lo, wr_hi);   /* reads what it writes */
    int x0 = (int)prim[2], x1 = (int)prim[3], y0 = (int)prim[4], y1 = (int)prim[5];
    const u32 tiles = box_tiles(x0, y0, x1, y1);
    if (batch_open) {
        /* a new batch when this draw's texture meets what the batch writes, or its writes meet what the
           batch's textures read: one dispatch runs them all at once, pixel by pixel */
        const u32 lo = wr_lo < bw_lo ? wr_lo : bw_lo, hi = wr_hi > bw_hi ? wr_hi : bw_hi;
        if (self || nprims - batch_first >= BATCH_PRIMS || memcmp(key, batch_key, sizeof batch_key) || (tex_hi > tex_lo && overlaps(tex_lo, tex_hi, lo, hi)) ||
            ((lo < bw_lo || hi > bw_hi) && batch_read_range(lo, hi)))
            close_batch();
        else {
            /* no room left for the lists of its tiles: a new run, which has it all (two primitives too big even for that go whole) */
            const u32 box = box_tiles(x0 < bx0 ? x0 : bx0, y0 < by0 ? y0 : by0, x1 > bx1 ? x1 : bx1, y1 > by1 ? y1 : by1), words = list_words(batch_bins + tiles, box);
            if (words > MAX_BINS - nbins && (words <= MAX_BINS || nprims - batch_first > 1)) run_cmds(0);
        }
    }
    if (self) { n_self_serial += prim[0] == 2; draw_pieces(setup, prim, NULL, 0); return; }   /* on its own, serially, a row a command */
    reserve(0, 1, 1, 0);                /* may run (closing the open batch first) */
    u32 first = add_prim(setup, prim);
    if (!batch_open) {
        batch_open = 1; batch_first = first; batch_ver = clut_ver; memcpy(batch_key, key, sizeof batch_key);
        bx0 = x0; bx1 = x1; by0 = y0; by1 = y1; bw_lo = wr_lo; bw_hi = wr_hi;
    } else {
        if (x0 < bx0) bx0 = x0;
        if (x1 > bx1) bx1 = x1;
        if (y0 < by0) by0 = y0;
        if (y1 > by1) by1 = y1;
        if (wr_lo < bw_lo) bw_lo = wr_lo;
        if (wr_hi > bw_hi) bw_hi = wr_hi;
    }
    batch_bins += tiles;
    batch_reads(setup, tex_lo, tex_hi);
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
    u32 pw, ph;
    gs_page_size(psm, &pw, &ph);
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    if (sax + rrw > per_row * pw || sax + rrw > 2048 || say + rrh > 2048) return 1;
    return ((say + rrh + ph - 1) / ph - say / ph) * per_row > GS_MEM_SIZE / 8192u;      /* more pages than there are: it wraps onto itself */
}

/* Must the open draw batch end before an upload of n pixels, from pixel start of the rectangle on? 1: yes. 0: the upload may
   run before everything the batch has drawn so far. Every upload path asks here, about all of a call at once. */
static int upload_closes(u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay, u32 rrw, u32 start, u32 n) {
    static Blocks k;
    if (!batch_open || !rrw || !n) return 0;
    const u32 y0 = start / rrw, y1 = (start + n - 1) / rrw;
    return ncmds >= HOIST_CMDS || rect_aliases(dbw, dpsm, dsax, dsay, rrw, y1 + 1) ||
           !blocks_of(&k, dpsm, dbp, dbw, dsax, dsay + y0, dsax + rrw - 1, dsay + y1) || batch_drew(&k) || batch_read(&k);
}
/* the same for a CLUT load (gsvk_clut's arguments) */
static int clut_closes(u32 cbp, u32 cpsm, u32 csm, int eight, u32 texclut) {
    static Blocks k;
    if (!batch_open) return 0;
    if (ncmds >= HOIST_CMDS || clut_ver + 1 - batch_ver >= CLUT_VERS) return 1;       /* the ring would reach a CLUT the batch uses */
    /* the entries' pixels, as gs_clut.comp reads them */
    const u32 psm = cpsm == PSMCT32 || cpsm == PSMCT24 ? PSMCT32 : cpsm == PSMCT16S ? PSMCT16S : PSMCT16;
    const u32 x = csm ? ((texclut >> 6) & 0x3fu) * 16 : 0, y = csm ? (texclut >> 12) & 0x3ffu : 0;
    const u32 w = csm ? (eight ? 256 : 16) : eight ? 16 : 8, h = csm ? 1 : eight ? 16 : 2;
    return !blocks_of(&k, psm, cbp, csm ? texclut & 0x3fu : 1, x, y, x + w - 1, y + h - 1) || batch_drew(&k);
}

static struct { u32 dbp, dbw, dpsm, dsax, dsay, rrw, at, serial; } wr;     /* gsvk_write_rect's; at: the next pixel */
void gsvk_write_rect(u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay, u32 rrw, u32 start, u32 n) {
    if (upload_closes(dbp, dbw, dpsm, dsax, dsay, rrw, start, n)) close_batch();
    wr.dbp = dbp; wr.dbw = dbw; wr.dpsm = dpsm; wr.dsax = dsax; wr.dsay = dsay; wr.rrw = rrw; wr.at = start;
    wr.serial = (u32)rect_aliases(dbw, dpsm, dsax, dsay, rrw, (start + n + rrw - 1) / rrw);
}
u32 g_gsvk_serial_most;
void gsvk_write(const void *src, u32 n, u32 bits) {
    const u8 *s = src;
    const u32 per = 32 / bits;          /* pixels a word */
    const u32 most = wr.serial && SERIAL_PIXELS / per < MAX_DATA ? SERIAL_PIXELS / per : MAX_DATA;      /* words a command */
    while (n) {
        const u32 want = (n + per - 1) / per, words = want < most ? want : most, k = words * per < n ? words * per : n;
        reserve(1, 0, 0, words);        /* room for the words and their command before copying */
        const u32 took = (k * bits + 7) / 8;
        memcpy((u32 *)bufs[B_DATA].map + ndata, s, took);
        Cmd *c = put_cmd(K_WRITE);
        u32 pc[11] = { wr.dbp, wr.dbw, wr.dpsm, wr.dsax, wr.dsay, wr.rrw, wr.at, k, ndata, wr.serial, bits };
        memcpy(c->pc, pc, sizeof pc); c->npc = 11;
        if (wr.serial) { c->gx = 1; c->gy = 1; if (k > g_gsvk_serial_most) g_gsvk_serial_most = k; } else groups_for(c, k);
        ndata += words; s += took; wr.at += k; n -= k;
    }
}

/* the bytes a PSM's w x h rectangle at bp/bw can touch, whole pages */
static void span(u32 bp, u32 bw, u32 psm, u32 h, u32 *lo, u32 *hi) {
    u32 pw, ph;
    gs_page_size(psm, &pw, &ph);
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    *lo = bp * 256; *hi = *lo + ((h + ph - 1) / ph) * per_row * 8192 + (bp & 31u ? 8192u : 0u);   /* a base inside a page: one more */
}

void gsvk_copy(u32 sbp, u32 sbw, u32 spsm, u32 ssax, u32 ssay, u32 dbp, u32 dbw, u32 dpsm, u32 dsax, u32 dsay,
               u32 rrw, u32 rrh, u32 dir) {
    close_batch();
    u32 slo, shi, dlo, dhi;
    span(sbp, sbw, spsm, ssay + rrh, &slo, &shi);
    span(dbp, dbw, dpsm, dsay + rrh, &dlo, &dhi);
    /* serial when source and destination can meet, or either rectangle wraps or outruns its buffer
       (the source then reads rows outside its span) */
    static int log = -1;
    if (log < 0) log = getenv("PS2_GSVK_BANDLOG") != NULL;
    if (log) LOG("gsvk: @%llu copy %#x/%u psm %#x at %u,%u -> %#x/%u psm %#x at %u,%u, %ux%u dir %u", (unsigned long long)g_gs_frame, sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, dir);
    const int alias = rect_aliases(dbw, dpsm, dsax, dsay, rrw, rrh) || rect_aliases(sbw, spsm, ssax, ssay, rrw, rrh);
    int serial = overlaps(slo, shi, dlo, dhi) || alias, shift;
    /* A copy inside one buffer (TXR0 moves its Z picture up 78 rows): a source row is D rows from its
       destination row, so any D rows in a run read nothing they write. Runs go one after another in the
       order TRXPOS DIR walks the rows, and leave what the CPU's pixel by pixel copy leaves. */
    u32 run = rrh;
    if (serial && !alias && shi <= GS_MEM_SIZE && dhi <= GS_MEM_SIZE && sbw == dbw && gs_rows_related(dbp, dpsm, sbp, spsm, dbw, &shift)) {
        const int D = (int)ssay + shift - (int)dsay;
        if (D) { serial = 0; run = (u32)(D < 0 ? -D : D); }
    }
    for (u32 done = 0; done < rrh; done += run) {
        const u32 h = rrh - done < run ? rrh - done : run, y = dir & 2u ? rrh - done - h : done;
        reserve(1, 0, 0, 0);
        Cmd *c = put_cmd(K_COPY);
        u32 pc[14] = { sbp, sbw, spsm, ssax, ssay + y, dbp, dbw, dpsm, dsax, dsay + y, rrw, h, dir, (u32)serial };
        memcpy(c->pc, pc, sizeof pc); c->npc = 14;
        if (serial) { c->gx = 1; c->gy = 1; } else groups_for(c, rrw * h);
    }
}

void gsvk_clut(u32 cbp, u32 cpsm, u32 csm, u32 csa, int eight, u32 texclut) {
    if (clut_closes(cbp, cpsm, csm, eight, texclut)) close_batch();
    reserve(1, 0, 0, 0);
    Cmd *c = put_cmd(K_CLUT);
    u32 pc[8] = { cbp, cpsm, csm, csa, (u32)eight, texclut, clut_slot(clut_ver) * 256u, clut_slot(clut_ver + 1) * 256u };
    clut_ver++;
    memcpy(c->pc, pc, sizeof pc); c->npc = 8; c->gx = 4; c->gy = 1;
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

/* ---- PS2_GSVK_PROF=N: every N VBLANKs, where the time went: the GPU's own clock per kind of command
   (commands run one after another, so the time between two stamps is one command's), the CPU's wait,
   and how much work the draws were: pixel tests done, and what testing only the 8x8 tiles each
   primitive's box touches would be */
enum { P_DRAW, P_WAVE, P_SERIAL, P_WRITE, P_COPY, P_CLUT, P_DOWN, P_KINDS };
static struct { double gpu[P_KINDS], wait, fetch, total0, display; u64 cmds[P_KINDS], submits, runs, prims, tests, uploads0, waves0, self0; u64 frame0; } pf;
u64 g_gsvk_cpu_why[6];                  /* gs_raster.c to_gpu: draws left to the CPU: mipmaps, points, lines, wide, overlap */
double g_gsvk_display;                  /* gs.c: seconds building the shown picture */
static void prof_stamp(int kind) {      /* kind -1: the start */
    if (prof <= 0 || cur->nq >= PROF_Q) return;
    cur->qkind[cur->nq] = (u8)kind;
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, cur->q, cur->nq++);
}
static void prof_begin(void) {
    if (prof <= 0) return;
    cur->nq = 0;
    vkCmdResetQueryPool(cb, cur->q, 0, PROF_Q);
    prof_stamp(-1);
}
static void prof_collect(struct Slot *s, double waited) {      /* the slot's submission has finished */
    if (prof <= 0) return;
    static u64 t[PROF_Q];
    pf.wait += waited; pf.submits++;
    if (s->nq > 1 && vkGetQueryPoolResults(dev, s->q, 0, s->nq, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        for (u32 i = 1; i < s->nq; i++) { pf.gpu[s->qkind[i]] += (double)(t[i] - t[i - 1]) * ts_ns * 1e-9; pf.cmds[s->qkind[i]]++; }
    s->nq = 0;
}
static int prof_kind(const Cmd *c) {
    return c->kind == K_DRAW ? (c->pc[6] & 1u ? P_SERIAL : P_DRAW) : c->kind == K_WAVE ? P_WAVE : c->kind == K_WRITE ? P_WRITE : c->kind == K_COPY ? P_COPY : P_CLUT;
}
static void prof_vblank(void) {
    if (prof <= 0 || prof_quiet) return;
    u64 gs_pictures(u64 from[2]);
    static u64 shown[2];
    double now = tl_now();
    if (pf.total0 == 0) { memset(&pf, 0, sizeof pf); pf.total0 = now; pf.frame0 = g_gs_frame; gs_pictures(shown); g_gsvk_display = 0; pf.uploads0 = n_uploads; pf.waves0 = g_gsvk_waves; pf.self0 = n_self_serial; memset(g_gsvk_cpu_why, 0, sizeof g_gsvk_cpu_why); return; }
    if (g_gs_frame - pf.frame0 < (u64)prof) return;
    double f = (double)(g_gs_frame - pf.frame0), k = 1000.0 / f;
    const u64 pics = gs_pictures(shown);
    LOG("gsvk prof @%llu: per VBLANK %.2f ms (%.1f game frames/s); CPU waits on GPU %.2f ms, fetches %.2f ms, shows picture %.2f ms; GPU: draws %.2f, waves %.2f, serial %.2f, writes %.2f, "
        "copies %.2f, cluts %.2f, download %.2f ms", (unsigned long long)g_gs_frame, (now - pf.total0) * k, (double)pics / (now - pf.total0),
        pf.wait * k, pf.fetch * k, g_gsvk_display * k, pf.gpu[P_DRAW] * k, pf.gpu[P_WAVE] * k, pf.gpu[P_SERIAL] * k, pf.gpu[P_WRITE] * k, pf.gpu[P_COPY] * k, pf.gpu[P_CLUT] * k, pf.gpu[P_DOWN] * k);
    LOG("gsvk prof   per VBLANK: %.0f draws, %.0f batches, %.0f wave commands, %.0f serial rows, %.0f writes, %.0f copies, %.0f cluts, %.1f submits, %.1f syncs; %.2fM pixel tests, "
        "%.2fM if tiled; CPU drew %.1f (mip %llu, points %llu, lines %llu, wide %llu, overlap %llu in all)",
        (double)n_prims_seen / f, (double)pf.cmds[P_DRAW] / f, (double)pf.cmds[P_WAVE] / f, (double)pf.cmds[P_SERIAL] / f, (double)pf.cmds[P_WRITE] / f, (double)pf.cmds[P_COPY] / f, (double)pf.cmds[P_CLUT] / f,
        (double)pf.submits / f, (double)pf.runs / f, (double)pf.tests * 1e-6 / f, (double)n_tiled * 1e-6 / f, (double)(n_uploads - pf.uploads0) / f,
        (unsigned long long)g_gsvk_cpu_why[0], (unsigned long long)g_gsvk_cpu_why[1], (unsigned long long)g_gsvk_cpu_why[2], (unsigned long long)g_gsvk_cpu_why[3], (unsigned long long)g_gsvk_cpu_why[4]);
    LOG("gsvk prof   triangles reading their own output: %.1f in waves, %.1f serially per %s", (double)(g_gsvk_waves - pf.waves0) / (double)(pics ? pics : 1),
        (double)(n_self_serial - pf.self0) / (double)(pics ? pics : 1), pics ? "picture" : "stretch (no picture in it)");
    pf.prims = 0; pf.total0 = 0; n_prims_seen = n_tiled = 0;
    prof_vblank();
}

/* The same measurements for tests/gs_replay.c: gsvk_prof_set starts (1) or stops (0) them and clears the sums,
   gsvk_prof_get gives the sums so far. Both wait for the GPU first. Needs PS2_GSVK_PROF set when the GS starts. */
static void prof_settle(void) {
    for (int i = 0; i < SLOTS; i++)
        if (slots[i].busy) { VKC(vkWaitForFences(dev, 1, &slots[i].fence, VK_TRUE, ~0ull)); slots[i].busy = 0; prof_collect(&slots[i], 0); }
}
int gsvk_prof_set(int on) {
    if (!g_gsvk) return 0;
    prof_settle();
    memset(&pf, 0, sizeof pf); n_prims_seen = n_tiled = 0; pf.uploads0 = n_uploads; pf.waves0 = g_gsvk_waves; pf.self0 = n_self_serial;
    memset(g_gsvk_cpu_why, 0, sizeof g_gsvk_cpu_why); g_gsvk_display = 0;
    prof_quiet = 1;
    prof = on && slots[0].q;
    return prof;
}
void gsvk_prof_get(GsvkProf *p) {
    if (!g_gsvk) { memset(p, 0, sizeof *p); return; }
    prof_settle();
    p->draws = pf.gpu[P_DRAW]; p->waves = pf.gpu[P_WAVE]; p->serial = pf.gpu[P_SERIAL]; p->writes = pf.gpu[P_WRITE]; p->copies = pf.gpu[P_COPY]; p->cluts = pf.gpu[P_CLUT]; p->download = pf.gpu[P_DOWN];
    p->fetch = pf.fetch; p->display = g_gsvk_display;
    p->ndraws = pf.cmds[P_DRAW]; p->nwaves = pf.cmds[P_WAVE]; p->nserial = pf.cmds[P_SERIAL]; p->nwrites = pf.cmds[P_WRITE]; p->ncopies = pf.cmds[P_COPY]; p->ncluts = pf.cmds[P_CLUT];
    p->prims = n_prims_seen; p->tests = pf.tests; p->tiled = n_tiled; p->cpu_drawn = n_uploads - pf.uploads0;
    p->self_waves = g_gsvk_waves - pf.waves0; p->self_serial = n_self_serial - pf.self0;
}

/* a command's cost in pixel tests, a serial one weighted for running in one invocation */
static int reversed(void) { static int r = -1; if (r < 0) r = getenv("PS2_GSVK_REVERSE") != NULL; return r; }
static u64 cmd_work(const Cmd *c) {
    if (c->kind == K_WAVE && c->pc[11] == WAY_COPY)     /* an ordinary draw, and a copy */
        return (u64)(c->pc[4] / 8 + 2) * (c->pc[5] / 8 + 2) * (reversed() ? DISPATCH_COST : 64u) + (c->pc[10] - c->pc[9]) / 4;
    if (c->kind == K_WAVE) {            /* one command's share of the triangle's box */
        const u32 waves = (c->pc[4] + 7) / 8 + (c->pc[5] + 7) / 8, tiles = ((c->pc[4] + 7) / 8 * ((c->pc[5] + 7) / 8) * (c->pc[10] - c->pc[9] + 1)) / waves + 1;
        return (u64)tiles * (reversed() ? DISPATCH_COST : 64u * SERIAL_COST / 8);
    }
    if (c->kind == K_DRAW && (c->pc[6] & 2u)) return (u64)c->gx * c->gy * DISPATCH_COST;
    switch (c->kind) {
    case K_DRAW: return (u64)c->pc[4] * c->pc[5] * (c->pc[6] & 4u ? 1u : c->pc[1]) * (c->pc[6] & 1u ? SERIAL_DRAW_COST : 1);
    case K_WRITE: return (u64)c->pc[7] * (c->pc[9] ? SERIAL_COST : 1);
    case K_COPY: return (u64)c->pc[10] * c->pc[11] * (c->pc[13] ? SERIAL_COST : 1);
    default: return (u64)c->gx * c->gy * 64u;
    }
}
static u32 shown[2][2], nshown;         /* a VBLANK's download: only the bytes the display circuits read; 0 = everything */
static void run_reset(void) { ncmds = nsetups = nprims = ndata = nbins = 0; run_no++; have_last_setup = 0; }
/* a K_WAVE command (gsvk_draw_waves) into cb: a dispatch and a barrier a wave, or the copy and one dispatch; run_cmds has
   bound pipes[K_WAVE], and binds again for the next command */
static void record_waves(const Cmd *c) {
    const int rev = reversed();
    u32 pc[9]; memcpy(pc, c->pc, 7 * 4);
    const u32 tx0 = pc[2] >> 3, tx1 = (pc[2] + pc[4] - 1) >> 3, ty0 = pc[3] >> 3, ty1 = (pc[3] + pc[5] - 1) >> 3;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, wave_pipes[c->pc[11]]);
    if (c->pc[11] == WAY_COPY) {
        const u32 w = tx1 - tx0 + 1, h = ty1 - ty0 + 1;
        const VkBufferCopy bc = { c->pc[9], c->pc[9], c->pc[10] - c->pc[9] };
        vkCmdCopyBuffer(cb, bufs[B_MEM].b, bufs[B_SNAP].b, 1, &bc);      /* what was drawn before is there: every command ends in a barrier */
        barrier_all();
        for (u32 k = rev ? w * h : 1; k-- > 0; ) {      /* PS2_GSVK_REVERSE: a tile a dispatch, last first */
            pc[7] = tx0 + k % w; pc[8] = ty0 + k / w;
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            vkCmdDispatch(cb, rev ? 1 : w, rev ? 1 : h, 1);
            barrier_all();
        }
        pf.tests += (u64)w * h * 64;
        return;
    }
    const Edges E = edges_of(&pinfo[c->pc[0]]);
    for (u32 w = c->pc[9]; w <= c->pc[10]; w++) {
        u32 a = w > tx0 + ty1 ? w - ty1 : tx0, b = w - ty0 < tx1 ? w - ty0 : tx1;
        while (a <= b && !tile_hit(&E, (int)a, (int)(w - a))) a++;      /* only the tiles the triangle touches: about half its box */
        while (b > a && !tile_hit(&E, (int)b, (int)(w - b))) b--;
        if (a > b) continue;
        pc[8] = w;
        for (u32 k = rev ? b - a + 1 : 1; k-- > 0; ) {      /* PS2_GSVK_REVERSE: a wave's tiles one by one, last first */
            pc[7] = a + k;
            vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            vkCmdDispatch(cb, rev ? 1 : b - a + 1, 1, 1);
            barrier_all();
        }
        pf.tests += (u64)(b - a + 1) * 64;
    }
}
static void run_cmds(int download) {
    close_batch();
    if (!ncmds && !download) { run_reset(); return; }   /* batches no tile saw (zero-area triangles) leave primitives and no command */
    pf.runs += download != 0;
    begin();
    prof_begin();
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
        if (c->kind == K_WAVE) record_waves(c);
        else if (c->kind == K_DRAW && (c->pc[6] & 2u)) {       /* PS2_GSVK_REVERSE: a group a dispatch, last first */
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
        prof_stamp(prof_kind(c));
        if (c->kind == K_DRAW) pf.tests += (u64)c->pc[4] * c->pc[5] * (c->pc[6] & 4u ? 1u : c->pc[1]);
        work += cmd_work(c);
        if ((work >= SUBMIT_WORK || each || i + 1 - seg0 >= submit_cap) && i + 1 < ncmds) {
            if (timelog) tl_submit(seg0, i + 1, heavy, heavyw);
            seg0 = i + 1; heavyw = 0;
            double t0 = tl_now();
            end_wait();
            adapt_cap(tl_now() - t0);
            prof_collect(cur, tl_now() - t0);
            if (timelog) tl_done();
            begin();
            prof_begin();
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            work = 0;
        }
    }
    if (download) {
        VkBufferCopy c1[2] = { { 0, 0, GS_MEM_SIZE } }, c2 = { clut_off(), GS_MEM_SIZE, sizeof g_gs.clut };
        for (u32 i = 0; i < nshown; i++) c1[i] = (VkBufferCopy){ shown[i][0], shown[i][0], shown[i][1] - shown[i][0] };
        vkCmdCopyBuffer(cb, bufs[B_MEM].b, bufs[B_STAGE].b, nshown ? nshown : 1, c1);
        vkCmdCopyBuffer(cb, bufs[B_CLUT].b, bufs[B_STAGE].b, 1, &c2);
        barrier_host_read();
        prof_stamp(P_DOWN);
    }
    if (timelog) tl_submit(seg0, ncmds, heavy, heavyw);
    if (download) {
        double t0 = tl_now();
        end_wait();
        if (ncmds - seg0 >= submit_cap / 2) adapt_cap(tl_now() - t0);
        prof_collect(cur, tl_now() - t0);
    } else {
        end_submit();
        cur->busy = 1;
        use_slot(&slots[(cur - slots + 1) % SLOTS]);
    }
    if (timelog) tl_done();
    run_reset();
}

/* check mode: the first differing pixels, by word (address -> page/block for the log) */
extern u64 g_gs_frame;                  /* gs.c: VBLANKs, for the log */
static u64 checks, bad_checks;
#ifndef CHECK_LOGS                      /* differing syncs logged; gsvk_test counts its failures from them, so it has them all */
#define CHECK_LOGS 40u
#endif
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
        if (bad_checks++ < CHECK_LOGS) {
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

static void fetch(void) {                /* the downloaded bytes into g_gs_mem */
    double t0 = tl_now();
    if (!nshown) memcpy(g_gs_mem, bufs[B_STAGE].map, GS_MEM_SIZE);
    for (u32 i = 0; i < nshown; i++) memcpy(g_gs_mem + shown[i][0], (u8 *)bufs[B_STAGE].map + shown[i][0], shown[i][1] - shown[i][0]);
    memcpy(g_gs.clut, (u8 *)bufs[B_STAGE].map + GS_MEM_SIZE, sizeof g_gs.clut);
    pf.fetch += tl_now() - t0;
}
void gsvk_sync(void) {
    if (!g_gsvk) return;
    nshown = 0;
    run_cmds(1);
    if (g_gsvk == 1) fetch(); else compare();
}
/* vk: only the picture's own memory comes back (n ranges; anything else the CPU reads, it syncs for
   first). n 0, ranges past 4 MB, or check mode: all of it. n -1: the picture is the last VBLANK's, nothing comes back. Only
   CLUT loads can be waiting then; they go with the next work, and until then g_gs.clut is behind, as after any CLUT load. */
void gsvk_vblank(int n, u32 r[2][2]) {
    if (!g_gsvk) return;
    if (n < 0) { prof_vblank(); return; }
    int part = g_gsvk == 1 && n > 0;
    for (int i = 0; i < n; i++) if (r[i][1] > GS_MEM_SIZE) part = 0;
    if (part && n == 2 && r[0][0] < r[1][1] && r[1][0] < r[0][1]) {         /* copies of one command mustn't overlap */
        if (r[1][0] < r[0][0]) r[0][0] = r[1][0];
        if (r[1][1] > r[0][1]) r[0][1] = r[1][1];
        n = 1;
    }
    if (part) {
        nshown = (u32)n; memcpy(shown, r, sizeof shown);
        run_cmds(1);
        fetch();
        nshown = 0;
    } else gsvk_sync();
    prof_vblank();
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
