/* GS replayer: plays a recording made with PS2_GS_RECORD (runtime/gs_rec.h) into the real GS code (gif.c, gs*.c),
   without the game, and measures it. The renderer is PS2_GS=soft|vk|check, as in a game.

     gs_replay FILE [options]
       --passes N       timed passes (5), then the same number of measured ones (GPU stamps, time per kind of call)
       --loops N        play the stretch N times in a row in each of those passes (1), for a steadier figure
       --from V --to V  only these VBLANKs of the recording; what comes before --from is played once, untimed
       --hashes FILE    write a line per VBLANK: hashes of GS memory, CLUT, registers, the shown picture, data read back
       --expect FILE    compare with such a file (of any renderer or build); a difference is exit 1
       --pace cpu|wall  wait before each call as long as the game was busy (cpu) or away (wall) there, live
       --table          what each VBLANK holds: calls, draws, uploads, picture changes, live time
       --uploads        does the same upload come again? (counts of repeated places and contents, per picture)
       --ppm DIR        write each VBLANK's shown picture that differs from the one before
       --ee-rounding    PS2_GS=soft with the game's own rounding (soft then differs from vk, as in the game)
       --synth FILE     no recording: make a random one there, with its hashes in FILE.hashes (gsreplay.mk check)

   The passes. 1: the state is compared after every VBLANK, which makes the vk renderer bring back everything each time.
   2: the way a game runs, comparing only the shown pictures, and the memory once at the end. Then the timed ones,
   checked at their end; their clock stops when the GPU has finished. Every pass starts from the recorded state.

   soft and vk give the same hashes because the soft renderer runs here in round-to-nearest, as gs_draw sets it
   for vk and check; in a game with PS2_GS=soft alone it has the EE's rounding.

   Exit: 0; 1 a difference; 2 a bad file or option; 77 PS2_GS=vk or check without a usable GPU. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xmmintrin.h>
#include <vulkan/vulkan.h>
#include "kernel.h"
#include "video.h"
#include "movie.h"
#include "gs.h"
#include "gif.h"
#include "gs_vk.h"
#include "gs_rec.h"

extern u64 g_gs_frame, g_gs_kicks, g_gs_pixels, g_gs_dispfb_writes[2];

/* ---- stand-ins for what the GS calls in the rest of the runtime ---- */
int g_log_level;
static int differ_lines, quiet;
void log_line(const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (strstr(b, "words differ") || strstr(b, "CLUT differs")) differ_lines++;
    if (!quiet || !strstr(b, "syncs match")) { fputs(b, stderr); fputc('\n', stderr); }
}
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); exit(2); }
void k_irq_raise(int cause) { (void)cause; }
static u32 imr = 0xff00;
u32 hw_gs_imr(void) { return imr; }
void hw_set_gs_imr(u32 v) { imr = v; }
static int movie_now;
int movie_active(void) { return movie_now; }
int giflog_on(void) { return 0; }
u32 g_vu1_entry; u64 g_vu1_prog; int g_vu1_bad; FILE *g_vu1_trace_fp;
void vu1_trace_arm(u64 prog, u32 entry) { (void)prog; (void)entry; }

static u64 pic_hash; static int hash_pics; static const char *ppm_dir;
void video_present_rgba(const u8 *rgba, int w, int h) {
    if (hash_pics) pic_hash = gs_rec_hash(rgba, (size_t)w * (size_t)h * 4) ^ ((u64)w << 32 | (u32)h);
    static u64 last;
    if (hash_pics && ppm_dir && pic_hash != last) {
        char p[1024]; snprintf(p, sizeof p, "%s/vblank_%05llu.ppm", ppm_dir, (unsigned long long)g_gs_frame);
        FILE *f = fopen(p, "wb");
        if (!f) fatal("gs_replay: can't write %s", p);
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) fwrite(rgba + i * 4, 1, 3, f);
        fclose(f);
        last = pic_hash;
    }
}

/* ---- the clock, and what the GS code asks of Vulkan (gsreplay.mk's --wrap: whatever gs_vk.c looks like) ---- */
static double now(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }
#define WALL now(CLOCK_MONOTONIC)
static struct { u64 submits, dispatches, barriers, waits, xfers, texels, reads, kicks; double wait; } n;
VkResult __real_vkQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
VkResult __wrap_vkQueueSubmit(VkQueue q, uint32_t c, const VkSubmitInfo *i, VkFence f) { n.submits++; return __real_vkQueueSubmit(q, c, i, f); }
void __real_vkCmdDispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
void __wrap_vkCmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) { n.dispatches++; __real_vkCmdDispatch(c, x, y, z); }
void __real_vkCmdDispatchIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize);
void __wrap_vkCmdDispatchIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o) { n.dispatches++; __real_vkCmdDispatchIndirect(c, b, o); }
void __real_vkCmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier *,
                                 uint32_t, const VkBufferMemoryBarrier *, uint32_t, const VkImageMemoryBarrier *);
