/* Checks for the software GS (runtime/gs.c, gs_mem.c, gs_raster.c, gif.c): swizzle round trips for
   every PSM over a whole page, host -> local -> host transfers (sizes that don't fill qwords,
   packets and readbacks split across calls), a flat sprite, a Gouraud triangle with its edge rule,
   PSMT8 + CT32 CLUT and PSMT4 + CT16 CLUT (CSA) texturing, XGKICK wrapping, SIGNAL/FINISH, the
   display picture and VSINT. Our own code. Build and run:
     clang-20 -O1 -g -Wall -Wextra -I runtime tests/gs_test.c runtime/gs.c runtime/gs_mem.c \
       runtime/gs_raster.c runtime/gif.c -lm -o work/gs_test && work/gs_test */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "video.h"
#include "movie.h"
#include "gs.h"
#include "gif.h"

/* ---- stubs for what the GS calls in the rest of the runtime ---- */
int g_log_level;
void log_line(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); }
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
/* the Vulkan GS (gs_vk.c) isn't linked here: the software GS only */
int g_gsvk;
void gsvk_init(void) {}
void gsvk_sync(void) {}
void gsvk_vblank(int n, u32 r[2][2]) { (void)n; (void)r; }
u64 g_gsvk_cpu_why[6]; double g_gsvk_display;
void gsvk_upload(void) {}
int gsvk_check_each(void) { return 0; }
const u8 *gsvk_gpu_mem(void) { return 0; }
void gsvk_draw(const u32 *a, const u32 *b, u32 *c, u32 d, u32 e, u32 f, u32 g) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; }
void gsvk_write_rect(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; }
void gsvk_write(const void *a, u32 b, u32 c) { (void)a; (void)b; (void)c; }
void gsvk_copy(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h, u32 i, u32 j, u32 k, u32 l, u32 m) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; (void)m; }
void gsvk_clut(u32 a, u32 b, u32 c, u32 d, int e, u32 f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; }
void gsvk_draw_rows(const u32 *a, const u32 *b, const u32 *c, int d) { (void)a; (void)b; (void)c; (void)d; }
void gsvk_draw_waves(const u32 *a, const u32 *b, int c, u32 d, u32 e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); exit(1); }

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); putchar('\n'); } } while (0)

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

static u32 download(u32 bp, u32 bw, u32 psm, u32 x, u32 y, u32 w, u32 h, u8 *out, u32 qwc) {
    AD(0x50, (u64)bp | ((u64)bw << 16) | ((u64)psm << 24), 0x51, (u64)x | ((u64)y << 16),
       0x52, (u64)w | ((u64)h << 32), 0x53, 1);
    u32 got = gif_read_local(out, 1);                    /* one qword, then the rest, as VIF1 FIFO reads would */
    return got + gif_read_local(out + 16, qwc - 1);
}

