/* gsvk_test.c's cases for uploads (gs_mem.c gs_xfer_write, gs_vk.c gsvk_write, gs_write.comp). Included by gsvk_test.c, after its
   helpers. Each upload runs in check mode, then again from the same memory with the GPU alone (PS2_GS=vk's way, which steps
   through the rectangle by itself): that must leave the same memory and the same transfer state.
     up FORMAT    every format, odd widths and places: in one packet, in many, in 8-byte register writes
     up alias     rectangles wider than their buffer, longer than a serial command may be (4,096 pixels)
     up wrap      past 2048 across and down, past 4 MB, and 4 MB round onto itself
     up change    TRXREG or the format changed halfway, the position then inside, right of or below the new rectangle
     up long      uploads that a small MAX_DATA must split (gsvk.mk small)
     up random    all of it mixed
     up between   draws, copies, syncs and register writes between the packets of one upload */
void gs_mem_state(void (*io)(void *p, size_t n)) __attribute__((weak));      /* weak: older runtimes lack these */
extern u32 g_gsvk_serial_most __attribute__((weak));
typedef struct Up { u32 bp, bw, psm, x, y, w, h, step, extra; u64 trxreg, bitblt; } Up;   /* step: qwords a packet, 0: HWREG;
                              extra: qwords after the rectangle's end; trxreg, bitblt: written after half the data (0: not) */
static u32 up_bits(u32 psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}
static void up_send(const u8 *data, u32 qwc, u32 step) {
    if (!step) {
        for (u32 i = 0; i < qwc * 2; i++) { u64 v; memcpy(&v, data + (size_t)i * 8, 8); AD(0x54, v); }
        return;
    }
    static u8 pkt[16 * 8193];
    for (u32 i = 0; i < qwc; i += step) {
        const u32 n = qwc - i < step ? qwc - i : step;
        const u64 t[2] = { tag(n, 1, 0, 0, 2, 0), 0 };
        memcpy(pkt, t, 16); memcpy(pkt + 16, data + (size_t)i * 16, (size_t)n * 16);
        gif_write_path3(pkt, n + 1);
    }
}
static void up_run(const Up *u, u32 seed) {
    static u8 data[16 * 8192];
    u32 qwc = (u32)(((u64)u->w * u->h * up_bits(u->psm) + 127) / 128) + u->extra, r = seed;
    if (qwc > 8192) fatal("gsvk_test: an upload too long");
    for (u32 i = 0; i < qwc * 4; i++) { r = r * 1664525u + 1013904223u; const u32 v = r >> 8 ^ r << 13; memcpy(data + (size_t)i * 4, &v, 4); }
    AD(0x50, ((u64)u->bp << 32) | ((u64)u->bw << 48) | ((u64)u->psm << 56), 0x51, ((u64)u->x << 32) | ((u64)u->y << 48),
       0x52, (u64)u->w | ((u64)u->h << 32), 0x53, 0);
    const u32 half = u->trxreg || u->bitblt ? qwc / 2 : 0;
    up_send(data, half, u->step);
    if (u->trxreg) AD(0x52, u->trxreg);
    if (u->bitblt) AD(0x50, u->bitblt);
    up_send(data + (size_t)half * 16, qwc - half, u->step);
}
static u8 up_state[64]; static u32 up_nstate;
static void up_io(void *p, size_t n) { if (n <= 4) { memcpy(up_state + up_nstate, p, n); up_nstate += (u32)n; } }   /* the transfer's fields, not the memory */
static int up_bad;
static void up_both(const char *name, const Up *u, u32 seed) {
    static u8 was[GS_MEM_SIZE], want[GS_MEM_SIZE];
    u8 state[sizeof up_state];
    const int before = differ_lines;
    memcpy(was, g_gs_mem, GS_MEM_SIZE);
    up_run(u, seed);
    if (gs_mem_state) { up_nstate = 0; gs_mem_state(up_io); memcpy(state, up_state, sizeof state); }
    gsvk_sync();
    int alone = 0;
    memcpy(want, g_gs_mem, GS_MEM_SIZE);
    memcpy(g_gs_mem, was, GS_MEM_SIZE);
    gsvk_upload();
    g_gsvk = 1;
    up_run(u, seed);
    if (gs_mem_state) { up_nstate = 0; gs_mem_state(up_io); if (memcmp(state, up_state, up_nstate)) alone |= 2; }
    gsvk_sync();
    g_gsvk = 2;
    if (memcmp(want, g_gs_mem, GS_MEM_SIZE)) { alone |= 1; memcpy(g_gs_mem, want, GS_MEM_SIZE); gsvk_upload(); }
    if (differ_lines == before && !alone) return;
    if (up_bad++ < 20)
        printf("gsvk_test: %s: block %#x width %u format %#x at %u,%u size %ux%u, step %u, extra %u, trxreg %#llx, bitblt %#llx:%s%s%s\n", name, u->bp, u->bw, u->psm,
               u->x, u->y, u->w, u->h, u->step, u->extra, (unsigned long long)u->trxreg, (unsigned long long)u->bitblt, differ_lines != before ? " check mode differs;" : "",
               alone & 1 ? " the GPU alone draws other pixels;" : "", alone & 2 ? " the GPU alone leaves another transfer state;" : "");
}
static void up_verdict(const char *name) {
    cases++; fails += up_bad != 0;
    printf("gsvk_test: %s %s\n", name, up_bad ? "FAIL" : "ok");
    up_bad = 0;
}

