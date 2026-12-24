/* Vulkan GS check (gs_vk.c) on synthetic cases no game route is likely to reach: each runs on the
   CPU and the GPU in check mode (PS2_GS=check), and the two GS memories must match after it.
     wrapcopy    a local copy whose source rows run past 4 MB (onto the destination at 0)
     ywrapcopy   a local copy whose source rows wrap at y 2048
     widescissor a Gouraud triangle with the scissor wider than FBW (pixels share words)
     wrapframe   a flipped sprite whose frame runs past 4 MB onto its own texture at 0
     widecopy    F&F's frame copy: ten strips, CT32 to CT16, a 1024-wide texture in a 640-wide buffer that
                 starts where the frame ends; must match and go out as one batch, not row by row
     edgeread    a sprite that reads one texel past its buffer's width, which is its own frame
     triedge     edgeread as a triangle strip
     tricopy     a full-screen strip from one 640x480 buffer (declared 1024 square) to the next, and back: one batch each
     t8hread     a sprite reading a PSMT8H texture whose lower rows are its own frame (32-bit pages, 32 rows each)
     clearpast   F&F's screen clear: 512 rows into a 448-row frame, onto its own first Z rows; must match and
                 stay on the GPU
     squash      TXR0's title: the screen's 224 Z rows squashed into its own lower 112, frame and Z one
                 buffer; must match, in bands
     squash up   the picture into its own upper half, reading one texel left of it
     eighth      a PSMT8H texture (laid out as 32-bit) whose last rows are the frame, read bottom up
     slide       copies inside one buffer, 78 rows up and down, both walking orders, and 3 rows
     odd Q       a mipmapped sprite whose Q an IEEE float calls infinite, NaN, huge or subnormal
     clampabove  a sprite on its own texture whose T lies all above it (CLAMP reads row 0)
     wave ...    triangle strips over their own buffer (Thrill Drive 3's glow): reading up and left, down and right,
                 up and right (must stay serial), then 96 single triangles at random distances
     batchread   a draw reading rows that the next draw (same FRAME) writes
     random      GSVK_N (default 1000) random operations from seed GSVK_SEED (default 1): single draws
                 and runs of 2-12 draws sharing FRAME/ZBUF/SCISSOR (so they batch) whose textures
                 start at a frame row some of them reach, with random FRAME, ZBUF, TEX0, CLAMP,
                 SCISSOR, TEST, ALPHA, PRIM and vertices on
                 small, overlapping base pointers (some near 4 MB), half with random mipmapping, with transfers and copies
                 mixed in, compared after every group of 10; prints the seed and the operations
                 of the first group that differs
   Needs a Vulkan GPU with 64-bit shader maths. Our own code. make -f tests/gsvk.mk check */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "video.h"
#include "movie.h"
#include "gs.h"
#include "gif.h"
#include "gs_vk.h"
#include <time.h>

static int differ_lines;
extern u64 g_gsvk_waves __attribute__((weak));
void gsvk_stats(u64 *gpu_draws, u64 *uploads, u64 *batches, u64 *largest) __attribute__((weak));
/* ---- stubs for what the GS calls in the rest of the runtime ---- */
int g_log_level;
void log_line(const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (strstr(b, "words differ") || strstr(b, "CLUT differs")) differ_lines++;
    puts(b);
}
static int irqs;
void k_irq_raise(int cause) { if (cause == 0) irqs++; }
static u32 imr = 0xff00;
u32 hw_gs_imr(void) { return imr; }
void hw_set_gs_imr(u32 v) { imr = v; }
static int presented_w, presented_h;
static u32 presented_px;
void video_present_rgba(const u8 *rgba, int w, int h) { presented_w = w; presented_h = h; memcpy(&presented_px, rgba + ((size_t)41 * w + 15) * 4, 4); }
int movie_active(void) { return 0; }
int giflog_on(void) { return 0; }                     /* PS2_GIFLOG lives in dmac.c */
u32 g_vu1_entry; u64 g_vu1_prog; int g_vu1_bad; FILE *g_vu1_trace_fp;   /* gs.c's VU1 shard probes (vu1.c) */
void vu1_trace_arm(u64 prog, u32 entry) { (void)prog; (void)entry; }
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); exit(1); }

static u32 rng = 12345;
static u32 rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8 ^ rng << 13; }

/* ---- GIF packet helpers ---- */
static u64 tag(u32 nloop, int eop, int pre, u32 prim, u32 flg, u32 nreg) {
    return (u64)nloop | ((u64)eop << 15) | ((u64)pre << 46) | ((u64)prim << 47) | ((u64)flg << 58) | ((u64)(nreg & 15) << 60);
}
/* A+D writes as one PACKED packet on PATH3 */
static void ad(int n, const u64 *rv) {
    u64 q[2 * 33];
    q[0] = tag((u32)n, 1, 0, 0, 0, 1); q[1] = 0xe;
    for (int i = 0; i < n; i++) { q[2 + 2 * i] = rv[2 * i + 1]; q[3 + 2 * i] = rv[2 * i]; }
    gif_write_path3((const u8 *)q, (u32)n + 1);
}
#define AD(...) do { const u64 rv_[] = { __VA_ARGS__ }; ad((int)(sizeof rv_ / sizeof rv_[0] / 2), rv_); } while (0)