/* ---- 1: swizzle ---- */
static void test_swizzle(void) {
    static const struct { u32 psm, pw, ph, bits, full; const char *name; } f[] = {
        { PSMCT32, 64, 32, 32, 1, "CT32" }, { PSMCT24, 64, 32, 24, 0, "CT24" }, { PSMCT16, 64, 64, 16, 1, "CT16" },
        { PSMCT16S, 64, 64, 16, 1, "CT16S" }, { PSMT8, 128, 64, 8, 1, "T8" }, { PSMT4, 128, 128, 4, 1, "T4" },
        { PSMT8H, 64, 32, 8, 0, "T8H" }, { PSMT4HL, 64, 32, 4, 0, "T4HL" }, { PSMT4HH, 64, 32, 4, 0, "T4HH" },
        { PSMZ32, 64, 32, 32, 1, "Z32" }, { PSMZ24, 64, 32, 24, 0, "Z24" }, { PSMZ16, 64, 64, 16, 1, "Z16" },
        { PSMZ16S, 64, 64, 16, 1, "Z16S" },
    };
    const u32 bp = 64;                                   /* page 2 */
    for (size_t k = 0; k < sizeof f / sizeof f[0]; k++) {
        memset(g_gs_mem, 0, GS_MEM_SIZE);
        u32 mask = f[k].bits == 32 ? 0xffffffffu : (1u << f[k].bits) - 1, bw = f[k].pw / 64, bad = 0;
        for (u32 y = 0; y < f[k].ph; y++)
            for (u32 x = 0; x < f[k].pw; x++) gs_write_pixel(f[k].psm, bp, bw, x, y, (x * 2654435761u + y * 40503u + 7) & mask);
        for (u32 y = 0; y < f[k].ph; y++)
            for (u32 x = 0; x < f[k].pw; x++) bad += gs_read_pixel(f[k].psm, bp, bw, x, y) != ((x * 2654435761u + y * 40503u + 7) & mask);
        CHECK(!bad, "%s: %u of %u pixels did not read back", f[k].name, bad, f[k].pw * f[k].ph);
        /* only the page was touched; full-width formats cover all 8192 bytes of it exactly once */
        u32 outside = 0, untouched = 0;
        for (u32 i = 0; i < GS_MEM_SIZE; i++) if ((i < bp * 256 || i >= bp * 256 + 8192) && g_gs_mem[i]) outside++;
        memset(g_gs_mem + bp * 256, 0, 8192);
        for (u32 y = 0; y < f[k].ph; y++)
            for (u32 x = 0; x < f[k].pw; x++) gs_write_pixel(f[k].psm, bp, bw, x, y, mask);
        for (u32 i = 0; i < 8192; i++) if (g_gs_mem[bp * 256 + i] != 0xff) untouched++;
        CHECK(!outside, "%s: %u bytes outside the page written", f[k].name, outside);
        if (f[k].full) CHECK(!untouched, "%s: %u bytes of the page not covered", f[k].name, untouched);
        else {                                           /* 24-bit: the top byte of each word; T8H: the other three; T4H*: every byte short of 0xff */
            u32 want = f[k].bits == 24 ? 2048u : f[k].psm == PSMT8H ? 6144u : 8192u;
            CHECK(untouched == want, "%s: %u bytes untouched (expected %u)", f[k].name, untouched, want);
        }
    }
    /* positions from the GS manual's PSMCT32 layout: column order 0 1 4 5 8 9 12 13 / 2 3 6 7...,
       blocks 0 1 4 5 16 17 20 21 across the first row of the page */
    memset(g_gs_mem, 0, GS_MEM_SIZE);
    gs_write_pixel(PSMCT32, 0, 1, 1, 0, 0x11111111); CHECK(g_gs_mem[4] == 0x11, "CT32 (1,0) at byte 4");
    gs_write_pixel(PSMCT32, 0, 1, 0, 1, 0x22222222); CHECK(g_gs_mem[8] == 0x22, "CT32 (0,1) at byte 8");
    gs_write_pixel(PSMCT32, 0, 1, 8, 0, 0x33333333); CHECK(g_gs_mem[256] == 0x33, "CT32 (8,0) in block 1");
    gs_write_pixel(PSMCT32, 0, 1, 16, 0, 0x44444444); CHECK(g_gs_mem[1024] == 0x44, "CT32 (16,0) in block 4");
    gs_write_pixel(PSMCT32, 0, 1, 0, 2, 0x55555555); CHECK(g_gs_mem[64] == 0x55, "CT32 (0,2) in column 1");
    /* shared words: T8H/T4HL/T4HH are the top byte/nibbles of CT32, CT24 keeps the top byte */
    gs_write_pixel(PSMCT32, 0, 1, 5, 5, 0x12345678);
    CHECK(gs_read_pixel(PSMT8H, 0, 1, 5, 5) == 0x12, "T8H");
    CHECK(gs_read_pixel(PSMT4HL, 0, 1, 5, 5) == 0x2, "T4HL");
    CHECK(gs_read_pixel(PSMT4HH, 0, 1, 5, 5) == 0x1, "T4HH");
    gs_write_pixel(PSMCT24, 0, 1, 5, 5, 0xabcdef);
    CHECK(gs_read_pixel(PSMCT32, 0, 1, 5, 5) == 0x12abcdef, "CT24 write keeps the top byte: %08x", gs_read_pixel(PSMCT32, 0, 1, 5, 5));
    /* a wider buffer: bw 2 puts (64,0) in the next page */
    memset(g_gs_mem, 0, GS_MEM_SIZE);
    gs_write_pixel(PSMCT32, 0, 2, 64, 0, 0x66666666); CHECK(g_gs_mem[8192] == 0x66, "CT32 bw 2: (64,0) in page 1");
    gs_write_pixel(PSMCT32, 0, 2, 0, 32, 0x77777777); CHECK(g_gs_mem[16384] == 0x77, "CT32 bw 2: (0,32) in page 2");
}