/* one upload in packets of a few qwords, something else between them: whatever draws or copies there must see just the
   pixels sent so far, and the transfer goes on from where it was (a copy ends it) */
static void up_between_run(u32 seed) {
    static u8 data[16 * 512];
    static const u32 psms[13] = { PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH, PSMZ32, PSMZ24, PSMZ16, PSMZ16S };
    rng = seed;
    for (u32 i = 0; i < sizeof data / 4; i++) { const u32 v = rnd(); memcpy(data + (size_t)i * 4, &v, 4); }
    const u32 bp = rand_block(), bw = PICK(1, 1, 2, 4), psm = psms[rnd() % 13], w = 1 + rnd() % 130, h = 8 + rnd() % 100;
    u32 qwc = (w * h * up_bits(psm) + 127) / 128 + 1;
    if (qwc > 512) qwc = 512;
    AD(0x50, ((u64)bp << 32) | ((u64)bw << 48) | ((u64)psm << 56), 0x51, ((u64)(rnd() % 40) << 32) | ((u64)(rnd() % 40) << 48),
       0x52, (u64)w | ((u64)h << 32), 0x53, 0);
    for (u32 i = 0, n; i < qwc; i += n) {
        n = 1 + rnd() % (qwc / 4 + 1);
        if (n > qwc - i) n = qwc - i;
        up_send(data + (size_t)i * 16, n, rnd() % 4 ? n : 0);
        switch (rnd() % 12) {
        case 0: case 1: case 2: rand_draw(); break;
        case 3: case 4: rand_run(); break;
        case 5: case 6:                                 /* the rectangle so far as a sprite's texture */
            frame(0x2000, 2, 127, 127);
            AD(0x06, (u64)bp | ((u64)bw << 14) | ((u64)psm << 20) | (7ull << 26) | (7ull << 30) | (1ull << 34) | (1ull << 35) | (0x20ull << 37) | (1ull << 61), 0x14, 0, 0x08, 0,
               0x00, 6 | 0x10 | 0x100, 0x03, 0, 0x05, (u64)OFS | ((u64)OFS << 16),
               0x03, (u64)(128 * 16) | ((u64)(128 * 16) << 16), 0x05, (u64)(OFS + 128 * 16) | ((u64)(OFS + 128 * 16) << 16));
            break;
        case 7: gsvk_sync(); break;
        case 8: AD(0x51, ((u64)(rnd() % 2048) << 32) | ((u64)(rnd() % 60) << 48)); break;
        case 9: AD(0x50, ((u64)rand_block() << 32) | ((u64)PICK(0, 1, 2, 4) << 48) | ((u64)psms[rnd() % 13] << 56)); break;
        case 10: AD(0x50, ((u64)bp << 32) | ((u64)bw << 48) | ((u64)PICK(PSMCT24, PSMCT24, PSMT4, PSMCT16) << 56), 0x52, (u64)(rnd() % 140) | ((u64)(rnd() % 110) << 32)); break;
        default: if (rnd() % 4 == 0) rand_copy(); break;
        }
    }
}
static void up_between(u32 seed) {
    static u8 was[GS_MEM_SIZE], want[GS_MEM_SIZE];
    u8 state[sizeof up_state];
    const int before = differ_lines;
    const GsState regs = g_gs;
    memcpy(was, g_gs_mem, GS_MEM_SIZE);
    up_between_run(seed);
    if (gs_mem_state) { up_nstate = 0; gs_mem_state(up_io); memcpy(state, up_state, sizeof state); }
    gsvk_sync();
    const GsState after = g_gs;
    memcpy(want, g_gs_mem, GS_MEM_SIZE);
    memcpy(g_gs_mem, was, GS_MEM_SIZE); g_gs = regs;
    gsvk_upload();
    g_gsvk = 1;
    up_between_run(seed);
    int alone = 0;
    if (gs_mem_state) { up_nstate = 0; gs_mem_state(up_io); if (memcmp(state, up_state, up_nstate)) alone |= 2; }
    gsvk_sync();
    g_gsvk = 2;
    if (memcmp(want, g_gs_mem, GS_MEM_SIZE) || memcmp(after.clut, g_gs.clut, sizeof g_gs.clut)) alone |= 1;
    if (alone) { memcpy(g_gs_mem, want, GS_MEM_SIZE); g_gs = after; gsvk_upload(); }
    if (differ_lines == before && !alone) return;
    if (up_bad++ < 20) printf("gsvk_test: between, seed %u:%s%s%s\n", seed, differ_lines != before ? " check mode differs;" : "",
                              alone & 1 ? " the GPU alone draws other pixels;" : "", alone & 2 ? " the GPU alone leaves another transfer state;" : "");
}