static void upload(u32 bp, u32 bw, u32 psm, u32 x, u32 y, u32 w, u32 h, const u8 *data, u32 bytes) {
    AD(0x50, ((u64)bp << 32) | ((u64)bw << 48) | ((u64)psm << 56), 0x51, ((u64)x << 32) | ((u64)y << 48),
       0x52, (u64)w | ((u64)h << 32), 0x53, 0);
    u32 qwc = (bytes + 15) / 16;
    static u8 buf[16 * 4096];
    u64 t[2] = { tag(qwc, 1, 0, 0, 2, 0), 0 };
    memset(buf, 0, (size_t)qwc * 16 + 16);
    memcpy(buf, t, 16);
    memcpy(buf + 16, data, bytes);
    u32 first = qwc / 2 + 1;                             /* tag and part of the data, then the rest */
    gif_write_path3(buf, first);
    gif_write_path3(buf + (size_t)first * 16, qwc + 1 - first);
}

#define OFS 0x8000u

/* random CT32 pixels into a w x h rectangle of a bw-wide buffer at bp */
static void fill(u32 bp, u32 bw, u32 w, u32 h) {
    static u32 px[64 * 64];
    for (u32 y0 = 0; y0 < h; y0 += 64) {
        u32 hh = h - y0 < 64 ? h - y0 : 64;
        for (u32 i = 0; i < w * hh; i++) px[i] = rnd();
        upload(bp, bw, PSMCT32, 0, y0, w, hh, (const u8 *)px, w * hh * 4);
    }
}
static void copy(u32 sbp, u32 sbw, u32 sx, u32 sy, u32 dbp, u32 dbw, u32 dx, u32 dy, u32 w, u32 h) {
    AD(0x50, (u64)sbp | ((u64)sbw << 16) | ((u64)PSMCT32 << 24) | ((u64)dbp << 32) | ((u64)dbw << 48) | ((u64)PSMCT32 << 56),
       0x51, (u64)sx | ((u64)sy << 16) | ((u64)dx << 32) | ((u64)dy << 48),
       0x52, (u64)w | ((u64)h << 32), 0x53, 2);
}
/* FRAME at block fbp (a multiple of 32), fbw, CT32; no Z; scissor x0..x1, y0..y1 */
static void frame(u32 fbp, u32 fbw, u32 x1, u32 y1) {
    AD(0x4c, (u64)(fbp / 32) | ((u64)fbw << 16) | ((u64)PSMCT32 << 24),
       0x4e, 0x100 | (1ull << 32),
       0x40, 0 | ((u64)x1 << 16) | (0ull << 32) | ((u64)y1 << 48),
       0x18, OFS | ((u64)OFS << 32),
       0x47, 0, 0x42, 0, 0x1a, 1, 0x46, 1);
}

static int fails;
static void verdict(const char *name) {
    int before = differ_lines;
    gsvk_sync();
    int bad = differ_lines != before;
    fails += bad;
    printf("gsvk_test: %s %s\n", name, bad ? "FAIL (GPU and CPU differ)" : "ok");
}

/* ---- random operations ---- */
static u32 pick(const u32 *a, u32 n) { return a[rnd() % n]; }
#define PICK(...) ({ static const u32 a_[] = { __VA_ARGS__ }; pick(a_, sizeof a_ / sizeof a_[0]); })
static u32 fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float frand(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() & 0xffff) / 65535.0f; }
/* base pointers in blocks: small and overlapping, some on the last pages */
/* a triangle (n = 3) or a strip of two (n = 4) over the w x h buffer it reads, (dx, dy) pixels from where it reads,
   which is then (du, dv) texels off that; TEX0 is 2^tl a side, STQ with one Q */