void __wrap_vkCmdPipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags d, uint32_t nm, const VkMemoryBarrier *m,
                                 uint32_t nb, const VkBufferMemoryBarrier *bm, uint32_t ni, const VkImageMemoryBarrier *im) {
    n.barriers++; __real_vkCmdPipelineBarrier(c, a, b, d, nm, m, nb, bm, ni, im);
}
VkResult __real_vkWaitForFences(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
VkResult __wrap_vkWaitForFences(VkDevice d, uint32_t c, const VkFence *f, VkBool32 all, uint64_t t) {
    const double t0 = WALL;
    VkResult r = __real_vkWaitForFences(d, c, f, all, t);
    n.waits++; n.wait += WALL - t0;
    return r;
}
VkResult __real_vkWaitSemaphores(VkDevice, const VkSemaphoreWaitInfo *, uint64_t);
VkResult __wrap_vkWaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *i, uint64_t t) {
    const double t0 = WALL;
    VkResult r = __real_vkWaitSemaphores(d, i, t);
    n.waits++; n.wait += WALL - t0;
    return r;
}

/* ---- the file ---- */
static u8 *file; static size_t file_size;
static const GsRecHead *head;
typedef struct Ev { const GsRecEvent *e; const u8 *data; } Ev;
static Ev *evs; static size_t nev;
static void load_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) fatal("gs_replay: can't open %s", path);
    fseek(f, 0, SEEK_END); file_size = (size_t)ftell(f); rewind(f);
    file = aligned_alloc(64, (file_size + 63) / 64 * 64 + 64);
    if (!file || fread(file, 1, file_size, f) != file_size) fatal("gs_replay: can't read %s", path);
    fclose(f);
    head = (const GsRecHead *)file;
    if (file_size < sizeof *head || memcmp(head->magic, GSR_MAGIC, 8) || head->version != GSR_VERSION) fatal("gs_replay: %s is no recording of version %u", path, GSR_VERSION);
    size_t at = sizeof *head + (head->state_bytes + 15u) / 16 * 16, cap = 0;
    for (;; ) {
        if (at + sizeof(GsRecEvent) > file_size) fatal("gs_replay: %s ends early (event %zu)", path, nev);
        const GsRecEvent *e = (const GsRecEvent *)(file + at);
        at += sizeof *e;
        if (e->type == GSR_END) break;
        if (e->type >= GSR_TYPES || at + e->bytes > file_size) fatal("gs_replay: %s: bad event %zu", path, nev);
        if (nev == cap) { cap = cap ? cap * 2 : 65536; evs = realloc(evs, cap * sizeof *evs); if (!evs) fatal("gs_replay: out of memory"); }
        evs[nev++] = (Ev){ e, file + at };
        at += (e->bytes + 15u) / 16 * 16;
    }
}

/* ---- state, from the file or from a copy taken here ---- */
static const u8 *in; static size_t in_left;
static void io_in(void *p, size_t k) { if (k > in_left) fatal("gs_replay: the recorded state is too short for this build"); memcpy(p, in, k); in += k; in_left -= k; }
static u8 *out; static size_t out_len, out_cap;
static void io_out(void *p, size_t k) {
    if (out_len + k > out_cap) { out_cap = (out_len + k) * 2; out = realloc(out, out_cap); if (!out) fatal("gs_replay: out of memory"); }
    memcpy(out + out_len, p, k); out_len += k;
}
static void state(GsIo io) { gs_state(io); gif_state(io); gs_mem_state(io); }
static u8 *start; static size_t start_len, ev0, ev1;        /* where every pass starts: state and events */
static void restore(void) {
    gsvk_sync();                        /* nothing of the last pass still runs or waits */
    in = start; in_left = start_len;
    state(io_in);
    if (in_left) fatal("gs_replay: the recorded state is longer than this build's by %zu bytes", in_left);
    gsvk_upload();
    pic_hash = 0;
}

