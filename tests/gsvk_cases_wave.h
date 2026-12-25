/* gsvk_test.c's cases for triangles that read their own output (gs_wave.comp, gs_vk.c gsvk_draw_waves, gs_raster.c waves_ok).
   Included by gsvk_test.c, after its helpers.
     wave ...    strips over their own buffer (Thrill Drive 3's glow): reading up and left, down and right, up and right
                 (must stay serial)
     wave random 96 small ones at random distances
     wave mixed  400 more with everything a pixel can have at random: colours, Gouraud, fog, Q, UV or STQ, TFX, blending, alpha,
                 destination alpha and Z tests, PABE, FBA, COLCLAMP, FBMSK
     wave formats 900 more over every pair of formats that share a layout (24- and 16-bit frames, 8H, 4HL and 4HH textures
                 through a CLUT, Z formats), textures some page rows away, farther reads, SCANMSK and dithering
     wave wild   300 runs of 14 operations: triangles of any shape and gradient among other draws, uploads, copies and palettes,
                 compared only after each run
   The last three also count the ways taken (gs_vk.c's WAY_ values): each must have had its share. */
extern u64 g_gsvk_ways[] __attribute__((weak));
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
/* one or two triangles over the 64 x 64 buffer at 0, reading it (dx, dy) texels away, the rest at random */
static void wave_mixed(void) {
    const u32 fst = rnd() & 1, lin = rnd() & 1, clamp = PICK(0, 5, 5, 10 | (3u << 4) | (50u << 14)), n = 3 + (rnd() & 1);
    const int w = 20 + (int)(rnd() % 44), h = 20 + (int)(rnd() % 44), back = (int)(rnd() & 1) ? 1 : -1;      /* both distances one way: waves take those */
    const float dx = (float)(back * (int)(rnd() % 40)) / 16.0f, dy = (float)(back * (int)(rnd() % 40)) / 16.0f, q = frand(0.3f, 3.0f);
    fill(0, 1, 64, 64); fill(0x2000, 1, 64, 64);          /* the frame, Z */
    frame(0, 1, 63, 63);
    AD(0x4c, (1ull << 16) | (rnd() % 4 ? 0 : (u64)rnd() << 32),
       0x4e, (0x2000 / 32) | ((u64)(rnd() & 1) << 32),
       0x47, (rnd() & 1) | ((rnd() % 8) << 1) | ((rnd() % 256) << 4) | ((rnd() % 4) << 12) | ((u64)(rnd() % 3 == 0) << 14) | ((rnd() & 1) << 15) | (1 << 16) | ((1 + rnd() % 3) << 17),
       0x42, (rnd() % 3) | ((rnd() % 3) << 2) | ((rnd() % 3) << 4) | ((rnd() % 3) << 6) | ((u64)(rnd() % 256) << 32),
       0x46, rnd() & 1, 0x49, rnd() % 4 == 0, 0x4a, rnd() % 4 == 0, 0x3d, rnd() & 0xffffff,
       0x06, (1ull << 14) | (6ull << 26) | (6ull << 30) | ((u64)(rnd() & 1) << 34) | ((u64)(rnd() % 4) << 35), 0x14, lin ? 0x60 : 0, 0x08, clamp,
       0x00, 4 | 0x10 | (rnd() & 1) << 3 | (rnd() & 1) << 5 | (rnd() & 1) << 6 | fst << 8);
    for (u32 i = 0; i < n; i++) {
        const float x = i & 1 ? (float)w : 0, y = i & 2 ? (float)h : 0;
        AD(0x01, rnd() | ((u64)fbits(q) << 32), 0x02, (u64)fbits(x / 64.0f * q) | ((u64)fbits(y / 64.0f * q) << 32), 0x03, (u64)((u32)x * 16) | ((u64)((u32)y * 16) << 16),
           0x0a, (u64)(rnd() & 255) << 56,
           0x05, (u64)(u32)((int)OFS + (int)((x + dx) * 16)) | ((u64)(u32)((int)OFS + (int)((y + dy) * 16)) << 16) | ((u64)rnd() << 32));
    }
}