static void self_tri(u32 bp, u32 bw, int w, int h, float dx, float dy, u32 tl, u32 clamp, int linear, u32 abe, int n) {
    AD(0x06, bp | ((u64)bw << 14) | ((u64)tl << 26) | ((u64)tl << 30) | (1ull << 34), 0x14, linear ? 0x60 : 0, 0x08, clamp, 0x42, 0x44, 0x00, 4 | 0x10 | abe << 6);
    for (int i = 0; i < n; i++) {
        const float x = i & 1 ? (float)w : 0, y = i & 2 ? (float)h : 0, sz = (float)(1u << tl);
        AD(0x01, 0x80808080ull | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(x / sz) | ((u64)fbits(y / sz) << 32),
           0x05, (u64)(u32)((int)OFS + (int)((x + dx) * 16)) | ((u64)(u32)((int)OFS + (int)((y + dy) * 16)) << 16));
    }
}
static u32 rand_block(void) { return PICK(0, 0, 0x20, 0x40, 0x80, 0x100, 0x3FC0, 0x3FE0, 0x3F00, 0x1000); }
static void rand_upload(void) {
    static u32 px[32 * 32];
    u32 psm = PICK(PSMCT32, PSMCT32, PSMCT16, PSMT8, PSMT4), w = 8u << (rnd() % 3), h = 8u << (rnd() % 3);
    u32 bits = psm == PSMCT32 ? 32 : psm == PSMCT16 ? 16 : psm == PSMT8 ? 8 : 4;
    for (u32 i = 0; i < w * h; i++) px[i] = rnd();
    upload(rand_block(), PICK(1, 2, 4), psm, (rnd() % 8) * 8, (rnd() % 8) * 8, w, h, (const u8 *)px, w * h * bits / 8);
}
static void rand_copy(void) {
    u32 psm = PICK(PSMCT32, PSMCT32, PSMCT16, PSMT8);
    AD(0x50, (u64)rand_block() | ((u64)PICK(1, 2, 4) << 16) | ((u64)psm << 24) | ((u64)rand_block() << 32) | ((u64)PICK(1, 2, 4) << 48) | ((u64)psm << 56),
       0x51, (u64)(rnd() % 64) | ((u64)(rnd() % 64) << 16) | ((u64)(rnd() % 64) << 32) | ((u64)(rnd() % 64) << 48) | ((u64)(rnd() % 4) << 59),
       0x52, (u64)(1 + rnd() % 64) | ((u64)(1 + rnd() % 64) << 32), 0x53, 2);
}
/* the frame state a run of draws shares (FRAME, ZBUF, SCISSOR and the Z test), so they batch */
static struct { u32 fpsm, zpsm, fbw, fbp, zbp, zmsk, x0, x1, y0, y1, ztest; u64 fbmsk; } F;
static void rand_frame(void) {
    F.fpsm = PICK(PSMCT32, PSMCT32, PSMCT24, PSMCT16, PSMCT16S); F.zpsm = PICK(0, 1, 2, 0xA);
    /* mostly draws the GPU takes (scissor inside FBW, Z apart from the frame); the rest test the
       CPU hand-over */
    F.fbw = PICK(1, 2, 4, 10, 32); F.fbp = rand_block() / 32;
    F.zbp = rnd() % 8 ? PICK(0x2000, 0x2800, 0x3000) / 32 : rand_block() / 32;
    F.x1 = rnd() % 8 ? PICK(63, 127, 255, 639) % (F.fbw * 64) : PICK(127, 255, 639); F.y1 = PICK(31, 63, 127, 255);
    F.x0 = rnd() % 16; F.y0 = rnd() % 16; F.zmsk = rnd() & 1;
    F.ztest = (rnd() & 1) | ((rnd() % 4) << 1);          /* ZTE, ZTST */
    F.fbmsk = rnd() % 4 == 0 ? (u64)rnd() : 0;
}
/* the block where row y of the frame starts (whole page rows) */
static u32 frame_row_block(u32 y) {
    u32 ph = F.fpsm == PSMCT16 || F.fpsm == PSMCT16S ? 64 : 32;
    return F.fbp * 32 + (y / ph) * F.fbw * 32;
}
/* one draw; past >= 0: its texture starts at frame row `past` (just below rows other draws of the
   run may reach) */
/* role 1: a reader, kept above the texture's rows and sampling them in the frame's own layout;
   role 2: a writer with no texture reaching down over them; 0: anything */
