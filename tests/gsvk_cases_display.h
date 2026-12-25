/* gsvk_test.c's cases for the shown picture (gs.c vsync, gs_display_image, gs_touched). Included by gsvk_test.c, after its
   helpers.
     touched     every writer of GS memory calls gs_touched, and a VBLANK or a register write alone doesn't
     kept        a VBLANK shows the last picture again when nothing changed, and only then: each kind of drawing and each display
                 register, a blank screen and a movie in between; drawn by the CPU, by the GPU, and in check mode (never kept)
     kept random random drawing, uploads, copies, palettes, readbacks, state loads, movies and display registers with VBLANKs in
                 between: every picture is the one the software GS builds when it never keeps any; KEPT_SEEDS (default 4) seeds from GSVK_SEED (1) */
extern int g_gs_touched __attribute__((weak));          /* weak: older runtimes lack them */
void gs_mem_state(void (*io)(void *p, size_t n)) __attribute__((weak));
static void no_io(void *p, size_t n) { (void)p; (void)n; }

/* One VBLANK. 1: the picture was built again; 0: the kept one was shown; -1: nothing was shown */
static int built(void) {
    static const u32 mark = 0x00c0ffee;                 /* alpha 0: no built picture has it */
    u32 old = 0;
    if (presented) { memcpy(&old, presented, 4); memcpy((u8 *)presented, &mark, 4); }
    const u8 *was = presented; const int n = presented_n;
    gs_vsync();
    if (presented_n != n + 1) { if (was) memcpy((u8 *)was, &old, 4); return -1; }
    if (memcmp(presented, &mark, 4)) return 1;
    memcpy((u8 *)presented, &old, 4);
    return 0;
}
static u64 kept_seen[64];                               /* each step's picture as the software GS shows it */
static int kept_steps, kept_bad;
/* the last VBLANK gave `got`; its picture must be the one GS memory and the registers now give, in every mode */
static void kept_step(const char *name, int got, int want) {
    static const char *mode[3] = { "software", "vk", "check" };
    static u8 was[64 * 64 * 4];
    const int w = presented_w, h = presented_h;
    if (got != want) { kept_bad++; printf("gsvk_test: kept (%s), %s: %s, want %s\n", mode[g_gsvk], name, got < 0 ? "nothing shown" : got ? "built" : "kept", want < 0 ? "nothing shown" : want ? "built" : "kept"); }
    if (got < 0) return;
    memcpy(was, presented, (size_t)w * h * 4);
    gsvk_sync();
    const u8 *now; int nw, nh;
    if (!gs_display_image(&now, &nw, &nh) || nw != w || nh != h || memcmp(now, was, (size_t)w * h * 4)) { kept_bad++; printf("gsvk_test: kept (%s), %s: an old picture\n", mode[g_gsvk], name); }
    u64 sum = (u64)w << 32 | (u32)h;
    for (size_t i = 0; i < (size_t)w * h * 4; i++) sum = (sum ^ was[i]) * 0x100000001b3ull;
    if (!g_gsvk) kept_seen[kept_steps] = sum;
    else if (kept_seen[kept_steps] != sum) { kept_bad++; printf("gsvk_test: kept (%s), %s: not the software GS's picture\n", mode[g_gsvk], name); }
    if (++kept_steps == 64) fatal("kept_seen is full");
    gs_vsync();                                         /* gs_display_image used the picture up: keep one again */
}
#define PRIV(off, v) gs_priv_write(0x12000000u + (off), (v))
/* do it, then a VBLANK: 1 the picture must be built, 0 kept (check mode always builds) */
#define STEP(want, name, ...) do { __VA_ARGS__; const int got_ = built(); kept_step(name, got_, g_gsvk == 2 && (want) >= 0 ? 1 : (want)); } while (0)
static void kept_sprite(u32 x, u32 y, u32 rgb) {
    AD(0x00, 6, 0x01, 0x80000000ull | rgb, 0x05, (u64)(OFS + x * 16) | ((u64)(OFS + y * 16) << 16), 0x05, (u64)(OFS + (x + 9) * 16) | ((u64)(OFS + (y + 7) * 16) << 16));
}
static void cases_kept(void) {
    extern u64 g_gs_frame;
    static u8 px[64 * 64];
    const u64 fb = 1ull << 9, size = (63ull << 32) | (63ull << 44), pmode = 3 | (1 << 5) | (0x60 << 8);
    const u32 rng0 = rng, imr0 = imr;
    gsvk_sync();
    for (int mode = 0; mode < 3; mode++) {
        /* 0 -> 1: the GPU gets the CPU's memory; 1 -> 2: the sync below brought it back */
        g_gsvk = mode; if (mode == 1) gsvk_upload();
        kept_steps = 0; rng = 77;
        fill(0, 1, 64, 64); fill(0x40, 1, 64, 64); fill(0x3000, 1, 64, 32);
        for (u32 i = 0; i < sizeof px; i++) px[i] = (u8)rnd();
        upload(0x2000, 1, PSMT8, 0, 0, 64, 64, px, sizeof px);
        /* circuit 1 (blocks 0) blended over circuit 2 (blocks 0x40), both 64 x 64 */
        PRIV(0x20, 2); PRIV(0x70, fb); PRIV(0x80, size); PRIV(0x90, fb | 2); PRIV(0xa0, size); PRIV(0xe0, 0x102030); PRIV(0x00, pmode);
        frame(0, 1, 63, 63);
        STEP(1, "the first", (void)0);
        STEP(0, "nothing", (void)0);
        STEP(0, "nothing again", (void)0);
        STEP(1, "a sprite", kept_sprite(3, 4, 0x2040ff));
        STEP(0, "after a sprite", (void)0);
        STEP(1, "a point (the CPU's in vk)", AD(0x00, 0, 0x01, 0x8000ff40, 0x05, (u64)(OFS + 20 * 16) | ((u64)(OFS + 9 * 16) << 16)));
        STEP(1, "an upload", upload(0x40, 1, PSMCT32, 8, 8, 16, 16, px, 16 * 16 * 4));
        /* an upload in two halves with a VBLANK between them */
        AD(0x50, 1ull << 48, 0x51, 40ull << 32, 0x52, 16 | (16ull << 32), 0x53, 0);
        STEP(1, "half an upload", gs_xfer_write(px, 512));
        STEP(1, "its other half", gs_xfer_write(px + 512, 512));
        STEP(1, "a local copy", copy(0x40, 1, 0, 0, 0, 1, 32, 32, 20, 20));
        STEP(1, "loading a state", gs_mem_state(no_io));
        /* drawn, and read back by the game before the VBLANK: nothing waits any more, but the picture is new */
        STEP(1, "a sprite and a sync", kept_sprite(30, 5, 0xff0080); gsvk_sync());
        /* what the display circuits don't look at */
        STEP(0, "the same registers", PRIV(0x00, pmode); PRIV(0x20, 2); PRIV(0x70, fb); PRIV(0x80, size); PRIV(0x90, fb | 2); PRIV(0xa0, size); PRIV(0xe0, 0x102030));
        STEP(0, "a register there and back", PRIV(0x70, fb | 2); PRIV(0x70, fb));
        STEP(0, "SYNCV", PRIV(0x60, 0x1234));
        /* a palette load doesn't change the picture; the sprite after it needs the palette */
        STEP(0, "a palette", AD(0x06, 0x2000ull | (1ull << 14) | ((u64)PSMT8 << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35) | (0x3000ull << 37) | (1ull << 61)));
        STEP(1, "a sprite with it", AD(0x14, 0, 0x08, 0, 0x00, 6 | 0x10 | 0x100, 0x03, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
             0x03, (u64)(30 * 16) | ((u64)(30 * 16) << 16), 0x05, (u64)(OFS + 30 * 16) | ((u64)(OFS + 30 * 16) << 16)));
        /* each display register alone, nothing drawn */
        STEP(1, "PMODE", PRIV(0x00, pmode ^ (0x20 << 8)));
        STEP(1, "DISPFB1", PRIV(0x70, fb | 2));
        STEP(1, "DISPFB2", PRIV(0x90, fb));
        STEP(1, "DISPLAY1", PRIV(0x80, size | 5 | (6 << 12)));
        STEP(1, "DISPLAY2", PRIV(0xa0, (47ull << 32) | (59ull << 44)));
        STEP(1, "BGCOLOR on show", PRIV(0x00, pmode | 0x80));
        STEP(1, "BGCOLOR", PRIV(0xe0, 0x665544));
        STEP(1, "SMODE2", PRIV(0x20, 3));
        STEP(1, "SetGsCrt", gs_set_crt(1, 2, 0));
        /* somebody else asks for a picture of other registers: it overwrites the kept one */
        const u8 *img; int iw, ih;
        STEP(1, "another caller", PRIV(0x00, 2); gs_display_image(&img, &iw, &ih); PRIV(0x00, pmode | 0x80));
        /* interlaced: the field changes every VBLANK, the picture doesn't; the rest of a VBLANK goes on */
        PRIV(0x1000, 8); imr = 0xff00 & ~0x800u;
        const u64 frames = g_gs_frame, field = gs_priv_read(0x12001000) & 0x2000; const int irq = irqs;
        const int got = built();
        if (g_gs_frame != frames + 1 || (gs_priv_read(0x12001000) & 0x2008) != (field ^ 0x2008) || irqs != irq + 1) { kept_bad++; printf("gsvk_test: kept: a VBLANK without its interrupt, field or count\n"); }
        imr = imr0;
        kept_step("the other field", got, g_gsvk == 2);
        /* nothing on screen for a while, with and without drawing */
        STEP(-1, "circuits off", PRIV(0x00, 0));
        STEP(1, "circuits on", PRIV(0x00, pmode));
        PRIV(0x00, 0); built(); kept_sprite(11, 40, 0x00ffff); built();
        STEP(1, "circuits on, drawn meanwhile", PRIV(0x00, pmode));
        /* a movie: this code shows nothing until it ends */
        STEP(-1, "a movie", movie_on = 1);
        STEP(1, "the movie's end", movie_on = 0);
        movie_on = 1; built(); kept_sprite(40, 40, 0xffff00); built();
        STEP(1, "the movie's end, drawn meanwhile", movie_on = 0);
        STEP(0, "nothing at last", (void)0);
        gsvk_sync();
    }
    PRIV(0x00, 0); PRIV(0x20, 3); rng = rng0;
    cases++; fails += kept_bad != 0;
    printf("gsvk_test: kept %s\n", kept_bad ? "FAIL" : "ok");
}
/* ---- the same at random ---- */
enum { KEPT_OPS = 500, KEPT_VBLANKS = KEPT_OPS * 3 };
static u64 shown_hash[KEPT_VBLANKS];                    /* every VBLANK's picture (0: none) when nothing is ever kept */
static u8 mem_flip;
static void flip_io(void *p, size_t n) { if (n == GS_MEM_SIZE) for (size_t i = 0; i < n; i += 61) ((u8 *)p)[i] ^= mem_flip; }
static void rand_display(void) {
    const u32 n = rnd() % 2, r = rnd() % 8;
    /* mostly the pages the drawing uses, some past the end of memory, FBW 0, any of the display's formats, far offsets */
    if (r < 4) PRIV(0x70 + n * 0x20, (u64)(rand_block() / 32) | ((u64)PICK(0, 1, 1, 2, 4, 10) << 9) | ((u64)PICK(PSMCT32, PSMCT32, PSMCT24, PSMCT16, PSMCT16S) << 15)
                    | ((u64)(rnd() % 4 ? rnd() % 64 : rnd() % 2048) << 32) | ((u64)(rnd() % 4 ? rnd() % 64 : rnd() % 2048) << 43));
    else if (r < 6) PRIV(0x80 + n * 0x20, (u64)(rnd() % 40) | ((u64)(rnd() % 40) << 12) | ((u64)(rnd() % 3) << 23) | ((u64)(rnd() % 2) << 27)
                    | ((u64)(1 + rnd() % 200) << 32) | ((u64)(1 + rnd() % 150) << 44));
    else if (r == 6) PRIV(0x00, (u64)PICK(0, 1, 2, 3, 3, 3) | ((u64)(rnd() % 8) << 5) | ((u64)(rnd() % 256) << 8));
    else if (rnd() & 1) PRIV(0x20, rnd() % 4); else PRIV(0xe0, rnd() & 0xffffff);
}
/* one run of the same operations. always: a new picture at every VBLANK, for the others to match */
static int kept_run(u32 seed, int mode, int always, int *kept, u64 *read) {
    static u8 px[8192], back[4096];
    int v = 0, bad = 0;
    gsvk_sync(); gs_reset(); g_gsvk = mode; gsvk_upload();
    rng = seed; movie_on = 0; *kept = 0; *read = 0;
    PRIV(0x00, 3 | (0x60 << 8)); PRIV(0x20, 2); PRIV(0x70, 1ull << 9); PRIV(0x90, (1ull << 9) | 2); PRIV(0xe0, 0);
    PRIV(0x80, (63ull << 32) | (63ull << 44)); PRIV(0xa0, (63ull << 32) | (63ull << 44));
    for (int op = 0; op < KEPT_OPS; op++) {
        const u32 r = rnd() % 32;
        if (r < 5) rand_draw(); else if (r < 7) rand_run(); else if (r < 9) rand_upload(); else if (r < 11) rand_copy();
        else if (r < 17) rand_display();
        else if (r == 17) AD(0x06, (u64)rand_block() | (1ull << 14) | ((u64)PSMT8 << 20) | ((u64)rand_block() << 37) | (1ull << 61));   /* only a palette */
        else if (r == 18) movie_on = rnd() % 3 == 0;
        else if (r == 19) {             /* the game reads GS memory back */
            AD(0x50, (u64)rand_block() | (1ull << 16), 0x51, 0, 0x52, 32 | (32ull << 32), 0x53, 1);
            gif_read_local(back, sizeof back / 16);
            for (size_t i = 0; i < sizeof back; i++) *read = (*read ^ back[i]) * 0x100000001b3ull;
        } else if (r == 20) { gsvk_sync(); mem_flip = (u8)(1 + rnd() % 255); gs_mem_state(flip_io); if (g_gsvk) gsvk_upload(); }
        else if (r == 21) gsvk_sync();
        const int split = r == 22;      /* an upload with this operation's VBLANKs in its middle */
        if (split) {
            for (u32 i = 0; i < sizeof px; i++) px[i] = (u8)rnd();
            AD(0x50, ((u64)rand_block() << 32) | (1ull << 48), 0x51, 0, 0x52, 64 | (32ull << 32), 0x53, 0);
            gs_xfer_write(px, 2048);
        }
        for (u32 n = rnd() % 4; n; n--, v++) {
            const u8 *was = presented; const int before = presented_n;
            u32 old = 0;
            const u32 mark = 0x00c0ffee;    /* as in built() */
            if (was) { memcpy(&old, was, 4); memcpy((u8 *)was, &mark, 4); }
            if (always) gs_touched();
            gs_vsync();
            u64 sum = 0;
            if (presented_n != before) {
                if (!memcmp(presented, &mark, 4)) { ++*kept; memcpy((u8 *)presented, &old, 4); }
                sum = (u64)presented_w << 32 | (u32)presented_h | 1ull << 63;
                for (size_t i = 0; i < (size_t)presented_w * presented_h * 4; i++) sum = (sum ^ presented[i]) * 0x100000001b3ull;
            } else if (was) memcpy((u8 *)was, &old, 4);
            if (always) shown_hash[v] = sum;
            else if (shown_hash[v] != sum && bad++ < 3) printf("gsvk_test: kept random seed %u (%s): operation %d (%u), VBLANK %d: another picture\n", seed, mode ? "vk" : "software", op, r, v);
        }
        if (split) gs_xfer_write(px + 2048, sizeof px - 2048);
    }
    movie_on = 0; gsvk_sync();
    return bad;
}
static void cases_kept_random(void) {
    const char *e = getenv("GSVK_SEED"), *c = getenv("KEPT_SEEDS");
    const u32 rng0 = rng, first = e ? (u32)strtoul(e, NULL, 0) : 1u, seeds = c ? (u32)strtoul(c, NULL, 0) : 4u;
    int bad = 0, kept_all = 0;
    for (u32 seed = first; seed < first + seeds; seed++) {
        int none, soft, vk; u64 want, got[2];
        kept_run(seed, 0, 1, &none, &want);
        bad += kept_run(seed, 0, 0, &soft, &got[0]);
        bad += kept_run(seed, 1, 0, &vk, &got[1]);
        if (got[0] != want || got[1] != want) { bad++; printf("gsvk_test: kept random seed %u: the game read something else back\n", seed); }
        if (none || soft != vk || !soft) { bad++; printf("gsvk_test: kept random seed %u: %d, %d and %d pictures kept, want none, some and as many\n", seed, none, soft, vk); }
        kept_all += soft;
    }
    gs_reset(); g_gsvk = 2; gsvk_upload();              /* the other cases go on in check mode */
    PRIV(0x00, 0); PRIV(0x20, 3); rng = rng0;
    cases++; fails += bad != 0;
    printf("gsvk_test: kept random %s (%d pictures kept)\n", bad ? "FAIL" : "ok", kept_all);
}
static void cases_display(void) {
    if (!&g_gs_touched) printf("gsvk_test: touched left out: this runtime has no gs_touched\n");
    else {
        static const u32 px[64];
        int bad = 0;
#define TOUCHES(want, name, ...) do { g_gs_touched = 0; __VA_ARGS__; \
            if (g_gs_touched != (want)) { bad++; printf("gsvk_test: %s %s gs_touched\n", name, (want) ? "didn't call" : "called"); } } while (0)
        frame(0, 1, 63, 63);
        gsvk_sync();
        TOUCHES(0, "a register write", AD(0x00, 6, 0x01, 0x80102030));
        TOUCHES(0, "a VBLANK", gs_vsync());
        TOUCHES(1, "a draw", AD(0x05, (u64)OFS | ((u64)OFS << 16), 0x05, (u64)(OFS + 64 * 16) | ((u64)(OFS + 64 * 16) << 16)));
        TOUCHES(1, "an upload", upload(0, 1, PSMCT32, 0, 0, 8, 8, (const u8 *)px, sizeof px));
        TOUCHES(1, "a local copy", copy(0, 1, 0, 0, 0, 1, 32, 0, 32, 32));
        TOUCHES(1, "loading a state", gs_mem_state(no_io));
        gsvk_sync();
        TOUCHES(1, "gsvk_upload", gsvk_upload());
        TOUCHES(1, "gs_mem_reset", gs_mem_reset());
        TOUCHES(1, "gs_reset", gs_reset());
        gsvk_upload();                  /* the reset cleared the CPU's memory only */
#undef TOUCHES
        cases++; fails += bad != 0;
        printf("gsvk_test: touched %s\n", bad ? "FAIL" : "ok");
        cases_kept();
        cases_kept_random();
    }
}