/* ---- 2: transfers ---- */
static void test_transfers(void) {
    static const struct { u32 psm, w, h; const char *name; } t[] = {
        { PSMCT32, 13, 7, "CT32" }, { PSMCT24, 13, 7, "CT24" }, { PSMCT16, 13, 7, "CT16" }, { PSMCT16S, 9, 5, "CT16S" },
        { PSMT8, 13, 7, "T8" }, { PSMT4, 14, 7, "T4" }, { PSMT8H, 6, 3, "T8H" }, { PSMZ32, 5, 5, "Z32" },
    };
    for (size_t k = 0; k < sizeof t / sizeof t[0]; k++) {
        memset(g_gs_mem, 0, GS_MEM_SIZE);
        u32 bits = gs_bits_per_pixel(t[k].psm), bytes = t[k].w * t[k].h * bits / 8, qwc = (bytes + 15) / 16;
        u8 in[4096], out[4096 + 16];
        for (u32 i = 0; i < bytes; i++) in[i] = (u8)rnd();
        upload(0x100, 2, t[k].psm, 3, 5, t[k].w, t[k].h, in, bytes);
        /* pixel (i, j) of the rectangle is pixel number j*w+i of the stream */
        u32 bad = 0;
        for (u32 j = 0; j < t[k].h; j++)
            for (u32 i = 0; i < t[k].w; i++) {
                u32 n = j * t[k].w + i, v = 0;
                if (bits == 4) v = (in[n / 2] >> ((n & 1) * 4)) & 15u;
                else memcpy(&v, in + n * (bits / 8), bits / 8);
                bad += gs_read_pixel(t[k].psm, 0x100, 2, 3 + i, 5 + j) != v;
            }
        CHECK(!bad, "%s upload: %u pixels wrong", t[k].name, bad);
        memset(out, 0xcc, sizeof out);
        u32 got = download(0x100, 2, t[k].psm, 3, 5, t[k].w, t[k].h, out, qwc + 1);
        CHECK(got == qwc, "%s readback: %u qwords, expected %u", t[k].name, got, qwc);
        CHECK(!memcmp(in, out, bytes), "%s readback differs", t[k].name);
        u32 tail = 0;
        for (u32 i = bytes; i < (qwc + 1) * 16; i++) tail += out[i] != 0;
        CHECK(!tail, "%s readback: %u nonzero bytes past the data", t[k].name, tail);
    }
    /* local -> local, overlapping, right to left (DIR 1): a sequential copy shifted right by 1 */
    memset(g_gs_mem, 0, GS_MEM_SIZE);
    for (u32 x = 0; x < 8; x++) gs_write_pixel(PSMCT32, 0, 1, x, 0, x + 1);
    AD(0x50, 0 | (1ull << 16) | (0ull << 24) | (0ull << 32) | (1ull << 48), 0x51, 0 | (1ull << 32) | (1ull << 59),
       0x52, 7 | (1ull << 32), 0x53, 2);
    u32 okc = gs_read_pixel(PSMCT32, 0, 1, 0, 0) == 1;
    for (u32 x = 1; x < 8; x++) okc &= gs_read_pixel(PSMCT32, 0, 1, x, 0) == x;
    CHECK(okc, "local copy with DIR 1 is a right-to-left sequential copy");
}

/* ---- drawing setup: 640x448 CT32 frame at 0, context 1, offset 2048,2048 ---- */
#define OFS 0x8000u
static void frame_setup(void) {
    memset(g_gs_mem, 0, GS_MEM_SIZE);
    AD(0x4c, 0 | (10ull << 16) | ((u64)PSMCT32 << 24),     /* FRAME_1 */
       0x4e, 0x100 | (1ull << 32),                          /* ZBUF_1: Z32 at block 0x2000, ZMSK */
       0x40, 0 | (639ull << 16) | (0ull << 32) | (447ull << 48),
       0x18, OFS | ((u64)OFS << 32),
       0x47, 1ull << 16 | 1ull << 17,                       /* TEST_1: ZTE, ZTST ALWAYS */
       0x42, 0, 0x1a, 1, 0x46, 1);
}
static u32 px(u32 x, u32 y) { return gs_read_pixel(PSMCT32, 0, 10, x, y); }