/* wave_mixed with the formats at random too: the buffer is 64 or 128 wide at 0 (three page rows), Z at 0x2000, the CLUT at 0x3000 */
static void wave_formats(void) {
    static const u8 pairs[][2] = { { PSMCT32, PSMCT32 }, { PSMCT32, PSMCT24 }, { PSMCT24, PSMCT32 }, { PSMCT24, PSMCT24 }, { PSMCT32, PSMT8H }, { PSMCT32, PSMT4HL },
        { PSMCT32, PSMT4HH }, { PSMCT24, PSMT8H }, { PSMCT16, PSMCT16 }, { PSMCT16S, PSMCT16S }, { PSMZ32, PSMZ32 }, { PSMZ32, PSMZ24 }, { PSMZ16, PSMZ16 }, { PSMZ16S, PSMZ16S } };
    const u32 k = rnd() % 14, fpsm = pairs[k][0], tpsm = pairs[k][1], ph = (fpsm & 2) ? 64 : 32, bw = 1 + (rnd() & 1), tw = 5 + bw;
    const u32 fst = rnd() & 1, lin = rnd() & 1, mode = rnd() % 4, ahead = rnd() & 1, cpsm = PICK(PSMCT32, PSMCT16);
    const u32 wm = mode ? mode == 3 ? 2 : 1 : 0;                              /* CLAMP mostly; REGION_CLAMP; REPEAT */
    const u64 clamp = wm | wm << 2 | ((rnd() % 9) << 4) | ((u64)(40 + rnd() % 24) << 14) | ((u64)(rnd() % 9) << 24) | ((u64)(40 + rnd() % 24) << 34);
    const u32 up = rnd() % 4 == 0;                                            /* the texture's buffer starts a page row after the frame's, or before */
    const u32 fbp = up && ahead ? 0 : up ? bw * 32 : 0, tbp = up && ahead ? bw * 32 : 0;
    const int shift = !up ? 0 : ahead ? (int)ph : -(int)ph;                   /* texel row y is the frame's row y + shift */
    const int w = 20 + (int)(rnd() % (bw * 64 - 20)), h = 20 + (int)(rnd() % 44), far = rnd() % 4 ? 40 : 200;
    float dx = (float)(rnd() % (u32)far) / 16.0f, dy = (float)(rnd() % (u32)far) / 16.0f;
    if (rnd() % 8 == 0) dx = 0;
    if (rnd() % 8 == 0) dy = 0;
    if (up) dy += (float)(rnd() % ph);
    if (ahead) { dx = -dx - 0.5625f; dy = -dy - 0.5625f; }                    /* bilinear reads half a texel up and left */
    const float q = frand(0.3f, 3.0f), tsw = (float)(1u << tw), tsh = 64.0f;
    for (u32 i = 0; i < bw; i++) { fill(i * 32, bw, 64, 192); fill(0x2000 + i * 32, bw, 64, 128); }     /* a column of pages at a time */
    fill(0x3000, 1, 16, 16);
    AD(0x4c, (fbp / 32) | (bw << 16) | ((u64)fpsm << 24) | (rnd() % 3 ? 0 : (u64)rnd() << 32),
       0x4e, (0x2000 / 32) | ((u64)PICK(0, 1, 2, 0xA) << 24) | ((u64)(rnd() & 1) << 32),
       0x40, (rnd() % 3 ? 0 : rnd() % 12) | ((u64)(rnd() % 3 ? bw * 64 - 1 : 40 + rnd() % 24) << 16) | ((u64)(rnd() % 3 ? 0 : rnd() % 12) << 32) | ((u64)(rnd() % 3 ? 127 : 40 + rnd() % 24) << 48),
       0x18, OFS | ((u64)OFS << 32),
       0x47, (rnd() % 3 == 0) | ((rnd() % 8) << 1) | ((rnd() % 256) << 4) | ((rnd() % 4) << 12) | ((u64)(rnd() % 3 == 0) << 14) | ((rnd() & 1) << 15) | (1 << 16) | (PICK(1, 1, 2, 2, 3, 0) << 17),
       0x42, (rnd() % 3) | ((rnd() % 3) << 2) | ((rnd() % 3) << 4) | ((rnd() % 3) << 6) | ((u64)(rnd() % 256) << 32),
       0x44, rnd() | (u64)rnd() << 32, 0x45, rnd() & 1, 0x22, PICK(0, 0, 0, 0, 0, 0, 2, 3),
       0x46, rnd() & 1, 0x49, rnd() % 4 == 0, 0x4a, rnd() % 4 == 0, 0x3d, rnd() & 0xffffff, 0x3b, (rnd() % 256) | ((rnd() & 1) << 15) | ((u64)(rnd() % 256) << 32),
       0x06, tbp | ((u64)bw << 14) | ((u64)tpsm << 20) | ((u64)tw << 26) | (6ull << 30) | ((u64)(rnd() & 1) << 34) | ((u64)(rnd() % 4) << 35) | (0x3000ull << 37) | ((u64)cpsm << 51) |
             ((u64)(tpsm == PSMT8H ? 0 : rnd() % 16) << 56) | (1ull << 61),
       0x14, lin ? 0x60 : 0, 0x08, clamp, 0x1a, 1,
       0x00, 4 | 0x10 | (rnd() & 1) << 3 | (rnd() & 1) << 5 | (rnd() & 1) << 6 | fst << 8);
    for (u32 i = 0, n = 3 + (rnd() & 1); i < n; i++) {
        const float x = i & 1 ? (float)w : 0, y = i & 2 ? (float)h : 0;
        AD(0x01, rnd() | ((u64)fbits(q) << 32), 0x02, (u64)fbits(x / tsw * q) | ((u64)fbits(y / tsh * q) << 32), 0x03, (u64)((u32)x * 16) | ((u64)((u32)y * 16) << 16),
           0x0a, (u64)(rnd() & 255) << 56,
           0x05, (u64)(u32)((int)OFS + (int)((x + dx) * 16)) | ((u64)(u32)((int)OFS + (int)((y + (float)shift + dy) * 16)) << 16) | ((u64)rnd() << 32));
    }
}
/* A run of operations with nothing compared in between, all over one buffer (1 to 16 pages wide, sometimes the last pages of GS
   memory): triangles of any shape whose texels lie another distance away at each corner, both kinds in turn, cut by the scissor and
   by XYOFFSET, among ordinary draws, uploads, copies and palettes read from what was just drawn. */