/* ---- playing ---- */
static u8 scratch[65536 * 16], vumem[16384];
static u64 read_hash; static int read_bad;
static int pace;                        /* 1 cpu, 2 wall */
static double in_type[GSR_TYPES], cpu_type[GSR_TYPES]; static u64 n_type[GSR_TYPES];
static void wait_like(const GsRecEvent *e, double since) {
    const double away = pace == 2 && e->gap_ns > e->gap_cpu_ns ? (double)(e->gap_ns - e->gap_cpu_ns) * 1e-9 : 0;
    if (away > 100e-6) { struct timespec t = { (time_t)away, (long)((away - (double)(time_t)away) * 1e9) }; clock_nanosleep(CLOCK_MONOTONIC, 0, &t, NULL); }
    while (WALL - since < away + (double)e->gap_cpu_ns * 1e-9) _mm_pause();
}
static void play(const Ev *v) {
    const GsRecEvent *e = v->e;
    if (pace) wait_like(e, WALL);
    switch (e->type) {
    case GSR_PATH1:                     /* the packet in place of VU1's memory; it reads from qword arg on */
        if (e->bytes == 16384) memcpy(vumem, v->data, 16384);
        gif_path1(e->bytes == 16384 ? vumem : (const u8 *)((uintptr_t)v->data - (uintptr_t)e->arg * 16), e->arg);
        break;
    case GSR_PATH2: gif_path2(v->data, e->bytes / 16); break;
    case GSR_PATH3: gif_write_path3(v->data, e->bytes / 16); break;
    case GSR_MASK3: gif_mask_path3((int)e->arg); break;
    case GSR_VIF1_IDLE: { void gif_vif1_idle(void); gif_vif1_idle(); break; }
    case GSR_PRIV: gs_priv_write(e->arg, e->val); break;
    case GSR_CRT: gs_set_crt(e->arg, 0, (u32)e->val); break;
    case GSR_READ:
        if (e->arg > sizeof scratch / 16) fatal("gs_replay: a read of %u qwords", e->arg);
        gif_read_local(scratch, e->arg);
        n.reads++;
        if (hash_pics) { const u64 h = gs_rec_hash(scratch, (size_t)e->arg * 16); read_hash = (read_hash ^ h) * 0x100000001b3ull; read_bad += h != e->val; }
        break;
    case GSR_VBLANK: movie_now = (int)e->arg; gs_vsync(); break;
    }
}

/* ---- hashes ---- */
typedef struct Hash { u64 vblank, mem, clut, regs, pic, reads; } Hash;
static Hash hash_now(void) {
    gsvk_sync();
    Hash h = { .vblank = g_gs_frame, .mem = gs_rec_hash(g_gs_mem, GS_MEM_SIZE), .clut = gs_rec_hash(g_gs.clut, sizeof g_gs.clut), .pic = pic_hash, .reads = read_hash };
    out_len = 0; gs_state(io_out); gif_state(io_out);
    h.regs = gs_rec_hash(out, out_len);
    return h;
}
static Hash *hashes; static size_t nhash, nvb;
static void print_hash(FILE *f, const Hash *h) {
    fprintf(f, "%llu mem %016llx clut %016llx regs %016llx picture %016llx reads %016llx\n", (unsigned long long)h->vblank, (unsigned long long)h->mem,
            (unsigned long long)h->clut, (unsigned long long)h->regs, (unsigned long long)h->pic, (unsigned long long)h->reads);
}