/* ---- 3: flat sprite through a PACKED packet split over PATH2 calls ---- */
static void test_sprite(void) {
    frame_setup();
    u32 col = 0x80402010u;
    u32 q[4 * 4] = {
        0, 0, 0, 0,
        col & 0xff, (col >> 8) & 0xff, (col >> 16) & 0xff, col >> 24,      /* RGBAQ */
        OFS + 10 * 16, OFS + 20 * 16, 0, 0,                                 /* XYZ2 */
        OFS + 30 * 16, OFS + 40 * 16, 0, 0,                                 /* XYZ2: kick */
    };
    u64 t = tag(1, 1, 1, 6, 0, 3);
    memcpy(q, &t, 8);
    u64 regs = 0x1 | 0x5 << 4 | 0x5 << 8;
    memcpy(&q[2], &regs, 8);
    gif_path2((const u8 *)q, 2);
    gif_path2((const u8 *)&q[8], 2);
    u32 in = 0, out = 0;
    for (u32 y = 0; y < 60; y++)
        for (u32 x = 0; x < 60; x++) {
            int inside = x >= 10 && x < 30 && y >= 20 && y < 40;
            if (inside) in += px(x, y) == col; else out += px(x, y) == 0;
        }
    CHECK(in == 400 && out == 3600 - 400, "flat sprite: %u of 400 inside, %u of 3200 outside right", in, out);
}

/* ---- 4: Gouraud triangle ---- */
static void tri(u32 prim, const u32 *xy, const u32 *rgb) {
    AD(0x00, prim,
       0x01, rgb[0] | 0x80000000ull, 0x05, (OFS + xy[0] * 16) | ((u64)(OFS + xy[1] * 16) << 16),
       0x01, rgb[1] | 0x80000000ull, 0x05, (OFS + xy[2] * 16) | ((u64)(OFS + xy[3] * 16) << 16),
       0x01, rgb[2] | 0x80000000ull, 0x05, (OFS + xy[4] * 16) | ((u64)(OFS + xy[5] * 16) << 16));
}
static void test_triangle(void) {
    frame_setup();
    const u32 xy[6] = { 0, 0, 16, 0, 0, 16 }, rgb[3] = { 0x0000ff, 0x00ff00, 0xff0000 };
    tri(3 | 8, xy, rgb);
    u32 n = 0, wrong = 0;
    for (u32 y = 0; y < 32; y++)
        for (u32 x = 0; x < 32; x++) {
            int covered = px(x, y) != 0;
            n += covered;
            wrong += covered != (x + y < 16);           /* left and top edges in, the hypotenuse out */
        }
    CHECK(n == 136 && !wrong, "triangle covers %u pixels (expected 136), %u misplaced", n, wrong);
    CHECK(px(0, 0) == 0x800000ffu, "v0 colour exact: %08x", px(0, 0));
    CHECK(px(8, 0) == 0x80007f7fu, "edge midpoint: %08x", px(8, 0));
    CHECK(px(4, 4) == 0x803f3f7fu, "interior (4,4): %08x", px(4, 4));
    frame_setup();
    tri(3, xy, rgb);                                     /* flat: the last vertex's colour */
    CHECK(px(1, 1) == 0x80ff0000u && px(10, 2) == 0x80ff0000u, "flat triangle: %08x", px(1, 1));
    /* a strip of two triangles shares its edge without gaps or overlap: a 16x16 square, additive blend */
    frame_setup();
    AD(0x42, 0 | (2 << 2) | (2 << 4) | (1 << 6) | (0x80ull << 32));   /* Cs*FIX + Cd: (Cs-0)*128>>7 + Cd */
    AD(0x00, 4 | 0x40,
       0x01, 0x80000010ull, 0x05, (u64)(OFS + 0) | ((u64)(OFS + 0) << 16),
       0x05, (u64)(OFS + 256) | ((u64)(OFS + 0) << 16),
       0x05, (u64)(OFS + 0) | ((u64)(OFS + 256) << 16),
       0x05, (u64)(OFS + 256) | ((u64)(OFS + 256) << 16));
    u32 ones = 0, other = 0;
    for (u32 y = 0; y < 20; y++)
        for (u32 x = 0; x < 20; x++) {
            u32 r = px(x, y) & 0xff;
            if (x < 16 && y < 16) ones += r == 0x10; else other += r != 0;
        }
    CHECK(ones == 256 && !other, "strip square: %u of 256 drawn once, %u stray", ones, other);
}

