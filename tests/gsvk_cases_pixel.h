/* gsvk_test.c's cases for what one primitive does to one pixel (gs_pixel.glsl, gs_math.glsl, gs_raster.c shade and triangle).
   Included by gsvk_test.c, after its helpers. They run with the EE's rounding set, as a game's calls do.
     pixel tests   every AFAIL mode with either DATM and every ZTST, in each pair of frame and Z formats
     pixel words   sprites whose Z lies in their own frame, in formats that share words
     pixel mixed   everything a pixel can have at random, SCANMSK and dithering too
     pixel hash    all of that against what the software GS drew before its tests moved ahead of the texture: the two
                   renderers were changed together, so comparing them alone would miss a mistake made in both
     pixel never   ZTST NEVER writes nothing
     pixel Q       triangles with one Q, which comes out as 1 or 1 - 2^-53: S/Q an ulp off changes a pixel. The first is one
                   that a divide by fma gets wrong
     pixel area    triangles of no area among others in one batch
     pixel self    draws whose texture is their own frame or Z
     pixel waves   triangles over their own frame, in waves, in every pair of formats
     pixel plane   one plane of Z, most often a flat one, again and again, each time from another corner
     pixel levels  mip levels chosen by Q, some of it near 0 or changing sign */
#define PIXEL_HASH 0xcf93e37du

#define UNITF(x) ((float)((x) & 0xffff) / 65536.0f)
static u32 pixel_hash;
static void hash_mem(u32 block, u32 bytes) {
    for (u32 i = 0; i < bytes; i++) pixel_hash = (pixel_hash ^ g_gs_mem[block * 256u + i]) * 16777619u;
}
static u32 z_top(u32 zpsm) { return (zpsm & 15) == 1 ? 0xffffffu : (zpsm & 15) == 0 ? 0xffffffffu : 0xffffu; }
/* n random numbers, in an order that no compiler can change: the hash depends on it */
static void rolls(u32 *r, u32 n) { for (u32 i = 0; i < n; i++) r[i] = rnd(); }
/* a triangle or sprite in the 64 x 64 frame at block 0 with the CT32 texture at 0x1000, test: the TEST register, the rest at random */
#define PIXEL_TEX 0x1000u
static void pixel_draw_tex(u32 fpsm, u32 zpsm, u32 zbp, u32 test, int sprite, u32 tex) {
    u32 r[32];
    rolls(r, 32);
    AD(0x4c, (1ull << 16) | ((u64)fpsm << 24) | (r[0] % 4 ? 0 : (u64)r[1] << 32), 0x4e, (zbp / 32) | ((u64)(zpsm & 15) << 24) | ((u64)(r[2] % 4 == 0) << 32),
       0x40, (r[3] % 8) | ((63ull - r[4] % 8) << 16) | ((u64)(r[5] % 8) << 32) | ((63ull - r[6] % 8) << 48), 0x18, OFS | ((u64)OFS << 32), 0x47, test,
       0x42, (r[7] % 3) | ((r[8] % 3) << 2) | ((r[9] % 3) << 4) | ((r[10] % 3) << 6) | ((u64)(r[11] % 256) << 32),
       0x46, r[12] & 1, 0x49, r[13] % 4 == 0, 0x4a, r[14] % 4 == 0, 0x3d, r[15] & 0xffffff, 0x45, r[16] & 1, 0x44, r[17] | (u64)r[18] << 32, 0x3b, 0x8000008040ull,
       0x06, (u64)tex | (1ull << 14) | (6ull << 26) | (6ull << 30) | ((u64)(r[19] & 1) << 34) | ((u64)(r[20] % 4) << 35), 0x14, r[21] & 1 ? 0x60 : 0, 0x08, r[22] & 1 ? 5 : 0,
       0x1a, 1, 0x00, (sprite ? 6 : 3) | (r[23] & 1) << 3 | (r[24] % 8 != 0) << 4 | (r[25] & 1) << 5 | (r[26] & 1) << 6 | (r[27] & 1) << 8);
    for (u32 i = 0, n = sprite ? 2 : 3; i < n; i++) {
        const u32 far = i == 1 ? 40 * 16 : 0, low = i == n - 1 ? 40 * 16 : 0;
        rolls(r, 10);
        AD(0x01, r[0] | ((u64)fbits(0.5f + 1.5f * UNITF(r[1])) << 32), 0x02, (u64)fbits(3.0f * UNITF(r[2]) - 0.5f) | ((u64)fbits(3.0f * UNITF(r[3]) - 0.5f) << 32),
           0x03, (r[4] % 1024) | ((r[5] % 1024) << 16), 0x0a, (u64)(r[6] & 255) << 56,
           0x05, (u64)(OFS + far + r[7] % 384) | ((u64)(OFS + low + r[8] % 384) << 16) | ((u64)(r[9] & (z_top(zpsm) * 2ull + 1)) << 32));
    }
}
static void pixel_draw(u32 fpsm, u32 zpsm, u32 zbp, u32 test, int sprite) { pixel_draw_tex(fpsm, zpsm, zbp, test, sprite, PIXEL_TEX); }
static int pixel_sync(const char *name, u32 a, u32 b) {
    const int before = differ_lines;
    gsvk_sync();
    hash_mem(0, 16384); hash_mem(0x2000, 16384);
    if (differ_lines == before) return 0;
    printf("gsvk_test: %s: %#x %#x differs\n", name, a, b);
    return 1;
}
static void pixel_verdict(const char *name, int bad) { cases++; fails += bad != 0; printf("gsvk_test: %s %s (%d differ)\n", name, bad ? "FAIL" : "ok", bad); }