/* ---- passes ---- */
static int loops = 1;                    /* --loops */
typedef struct Pass { double wall, cpu, wait; u64 submits, dispatches, barriers; } Pass;
static Pass timed(int split) {
    restore();
    memset(&n, 0, sizeof n);
    const double t0 = WALL, c0 = now(CLOCK_PROCESS_CPUTIME_ID);
    for (int l = 0; l < loops; l++) for (size_t i = ev0; i < ev1; i++) {
        if (!split) { play(&evs[i]); continue; }
        const double a = WALL, c = now(CLOCK_THREAD_CPUTIME_ID);
        play(&evs[i]);
        in_type[evs[i].e->type] += WALL - a; cpu_type[evs[i].e->type] += now(CLOCK_THREAD_CPUTIME_ID) - c; n_type[evs[i].e->type]++;
    }
    GsvkProf q; gsvk_prof_get(&q);      /* waits for the GPU: work still running belongs to this pass */
    Pass p = { WALL - t0, now(CLOCK_PROCESS_CPUTIME_ID) - c0, n.wait, n.submits, n.dispatches, n.barriers };
    return p;
}
static int check_end(const char *what, const Hash *w) {
    const Hash h = hash_now();
    if (h.mem == w->mem && h.clut == w->clut && h.regs == w->regs) return 0;
    printf("replay: %s ENDS DIFFERENTLY from the pass that compared every VBLANK:\n  ", what); print_hash(stdout, w); printf("  "); print_hash(stdout, &h);
    return 1;
}
static int cmp_double(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static double median(double *v, int k) { qsort(v, (size_t)k, sizeof *v, cmp_double); return k & 1 ? v[k / 2] : (v[k / 2 - 1] + v[k / 2]) / 2; }

/* uploads (host -> local) as the GS sees them start; --wrap=gs_xfer_start */
void __real_gs_xfer_start(void);
static int watch_up;
typedef struct Up { u64 place, hash; u32 pic, bytes; } Up;
static Up *ups; static size_t nups, ups_cap; static u32 pic_no;
void __wrap_gs_xfer_start(void) {
    __real_gs_xfer_start();
    if ((g_gs.trxdir & 3) != 0) return;
    const u32 w = (u32)g_gs.trxreg & 0xfffu, h = (u32)(g_gs.trxreg >> 32) & 0xfffu;
    n.xfers++; n.texels += (u64)w * h;
    if (!watch_up) return;
    if (nups == ups_cap) { ups_cap = ups_cap ? ups_cap * 2 : 4096; ups = realloc(ups, ups_cap * sizeof *ups); if (!ups) fatal("gs_replay: out of memory"); }
    const u64 key[3] = { g_gs.bitbltbuf >> 32, g_gs.trxpos >> 32, g_gs.trxreg };
    ups[nups++] = (Up){ gs_rec_hash(key, sizeof key), 0, pic_no, 0 };
}
void __real_gs_xfer_write(const u8 *, u32);
void __wrap_gs_xfer_write(const u8 *d, u32 b) {     /* IMAGE data (gif.c); --uploads only */
    if (watch_up && nups && gs_xfer_active()) { Up *u = &ups[nups - 1]; u->hash = (u->hash ^ gs_rec_hash(d, b)) * 0x100000001b3ull; u->bytes += b; }
    __real_gs_xfer_write(d, b);
}
static int cmp_up(const void *a, const void *b) {
    const Up *x = a, *y = b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    if (x->place != y->place) return x->place < y->place ? -1 : 1;
    return x->pic < y->pic ? -1 : x->pic > y->pic;
}
static void report_uploads(void) {
    if (!nups) { printf("uploads: none\n"); return; }
    u64 bytes = 0, again = 0, again_b = 0, moved = 0, moved_b = 0, fresh = 0;
    for (size_t i = 0; i < nups; i++) bytes += ups[i].bytes;
    const size_t total = nups; const u32 pics = pic_no + 1;
    qsort(ups, nups, sizeof *ups, cmp_up);
    for (size_t i = 0; i < nups; i++) {
        if (!i || ups[i].hash != ups[i - 1].hash) fresh++;
        else if (ups[i].place == ups[i - 1].place) { again++; again_b += ups[i].bytes; }
        else { moved++; moved_b += ups[i].bytes; }
    }
    printf("uploads: %zu in %u stretches between picture changes, %.2f MB; contents seen for the first time %llu, the same contents to the same place again %llu (%.2f MB), "
           "the same contents to another place %llu (%.2f MB). Whether the place was overwritten in between is not looked at.\n", total, pics, (double)bytes / 1e6, (unsigned long long)fresh,
           (unsigned long long)again, (double)again_b / 1e6, (unsigned long long)moved, (double)moved_b / 1e6);
}

static const char *const tname[GSR_TYPES] = { "end", "PATH1", "PATH2", "PATH3", "mask3", "vif1idle", "priv", "crt", "read", "vblank" };

/* ---- a random recording, for the replayer's own check ---- */
static u32 rng = 12345;
static u32 rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8 ^ rng << 13; }
static u64 gtag(u32 nloop, int eop, u32 flg, u32 nreg) { return (u64)nloop | ((u64)eop << 15) | ((u64)flg << 58) | ((u64)(nreg & 15) << 60); }
static u32 put_ad(u64 *q, int k, const u64 *rv, int eop) {     /* A+D writes as a packet; its qwords */
    q[0] = gtag((u32)k, eop, 0, 1); q[1] = 0xe;
    for (int i = 0; i < k; i++) { q[2 + 2 * i] = rv[2 * i + 1]; q[3 + 2 * i] = rv[2 * i]; }
    return (u32)k + 1;
}
static u32 draw_packet(u64 *q) {
    static const u32 bases[] = { 0, 32, 64, 320, 640, 2048, 4096 };
    const u32 fb = bases[rnd() % 7], tb = rnd() % 3 ? 8192 + (rnd() % 64) * 32 : bases[rnd() % 7], tpsm = (const u32[]){ PSMCT32, PSMT8, PSMT4, PSMCT16 }[rnd() % 4];
    u64 rv[2 * 24]; int k = 0;
#define R(r, v) do { rv[2 * k] = (r); rv[2 * k + 1] = (v); k++; } while (0)
    R(0x4c, (u64)(fb / 32) | (4ull << 16)); R(0x4e, (u64)(1000 / 32 + 200) | (rnd() % 2 ? 1ull << 32 : 0)); R(0x40, (255ull << 16) | (127ull << 48));
    R(0x18, 0); R(0x47, rnd() % 2 ? 0x30000 : 0x50000); R(0x42, rnd() % 2 ? 0x44 : 0x68 | (u64)(rnd() & 255) << 32); R(0x1a, 1); R(0x46, 1); R(0x08, 0);
    R(0x06, (u64)tb | (4ull << 14) | ((u64)tpsm << 20) | (7ull << 26) | (6ull << 30) | (1ull << 34) | ((u64)(12288 + (rnd() % 8)) << 37) | ((u64)(rnd() % 6) << 61));
    const u32 prim = (const u32[]){ 3, 4, 5, 6, 6, 1, 0 }[rnd() % 7];
    R(0x00, prim | (rnd() & 1) << 3 | (rnd() & 3 ? 1u << 4 : 0) | (rnd() & 1) << 6 | 1u << 8);
    while (k + 3 <= 24) { R(0x01, (u64)rnd() | 0x3f80000000000000ull); R(0x03, (u64)(rnd() & 0x7ff) | (u64)(rnd() & 0x3ff) << 16); R(0x05, (u64)(rnd() % 4096) | (u64)(rnd() % 2048) << 16 | (u64)rnd() << 32); }
#undef R
    return put_ad(q, k, rv, 1);
}
static u32 upload_packet(u64 *q) {
    const u32 psm = (const u32[]){ PSMCT32, PSMT8, PSMT4, PSMCT24, PSMCT16 }[rnd() % 5], w = 8u << rnd() % 4, h = 2u << rnd() % 4, bits = gs_bits_per_pixel(psm);
    const u64 rv[] = { 0x50, ((u64)(rnd() % 3 ? 8192 + (rnd() % 64) * 32 : 12288 + (rnd() % 8)) << 32) | (4ull << 48) | ((u64)psm << 56), 0x51, 0, 0x52, w | (u64)h << 32, 0x53, 0 };
    u32 at = put_ad(q, 4, rv, 0);
    const u32 qwc = (w * h * bits / 8 + 15) / 16;
    q[2 * at] = gtag(qwc, 1, 2, 0); q[2 * at + 1] = 0;
    for (u32 i = 0; i < qwc * 2; i++) q[2 * at + 2 + i] = (u64)rnd() << 32 | rnd();
    return at + 1 + qwc;
}
static void synth(const char *path) {
    enum { FROM = 5, TO = 21 };
    char env[1200], hp[1200]; snprintf(env, sizeof env, "%s,%d,%d", path, FROM, TO); setenv("PS2_GS_RECORD", env, 1);
    snprintf(hp, sizeof hp, "%s.hashes", path);
    FILE *f = fopen(hp, "w");
    if (!f) fatal("gs_replay: can't write %s", hp);
    static u64 q[2 * 8192], half[2 * 8192]; static u8 vu[16384]; u32 half_at = 0, half_len = 0;
    void gif_vif1_idle(void);
    int masked = 0;
    gs_reset(); gif_reset();
    hash_pics = 1;
    gs_priv_write(0x12000000, 0xff61); gs_set_crt(1, 2, 1);
    gs_priv_write(0x12000080, (1279ull << 32) | (223ull << 44) | (3ull << 23));
    for (int frame = 0; frame < TO + 2; frame++) {
        gs_priv_write(0x12000070, (u64)(frame % 3) | (5ull << 9));
        for (int op = 0; op < 60; op++) {
            switch (rnd() % 9) {
            case 0: case 1:             /* PATH3: an upload, sometimes in two parts with other things (or a VBLANK) between */
                if (half_at < half_len) { gif_write_path3((u8 *)(half + 2 * half_at), half_len - half_at); half_at = half_len = 0; break; }
                half_len = upload_packet(half); half_at = rnd() % 2 ? half_len : 6 + rnd() % (half_len - 5);
                if (half_at > half_len) half_at = half_len;
                gif_write_path3((u8 *)half, half_at);
                break;
            case 2: { const u32 k = draw_packet(q), a = 1 + rnd() % k; gif_path2((u8 *)q, a); if (k > a) gif_path2((u8 *)(q + 2 * a), k - a); break; }
            case 3: case 4: {           /* PATH1, from anywhere in VU1's memory */
                const u32 k = draw_packet(q), a = rnd() & 1023;
                for (u32 i = 0; i < k; i++) memcpy(vu + ((a + i) & 1023) * 16, q + 2 * i, 16);
                gif_path1(vu, a);
                break;
            }
            case 5: masked = !masked; gif_mask_path3(masked); break;
            case 6: if (rnd() % 4 == 0) { masked = 0; gif_mask_path3(0); gif_vif1_idle(); } break;
            case 7: gs_priv_write(0x12001000, rnd() & 31); gs_priv_write(0x120000e0, rnd() & 0xffffff); break;
            case 8: {                   /* local -> host, on PATH2 */
                const u64 rv[] = { 0x50, (u64)(rnd() % 64) * 32 | (4ull << 16), 0x51, 0, 0x52, 16 | (8ull << 32), 0x53, 1, 0x61, 0 };
                if (half_at < half_len || masked) break;       /* the GS has one transfer at a time */
                gif_path2((u8 *)q, put_ad(q, 5, rv, 1));
                const int seen = frame >= FROM && frame < TO;
                gif_read_local(scratch, 32);
                if (seen) read_hash = (read_hash ^ gs_rec_hash(scratch, 512)) * 0x100000001b3ull;
                break;
            }
            }
        }
        if (g_gs_frame == FROM) pic_hash = 0;
        gs_vsync();
        if (g_gs_frame > FROM && g_gs_frame <= TO) { const Hash h = hash_now(); print_hash(f, &h); }
    }
    if (fclose(f)) fatal("gs_replay: can't write %s", hp);
}