static void wave_wild(void) {
    static const u8 pairs[][2] = { { PSMCT32, PSMCT32 }, { PSMCT32, PSMCT32 }, { PSMCT24, PSMCT24 }, { PSMCT32, PSMCT24 }, { PSMCT24, PSMCT32 }, { PSMCT32, PSMT8H }, { PSMCT24, PSMT4HH },
        { PSMCT16, PSMCT16 }, { PSMCT16S, PSMCT16S }, { PSMZ32, PSMZ24 }, { PSMZ16, PSMZ16 } };
    const u32 k = rnd() % 11, fpsm = pairs[k][0], tpsm = pairs[k][1], ph = (fpsm & 2) ? 64 : 32, bw = PICK(1, 2, 3, 10, 16), W = bw * 64, H = ph == 64 ? 128 : 96;
    const u32 row = bw * 32, all = row * (H / ph + 1), at = rnd() % 3 ? 0x40 : 0x4000 - all;      /* one page row more than is drawn */
    const u32 zbp = rnd() & 1 && at == 0x40 ? at + all : 0x2000;                                  /* Z right behind it, or far off */
    for (u32 y = 0; y <= H / ph; y++) for (u32 x = 0; x < bw; x++) fill(at + y * row + x * 32, bw, 64, 32);
    for (u32 x = 0; x < bw; x++) fill(zbp + x * 32, bw, 64, H);
    fill(0x3000, 1, 16, 16);
    for (u32 op = 0; op < 14; op++) {
        const u32 what = rnd() % 16, down = rnd() % 4 == 0 ? 1 : 0;        /* down: the texture's buffer starts a page row after the frame's */
        if (what == 0) { static u32 px[32 * 32]; for (u32 i = 0; i < 1024; i++) px[i] = rnd(); upload(at, bw, PSMCT32, rnd() % (W - 31), rnd() % 60, 32, 32, (const u8 *)px, 4096); continue; }
        if (what == 1) { copy(at, bw, rnd() % 32, rnd() % 64, at, bw, rnd() % 32, rnd() % 64, 1 + rnd() % 32, 1 + rnd() % 32); continue; }
        const u32 ordinary = what < 5, lin = rnd() & 1, ahead = down || (rnd() & 1), ofx = OFS + rnd() % 16, ofy = OFS + rnd() % 16, fst = rnd() & 1;
        const u32 tw = bw < 3 ? 5 + bw : bw == 3 ? 7 : bw == 10 ? 9 + (rnd() & 1) : 10, far = PICK(8, 8, 60, 600);
        const u32 mode = PICK(1, 1, 2, 2, 0), maxu = rnd() & 1 ? W - 1 : W - 1 - rnd() % 24, maxv = rnd() & 1 ? H - 1 : H - 1 - rnd() % 24, cbp = rnd() % 3 ? 0x3000 : at + rnd() % 32;
        const int shift = down ? (int)ph : 0;
        const float q = frand(0.3f, 3.0f);
        float X[3], Y[3], U[3], V[3];
        int neg = 0;
        const u32 sliver = rnd() % 6 == 0;
        for (int i = 0; i < 3; i++) {
            X[i] = (float)((int)(rnd() % ((W + 80) * 16)) - 640) / 16.0f; Y[i] = (float)((int)(rnd() % ((H + 80) * 16)) - 640) / 16.0f;
            if (sliver && i == 2) { X[2] = X[1] + (float)(rnd() % 40) / 16.0f; Y[2] = Y[1] + (float)(rnd() % 40) / 16.0f; }
            const float du = (float)(rnd() % far) / 16.0f, dv = (float)(rnd() % far) / 16.0f;
            U[i] = ahead ? X[i] + (lin ? 0.5625f : 0.0625f) + du : X[i] + 0.4375f - du;
            V[i] = (ahead ? Y[i] + (lin ? 0.5625f : 0.0625f) + dv : Y[i] + 0.4375f - dv) - (float)shift;
            neg |= U[i] < 0 || V[i] < 0 || U[i] > 1023 || V[i] > 1023;
        }
        const u32 uv = fst && !neg;
        AD(0x4c, (at / 32) | (bw << 16) | ((u64)fpsm << 24) | (rnd() % 4 ? 0 : (u64)rnd() << 32),
           0x4e, (zbp / 32) | ((u64)PICK(0, 1, 2, 0xA) << 24) | ((u64)(rnd() & 1) << 32),
           0x40, (rnd() & 1 ? 0 : rnd() % 20) | ((u64)(W - 1 - (rnd() & 1 ? 0 : rnd() % 20)) << 16) | ((u64)(rnd() & 1 ? 0 : rnd() % 20) << 32) | ((u64)(H - 1 - (rnd() & 1 ? 0 : rnd() % 20)) << 48),
           0x18, ofx | ((u64)ofy << 32),
           0x47, (rnd() % 4 == 0) | ((rnd() % 8) << 1) | ((rnd() % 256) << 4) | ((rnd() % 4) << 12) | ((u64)(rnd() % 4 == 0) << 14) | ((rnd() & 1) << 15) | (1 << 16) | (PICK(1, 1, 1, 2, 3) << 17),
           0x42, (rnd() % 3) | ((rnd() % 3) << 2) | ((rnd() % 3) << 4) | ((rnd() % 3) << 6) | ((u64)(rnd() % 256) << 32),
           0x45, 0, 0x22, 0, 0x46, 1, 0x49, 0, 0x4a, 0, 0x3b, (rnd() % 256) | ((rnd() & 1) << 15) | ((u64)(rnd() % 256) << 32),
           0x06, (at + (down ? row : 0)) | ((u64)bw << 14) | ((u64)tpsm << 20) | ((u64)tw << 26) | (7ull << 30) | ((u64)(rnd() & 1) << 34) | ((u64)(rnd() % 4) << 35) | ((u64)cbp << 37) | (1ull << 61),
           0x14, lin ? 0x60 : 0, 0x08, mode | mode << 2 | ((rnd() & 1 ? 0 : rnd() % 9) << 4) | ((u64)maxu << 14) | ((u64)(rnd() & 1 ? 0 : rnd() % 9) << 24) | ((u64)(maxv - (u32)shift) << 34), 0x1a, 1,
           0x00, 3 | (ordinary ? 0 : 0x10) | (rnd() & 1) << 3 | (rnd() & 1) << 6 | uv << 8);
        for (int i = 0; i < 3; i++)
            AD(0x01, rnd() | ((u64)fbits(q) << 32), 0x02, (u64)fbits(U[i] / (float)(1u << tw) * q) | ((u64)fbits(V[i] / 128.0f * q) << 32),
               0x03, uv ? (u64)(u32)(U[i] * 16) | ((u64)(u32)(V[i] * 16) << 16) : 0,
               0x05, (u64)(u32)((int)ofx + (int)(X[i] * 16)) | ((u64)(u32)((int)ofy + (int)(Y[i] * 16)) << 16) | ((u64)rnd() << 32));
    }
}
/* n of a random case, each compared; each way must have drawn at least want[way] triangles */
static void wave_many(const char *name, void (*one)(void), int n, const u64 want[3]) {
    u64 w0[3], got[3] = { 0, 0, 0 };
    int bad = 0, few = 0;
    for (int k = 0; k < 3; k++) w0[k] = g_gsvk_ways ? g_gsvk_ways[k] : 0;
    for (int k = 0; k < n; k++) {
        one();
        const int b4 = differ_lines;
        gsvk_sync();
        if (differ_lines != b4 && bad++ < 8) printf("gsvk_test: %s %d differs\n", name, k);
    }
    for (int k = 0; k < 3 && g_gsvk_ways; k++) { got[k] = g_gsvk_ways[k] - w0[k]; few |= got[k] < want[k]; }
    cases++; fails += bad || few;
    printf("gsvk_test: %s %s (%d differ; triangles in general waves %d, from a copy %d, over themselves %d)\n", name, bad || few ? "FAIL" : "ok", bad, (int)got[0], (int)got[1], (int)got[2]);
}

static void cases_wave(void) {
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
        cases++; fails += bad != 0 || got < 10;
        printf("gsvk_test: wave random %s (%d differ, %d triangles in waves)\n", bad || got < 10 ? "FAIL" : "ok", bad, got);
    }
    wave_many("wave mixed", wave_mixed, 400, (const u64[]){ 0, 80, 80 });
    wave_many("wave formats", wave_formats, 900, (const u64[]){ 60, 60, 60 });
    wave_many("wave wild", wave_wild, 300, (const u64[]){ 100, 200, 100 });
    AD(0x49, 0, 0x4a, 0, 0x0a, 0, 0x3d, 0, 0x44, 0, 0x45, 0, 0x22, 0, 0x3b, 0);
}