/* ---- 5: indexed textures ---- */
static u32 swap34(u32 i) { return (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1); }
static u32 clut_col(u32 i) { return i | ((255 - i) << 8) | (((i * 7) & 255) << 16) | (0x80u << 24); }
static void test_texture(void) {
    frame_setup();
    /* CT32 CLUT, CSM1 16x16 at block 0x3000: pixel (j&15, j>>4) holds entry swap34(j) */
    static u32 clut[256];
    for (u32 j = 0; j < 256; j++) clut[j] = clut_col(swap34(j));
    upload(0x3000, 1, PSMCT32, 0, 0, 16, 16, (const u8 *)clut, sizeof clut);
    /* 16x16 PSMT8 texture at block 0x2800, index (x*3 + y*37) & 255 */
    static u8 tex[256];
    for (u32 y = 0; y < 16; y++) for (u32 x = 0; x < 16; x++) tex[y * 16 + x] = (u8)((x * 3 + y * 37) & 255);
    upload(0x2800, 2, PSMT8, 0, 0, 16, 16, tex, sizeof tex);
    u64 tex0 = 0x2800 | (2ull << 14) | ((u64)PSMT8 << 20) | (4ull << 26) | (4ull << 30) | (1ull << 34) | (1ull << 35)
             | (0x3000ull << 37) | (0ull << 51) | (1ull << 61);
    AD(0x06, tex0, 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100,
       0x03, 0, 0x05, (u64)(OFS + 100 * 16) | ((u64)(OFS + 100 * 16) << 16),
       0x03, (16 * 16) | ((u64)(16 * 16) << 16), 0x05, (u64)(OFS + 116 * 16) | ((u64)(OFS + 116 * 16) << 16));
    u32 bad = 0;
    for (u32 y = 0; y < 16; y++)
        for (u32 x = 0; x < 16; x++) bad += px(100 + x, 100 + y) != clut_col((x * 3 + y * 37) & 255);
    CHECK(!bad, "T8 + CT32 CLUT: %u of 256 texels wrong (first %08x want %08x)", bad, px(100, 100), clut_col(0));
    CHECK(px(99, 100) == 0 && px(116, 100) == 0 && px(100, 116) == 0, "T8 sprite edges");

    /* PSMT4 with a CT16 CLUT at CSA 2 (entries 32-47), TEXA: TA0 0x40, TA1 0xc0 */
    frame_setup();
    u16 c16[16];
    for (u32 i = 0; i < 16; i++) c16[i] = (u16)((i << 10) | ((15 - i) << 5) | (i * 2) | (i & 1 ? 0x8000 : 0));
    upload(0x3100, 1, PSMCT16, 0, 0, 8, 2, (const u8 *)c16, sizeof c16);
    static u8 t4[32];                                    /* 8x8 nibbles, index (x + y) & 15 */
    for (u32 n = 0; n < 64; n++) t4[n / 2] |= (u8)((((n & 7) + (n >> 3)) & 15) << ((n & 1) * 4));
    upload(0x2a00, 2, PSMT4, 0, 0, 8, 8, t4, sizeof t4);
    tex0 = 0x2a00 | (2ull << 14) | ((u64)PSMT4 << 20) | (3ull << 26) | (3ull << 30) | (1ull << 34) | (1ull << 35)
         | (0x3100ull << 37) | ((u64)PSMCT16 << 51) | (2ull << 56) | (1ull << 61);
    AD(0x3b, 0x40 | (0xc0ull << 32), 0x06, tex0,
       0x00, 6 | 0x10 | 0x100,
       0x03, 0, 0x05, (u64)(OFS + 0) | ((u64)OFS << 16),
       0x03, (8 * 16) | ((u64)(8 * 16) << 16), 0x05, (u64)(OFS + 8 * 16) | ((u64)(OFS + 8 * 16) << 16));
    bad = 0;
    for (u32 y = 0; y < 8; y++)
        for (u32 x = 0; x < 8; x++) {
            u32 c = c16[(x + y) & 15];
            u32 want = ((c & 0x1f) << 3) | (((c >> 5) & 0x1f) << 11) | (((c >> 10) & 0x1f) << 19) | ((c & 0x8000 ? 0xc0u : 0x40u) << 24);
            bad += px(x, y) != want;
        }
    CHECK(!bad, "T4 + CT16 CLUT at CSA 2: %u of 64 texels wrong (%08x)", bad, px(0, 0));
}