int main(int argc, char **argv) {
    const char *path = NULL, *hash_out = NULL, *expect = NULL;
    int passes = 5, table = 0, uploads = 0, ee_round = 0, bad = 0; u64 from = 0, to = ~0ull;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--table")) table = 1;
        else if (!strcmp(a, "--uploads")) uploads = 1;
        else if (!strcmp(a, "--ee-rounding")) ee_round = 1;
        else if (*a != '-' && !path) path = a;
        else if (*a != '-' || !v) fatal("gs_replay: %s? (see tests/gs_replay.c)", a);
        else if (!strcmp(a, "--passes")) { passes = atoi(v); i++; }
        else if (!strcmp(a, "--loops")) { loops = atoi(v); if (loops < 1) loops = 1; i++; }
        else if (!strcmp(a, "--from")) { from = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "--to")) { to = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "--hashes")) { hash_out = v; i++; }
        else if (!strcmp(a, "--expect")) { expect = v; i++; }
        else if (!strcmp(a, "--ppm")) { ppm_dir = v; i++; }
        else if (!strcmp(a, "--pace") && (!strcmp(v, "cpu") || !strcmp(v, "wall"))) { pace = *v == 'c' ? 1 : 2; i++; }
        else if (!strcmp(a, "--synth")) { _mm_setcsr(0x1f80); synth(v); return 0; }
        else fatal("gs_replay: %s %s? (see tests/gs_replay.c)", a, v);
    }
    if (!path) fatal("gs_replay: which recording?");
    unsetenv("PS2_GS_RECORD");
    setenv("PS2_GSVK_PROF", "1", 1);    /* makes the time stamps' query pools; gsvk_prof_set turns them on and off */
    load_file(path);
    _mm_setcsr(ee_round ? head->mxcsr : 0x1f80);
    const char *mode = getenv("PS2_GS"); if (!mode) mode = "soft";

    /* the recorded state, then the window's first VBLANK */
    start = file + sizeof *head; start_len = head->state_bytes;
    in = start; in_left = start_len; state(io_in);
    const u64 vb0 = g_gs_frame;
    gsvk_init();
    if (strcmp(mode, "soft") && strcmp(mode, "cpu") && !g_gsvk) { printf("replay: PS2_GS=%s, but no usable GPU here\n", mode); return 77; }
    gsvk_prof_set(0);
    u64 vb = vb0; ev1 = nev;
    for (size_t i = 0; i < nev; i++) if (evs[i].e->type == GSR_VBLANK) {
        vb++;
        if (vb == from) ev0 = i + 1;
        if (vb == to) { ev1 = i + 1; break; }
        if (i + 1 == nev || vb > to) break;
    }
    while (ev1 > ev0 && evs[ev1 - 1].e->type != GSR_VBLANK) ev1--;         /* end on a VBLANK */
    if (ev1 <= ev0) fatal("gs_replay: no VBLANKs in that window (the recording has %llu to %llu)", (unsigned long long)vb0, (unsigned long long)vb);
    if (ev0) {
        restore();
        for (size_t i = 0; i < ev0; i++) play(&evs[i]);
        gsvk_sync();
        out_len = 0; state(io_out);
        start = malloc(out_len); if (!start) fatal("gs_replay: out of memory");
        memcpy(start, out, out_len); start_len = out_len;
    }
    for (size_t i = ev0; i < ev1; i++) nvb += evs[i].e->type == GSR_VBLANK;
    const u64 w0 = ev0 ? from : vb0;

    /* live, as recorded */
    double lin = 0, lin_cpu = 0, lgap = 0, lgap_cpu = 0; u64 payload = 0; double lt[GSR_TYPES] = { 0 };
    for (size_t i = ev0; i < ev1; i++) {
        const GsRecEvent *e = evs[i].e;
        lin += e->in_ns * 1e-6; lin_cpu += e->in_cpu_ns * 1e-6; lgap += e->gap_ns * 1e-6; lgap_cpu += e->gap_cpu_ns * 1e-6; payload += e->bytes; lt[e->type] += e->in_ns * 1e-6;
    }

    /* pass 1: everything after every VBLANK */
    const int save_pace = pace; pace = 0;
    hashes = calloc(nvb, sizeof *hashes);
    restore();
    hash_pics = 1; read_hash = 0; read_bad = 0; watch_up = uploads; quiet = 1;
    const u64 w_start[2] = { g_gs_dispfb_writes[0], g_gs_dispfb_writes[1] };
    memset(&n, 0, sizeof n);
    if (table) printf("VBLANK  live ms (in the GS)  events  draw kicks  uploads  texels  picture changes\n");
    u64 k0 = g_gs_kicks, x0 = 0, t0 = 0, pw[2] = { g_gs_dispfb_writes[0], g_gs_dispfb_writes[1] }, e0 = ev0, kicks_all = g_gs_kicks; double lm = 0, li = 0;
    for (size_t i = ev0; i < ev1; i++) {
        const GsRecEvent *e = evs[i].e;
        const u64 flips = g_gs_dispfb_writes[0] + g_gs_dispfb_writes[1];
        play(&evs[i]);
        if (g_gs_dispfb_writes[0] + g_gs_dispfb_writes[1] != flips) pic_no++;
        lm += (e->gap_ns + e->in_ns) * 1e-6; li += e->in_ns * 1e-6;
        if (e->type != GSR_VBLANK) continue;
        hashes[nhash++] = hash_now();
        if (table) printf("%llu %8.2f (%.2f) %6llu %6llu %4llu %8llu  %llu+%llu\n", (unsigned long long)g_gs_frame, lm, li, (unsigned long long)(i + 1 - e0), (unsigned long long)(g_gs_kicks - k0),
                          (unsigned long long)(n.xfers - x0), (unsigned long long)(n.texels - t0), (unsigned long long)(g_gs_dispfb_writes[0] - pw[0]), (unsigned long long)(g_gs_dispfb_writes[1] - pw[1]));
        k0 = g_gs_kicks; x0 = n.xfers; t0 = n.texels; pw[0] = g_gs_dispfb_writes[0]; pw[1] = g_gs_dispfb_writes[1]; e0 = i + 1; lm = li = 0;
    }
    watch_up = 0;
    const u64 pa = g_gs_dispfb_writes[0] - w_start[0], pb = g_gs_dispfb_writes[1] - w_start[1], pics = pa > pb ? pa : pb;
    double P = pics ? (double)pics : 1;
    const u64 xfers = n.xfers, texels = n.texels, reads = n.reads, kicks = g_gs_kicks - kicks_all;
    printf("replay: %s, PS2_GS=%s%s; VBLANKs %llu to %llu (%zu), %llu pictures, %zu calls, %.1f MB to the GS\n", path, mode, ee_round ? " (the game's rounding)" : "", (unsigned long long)w0,
           (unsigned long long)(w0 + nvb), nvb, (unsigned long long)pics, ev1 - ev0, (double)payload / 1e6);
    if (!pics) printf("replay: no picture change in it; \"per picture\" below is for the whole stretch\n");
    printf("per picture, live when recorded (renderer %u): %.1f ms = in the GS %.1f (CPU busy %.1f) + the rest of the game %.1f (CPU busy %.1f)\n", head->renderer,
           (lin + lgap) / P, lin / P, lin_cpu / P, lgap / P, lgap_cpu / P);
    printf("per picture: %.0f draw kicks, %.0f uploads of %.2fM texels, %.1f reads back\n", (double)kicks / P, (double)xfers / P, (double)texels / P * 1e-6, (double)reads / P);
    if (read_bad) printf("replay: %d reads back gave other data than the game got when recorded\n", read_bad);
    if (uploads) report_uploads();
    if (hash_out) {
        FILE *f = fopen(hash_out, "w");
        if (!f) fatal("gs_replay: can't write %s", hash_out);
        for (size_t i = 0; i < nhash; i++) print_hash(f, &hashes[i]);
        fclose(f);
    }
    out_len = 0; for (size_t i = 0; i < nhash; i++) io_out(&hashes[i], sizeof hashes[i]);
    printf("hash of all %zu VBLANKs: %016llx; the last: ", nhash, (unsigned long long)gs_rec_hash(out, out_len)); print_hash(stdout, &hashes[nhash - 1]);
    if (expect) {
        FILE *f = fopen(expect, "r");
        if (!f) fatal("gs_replay: can't open %s", expect);
        size_t same = 0, seen = 0, miss = 0;
        unsigned long long h[6];
        while (fscanf(f, "%llu mem %llx clut %llx regs %llx picture %llx reads %llx\n", &h[0], &h[1], &h[2], &h[3], &h[4], &h[5]) == 6) {
            if (h[0] <= w0 || h[0] > w0 + nvb) continue;
            const Hash *g = &hashes[h[0] - w0 - 1]; seen++;
            /* registers before a VBLANK that --from skipped are the same; the picture and reads hashes start with the window */
            if (g->mem == h[1] && g->clut == h[2] && g->regs == h[3] && (ev0 || (g->pic == h[4] && g->reads == h[5]))) { same++; continue; }
            if (miss++ < 5) printf("DIFFERS at VBLANK %llu:%s%s%s%s%s\n", h[0], g->mem != h[1] ? " memory" : "", g->clut != h[2] ? " CLUT" : "", g->regs != h[3] ? " registers" : "",
                                   g->pic != h[4] ? " picture" : "", g->reads != h[5] ? " reads" : "");
        }
        fclose(f);
        const int ok = !miss && seen == nvb;
        printf("%s: %zu of %zu VBLANKs equal to %s\n", ok ? "EXACT" : "NOT EXACT", same, nvb, expect);
        bad |= !ok;
    }

    /* pass 2: as a game runs, the shown pictures */
    restore();
    read_hash = 0; size_t v = 0, pbad = 0;
    for (size_t i = ev0; i < ev1; i++) {
        play(&evs[i]);
        if (evs[i].e->type == GSR_VBLANK) { pbad += pic_hash != hashes[v].pic || read_hash != hashes[v].reads; v++; }
    }
    if (pbad) printf("replay: %zu shown pictures (or reads) DIFFER between pass 1 and an ordinary run\n", pbad);
    bad |= pbad != 0; bad |= check_end("pass 2", &hashes[nhash - 1]);
    hash_pics = 0; pace = save_pace;

    /* the timed passes */
    if (passes > 0) {
        P *= loops;
        double *w = calloc((size_t)passes, sizeof *w), *c = calloc((size_t)passes, sizeof *c), *g = calloc((size_t)passes, sizeof *g);
        Pass p = { 0 };
        Hash end = hashes[nhash - 1];
        if (loops > 1) {                /* where the loops must end: once with everything brought back after every VBLANK */
            const int sp = pace; pace = 0;
            restore();
            for (int l = 0; l < loops; l++) for (size_t i = ev0; i < ev1; i++) { play(&evs[i]); if (evs[i].e->type == GSR_VBLANK) gsvk_sync(); }
            end = hash_now(); pace = sp;
        }
        for (int i = 0; i < passes; i++) {
            p = timed(0);
            w[i] = p.wall * 1e3 / P; c[i] = p.cpu * 1e3 / P; g[i] = p.wait * 1e3 / P;
            printf("pass %d: %.2f ms a picture (CPU %.2f, waiting for the GPU %.2f), %.0f ms in all\n", i + 1, w[i], c[i], g[i], p.wall * 1e3);
            bad |= check_end("a timed pass", &end);
        }
        const double mw = median(w, passes), mc = median(c, passes), mg = median(g, passes);
        printf("RESULT %s%s: %.2f ms a picture (median of %d; best %.2f, worst %.2f); CPU %.2f; waiting for the GPU %.2f\n", mode, save_pace == 1 ? " paced by CPU time" : save_pace ? " paced by wall time" : "",
               mw, passes, w[0], w[passes - 1], mc, mg);
        if (g_gsvk) printf("per picture: %.1f submits, %.1f dispatches, %.1f barriers\n", (double)p.submits / P, (double)p.dispatches / P, (double)p.barriers / P);
        /* and measured: GPU stamps, time per kind of call */
        const int gpu = gsvk_prof_set(1);
        double mall = 0;
        for (int i = 0; i < passes; i++) { p = timed(1); w[i] = p.wall * 1e3 / P; }
        mall = median(w, passes);
        const double k = 1e3 / P / passes, u = 1.0 / P / passes;
        GsvkProf q; gsvk_prof_get(&q);
        if (gpu) {
            printf("GPU ms a picture: draws %.2f, waves %.2f, serial %.2f, writes %.2f, copies %.2f, cluts %.2f, download %.2f; sum %.2f\n", q.draws * k, q.waves * k, q.serial * k, q.writes * k, q.copies * k, q.cluts * k, q.download * k,
                   (q.draws + q.waves + q.serial + q.writes + q.copies + q.cluts + q.download) * k);
            printf("per picture: %.0f primitives in %.1f batches, %.1f wave commands (%.1f serial), %.1f writes, %.1f copies, %.1f cluts; %.2fM pixel tests, %.2fM if tiled; %.1f drawn by the CPU\n", (double)q.prims * u,
                   (double)q.ndraws * u, (double)q.nwaves * u, (double)q.nserial * u, (double)q.nwrites * u, (double)q.ncopies * u, (double)q.ncluts * u, (double)q.tests * u * 1e-6, (double)q.tiled * u * 1e-6, (double)q.cpu_drawn * u);
            printf("per picture: triangles reading their own output: %.1f in waves, %.1f serially\n", (double)q.self_waves * u, (double)q.self_serial * u);
        }
        printf("CPU ms a picture copying back %.2f, building the shown picture %.2f\n", q.fetch * k, g_gsvk ? q.display * k : 0.0);
        printf("ms a picture by kind of call (%.2f with this measuring on), wall/CPU, live:", mall);
        for (int t = 1; t < GSR_TYPES; t++) if (n_type[t]) printf("  %s %.2f/%.2f, %.2f (%.0f calls)", tname[t], in_type[t] * k, cpu_type[t] * k, lt[t] / P * loops, (double)n_type[t] * u);
        printf("\n");
        gsvk_prof_set(0);
    }
    if (g_gsvk == 2) { printf("check mode: %d comparisons differ\n", differ_lines); bad |= differ_lines != 0; }
    printf("replay: %s\n", bad ? "FAILED (see above)" : "ok");
    return bad;
}