/* a triangle over the texture at 0x1000, STQ with Q 1; x, y in 1/16 pixels */
static void q_tri(const int x[3], const int y[3], const float s[3], float t) {
    AD(0x00, 3 | 0x10);
    for (int i = 0; i < 3; i++)
        AD(0x01, 0x80808080ull | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(s[i]) | ((u64)fbits(t) << 32), 0x05, (u64)(OFS + (u32)x[i]) | ((u64)(OFS + (u32)y[i]) << 16));
}

/* a triangle or a strip of two over its own 64 x 64 frame at 0, reading it 0 to 2 pixels to one side: waves draw it */
static void pixel_wave(u32 fpsm, u32 zpsm, int back) {
    u32 r[20];
    rolls(r, 20);
    const int dx = back * (int)(r[0] % 40), dy = back * (int)(r[1] % 40), w = 20 + (int)(r[2] % 44), h = 20 + (int)(r[3] % 44), n = 3 + (int)(r[4] & 1);
    AD(0x4c, (1ull << 16) | ((u64)fpsm << 24) | (r[5] % 4 ? 0 : (u64)r[6] << 32), 0x4e, (0x2000 / 32) | ((u64)(zpsm & 15) << 24) | ((u64)(r[7] % 4 == 0) << 32),
       0x40, (63ull << 16) | (63ull << 48), 0x18, OFS | ((u64)OFS << 32), 0x22, r[8] % 4,
       0x47, (r[9] & 0xffff) | (1 << 16) | ((1 + r[10] % 3) << 17), 0x42, (r[11] % 3) | ((r[12] % 3) << 2) | ((r[13] % 3) << 4) | ((r[14] % 3) << 6) | (0x60ull << 32),
       0x06, (1ull << 14) | ((u64)fpsm << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | ((u64)(r[15] % 4) << 35), 0x14, r[16] & 1 ? 0x60 : 0, 0x08, 5,
       0x1a, 1, 0x00, 4 | 1 << 4 | (r[17] & 1) << 3 | (r[18] & 1) << 6);
    for (int i = 0; i < n; i++) {
        const int x = i & 1 ? w : 0, y = i & 2 ? h : 0;
        rolls(r, 2);
        AD(0x01, r[0] | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits((float)x / 64.0f) | ((u64)fbits((float)y / 64.0f) << 32),
           0x05, (u64)(u32)((int)OFS + x * 16 + dx) | ((u64)(u32)((int)OFS + y * 16 + dy) << 16) | ((u64)(r[1] & (z_top(zpsm) * 2ull + 1)) << 32));
    }
}

static void cases_pixel(void) {
    static const u32 fps[5] = { PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMZ32 }, zps[4] = { PSMZ32, PSMZ24, PSMZ16, PSMZ16S };
    const u32 keep = rng;
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(0xffc0);                 /* toward zero, no subnormals: main.c */
    rng = 77; pixel_hash = 2166136261u;
    u64 d0 = 0, u0 = 0, d1 = 0, u1 = 0, x;
    u32 r[5];
    int bad = 0;
    fill(0x1000, 1, 64, 64);
    gsvk_sync();
    if (gsvk_stats) gsvk_stats(&d0, &u0, &x, &x);
    for (u32 f = 0; f < 4; f++) for (u32 z = 0; z < 4; z++) for (u32 k = 0; k < 32; k += 8) {
        fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);
        for (u32 i = k; i < k + 8; i++) {                   /* i: AFAIL, DATM, ZTST */
            rolls(r, 3);
            pixel_draw(fps[f], zps[z], 0x2000, 1 | ((r[0] % 8) << 1) | ((r[1] % 256) << 4) | ((i & 3) << 12) | (1 << 14) | ((i >> 2 & 1) << 15) | (1 << 16) | ((i >> 3) << 17), (int)(r[2] & 1));
        }
        bad += pixel_sync("pixel tests", fps[f] << 8 | zps[z], k);
    }
    if (gsvk_stats) gsvk_stats(&d1, &u1, &x, &x);
    if (gsvk_stats && (d1 - d0 != 512 || u1 != u0)) { bad++; printf("gsvk_test: pixel tests: the GPU took %d of 512 draws, the CPU %d\n", (int)(d1 - d0), (int)(u1 - u0)); }
    pixel_verdict("pixel tests", bad);

    bad = 0;
    for (u32 k = 0; k < 80; k++) {
        const u32 f = fps[k % 5], z = zps[k / 5 % 4];
        fill(0, 1, 64, 64);
        rolls(r, 2);
        pixel_draw(f, z, 0, (r[0] & 0xffff) | (1 << 16) | ((1 + r[1] % 3) << 17), 1);
        bad += pixel_sync("pixel words", f << 8 | z, k);
    }
    pixel_verdict("pixel words", bad);

    bad = 0;
    for (u32 k = 0; k < 200; k++) {
        const u32 f = fps[rnd() % 5], z = zps[rnd() % 4];
        fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);
        AD(0x22, rnd() % 4);
        for (u32 i = 0; i < 3; i++) { rolls(r, 2); pixel_draw(f, z, 0x2000, r[0] & 0x7ffff, (int)(r[1] & 1)); }
        bad += pixel_sync("pixel mixed", f << 8 | z, k);
    }
    pixel_verdict("pixel mixed", bad);
    AD(0x22, 0, 0x49, 0, 0x4a, 0, 0x3d, 0, 0x45, 0, 0x44, 0, 0x0a, 0);
    cases++; fails += pixel_hash != PIXEL_HASH;
    printf("gsvk_test: pixel hash %s (%#x)\n", pixel_hash != PIXEL_HASH ? "FAIL" : "ok", pixel_hash);

    pixel_hash = 0; hash_mem(0, 16384); hash_mem(0x2000, 16384);
    const u32 was = pixel_hash;
    for (u32 i = 0; i < 16; i++) pixel_draw(PSMCT32, zps[i % 4], 0x2000, (rnd() & 0x3fff) | (1 << 16), (int)(i >> 2 & 1));
    pixel_hash = 0;
    bad = pixel_sync("pixel never", 0, 0);
    if (pixel_hash != was) { bad++; printf("gsvk_test: pixel never: something was drawn\n"); }
    pixel_verdict("pixel never", bad);

    /* columns of 0 and 1: where S/Q lands on a texel's edge, linear filtering is a tie, which an ulp tips */
    static u32 px[256 * 4];
    for (u32 i = 0; i < 1024; i++) px[i] = (i & 1) * 0x01010101u;
    for (u32 y = 0; y < 64; y += 4) upload(0x1000, 4, PSMCT32, 0, y, 256, 4, (const u8 *)px, sizeof px);
    frame(0, 4, 255, 63);
    AD(0x45, 0, 0x06, 0x1000ull | (4ull << 14) | (8ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35), 0x14, 0x60, 0x08, 0);
    /* pixel 48, 16: weights 613, 4625 and 613 of 5851, which add up to 1 - 2^-53 */
    q_tri((const int[]){ 768 + 2312, 768 - 613, 768 + 2313 }, (const int[]){ 257, 256, 255 }, (const float[]){ 15 / 256.0f, 0.5f, 241 / 256.0f }, 0.25f);
    verdict("pixel Q");
    bad = 0;
    for (u32 k = 0; k < 40; k++) {
        for (u32 i = 0; i < 10; i++) {
            const float s = (float)(rnd() % 256) / 256.0f;
            q_tri((const int[]){ (int)(rnd() % 1000), (int)(2000 + rnd() % 2000), (int)(rnd() % 4000) }, (const int[]){ (int)(rnd() % 1000), (int)(rnd() % 1000), (int)(rnd() % 1000) },
                  (const float[]){ s, s, s }, (float)(rnd() % 64) / 64.0f);
        }
        const int before = differ_lines;
        gsvk_sync();
        bad += differ_lines != before;
    }
    pixel_verdict("pixel Q random", bad);

    for (u32 i = 0; i < 20; i++) {
        const int a = (int)(rnd() % 1000), b = (int)(rnd() % 500);
        q_tri((const int[]){ a, a + 160, a + 320 }, (const int[]){ b, b + 160, b + 320 }, (const float[]){ 0, 1, 0 }, 0.5f);     /* on one line */
        q_tri((const int[]){ a, a + 700, a }, (const int[]){ b, b, b + 400 }, (const float[]){ 0, 1, 0 }, 0.5f);
        q_tri((const int[]){ a, a, a }, (const int[]){ b, b, b }, (const float[]){ 0, 1, 0 }, 0.5f);
    }
    verdict("pixel area");

    /* the frame or Z as the texture, in any format: what a pixel's tests read must be as the pixels before it left it */
    static const u32 tps[9] = { PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMT8H, PSMT4HH, PSMZ32, PSMZ24, PSMZ16 };
    bad = 0;
    for (u32 k = 0; k < 400; k++) {
        const u32 f = fps[rnd() % 5], z = zps[rnd() % 4], zbp = rnd() % 4 ? 0x2000 : 0, t = PICK(0, 0, 0x2000, 0x10) | (rnd() & 1 ? f : tps[rnd() % 9]) << 20;
        fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);
        AD(0x22, rnd() % 4);
        for (u32 i = 0; i < 3; i++) { rolls(r, 2); pixel_draw_tex(f, z, zbp, r[0] & 0x7ffff, (int)(r[1] & 1), t); }
        bad += pixel_sync("pixel self", f << 8 | z, t);
    }
    pixel_verdict("pixel self", bad);

    bad = 0;
    const u64 w0 = &g_gsvk_waves ? g_gsvk_waves : 0;
    for (u32 k = 0; k < 400; k++) {
        const u32 f = fps[k % 5], z = zps[k / 5 % 4];
        fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);
        pixel_wave(f, z, k & 1 ? 1 : -1);
        bad += pixel_sync("pixel waves", f << 8 | z, k);
    }
    const int waves = &g_gsvk_waves ? (int)(g_gsvk_waves - w0) : -1;
    if (&g_gsvk_waves && waves < 300) { bad++; printf("gsvk_test: pixel waves: only %d triangles in waves\n", waves); }
    pixel_verdict("pixel waves", bad);

    /* one plane of Z drawn over and over with GEQUAL or GREATER, each time from another corner: whether a pixel passes hangs on
       the last bit of its Z. Most are flat: one Z at all corners must come out as just that at every pixel.
       Corners far outside the frame give the weights large areas */
    bad = 0;
    AD(0x22, 0);
    for (u32 k = 0; k < 150; k++) {
        const u32 z = zps[k % 4], big = k & 1;
        int x[3], y[3];
        u32 zv[3];
        fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);
        AD(0x4c, 1ull << 16, 0x4e, (0x2000 / 32) | ((u64)(z & 15) << 24), 0x40, (63ull << 16) | (63ull << 48), 0x18, OFS | ((u64)OFS << 32),
           0x42, 0x44, 0x49, 0, 0x4a, 0, 0x46, 1, 0x47, (1 << 16) | (1 << 17), 0x00, 3 | 1 << 3);
        for (int i = 0; i < 3; i++) {
            rolls(r, 3);
            x[i] = big ? (i == 1 ? 32000 : -32000) + (int)(r[0] % 700) : (i == 1 ? 1000 : 0) + (int)(r[0] % 300);
            y[i] = big ? (i == 2 ? 32000 : -32000) + (int)(r[1] % 700) : (i == 2 ? 1000 : 0) + (int)(r[1] % 300);
            zv[i] = k % 3 && i ? zv[0] : r[2] & z_top(z);
        }
        for (u32 n = 0; n < 7; n++) {
            if (n == 1) AD(0x47, (1 << 16) | ((2 + (k >> 1 & 1)) << 17), 0x00, 3 | 1 << 3 | 1 << 6);
            for (u32 i = 0; i < 3; i++) {
                const u32 j = n < 4 ? (n + i) % 3 : (n + 3 - i) % 3;
                AD(0x01, rnd(), 0x05, (u64)(u32)((int)OFS + x[j]) | ((u64)(u32)((int)OFS + y[j]) << 16) | ((u64)zv[j] << 32));
            }
        }
        bad += pixel_sync("pixel plane", z, k);
    }
    pixel_verdict("pixel plane", bad);

    /* mipmaps by Q: 1 / |Q| and the logarithm's own divide decide the level and the blend */
    bad = 0;
    fill(0x1000, 1, 64, 64); fill(0x1100, 1, 64, 64);
    for (u32 k = 0; k < 200; k++) {
        fill(0, 1, 64, 64);
        frame(0, 1, 63, 63);
        rolls(r, 5);
        AD(0x06, 0x1000ull | (1ull << 14) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35), 0x08, 0, 0x34, 0x5000 | (0x5040ull << 20) | (0x5080ull << 40),
           0x36, 0x50c0 | (0x5100ull << 20) | (0x5140ull << 40),
           0x14, ((r[0] % 7) << 2) | ((r[1] & 1) << 5) | ((2 + r[2] % 4) << 6) | ((r[3] % 4) << 19) | ((u64)((r[4] % 96 - 32) & 0xfff) << 32), 0x00, 3 | 0x10);
        for (u32 i = 0; i < 3; i++) {
            rolls(r, 5);
            const float q = UNITF(r[0]) * (k & 1 ? 1.0f : 1.0f / 65536.0f) + (k & 2 ? 0.0f : 0.01f);
            AD(0x01, 0x80808080ull | ((u64)fbits(k & 4 && r[4] & 1 ? -q : q) << 32), 0x02, (u64)fbits(q * 3.0f * UNITF(r[1])) | ((u64)fbits(q * 3.0f * UNITF(r[2])) << 32),
               0x05, (u64)(OFS + (i == 1 ? 900 : 0) + r[3] % 200) | ((u64)(OFS + (i == 2 ? 900 : 0) + (r[3] >> 8) % 200) << 16));
        }
        bad += pixel_sync("pixel levels", 0, k);
    }
    AD(0x14, 0);
    pixel_verdict("pixel levels", bad);
    rng = keep;
    _mm_setcsr(csr);
}
