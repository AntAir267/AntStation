/* gsvk_test.c's cases for what may share a batch (gs_vk.c gsvk_draw, close_batch, upload_closes, clut_closes). Included by
   gsvk_test.c, after its helpers.
     batchread   a draw reading rows that the next draw (same FRAME) writes
     near ...    uploads and CLUT loads that touch nothing of the open batch, some in the same 8 KB page: they go in front of it,
                 so it stays one batch
     meet ...    ones that touch what the batch read or drew, and what always ends a batch: put in front they'd leave
                 another picture
     every block a page read in each format with one of its blocks uploaded after, and one block read with part of its page
                 uploaded in each format after
     palettes    more CLUTs than the ring keeps, a draw with each
     crowd       more uploads than may wait in front of a batch
     big lists   more tile lists than a run holds: none may go out as a whole batch
     batch mixed 600 groups of draws, uploads and CLUT loads in every format at random, on a few pages of blocks beside and
                 inside the frame and Z
     batch wild  the same with what a batch must be closed for or a transfer can do mixed in: uploads that stop halfway through
                 a row with draws in between, rows wider than their buffer, buffers of width 0, everything round 4 MB, long
                 CSM2 palettes, copies, lines (the CPU draws them), a second frame, wide frames and big textures */
extern u64 g_gsvk_whole __attribute__((weak));
static u64 batches_from;
static u64 batches_now(void) { u64 a, b, n = 0, l; if (gsvk_stats) gsvk_stats(&a, &b, &n, &l); return n; }
static void batch_start(void) { gsvk_sync(); batches_from = batches_now(); }
/* want: the batches it may take, 0: any number, -1: more than one */
static void batch_verdict(const char *name, int want) {
    verdict(name);
    const int got = (int)(batches_now() - batches_from);
    if (COUNTS && want && (want < 0 ? got < 2 : got != want)) { fails++; printf("gsvk_test: %s FAIL (%d batches, want %d)\n", name, got, want); }
}
static void flat(u32 x0, u32 y0, u32 x1, u32 y1, u32 rgba, u32 z) {
    AD(0x00, 6, 0x01, rgba, 0x05, (u64)(OFS + x0 * 16) | ((u64)(OFS + y0 * 16) << 16) | ((u64)z << 32), 0x05, (u64)(OFS + x1 * 16) | ((u64)(OFS + y1 * 16) << 16) | ((u64)z << 32));
}
/* a w x h sprite at (x, y), a texel a pixel from (u, v) on */
static void texels(u32 x, u32 y, u32 w, u32 h, u32 u, u32 v) {
    AD(0x00, 6 | 0x10 | 0x100, 0x01, 0x80808080, 0x03, (u64)(u * 16) | ((u64)(v * 16) << 16), 0x05, (u64)(OFS + x * 16) | ((u64)(OFS + y * 16) << 16),
       0x03, (u64)((u + w) * 16) | ((u64)((v + h) * 16) << 16), 0x05, (u64)(OFS + (x + w) * 16) | ((u64)(OFS + (y + h) * 16) << 16));
}
/* TEX0 with DECAL; tl: 2^tl a side; cld 1 loads the CLUT */
static void texture(u32 bp, u32 bw, u32 psm, u32 tl) { AD(0x06, bp | ((u64)bw << 14) | ((u64)psm << 20) | ((u64)tl << 26) | ((u64)tl << 30) | (1ull << 34) | (1ull << 35)); }
static void indexed_tex(u32 bp, u32 psm, u32 tl, u32 cbp, u32 cpsm, u32 csm, u32 csa, u32 cld) {
    AD(0x06, bp | (1ull << 14) | ((u64)psm << 20) | ((u64)tl << 26) | ((u64)tl << 30) | (1ull << 34) | (1ull << 35) | ((u64)cbp << 37) | ((u64)cpsm << 51) |
             ((u64)csm << 55) | ((u64)csa << 56) | ((u64)cld << 61));
}
static void noise(u32 bp, u32 bw, u32 psm, u32 x, u32 y, u32 w, u32 h) {
    static u32 px[64 * 64];
    const u32 bytes = (w * h * gs_bits_per_pixel(psm) + 7) / 8;
    for (u32 i = 0; i < bytes / 4 + 1; i++) px[i] = rnd();
    upload(bp, bw, psm, x, y, w, h, (const u8 *)px, bytes);
}
/* n quadwords of noise as one more packet of the upload under way */
static void image(u32 n) {
    static u8 q[16 + 64 * 64 * 4 + 16] __attribute__((aligned(16)));
    const u64 t[2] = { tag(n, 1, 0, 0, 2, 0), 0 };
    memcpy(q, t, 16);
    for (u32 i = 0; i < n * 4; i++) { const u32 v = rnd(); memcpy(q + 16 + i * 4, &v, 4); }
    gif_write_path3(q, n + 1);
}
static void batch_scene(void) {         /* textures at 0x1000 on, the frame at 0x2000 */
    fill(0x1000, 1, 64, 128); fill(0x2000, 1, 64, 64);
    frame(0x2000, 1, 63, 63);
    AD(0x14, 0, 0x08, 0);
    batch_start();
}