static void rand_draw1(int past, int role) {
    int confine = role == 1 ? 1 : role == 2 ? 0 : (int)(rnd() & 1);
    u32 tpsm = role == 1 ? (F.fpsm == PSMCT24 ? PSMCT32 : F.fpsm) : PICK(PSMCT32, PSMCT24, PSMCT16, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH), tw = 3 + rnd() % 5, th = 3 + rnd() % 5;
    u32 tbp = past >= 0 ? frame_row_block((u32)past) % 0x4000 : rand_block();
    u64 tex0 = (u64)tbp | ((u64)(role == 1 ? F.fbw : PICK(1, 2, 3, 4)) << 14) | ((u64)tpsm << 20) | ((u64)tw << 26) | ((u64)th << 30)
             | ((u64)(rnd() & 1) << 34) | ((u64)(rnd() % 4) << 35) | ((u64)rand_block() << 37) | ((u64)PICK(PSMCT32, PSMCT16) << 51)
             | ((u64)(rnd() % 2) << 61);
    u64 clamp = (u64)(rnd() % 4) | ((u64)(rnd() % 4) << 2) | ((u64)(rnd() % 128) << 4) | ((u64)(rnd() % 128) << 14)
              | ((u64)(rnd() % 128) << 24) | ((u64)(rnd() % 128) << 34);
    u64 test = (u64)(rnd() & 1) | ((u64)(rnd() % 8) << 1) | ((u64)(rnd() % 256) << 4) | ((u64)(rnd() % 4) << 12)
             | ((u64)((rnd() % 4) == 0) << 14) | ((u64)(rnd() & 1) << 15) | ((u64)F.ztest << 16);
    u64 alpha = (u64)(rnd() % 3) | ((u64)(rnd() % 3) << 2) | ((u64)(rnd() % 3) << 4) | ((u64)(rnd() % 3) << 6) | ((u64)(rnd() % 256) << 32);
    u32 type = past >= 0 ? PICK(3, 6, 6, 4) : PICK(3, 3, 3, 6, 6, 6, 4, 4, 0, 1), tme = role == 2 ? 0 : past >= 0 ? 1 : rnd() & 1, fst = rnd() & 1;
    u32 prim = type | ((rnd() & 1) << 3) | (tme << 4) | ((rnd() & 1) << 6) | (fst << 8);
    /* half with TEX1 at random: LCM, MXL, MMAG, MMIN, MTBA, L and K, levels on the same few blocks */
    u64 tex1 = 0, mip1 = 0, mip2 = 0;
    if (rnd() & 1) {
        tex1 = (rnd() & 1) | ((rnd() % 7) << 2) | ((rnd() & 1) << 5) | ((rnd() % 6) << 6) | ((u64)(rnd() % 8 == 0) << 9) | ((rnd() % 4) << 19) | ((u64)((rnd() % 128 - 48) & 0xfffu) << 32);
        for (int k = 0; k < 3; k++) {
            mip1 |= ((u64)rand_block() | (u64)PICK(1, 2, 4) << 14) << (20 * k);
            mip2 |= ((u64)rand_block() | (u64)PICK(1, 2, 4) << 14) << (20 * k);
        }
    }
    AD(0x4c, (u64)F.fbp | ((u64)F.fbw << 16) | ((u64)F.fpsm << 24) | (F.fbmsk << 32),
       0x4e, (u64)F.zbp | ((u64)F.zpsm << 24) | ((u64)F.zmsk << 32),
       0x40, (u64)F.x0 | ((u64)F.x1 << 16) | ((u64)F.y0 << 32) | ((u64)F.y1 << 48),
       0x18, OFS | ((u64)OFS << 32), 0x47, test, 0x42, alpha, 0x08, clamp, 0x34, mip1, 0x36, mip2, 0x14, tex1,
       0x3b, (u64)(rnd() % 256) | ((u64)(rnd() & 1) << 15) | ((u64)(rnd() % 256) << 32),
       0x1a, 1, 0x46, rnd() & 1, 0x45, 0, 0x49, 0, 0x4a, 0, 0x06, tex0);
    u32 nv = type == 6 || type == 1 ? 2 : type == 0 ? 1 : type == 4 ? 4 : 3;
    u64 rv[2 * 16]; int n = 0;
    rv[n++] = 0x00; rv[n++] = prim;
    for (u32 i = 0; i < nv; i++) {
        u32 ylim = past > 0 && confine ? (u32)past : 140u;    /* confined: stays above the texture's rows */
        u32 y0 = role == 2 ? (u32)past - 8 : 0, yspan = role == 2 ? 72 : ylim;   /* writer: across the texture's top */
        u32 x = OFS + rnd() % (150 * 16), y = OFS + (y0 + rnd() % yspan) * 16 + rnd() % 16, z = rnd();
        rv[n++] = 0x01; rv[n++] = (u64)rnd() | ((u64)fbits(frand(0.5f, 2.0f)) << 32);
        if (fst) { rv[n++] = 0x03; rv[n++] = (u64)(rnd() % (160 * 16)) | ((u64)(rnd() % (160 * 16)) << 16); }
        else { rv[n++] = 0x02; rv[n++] = (u64)fbits(frand(-0.5f, 2.5f)) | ((u64)fbits(frand(-0.5f, 2.5f)) << 32); }
        rv[n++] = 0x05; rv[n++] = (u64)x | ((u64)y << 16) | ((u64)z << 32);
    }
    ad(n / 2, rv);
}
static void rand_draw(void) { rand_frame(); rand_draw1(-1, 0); }
/* 2-12 draws sharing the frame state, textures starting at a frame row some of them reach; with
   PS2_GSVK_REVERSE=1 a draw reading what a later one in its batch writes shows up */
static void rand_run(void) {
    rand_frame();
    /* the texture starts on a page row: draws kept above it read it while others write it */
    u32 ph = F.fpsm == PSMCT16 || F.fpsm == PSMCT16S ? 64 : 32, n = 2 + rnd() % 11, past = ph * (1 + rnd() % 3);
    if (F.y1 < past + 63) F.y1 = past + 63;                 /* writers can reach the texture */
    for (u32 i = 0; i < n; i++) {
        u32 r = rnd() % 8;
        if (r < 3) rand_draw1((int)past, 1); else if (r < 6) rand_draw1((int)past, 2); else rand_draw1(r == 6 ? (int)past : -1, 0);
    }
}