/* ---- 6: XGKICK wrapping, SIGNAL/FINISH, display ---- */
static void test_events_display(void) {
    static u8 vu1[16384];
    u64 q[6] = { tag(2, 1, 0, 0, 0, 1), 0xe, 0x123456, 0x3d, 0, 0x61 };   /* FOGCOL, FINISH */
    memcpy(vu1 + 1023 * 16, q, 16);
    memcpy(vu1, q + 2, 32);
    imr = 0xff00 & ~0x200u;                              /* FINISH unmasked */
    gs_priv_write(0x12001000, 0x1f);
    irqs = 0;
    gif_path1(vu1, 1023);
    CHECK((g_gs.fogcol & 0xffffff) == 0x123456, "XGKICK wraps at 1024 qwords");
    CHECK((gs_priv_read(0x12001000) & 2) && irqs == 1, "FINISH sets CSR and interrupts");
    gif_path1(vu1, 1023);                                /* a second FINISH while the bit is set waits */
    CHECK(irqs == 1, "second FINISH waits for the clear");
    gs_priv_write(0x12001000, 2);
    CHECK((gs_priv_read(0x12001000) & 2) && irqs == 2, "the waiting FINISH comes when the bit is cleared");
    gs_priv_write(0x12001000, 2);
    CHECK(!(gs_priv_read(0x12001000) & 2), "CSR FINISH clears");
    AD(0x60, 0xabcd | (0xffffull << 32));
    CHECK((gs_priv_read(0x12001000) & 1) && (gs_priv_read(0x12001080) & 0xffff) == 0xabcd && irqs == 2, "SIGNAL (masked: no interrupt)");
    CHECK((gs_priv_read(0x12001000) >> 16 & 0xffff) == 0x551b, "CSR ID/REV");

    frame_setup();
    for (u32 y = 0; y < 224; y++) for (u32 x = 0; x < 640; x++) gs_write_pixel(PSMCT32, 0, 10, x, y, x * 3 + y * 1000);
    gs_priv_write(0x12000000, 0xff01 | (1 << 5));        /* PMODE: EN1, MMOD, ALP 0xFF */
    gs_priv_write(0x12000020, 3);                        /* SMODE2: interlaced frame mode */
    gs_priv_write(0x12000070, 0 | (10 << 9) | (0 << 15));
    gs_priv_write(0x12000080, 636 | (50ull << 12) | (3ull << 23) | (2559ull << 32) | (447ull << 44));
    const u8 *img; int w, h;
    CHECK(gs_display_image(&img, &w, &h) && w == 640 && h == 448, "display size %dx%d", w, h);
    u32 p; memcpy(&p, img + ((size_t)41 * 640 + 15) * 4, 4);
    CHECK(p == ((15 * 3 + 20 * 1000) | 0xff000000u), "frame mode doubles lines: %08x", p);
    imr = 0xff00 & ~0x800u;
    irqs = 0;
    u64 field = gs_priv_read(0x12001000) & 0x2000;
    gs_vsync();
    CHECK((gs_priv_read(0x12001000) & 8) && irqs == 1, "VSINT set and interrupting");
    CHECK((gs_priv_read(0x12001000) & 0x2000) != field, "FIELD toggles");
    CHECK(presented_w == 640 && presented_h == 448 && presented_px == p, "presented %dx%d", presented_w, presented_h);
}

int main(void) {
    gs_reset();
    test_swizzle();
    test_transfers();
    test_sprite();
    test_triangle();
    test_texture();
    test_events_display();
    printf("gs_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