/* Which blocks a format's pixels lie in: a wrong table leaves out a block that was read, or one that is uploaded */
static void every_block(void) {
    static const u32 fmt[13] = { PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH, PSMZ32, PSMZ24, PSMZ16, PSMZ16S };
    const int before = differ_lines;
    const u64 b0 = batches_now();
    frame(0x2000, 1, 63, 63);
    AD(0x14, 0, 0x08, 0, 0x3b, 0x80 | (0x40ull << 32));
    for (u32 f = 0; f < 13; f++) {
        u32 pw, ph;
        gs_page_size(fmt[f], &pw, &ph);
        for (u32 b = 0; b < 32; b++) {
            fill(0x1000, 1, 64, 64);
            gsvk_sync();
            AD(0x06, 0x1000 | (1ull << 14) | ((u64)fmt[f] << 20) | ((pw == 128 ? 7ull : 6ull) << 26) | ((ph == 128 ? 7ull : ph == 64 ? 6ull : 5ull) << 30) | (1ull << 34) | (1ull << 35) |
                     (0x1020ull << 37) | (1ull << 61),
               0x00, 6 | 0x10 | 0x100, 0x03, 0, 0x05, OFS | ((u64)OFS << 16), 0x03, (pw * 16) | ((u64)(ph * 16) << 16), 0x05, (OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
            noise(0x1000 + b, 1, PSMCT32, 0, 0, 8, 8);
            gsvk_sync();
            texture(0x1000 + b, 1, PSMCT32, 3); texels(0, 0, 8, 8, 0, 0);
            noise(0x1000, 1, fmt[f], rnd() % (pw / 8) * 4, rnd() % (ph / 8) * 4, pw / 2, ph / 2);
            gsvk_sync();
        }
    }
    const int bad = differ_lines - before;
    cases++; fails += bad != 0;
    printf("gsvk_test: every block %s (%d of %d differ, %d batches)\n", bad ? "FAIL" : "ok", bad, 13 * 32 * 2, (int)(batches_now() - b0));
}

static void batch_directed(void) {
    every_block();
    /* a 32 x 32 texture is blocks 0-15 of its page; x 32 on is blocks 16-31 */
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x1000, 1, PSMCT32, 32, 0, 8, 8);
    texture(0x1010, 1, PSMCT32, 5); texels(32, 0, 32, 32, 0, 0);
    batch_verdict("near a texture", 1);

    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x1000, 1, PSMCT32, 24, 24, 8, 8);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a texture", 2);

    /* one texture, its lower page read by the second draw only */
    batch_scene();
    texture(0x1000, 1, PSMCT32, 6); texels(0, 0, 32, 32, 0, 0); texels(32, 0, 32, 32, 0, 32);
    noise(0x1020, 1, PSMCT32, 0, 0, 8, 8);
    texels(0, 32, 32, 32, 0, 32);
    batch_verdict("meet a texture's other rows", 2);

    /* only the high bits of the words just read, in another format */
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x1000, 1, PSMT4HH, 30, 10, 4, 4);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a texture in 4HH", 2);

    /* 8 rows from row 28 on, in two packets: the second reaches the next page, which was read */
    batch_scene();
    texture(0x1020, 1, PSMCT32, 3); texels(0, 0, 8, 8, 0, 0);
    noise(0x1000, 1, PSMCT32, 0, 28, 30, 8);
    texels(8, 0, 8, 8, 0, 0);
    batch_verdict("meet a texture halfway", 2);

    /* 12 wide from row 24 on: the second packet is 12 pixels from the middle of row 31 on, so it reaches row 32 */
    batch_scene();
    texture(0x1020, 1, PSMCT32, 3); texels(0, 0, 8, 8, 0, 0);
    AD(0x50, 0x1000ull << 32 | 1ull << 48, 0x51, 24ull << 48, 0x52, 12 | 9ull << 32, 0x53, 0);
    image(22); image(3); image(2);
    texels(8, 0, 8, 8, 0, 0);
    batch_verdict("meet a texture in mid-row", 2);

    /* a buffer of width 0 is a page wide: row 32 is the next page */
    batch_scene();
    texture(0x1020, 1, PSMCT32, 3); texels(0, 0, 8, 8, 0, 0);
    noise(0x1000, 0, PSMCT32, 0, 32, 8, 8);
    texels(8, 0, 8, 8, 0, 0);
    batch_verdict("meet a texture at width 0", 2);

    batch_scene();
    flat(0, 0, 32, 32, 0x80102030, 0);
    noise(0x2000, 1, PSMCT32, 8, 8, 16, 16);
    flat(12, 12, 40, 40, 0x80405060, 0);
    batch_verdict("meet the frame", 2);

    batch_scene();
    AD(0x4e, 0x3000 / 32, 0x47, 0x30000);                     /* Z written, always passes */
    flat(0, 0, 64, 64, 0x80102030, 0x80000000u);
    noise(0x3000, 1, PSMZ32, 8, 8, 16, 16);
    AD(0x47, 0x50000);                                       /* GEQUAL */
    flat(0, 0, 64, 64, 0x80405060, 0x80000000u);
    batch_verdict("meet Z", 2);

    /* past 4 MB: rows 32 on are block 0's page */
    fill(0, 1, 64, 32);
    batch_scene();
    texture(0, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x3fe0, 1, PSMCT32, 0, 24, 16, 24);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a texture past 4 MB", 2);

    /* wider than its buffer: x 64 on is the next page row */
    batch_scene();
    texture(0x1020, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x1000, 1, PSMCT32, 56, 0, 16, 16);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a texture past the width", 2);

    /* REGION_REPEAT: u = (u & 7) | 32, outside the 8 texels TW gives */
    batch_scene();
    AD(0x08, 3 | (7ull << 4) | (32ull << 14));
    texture(0x1000, 1, PSMCT32, 3); texels(0, 0, 8, 8, 0, 0);
    noise(0x1000, 1, PSMCT32, 32, 0, 8, 8);
    texels(8, 0, 8, 8, 0, 0);
    batch_verdict("meet a region", 2);

    /* level 1 at 0x1040: LCM 1, K 1, MXL 1, MMIN 2 */
    batch_scene();
    AD(0x34, 0x1040 | (1ull << 14), 0x14, 1 | (1ull << 2) | (2ull << 6) | (16ull << 32));
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    noise(0x1040, 1, PSMCT32, 0, 0, 16, 16);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a mipmap", 2);

    /* a texture that was just drawn, a page further down the frame; "batchread" is the other way round */
    batch_scene();
    flat(0, 32, 64, 64, 0x80102030, 0);
    texture(0x2020, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    batch_verdict("meet a drawn texture", 2);

    /* textures on both sides of the frame */
    fill(0x2100, 1, 64, 32);
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    texture(0x2100, 1, PSMCT32, 5); texels(32, 0, 32, 32, 0, 0);
    flat(0, 40, 64, 64, 0x80102030, 0);
    batch_verdict("near on both sides", 1);

    /* the palette is a texture drawn into the frame: 16 x 16 at its start, then 16 entries of row 20 from x 16 (CSM2) */
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    indexed_tex(0x1020, PSMT8, 4, 0x2000, PSMCT32, 0, 0, 1); texels(32, 0, 16, 16, 0, 0);
    batch_verdict("meet a drawn palette", 2);
    batch_scene();
    AD(0x1c, 1 | (1 << 6) | (20 << 12));
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    indexed_tex(0x1020, PSMT4, 4, 0x2000, PSMCT16, 1, 2, 1); texels(32, 0, 16, 16, 0, 0);
    batch_verdict("meet a drawn row palette", 2);
    /* a row palette that starts three pages before the frame and lies in it: 2 pages wide, row 32, x 64 on */
    fill(0x1fa0, 1, 64, 96);
    batch_scene();
    AD(0x1c, 2 | (4 << 6) | (32 << 12));
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    indexed_tex(0x1020, PSMT4, 4, 0x1fa0, PSMCT32, 1, 0, 1); texels(32, 0, 16, 16, 0, 0);
    batch_verdict("meet a wide row palette", 2);
    fill(0x2040, 1, 64, 32);
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    indexed_tex(0x1020, PSMT8, 4, 0x2040, PSMCT32, 0, 0, 1); texels(32, 0, 16, 16, 0, 0);
    batch_verdict("near a palette", 1);

    /* 256 entries, then 16 over some of them (each format), then all 256 again without a load */
    static const u32 fmt[3] = { PSMCT32, PSMCT16, PSMCT16S };
    batch_scene();
    for (u32 i = 0; i < 3; i++) {
        const u32 y = i * 20;
        indexed_tex(0x1020, PSMT8, 4, 0x1040, fmt[i], 0, 0, 1); texels(0, y, 16, 16, 0, 0);
        indexed_tex(0x1020, PSMT4, 4, 0x1050 + i, fmt[i], 0, 3, 1); texels(16, y, 16, 16, 0, 0);
        indexed_tex(0x1020, PSMT4, 4, 0x1054 + i, fmt[i], 0, i ? 17 : 15, 1); texels(32, y, 16, 16, 0, 0);
        indexed_tex(0x1020, PSMT8, 4, 0x1040, fmt[i], 0, 0, 0); texels(48, y, 16, 16, 0, 0);
    }
    batch_verdict("near two palettes", 1);

    batch_scene();
    for (u32 i = 0; i < 24; i++) { indexed_tex(0x1020, i % 3 ? PSMT4 : PSMT8, 3, 0x1040 + i, PSMCT32, 0, i % 16, 1); texels(i % 8 * 8, i / 8 * 8, 8, 8, 0, 0); }
    batch_verdict("near 24 palettes", 1);
    batch_scene();
    for (u32 i = 0; i < 600; i++) { indexed_tex(0x1020, i % 5 ? PSMT4 : PSMT8, 3, 0x1040 + i % 60, i % 3 ? PSMCT32 : PSMCT16, 0, i % 16, 1); texels(i % 8 * 8, i / 8 % 8 * 8, 7, 7, 0, 0); }
    batch_verdict("palettes", 0);
    batch_scene();
    for (u32 i = 0; i < 300; i++) { noise(0x1100 + i, 1, PSMCT32, 0, 0, 8, 8); texture(0x1100 + i, 1, PSMCT32, 3); texels(i % 8 * 8, i / 8 % 8 * 8, 7, 7, 0, 0); }
    batch_verdict("crowd", -1);

    /* what always ends a batch */
    batch_scene();
    texture(0x1000, 1, PSMCT32, 5); texels(0, 0, 32, 32, 0, 0);
    copy(0x1020, 1, 0, 0, 0x1000, 1, 0, 0, 32, 32);
    texels(32, 0, 32, 32, 0, 0);
    batch_verdict("meet a copy", 2);
    batch_scene();
    flat(4, 4, 40, 40, 0x80102030, 0);
    self_tri(0x2000, 1, 60, 60, -1, -1, 6, 5, 1, 0, 3);
    AD(0x14, 0, 0x08, 0);
    batch_verdict("meet waves", 1);
    batch_scene();
    flat(4, 4, 40, 40, 0x80102030, 0);
    texture(0x2000, 1, PSMCT32, 6); texels(0, 0, 64, 40, 0, 20);
    batch_verdict("meet row bands", 1);

    /* 40 sprites of 80 x 56 tiles */
    const u64 w0 = &g_gsvk_whole ? g_gsvk_whole : 0;
    frame(0x2000, 10, 639, 447);
    batch_start();
    for (u32 i = 0; i < 40; i++) flat(i, i, 640, 448, 0x80000000u | i * 0x50403, 0);
    verdict("big lists");
    const int whole = &g_gsvk_whole ? (int)(g_gsvk_whole - w0) : 0;
#if defined MAX_BINS && MAX_BINS < 22400
    printf("gsvk_test: big lists: %d batches drawn whole\n", whole);
#else
    if (whole) { fails++; printf("gsvk_test: big lists FAIL (%d batches drawn whole)\n", whole); }
#endif
}