static int run_random(u32 seed, u32 count) {
    rng = seed;
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    int first_bad = -1, bad_groups = 0;
    for (u32 i = 0; i < count; ) {
        u32 g0 = i;
        for (u32 k = 0; k < 10 && i < count; k++, i++) {
            u32 r = rnd() % 16;
            if (r == 0) rand_upload(); else if (r == 1) rand_copy(); else if (r < 8) rand_run(); else rand_draw();
        }
        int before = differ_lines;
        gsvk_sync();
        if (differ_lines != before) { bad_groups++; if (first_bad < 0) { first_bad = (int)g0; printf("gsvk_test: random seed %u: operations %u-%u differ\n", seed, g0, i - 1); } }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    u64 gd = 0, up = 0, nb = 0, lb = 0;
    if (gsvk_stats) gsvk_stats(&gd, &up, &nb, &lb);   /* weak: older runtimes lack it (or take two) */
    printf("gsvk_test: random seed %u: the GPU took %llu draws in %llu batches (largest %llu), the CPU about %llu\n", seed,
           (unsigned long long)gd, (unsigned long long)nb, (unsigned long long)lb, (unsigned long long)up);
    printf("gsvk_test: random seed %u, %u operations: %s (%d groups differ), %.1f s\n", seed, count, first_bad < 0 ? "ok" : "FAIL", bad_groups,
           (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9);
    return first_bad >= 0;
}

int main(void) {
    setenv("PS2_GS", "check", 1);
    gs_reset();
    gsvk_init();
    if (g_gsvk != 2) { printf("gsvk_test: no usable GPU, skipped\n"); return 77; }

    /* the last page (block 0x3FE0) and the first two pages (block 0) hold random pixels */
    fill(0x3FE0, 1, 64, 32); fill(0, 1, 64, 64);
    gsvk_sync();
    /* source rows 32-63 lie past 4 MB, i.e. at block 0: the copy writes them (destination rows 0-31)
       before it reads them, in the CPU's order */
    copy(0x3FE0, 1, 0, 0, 0, 1, 0, 0, 64, 64);
    verdict("wrapcopy");

    /* source rows 2040-2055 of a 1-page-wide buffer at block 0x1000: rows 2048 on are rows 0-7,
       which the destination (rows 4-19 of the same buffer) overwrites first */
    fill(0x1000, 1, 64, 32);
    copy(0x1000, 1, 0, 2040, 0x1000, 1, 0, 4, 64, 16);
    verdict("ywrapcopy");

    /* FBW 1 (64 pixels) with the scissor 128 wide: x 64-127 lands on the next page row's words */
    frame(0x2000, 1, 127, 63);
    static const u32 xy[6] = { 0, 0, 256, 0, 0, 256 }, rgb[3] = { 0x0000ff, 0x00ff00, 0xff0000 };
    AD(0x00, 3 | 0x8,                                    /* triangle, Gouraud */
       0x01, rgb[0] | 0x80000000ull, 0x05, (OFS + xy[0] * 16) | ((u64)(OFS + xy[1] * 16) << 16),
       0x01, rgb[1] | 0x80000000ull, 0x05, (OFS + xy[2] * 16) | ((u64)(OFS + xy[3] * 16) << 16),
       0x01, rgb[2] | 0x80000000ull, 0x05, (OFS + xy[4] * 16) | ((u64)(OFS + xy[5] * 16) << 16));
    verdict("widescissor");

    /* frame at block 0x3FE0 (FBW 1): its rows 32-63 lie past 4 MB, i.e. on the texture's rows 0-31
       at block 0; the sprite reads the texture upside down, so later rows read what earlier ones
       wrote */
    fill(0, 1, 64, 64);
    frame(0x3FE0, 1, 63, 63);
    u64 tex0 = 0 | (1ull << 14) | ((u64)PSMCT32 << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35);
    AD(0x06, tex0, 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100,                           /* sprite, textured, UV */
       0x03, (u64)(64 * 16) << 16, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(64 * 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
    verdict("wrapframe");

    /* a sprite on its own texture with every T above it: CLAMP reads row 0 for every row, which the first row
       has already changed (U is shifted by 16) */
    fill(0, 1, 64, 64);
    frame(0, 1, 63, 63);
    AD(0x06, tex0, 0x14, 0, 0x08, 1 | (1 << 2),
       0x00, 6 | 0x10,                                   /* sprite, textured, STQ */
       0x01, 0x80808080ull | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(0.25f) | ((u64)fbits(-1.0f) << 32),
       0x05, (u64)OFS | ((u64)OFS << 16),
       0x01, 0x80808080ull | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(1.25f) | ((u64)fbits(-0.5f) << 32),
       0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
    verdict("clampabove");

    /* F&F's title, once a frame [its GS probe, 2026-12-22]: texture at 0x8c0, just past the 640x448 CT16 frame */
    fill(0x8c0, 10, 64, 448); fill(0x8c0 + 9 * 32, 10, 64, 448);     /* the first and last 64 columns */
    gsvk_sync();
    u64 d0 = 0, u0 = 0, b0 = 0, l0 = 0, d1 = 0, u1 = 0, b1 = 0, l1 = 0;
    if (gsvk_stats) gsvk_stats(&d0, &u0, &b0, &l0);
    AD(0x4c, 0x20a0000ull, 0x4e, 0x1000000d2ull, 0x40, 0x1bf0000027f0000ull, 0x18, 0x790000006c00ull, 0x47, 0x30000, 0x42, 0, 0x46, 1, 0x1a, 1,
       0x06, 0x6680288c0ull, 0x14, 0x60, 0x08, 5, 0x00, 0x156, 0x01, 0x40808080);
    for (u32 i = 0; i < 10; i++) {
        u64 x = 27648 + i * 1024, u = i * 1024;
        AD(0x03, u, 0x05, x | (30976ull << 16), 0x03, (u + 1024) | (7168ull << 16), 0x05, (x + 1024) | (38144ull << 16));
    }
    verdict("widecopy");
    if (gsvk_stats) gsvk_stats(&d1, &u1, &b1, &l1);
    if (d1 - d0 != 10 || b1 - b0 != 1 || u1 != u0) {
        fails++; printf("gsvk_test: widecopy FAIL (%d draws in %d batches, %d by the CPU; want 10, 1, 0)\n", (int)(d1 - d0), (int)(b1 - b0), (int)(u1 - u0));
    }

    /* ten strips, FRAME at block 0x8c0, Z at 0x1a40, both 640 wide CT32 / Z32; Z written */
    if (gsvk_stats) gsvk_stats(&d0, &u0, &b0, &l0);
    AD(0x4c, 0xa0046ull, 0x4e, 0xd2ull, 0x40, 0x1ff0000027f0000ull, 0x18, 0x790000006c00ull, 0x47, 0x30000, 0x42, 0, 0x46, 1, 0x1a, 1,
       0x00, 6, 0x01, 0x80102030);
    for (u32 i = 0; i < 10; i++) {
        u64 x = 27648 + i * 1024;
        AD(0x05, x | (30976ull << 16) | (0x1234567ull << 32), 0x05, (x + 1024) | ((30976ull + 8192) << 16) | (0x89abcdefull << 32));
    }
    verdict("clearpast");
    if (gsvk_stats) gsvk_stats(&d1, &u1, &b1, &l1);
    if (d1 - d0 != 10 || u1 != u0) { fails++; printf("gsvk_test: clearpast FAIL (the GPU took %d of 10, the CPU %d)\n", (int)(d1 - d0), (int)(u1 - u0)); }

    /* TXR0's title [its registers, 2026-12-23]: row y reads row 2(y - 112) */
    fill(0x1180, 10, 64, 224); fill(0x1180 + 9 * 32, 10, 64, 224);
    AD(0x4c, 0x300a008cull, 0x4e, 0x3000008cull, 0x40, (639ull << 16) | (223ull << 48), 0x18, 0, 0x47, 0x30000, 0x42, 0, 0x46, 1, 0x1a, 1,
       0x06, 0x1180ull | (10ull << 14) | (0x30ull << 20) | (10ull << 26) | (8ull << 30) | (1ull << 34) | (1ull << 35), 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100, 0x03, 10239ull | (3583ull << 16), 0x05, 10239ull | (3583ull << 16) | (0x1234ull << 32), 0x03, 0, 0x05, (1792ull << 16) | (0x5678ull << 32));
    verdict("squash");
    /* and the picture itself, twice its height into the top half, linear: the first column reads texel -1, which
       REPEAT makes 1023, on the next page row */
    fill(0, 10, 64, 256); fill(9 * 32, 10, 64, 256); fill(5 * 32, 10, 64, 256);
    AD(0x4c, 0xa0000ull, 0x4e, 0x3000008cull, 0x40, (639ull << 16) | (223ull << 48), 0x06, 0ull | (10ull << 14) | (10ull << 26) | (8ull << 30) | (1ull << 34) | (1ull << 35),
       0x14, 0x60, 0x00, 6 | 0x10 | 0x100, 0x03, 0, 0x05, 0x123400000000ull, 0x03, 10239ull | (3583ull << 16), 0x05, 10239ull | (1791ull << 16) | (0x5678ull << 32));
    verdict("squash up");
    /* an 8H texture 128 rows high, in the 32-bit layout: its rows 96-127 are the frame's page */
    fill(0x1000, 1, 64, 128);
    frame(0x1000 + 3 * 32, 1, 63, 31);
    AD(0x06, 0x1000ull | (1ull << 14) | ((u64)PSMT8H << 20) | (6ull << 26) | (7ull << 30) | (1ull << 34) | (1ull << 35) | (0x3000ull << 37) | (1ull << 61), 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100, 0x03, 8 | ((127ull * 16 + 8) << 16), 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (64 * 16 + 8) | ((95ull * 16 + 8) << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16));
    verdict("eighth");
    fill(0x1000, 1, 64, 256);
    copy(0x1000, 1, 0, 113, 0x1000, 1, 0, 35, 64, 110); verdict("slide up");
    copy(0x1000, 1, 0, 35, 0x1000, 1, 0, 113, 64, 110); verdict("slide down");
    copy(0x1000, 1, 5, 40, 0x1000, 1, 0, 37, 50, 100); verdict("slide 3");
    AD(0x51, (113ull << 16) | (35ull << 48) | (2ull << 59), 0x52, 64ull | (110ull << 32), 0x53, 2); verdict("slide bottom up");

    /* Q with exponent 255 (no infinity or NaN on a PS2, just huge) or subnormal (0 there): both must see the same number.
       MMIN 2, level 1 beside level 0, so a wrong LOD shows */
    fill(0, 1, 64, 64); fill(0x40, 1, 32, 32);
    frame(0x2000, 1, 63, 63);
    AD(0x06, tex0, 0x34, 0x40ull | (1ull << 14), 0x36, 0, 0x14, (1ull << 2) | (2ull << 6), 0x08, 0, 0x00, 6 | 0x10);
    static const u32 odd_q[6] = { 0x7f800000u, 0x7fffffffu, 0x7f7fffffu, 0x00000001u, 0x7f000000u, 0x7e900000u };
    for (u32 i = 0; i < 6; i++) {
    AD(0x01, 0x80808080ull | ((u64)odd_q[i] << 32), 0x02, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x01, 0x80808080ull | ((u64)odd_q[i] << 32), 0x02, i < 4 ? (u64)fbits(1.0f) | ((u64)fbits(1.0f) << 32) : (u64)odd_q[i] | ((u64)odd_q[i] << 32),   /* the last two: S/Q = 1 */
       0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
    char name[32]; snprintf(name, sizeof name, "odd Q %08x", odd_q[i]); verdict(name);
    }
    /* Q (and S, T) from 0 to the smallest PS2 float across a triangle: in between, less than a float holds */
    {
        const u64 m = 0x00800000u;
        AD(0x00, 3 | 0x10,
           0x01, 0x80808080ull, 0x02, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
           0x01, 0x80808080ull | (m << 32), 0x02, m, 0x05, (u64)(OFS + 64 * 16) | ((u64)OFS << 16),
           0x01, 0x80808080ull | (m << 32), 0x02, m << 32, 0x05, (u64)OFS | ((u64)(OFS + 64 * 16) << 16));
        verdict("tiny Q");
    }
    /* more zero-area triangles than a run holds: no tile gets one, so the run fills without a command */
    AD(0x00, 3);
    for (u32 i = 0; i < 20000; i++)
        AD(0x05, (u64)OFS | ((u64)OFS << 16), 0x05, (u64)(OFS + 20 * 16) | ((u64)(OFS + 20 * 16) << 16), 0x05, (u64)(OFS + 40 * 16) | ((u64)(OFS + 40 * 16) << 16));
    verdict("nothing drawn");

    /* U runs 1-64 over pixels 0-63 of a 64-wide buffer: texel 64 is the next page, where the frame is */
    fill(0, 1, 64, 64);
    frame(0x20, 1, 63, 31);
    AD(0x14, 0, 0x08, 0, 0x06, tex0 + (1ull << 26),                  /* TW 128, TBW 64 */
       0x00, 6 | 0x10 | 0x100,
       0x03, 16, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(65 * 16) | ((u64)(32 * 16) << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16));
    verdict("edgeread");

    /* the same as a triangle strip: its second triangle reads texel 64 too */
    fill(0, 1, 64, 64);
    frame(0x20, 1, 63, 31);
    AD(0x14, 0, 0x08, 0, 0x06, tex0 + (1ull << 26), 0x00, 4 | 0x10 | 0x100,
       0x03, 16, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(65 * 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)OFS << 16),
       0x03, 16 | ((u64)(32 * 16) << 16), 0x05, (u64)OFS | ((u64)(OFS + 32 * 16) << 16),
       0x03, (u64)(65 * 16) | ((u64)(32 * 16) << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16));
    verdict("triedge");

    /* Thrill Drive 3's full-screen effects: a strip reading the 640x480 buffer at page 150 (declared 1024 x 1024) into
       the one at 0, then the other way round; bilinear, STQ. Each is one batch */
    fill(0x12c0, 10, 64, 480); fill(0, 10, 64, 480);
    for (u32 back = 0; back < 2; back++) {
        gsvk_sync();
        if (gsvk_stats) gsvk_stats(&d0, &u0, &b0, &l0);
        frame(back ? 0x12c0 : 0, 10, 639, 479);
        AD(0x06, (back ? 0 : 0x12c0) | (10ull << 14) | (10ull << 26) | (10ull << 30) | (1ull << 34), 0x14, 0x60, 0x08, 5, 0x00, 4 | 0x10);
        for (u32 i = 0; i < 4; i++)
            AD(0x01, 0x80808080ull | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(i & 1 ? 0.625f : 0.0f) | ((u64)fbits(i & 2 ? 0.46875f : 0.0f) << 32),
               0x05, (u64)(OFS + (i & 1 ? 640 * 16 : 0)) | ((u64)(OFS + (i & 2 ? 480 * 16 : 0)) << 16));
        verdict(back ? "triback" : "tricopy");
        if (gsvk_stats) gsvk_stats(&d1, &u1, &b1, &l1);
        if (d1 - d0 != 2 || b1 - b0 != 1 || u1 != u0) {
            fails++; printf("gsvk_test: %s FAIL (%d draws in %d batches, %d by the CPU; want 2, 1, 0)\n", back ? "triback" : "tricopy", (int)(d1 - d0), (int)(b1 - b0), (int)(u1 - u0));
        }
    }

    /* PSMT8H is laid out as 32-bit pixels: rows 32-63 of a 64-wide one are the next page, where the frame is.
       U and V are swapped end for end, so late pixels read what early ones wrote */
    fill(0, 1, 64, 64); fill(0x3000, 1, 16, 16);          /* the second: its 256 colours */
    frame(0x20, 1, 63, 31);
    AD(0x14, 0, 0x08, 0, 0x06, (1ull << 14) | ((u64)PSMT8H << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35) | (0x3000ull << 37) | (1ull << 61),
       0x00, 6 | 0x10 | 0x100,
       0x03, (u64)(63 * 16 + 8) | ((u64)(63 * 16 + 8) << 16), 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(31 * 16 + 8) << 16, 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16));
    verdict("t8hread");

    for (int k = 0; k < 3; k++) {
        static const char *const nm[3] = { "wave back", "wave ahead", "wave upright" };
        const u64 w0 = &g_gsvk_waves ? g_gsvk_waves : 0;
        fill(0x12c0, 10, 64, 480);
        frame(0x12c0, 10, 639, 479);
        self_tri(0x12c0, 10, 640, 480, k ? -1.0f : 0.0f, k == 1 ? -1.0f : k ? 1.0f : 0.0f, 10, 5, 1, 1, 4);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        verdict(nm[k]);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("gsvk_test: %s took %.1f ms on the GPU, compared\n", nm[k], (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6);
        const int got = &g_gsvk_waves ? (int)(g_gsvk_waves - w0) : -1, want = k < 2 ? 2 : 0;
        if (got != want) { fails++; printf("gsvk_test: %s FAIL (%d triangles in waves, want %d)\n", nm[k], got, want); }
    }
    {
        const u64 w0 = &g_gsvk_waves ? g_gsvk_waves : 0;
        int bad = 0;
        for (int k = 0; k < 96; k++) {
            fill(0, 1, 64, 96);
            frame(0, 1, 63, 95);
            const float dx = (float)((int)(rnd() % 65) - 32) / 16.0f, dy = (float)((int)(rnd() % 65) - 32) / 16.0f;
            const u32 clamp = PICK(0, 5, 5, 10 | (3u << 4) | (50u << 14)) , lin = rnd() & 1, abe = rnd() & 1, n = 3 + (rnd() & 1);
            self_tri(PICK(0, 0, 0x20), 1, 20 + (int)(rnd() % 44), 20 + (int)(rnd() % 44), k % 3 ? dx : (float)(int)dx, k % 3 ? dy : (float)(int)dy, 6, clamp, (int)lin, abe, (int)n);
            const int b4 = differ_lines;
            gsvk_sync();
            if (differ_lines != b4) { bad++; printf("gsvk_test: wave random %d differs: dx %g dy %g clamp %#x linear %u\n", k, dx, dy, clamp, lin); }
        }
        const int got = &g_gsvk_waves ? (int)(g_gsvk_waves - w0) : -1;
        fails += bad != 0 || got < 10;
        printf("gsvk_test: wave random %s (%d differ, %d triangles in waves)\n", bad || got < 10 ? "FAIL" : "ok", bad, got);
    }

    /* draw A reads a texture lying on frame rows 32-63 and writes rows 0-31; draw B (same FRAME,
       no texture) writes rows 32-63. They batch only if the batch keeps A's reads: in one dispatch
       A's pixels could read B's output (PS2_GSVK_REVERSE=1 makes them) */
    frame(0x2000, 1, 63, 63);
    fill(0x2000, 1, 64, 64);
    u64 texb = 0x2020 | (1ull << 14) | ((u64)PSMCT32 << 20) | (6ull << 26) | (5ull << 30) | (1ull << 34) | (1ull << 35);
    AD(0x06, texb, 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100,
       0x03, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(64 * 16) | ((u64)(32 * 16) << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16),
       0x00, 6,
       0x01, 0x80ff00ffull, 0x05, (u64)OFS | ((u64)(OFS + 32 * 16) << 16),
       0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
    verdict("batchread");

    const char *se = getenv("GSVK_SEED"), *ne = getenv("GSVK_N");
    fails += run_random(se ? (u32)strtoul(se, NULL, 0) : 1u, ne ? (u32)strtoul(ne, NULL, 0) : 1000u);
    printf("gsvk_test: 31 cases, %d failed\n", fails);
    return fails != 0;
}