static void cases_upload(void) {
    static const struct { u32 psm; const char *name; } fmt[13] = {
        { PSMCT32, "CT32" }, { PSMCT24, "CT24" }, { PSMCT16, "CT16" }, { PSMCT16S, "CT16S" }, { PSMT8, "T8" }, { PSMT4, "T4" }, { PSMT8H, "T8H" },
        { PSMT4HL, "T4HL" }, { PSMT4HH, "T4HH" }, { PSMZ32, "Z32" }, { PSMZ24, "Z24" }, { PSMZ16, "Z16" }, { PSMZ16S, "Z16S" } };
    static const u32 steps[4] = { 8192, 7, 1, 0 };
    char name[32];
    gsvk_sync();
    for (u32 f = 0; f < 13; f++) {
        for (u32 k = 0; k < 4; k++) {
            const u32 psm = fmt[f].psm;
            up_both("odd size", &(Up){ 0x1000, 4, psm, 5, 3, 37 + k * 2, 29, steps[k], 0, 0, 0 }, 1 + k);
            up_both("extra data", &(Up){ 0x1007, 2, psm, 64, 0, 33, 9, steps[k], 3, 0, 0 }, 11 + k);
            up_both("one across", &(Up){ 0x1000, 2, psm, 127, 1, 1, 21, steps[k], 1, 0, 0 }, 21 + k);
        }
        snprintf(name, sizeof name, "up %s", fmt[f].name); up_verdict(name);
    }

    static const Up alias[6] = { { 0x1000, 1, PSMT4, 0, 0, 201, 150, 8192, 0, 0, 0 }, { 0x1000, 1, PSMT8, 3, 0, 201, 80, 8192, 0, 0, 0 },
        { 0x1000, 2, PSMT8, 0, 5, 135, 120, 100, 0, 0, 0 }, { 0x1000, 1, PSMT4HH, 0, 0, 101, 90, 8192, 0, 0, 0 }, { 0x1000, 1, PSMT8H, 0, 0, 101, 90, 8192, 0, 0, 0 },
        { 0x1000, 1, PSMCT16, 0, 0, 101, 150, 8192, 0, 0, 0 } };
    for (u32 i = 0; i < 6; i++) up_both("alias", &alias[i], 31 + i);
    if (&g_gsvk_serial_most && (!g_gsvk_serial_most || g_gsvk_serial_most > 4096)) {      /* one long command could reach a GPU timeout */
        up_bad++; printf("gsvk_test: alias: %u pixels in one serial command, want 1 to 4096\n", g_gsvk_serial_most);
    }
    up_verdict("up alias");

    for (u32 f = 0; f < 13; f++) {
        up_both("across 2048", &(Up){ 0x1000, 32, fmt[f].psm, 2037, 2, 27, 9, 8192, 0, 0, 0 }, 41 + f);
        up_both("down 2048", &(Up){ 0x1000, 1, fmt[f].psm, 2, 2041, 27, 15, 8192, 0, 0, 0 }, 61 + f);
        up_both("past 4 MB", &(Up){ 0x3FE0, 1, fmt[f].psm, 0, 0, 61, 140, 8192, 0, 0, 0 }, 81 + f);
    }
    up_both("4 MB round", &(Up){ 0x40, 32, PSMCT32, 1, 0, 9, 544, 8192, 0, 0, 0 }, 100);
    up_verdict("up wrap");

    for (u32 f = 0; f < 13; f++) {
        static const u32 to[9][2] = { { 10, 40 }, { 60, 40 }, { 37, 5 }, { 64, 3 }, { 3, 2 }, { 0, 40 }, { 40, 0 }, { 0, 0 }, { 1, 1 } };
        for (u32 i = 0; i < 9; i++)     /* 37 x 27, then to[i]; TRXREG's unused bit 63 tells 0 x 0 from no change */
            up_both("TRXREG", &(Up){ 0x1000, 2, fmt[f].psm, 5, 3, 37, 27, steps[i % 4], 0, to[i][0] | ((u64)to[i][1] << 32) | 1ull << 63, 0 }, 101 + f + i);
        const u32 g = (f + 1) % 13;
        up_both("format", &(Up){ 0x1000, 2, fmt[f].psm, 5, 3, 37, 27, 1, 0, 0, (0x1100ull << 32) | (2ull << 48) | ((u64)fmt[g].psm << 56) }, 131 + f);
    }
    up_verdict("up change");

    up_both("long", &(Up){ 0x1000, 8, PSMT4, 0, 0, 511, 500, 8192, 0, 0, 0 }, 141);
    up_both("long", &(Up){ 0x1000, 8, PSMT8, 1, 1, 511, 250, 8192, 0, 0, 0 }, 142);
    up_both("long", &(Up){ 0x1000, 8, PSMCT16S, 0, 0, 333, 190, 8192, 0, 0, 0 }, 143);
    up_both("long", &(Up){ 0x1000, 8, PSMCT24, 0, 0, 333, 130, 8192, 0, 0, 0 }, 144);
    up_both("long", &(Up){ 0x1000, 8, PSMCT32, 0, 0, 211, 150, 8192, 0, 0, 0 }, 145);
    up_verdict("up long");

    const u32 rng_was = rng;
    rng = 77;
    for (u32 i = 0; i < 300; i++) {
        const u32 psm = fmt[rnd() % 13].psm;
        Up u = { rnd() % 2 ? rand_block() : rnd() % 0x4000, PICK(0, 1, 1, 2, 3, 4, 10, 32), psm, rnd() % 8 ? rnd() % 200 : rnd() % 2048, rnd() % 8 ? rnd() % 200 : rnd() % 2048,
                 1 + rnd() % (rnd() % 4 ? 70 : 250), 1 + rnd() % (rnd() % 4 ? 40 : 100), PICK(8192, 8192, 1, 3, 50, 0), rnd() % 3, 0, 0 };
        if (!u.step) { u.w = 1 + u.w % 40; u.h = 1 + u.h % 20; }
        if (rnd() % 4 == 0) u.trxreg = (rnd() % 120) | ((u64)(rnd() % 60) << 32) | 1ull << 63;
        if (rnd() % 8 == 0) u.bitblt = ((u64)rand_block() << 32) | ((u64)PICK(1, 2, 4) << 48) | ((u64)fmt[rnd() % 13].psm << 56);
        up_both("random", &u, rnd());
    }
    up_verdict("up random");
    for (u32 i = 0; i < 300; i++) up_between(1000 + i);
    rng = rng_was;
    up_verdict("up between");
}