/* ---- at random: the frame at 0x1000, Z at 0x1040, textures and palettes mostly on the four pages after them */
static u32 mixed_at = 0x1000, wild;     /* the frame's block; batch wild */
static u32 mixed_block(void) { return (mixed_at + (rnd() % 12 ? 0x80 + rnd() % 0x80 : rnd() % 0x80)) & 0x3fff; }
static u32 mixed_psm(void) { return PICK(PSMT8, PSMT8, PSMT4, PSMT4, PSMCT32, PSMCT32, PSMCT16, PSMCT16S, PSMCT24, PSMT8H, PSMT4HL, PSMT4HH, PSMZ32, PSMZ24, PSMZ16, PSMZ16S); }
static void mixed_draw(void) {
    const u32 kind = rnd() % 8, big = wild && rnd() % 8 == 0 ? 7 : 3, tw = 3 + rnd() % big, th = 3 + rnd() % big, fst = rnd() & 1, mip = rnd() % 10 == 0, n = kind < 5 ? 2 : 3;
    const u32 x = rnd() % 48, y = rnd() % 48, w = 1 + rnd() % (64 - x), h = 1 + rnd() % (64 - y);
    AD(0x06, mixed_block() | ((u64)(wild ? PICK(0, 1, 1, 2, 3) : PICK(1, 1, 1, 2)) << 14) | ((u64)mixed_psm() << 20) | ((u64)tw << 26) | ((u64)th << 30) | (1ull << 34) | ((u64)(rnd() & 1) << 35) |
             ((u64)mixed_block() << 37) | ((u64)PICK(PSMCT32, PSMCT32, PSMCT16, PSMCT16S) << 51) | ((u64)(rnd() % 4 == 0) << 55) | ((u64)(rnd() % 32) << 56) | ((u64)PICK(1, 1, 1, 0, 0, 2, 3, 4, 5) << 61),
       0x08, rnd() % 6 ? (rnd() & 1) | (rnd() & 1) << 2 : (rnd() % 4) | (rnd() % 4) << 2 | (u64)(rnd() % 64) << 4 | (u64)(rnd() % 64) << 14 | (u64)(rnd() % 64) << 24 | (u64)(rnd() % 64) << 34,
       0x34, mixed_block() | (1ull << 14) | ((u64)mixed_block() << 20) | (1ull << 34) | ((u64)mixed_block() << 40) | (1ull << 54),
       0x14, mip ? 1 | (rnd() % 4) << 2 | (rnd() & 1) << 5 | (rnd() % 6) << 6 | (u64)(rnd() % 64) << 32 : (rnd() & 1) << 5,
       0x47, ((rnd() & 1) << 16) | ((rnd() % 4) << 17), 0x42, (rnd() % 3) | (rnd() % 3) << 2 | (rnd() % 3) << 4 | (rnd() % 3) << 6 | (u64)(rnd() % 256) << 32,
       0x00, (kind < 5 ? 6 : 3 | (rnd() & 1) << 3) | (rnd() % 8 != 0) << 4 | (rnd() & 1) << 6 | fst << 8);
    for (u32 i = 0; i < n; i++) {
        const u32 px = i ? n == 2 || i == 1 ? x + w : x : x, py = i ? n == 2 || i == 2 ? y + h : y : y;
        AD(0x01, rnd() | ((u64)fbits(1.0f) << 32), 0x02, (u64)fbits(frand(0, 1.2f)) | ((u64)fbits(frand(0, 1.2f)) << 32), 0x03, (u64)(rnd() % (20u << tw)) | ((u64)(rnd() % (20u << th)) << 16),
           0x05, (u64)(OFS + px * 16) | ((u64)(OFS + py * 16) << 16) | ((u64)rnd() << 32));
    }
}
static void batch_mixed(void) {
    u64 d0 = 0, d1 = 0, u, b0 = 0, b1 = 0, l;
    int bad = 0;
    gsvk_sync();
    if (gsvk_stats) gsvk_stats(&d0, &u, &b0, &l);
    for (int k = 0; k < 600; k++) {
        fill(0x1000, 1, 64, 256);
        AD(0x4c, (0x1000 / 32) | (1ull << 16) | ((u64)PICK(PSMCT32, PSMCT32, PSMCT24, PSMCT16, PSMCT16S) << 24), 0x4e, (0x1040 / 32) | ((u64)PICK(0, 1, 2, 0xA) << 24) | ((u64)(rnd() & 1) << 32),
           0x40, (63ull << 16) | (63ull << 48), 0x18, OFS | ((u64)OFS << 32), 0x1a, 1, 0x46, 1, 0x3b, 0x80 | (0x40ull << 32),
           0x1c, 1 | (rnd() % 4) << 6 | (rnd() % 32) << 12);
        gsvk_sync();
        for (u32 i = 0, n = 4 + rnd() % 30; i < n; i++) {
            if (rnd() % 3) { mixed_draw(); continue; }
            const u32 psm = mixed_psm();
            noise(mixed_block(), PICK(1, 1, 1, 2), psm, rnd() % 6 * 8, rnd() % 6 * 8, 2 + rnd() % 8 * 2, 1 + rnd() % 16);
        }
        const int before = differ_lines;
        gsvk_sync();
        if (differ_lines != before) { bad++; printf("gsvk_test: batch mixed %d differs\n", k); }
    }
    if (gsvk_stats) gsvk_stats(&d1, &u, &b1, &l);
    cases++; fails += bad != 0;
    printf("gsvk_test: batch mixed %s (%d differ, %d draws in %d batches)\n", bad ? "FAIL" : "ok", bad, (int)(d1 - d0), (int)(b1 - b0));
    AD(0x1c, 0, 0x08, 0, 0x14, 0);
}

/* an upload whose data comes in up to 4 packets of any number of quadwords, with draws and CLUT loads between them */
static void wild_upload(void) {
    const u32 psm = mixed_psm(), w = 1 + rnd() % 64, h = 1 + rnd() % 40;
    u32 left = (w * h * gs_bits_per_pixel(psm) + 127) / 128;
    AD(0x50, ((u64)mixed_block() << 32) | ((u64)PICK(0, 1, 1, 2) << 48) | ((u64)psm << 56), 0x51, ((u64)(rnd() % 80) << 32) | ((u64)(rnd() % 80) << 48),
       0x52, w | ((u64)h << 32), 0x53, 0);
    for (u32 part = 0; left; part++) {
        const u32 n = part == 3 ? left : 1 + rnd() % left;
        image(n);
        left -= n;
        if (left) for (u32 i = rnd() % 3; i-- > 0; ) mixed_draw();
    }
}
static void wild_frame(void) {
    const u32 fbw = PICK(1, 1, 2, 4), at = (mixed_at + PICK(0, 0, 0, 0x20)) & 0x3fff;
    AD(0x4c, (at / 32) | ((u64)fbw << 16) | ((u64)PICK(PSMCT32, PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMZ32) << 24) | ((u64)(rnd() % 4 ? 0 : rnd()) << 32),
       0x4e, (((mixed_at + 0x40) & 0x3fff) / 32) | ((u64)PICK(0, 1, 2, 0xA) << 24) | ((u64)(rnd() & 1) << 32),
       0x40, (u64)(fbw * 64 - 1) << 16 | (63ull << 48), 0x18, (OFS - rnd() % fbw * 64 * 16) | ((u64)OFS << 32));
}
static void batch_wild(void) {
    static const u32 at[5] = { 0x1000, 0, 0x3e00, 0x3f00, 0x3f80 };       /* the last three run past 4 MB */
    u64 d0 = 0, d1 = 0, u, b0 = 0, b1 = 0, l;
    int bad = 0;
    gsvk_sync();
    if (gsvk_stats) gsvk_stats(&d0, &u, &b0, &l);
    wild = 1;
    for (int k = 0; k < 600; k++) {
        mixed_at = at[k % 5];
        fill(mixed_at, 1, 64, 256);
        AD(0x1a, 1, 0x46, 1, 0x3b, 0x80 | (0x40ull << 32));
        wild_frame();
        gsvk_sync();
        for (u32 i = 0, n = 4 + rnd() % 40; i < n; i++) {
            const u32 r = rnd() % 64;
            if (r < 36) mixed_draw();
            else if (r < 50) wild_upload();
            else if (r < 58) {              /* TEXCLUT, then a load no draw follows */
                AD(0x1c, PICK(0, 1, 1, 2, 4, 63) | (rnd() % 64) << 6 | (rnd() % 1024) << 12);
                indexed_tex(mixed_block(), PICK(PSMT8, PSMT4, PSMT8H, PSMT4HH), 4, mixed_block(), PICK(PSMCT32, PSMCT24, PSMCT16, PSMCT16S), rnd() & 1, rnd() % 32, 1);
            } else if (r < 60) copy(mixed_block(), 1, rnd() % 40, rnd() % 40, mixed_block(), 1, rnd() % 40, rnd() % 40, 1 + rnd() % 30, 1 + rnd() % 30);
            else if (r < 63) wild_frame();
            else AD(0x00, 1, 0x01, rnd(), 0x05, (u64)OFS | ((u64)OFS << 16), 0x05, (u64)(OFS + 40 * 16) | ((u64)(OFS + 30 * 16) << 16));
        }
        const int before = differ_lines;
        gsvk_sync();
        if (differ_lines != before) { bad++; printf("gsvk_test: batch wild %d differs\n", k); }
    }
    wild = 0; mixed_at = 0x1000;
    if (gsvk_stats) gsvk_stats(&d1, &u, &b1, &l);
    cases++; fails += bad != 0;
    printf("gsvk_test: batch wild %s (%d differ, %d draws in %d batches)\n", bad ? "FAIL" : "ok", bad, (int)(d1 - d0), (int)(b1 - b0));
    AD(0x1c, 0, 0x08, 0, 0x14, 0);
}

static void cases_batch(void) {
    batch_directed();
    batch_mixed();
    batch_wild();
    /* draw A reads a texture lying on frame rows 32-63 and writes rows 0-31; draw B (same FRAME,
       no texture) writes rows 32-63. They batch only if the batch keeps A's reads: in one dispatch
       A's pixels could read B's output (PS2_GSVK_REVERSE=1 makes them) */
    frame(0x2000, 1, 63, 63);
    fill(0x2000, 1, 64, 64);
    batch_start();
    u64 texb = 0x2020 | (1ull << 14) | ((u64)PSMCT32 << 20) | (6ull << 26) | (5ull << 30) | (1ull << 34) | (1ull << 35);
    AD(0x06, texb, 0x14, 0, 0x08, 0,
       0x00, 6 | 0x10 | 0x100,
       0x03, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
       0x03, (u64)(64 * 16) | ((u64)(32 * 16) << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 32 * 16) << 16),
       0x00, 6,
       0x01, 0x80ff00ffull, 0x05, (u64)OFS | ((u64)(OFS + 32 * 16) << 16),
       0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16));
    batch_verdict("batchread", 2);
}
