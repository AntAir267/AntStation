/* PS1 layer: unit checks of the hardware model (make -f ps1/tests/ps1.mk hw-check). Our own code.
   DMA6 cases are ps1-tests' dma/otc-test assertions (MIT, Copyright (c) 2020 Jakub Czekanski) written against the
   registers directly; the rest are worked out from psx-spx's register descriptions. */
#include <math.h>
#include <unistd.h>
#include "gpu.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void adv(s64 n) {                 /* time passes in small steps, events run as the CPU's safe points would */
    while (n > 0) {
        const s64 k = n < 64 ? n : 64;
        ps1_cpu.cycles += k;
        n -= k;
        if (ps1_cpu.cycles >= ps1_cpu.next_event) ps1_event(&ps1_cpu);
    }
}
static u32 rd(u32 a) { return ps1_read32(a); }
static void wr(u32 a, u32 v) { ps1_write32(a, v); }
static u32 ram(u32 a) { return RD32(a); }

#define CH6 0x1f8010e0u
static void otc(u32 addr, u32 n, u32 chcr) {
    wr(CH6, addr); wr(CH6 + 4, n); wr(CH6 + 8, chcr);
}
static void fill4(u32 a) { for (u32 i = 0; i < 4; i++) WR32(a + 4 * i, 0x11111111u * (i + 1)); }

static void dma_checks(void) {
    const u32 b = 0x80100000u;
    const u32 OTC = 0x11000002u;                       /* start + trigger, backward step */
    wr(0x1f8010f0, 0x0fedcba9u | 0x08000000u);         /* DPCR: every channel on */
    fill4(b); otc(b + 12, 4, OTC);
    CHECK(ram(b + 12) == ((b + 8) & 0xffffff) && ram(b + 8) == ((b + 4) & 0xffffff) && ram(b + 4) == (b & 0xffffff) && ram(b) == 0xffffff,
          "OTC standard: %08x %08x %08x %08x", ram(b), ram(b + 4), ram(b + 8), ram(b + 12));
    /* size 0 = 0x10000 words */
    const u32 big = 0x80120000u;
    otc(big + 4 * 0xffff, 0, OTC);
    CHECK(ram(big + 4 * 0xffff) == ((big + 4 * 0xfffe) & 0xffffff) && ram(big) == 0xffffff, "OTC size 0 is 0x10000 words");
    fill4(b); otc(b, 1, 0x01000002u);
    CHECK(ram(b) == 0x11111111u, "OTC without the trigger bit doesn't start");
    fill4(b); otc(b, 1, 0x10000002u);
    CHECK(ram(b) == 0x11111111u, "OTC without the start bit doesn't start");
    fill4(b); otc(b + 12, 4, OTC | 1);
    CHECK(ram(b) == 0xffffff && ram(b + 12) == ((b + 8) & 0xffffff), "OTC ignores 'from RAM'");
    fill4(b); otc(b + 12, 4, OTC & ~2u);
    CHECK(ram(b) == 0xffffff, "OTC ignores 'forward'");
    for (u32 sync = 1; sync < 4; sync++) { fill4(b); otc(b + 12, 4, OTC | (sync << 9)); CHECK(ram(b) == 0xffffff, "OTC sync mode %u", sync); }
    wr(CH6 + 8, 0x70770703u);
    CHECK(rd(CH6 + 8) == 0x50000002u, "OTC CHCR writable bits: %08x", rd(CH6 + 8));
    wr(CH6 + 8, 0);
    CHECK(rd(CH6 + 8) == 2, "OTC CHCR bit 1 reads 1: %08x", rd(CH6 + 8));
    wr(CH6 + 8, 0x8e88f8fcu);
    CHECK(rd(CH6 + 8) == 2, "OTC CHCR unused bits read 0: %08x", rd(CH6 + 8));
    otc(0x80140000u + 4 * 0x7fff, 0x8000, OTC);
    CHECK(rd(CH6 + 8) == 2, "OTC CHCR after a transfer: %08x", rd(CH6 + 8));
    wr(0x1f8010f0, rd(0x1f8010f0) & ~0x08000000u);
    fill4(b); otc(b + 12, 4, OTC);
    CHECK(ram(b + 12) == 0x44444444u && ram(b) == 0x11111111u, "OTC with its DPCR enable off doesn't run");
    wr(0x1f8010f0, rd(0x1f8010f0) | 0x08000000u);
    CHECK(ram(b) == 0xffffff, "... and runs once enabled");
    /* DICR: channel 6 enabled + master -> flag, bit 31, IRQ3; writing 1 clears the flag */
    irq_stat = 0;
    wr(0x1f8010f4, 0x00c00000u);
    otc(b + 12, 4, OTC);
    CHECK((rd(0x1f8010f4) & 0xc0000000u) == 0xc0000000u, "DICR flag 6 and bit 31 after the transfer: %08x", rd(0x1f8010f4));
    CHECK(irq_stat & (1u << IRQ_DMA), "IRQ3 raised");
    wr(0x1f8010f4, 0x40c00000u);
    CHECK(!(rd(0x1f8010f4) & 0xc0000000u), "DICR flag cleared by writing 1: %08x", rd(0x1f8010f4));
    wr(0x1f8010f4, 0);
}

static void timer_checks(void) {
    /* timer 0, system clock, target 1000, reset at target, IRQ at target, repeat */
    irq_stat = 0;
    wr(0x1f801104, 0x0058);
    wr(0x1f801108, 1000);
    wr(0x1f801100, 0);
    adv(500);
    CHECK(rd(0x1f801100) == 500, "timer 0 after 500 cycles: %u", rd(0x1f801100));
    adv(600);
    CHECK(rd(0x1f801100) == 99, "timer 0 wraps at target+1: %u (want 99)", rd(0x1f801100));
    CHECK(irq_stat & (1u << IRQ_T0), "timer 0 IRQ at target");
    u32 m = rd(0x1f801104);
    CHECK(m & 0x800, "mode: reached target bit");
    m = rd(0x1f801104);
    CHECK(!(m & 0x800), "mode read cleared it");
    irq_stat = 0;
    adv(1001 * 3);
    CHECK(irq_stat & (1u << IRQ_T0), "repeat IRQ");
    /* one-shot: IRQ once until the mode is written */
    wr(0x1f801104, 0x0018);
    wr(0x1f801108, 100);
    irq_stat = 0; adv(150);
    CHECK(irq_stat & (1u << IRQ_T0), "one-shot first IRQ");
    irq_stat = 0; adv(300);
    CHECK(!(irq_stat & (1u << IRQ_T0)), "one-shot: no second IRQ");
    /* free run to 0xffff */
    wr(0x1f801104, 0x0020);
    irq_stat = 0; adv(65536 + 10);
    CHECK(irq_stat & (1u << IRQ_T0), "IRQ at 0xffff");
    CHECK(rd(0x1f801100) == 10, "wrapped at 0x10000: %u", rd(0x1f801100));
    wr(0x1f801104, 0);
    /* timer 2: system clock / 8 */
    wr(0x1f801124, 0x0200);
    adv(8000);
    CHECK(rd(0x1f801120) == 1000, "timer 2 / 8: %u after 8000 cycles", rd(0x1f801120));
    /* timer 2 sync mode 0 (stop) */
    wr(0x1f801124, 0x0001);
    adv(5000);
    CHECK(rd(0x1f801120) == 0, "timer 2 sync 0 stops: %u", rd(0x1f801120));
    /* timer 1: hblank: one field = 263 lines (ps1-tests timers/psx.log: 263 per frame) */
    wr(0x1f801114, 0x0100);
    const s64 t0 = ps1_cpu.cycles;
    adv((s64)(PS1_LINE_CYCLES * PS1_LINES));
    const u32 h = rd(0x1f801110);
    CHECK(h >= 262 && h <= 264, "timer 1 hblanks per field: %u (%lld cycles)", h, (long long)(ps1_cpu.cycles - t0));
    /* timer 0 dot clock at 320 wide: ps1-tests' psx.log has 983 for a 5000-cycle delay -> 5.08 cycles per dot */
    gpu_gp1(0x08000001u);
    wr(0x1f801104, 0x0100);
    adv(5000);
    const u32 d = rd(0x1f801100);
    CHECK(d >= 975 && d <= 995, "timer 0 dot clock (320 wide): %u dots in 5000 cycles", d);
    wr(0x1f801104, 0);
    wr(0x1f801114, 0);
    wr(0x1f801124, 0);
}

static void irq_checks(void) {
    irq_stat = 0;
    const int f = ps1_frames;
    adv((s64)(PS1_LINE_CYCLES * PS1_LINES) + 10);
    CHECK(ps1_frames == f + 1, "one field: %d -> %d", f, ps1_frames);
    CHECK(irq_stat & 1, "VBLANK in I_STAT");
    wr(0x1f801070, ~1u);
    CHECK(!(irq_stat & 1), "I_STAT acknowledge by writing 0");
    const u32 s0 = gpu_read(0x1f801814);
    adv((s64)(PS1_LINE_CYCLES * PS1_LINES));
    CHECK(((gpu_read(0x1f801814) ^ s0) >> 31) == 1, "GPUSTAT bit 31 alternates each field");
    wr(0x1f801074, 0xffffffffu);
    CHECK(rd(0x1f801074) == 0x7ff, "I_MASK 11 bits: %03x", rd(0x1f801074));
    wr(0x1f801074, 0);
}

static void gpu_checks(void) {
    /* CPU -> VRAM: 2x2 at (10, 20) */
    gpu_gp0(0xa0000000u); gpu_gp0((20u << 16) | 10); gpu_gp0((2u << 16) | 2);
    gpu_gp0(0x22221111u); gpu_gp0(0x44443333u);
    CHECK(gpu_vram[20 * 1024 + 10] == 0x1111 && gpu_vram[21 * 1024 + 11] == 0x4444, "CPU->VRAM lands in VRAM");
    /* a command right after the upload parses: fill (0x02) 16x1 at (0,0) */
    gpu_gp0(0x02ffffffu); gpu_gp0(0); gpu_gp0((1u << 16) | 16);
    CHECK(gpu_vram[0] == 0x7fff && gpu_vram[15] == 0x7fff, "fill after an upload: %04x", gpu_vram[0]);
    /* VRAM -> CPU reads back */
    gpu_gp0(0xc0000000u); gpu_gp0((20u << 16) | 10); gpu_gp0((2u << 16) | 2);
    const u32 r0 = gpu_read(0x1f801810), r1 = gpu_read(0x1f801810);
    CHECK(r0 == 0x22221111u && r1 == 0x44443333u, "VRAM->CPU: %08x %08x", r0, r1);
    /* a polyline ends at its terminator, then a 1-word command is a command again */
    gpu_gp0(0x48ffffffu); gpu_gp0(0); gpu_gp0(0x00100010u); gpu_gp0(0x00200020u); gpu_gp0(0x55555555u);
    gpu_gp0(0xe6000001u);
    CHECK(gpu_read(0x1f801814) & 0x800, "polyline terminator then GP0(E6) mask bit -> GPUSTAT bit 11");
    gpu_gp0(0xe6000000u);
    gpu_gp1(0x10000007u);
    CHECK(gpu_read(0x1f801810) == 2, "GP1(10h) version query");
}

/* a polyline's end mark counts only as a vertex's first word, from the third vertex on */
static void polyline_checks(void) {
    gpu_gp0(0xe6000000u);
    /* shaded: the second colour and a vertex that look like the mark */
    gpu_gp0(0x58ffffffu); gpu_gp0(0); gpu_gp0(0x50005000u); gpu_gp0(0x50005000u); gpu_gp0(0x00ffffffu); gpu_gp0(0x50005000u);
    gpu_gp0(0xe6000001u);                                               /* still inside the line: a colour */
    CHECK(!(gpu_read(0x1f801814) & 0x800), "shaded polyline: its data doesn't end it");
    gpu_gp0(0); gpu_gp0(0x55555555u);
    gpu_gp0(0xe6000001u);
    CHECK(gpu_read(0x1f801814) & 0x800, "shaded polyline: the mark where a colour goes ends it");
    gpu_gp0(0xe6000000u);
    gpu_gp0(0x48ffffffu); gpu_gp0(0x50005000u); gpu_gp0(0x50005000u); gpu_gp0(0x55555555u); gpu_gp0(0xe6000001u);
    CHECK(gpu_read(0x1f801814) & 0x800, "flat polyline: two vertices, then the mark");
    gpu_gp0(0xe6000000u);
}

/* PAL (GP1(08h) bit 3): 314 lines of 2168.24 cycles a field, NTSC again after */
static void pal_checks(void) {
    gpu_gp1(0x08000008u);
    int f = ps1_frames;
    while (ps1_frames == f) adv(64);                                    /* the field under way still has its old length */
    f = ps1_frames;
    const s64 t0 = ps1_cpu.cycles;
    while (ps1_frames < f + 10) adv(64);
    const double pal = (double)(ps1_cpu.cycles - t0) / 10;
    CHECK(fabs(pal - 314 * 2168.24) < 20, "a PAL field: %.0f cycles", pal);
    gpu_gp1(0x08000000u);
    f = ps1_frames;
    while (ps1_frames == f) adv(64);
    const s64 t1 = ps1_cpu.cycles;
    f = ps1_frames;
    while (ps1_frames < f + 10) adv(64);
    CHECK(fabs((double)(ps1_cpu.cycles - t1) / 10 - PS1_LINES * PS1_LINE_CYCLES) < 20, "an NTSC field again");
}

/* ---------------------------------------------------------------- the BIOS: threads, nested interrupts */
static u32 b0(u32 n, u32 a0, u32 a1, u32 a2) {
    CPU *c = &ps1_cpu;
    c->r[4] = a0; c->r[5] = a1; c->r[6] = a2; c->r[9] = n; c->r[31] = 0xbfc00000u;
    guest_fn(0xb0)(c);
    return c->r[2];
}
static void put(u32 at, const u32 *w, int n) { for (int i = 0; i < n; i++) WR32(at + 4 * (u32)i, w[i]); }
#define LI(r, v) (0x24000000u | (r) << 16 | ((v) & 0xffff))
#define LUI(r, v) (0x3c000000u | (r) << 16 | (v))
#define SW(r, o, b) (0xac000000u | (b) << 21 | (r) << 16 | (o))
#define CHANGE_TH0 LUI(4, 0xff00), LI(9, 0x10), LI(10, 0xb0), 0x0140f809u, 0
static void thread_checks(void) {
    CPU *c = &ps1_cpu;
    const u32 at = 0x80110000u, out = 0x80111000u;
    bios_init();
    /* stores a mark, changes to thread 0, goes on where it was, stores its sp and its s0, changes back again */
    const u32 code[] = { LUI(16, 0x8011), LI(8, 0x55), SW(8, 0x1000, 16), CHANGE_TH0, SW(29, 0x1004, 16), SW(28, 0x1008, 16), CHANGE_TH0 };
    put(at, code, sizeof code / 4);
    WR32(out, 0); WR32(out + 4, 0);
    const u32 h = b0(0x0e, at, 0x80120000u, 0x80130000u);
    CHECK(h == 0xff000001u, "OpenTh: %08x", h);
    c->r[16] = 0x1234; c->r[29] = 0x801f0000u;
    const u32 r1 = b0(0x10, h, 0, 0);
    CHECK(r1 == 1 && RD32(out) == 0x55 && !RD32(out + 4), "ChangeTh runs the thread up to its own ChangeTh: %u, %x", r1, RD32(out));
    CHECK(c->r[16] == 0x1234 && c->r[29] == 0x801f0000u, "thread 0's registers are back: s0 %x sp %x", c->r[16], c->r[29]);
    b0(0x10, h, 0, 0);
    CHECK(RD32(out + 4) == 0x80120000u && RD32(out + 8) == 0x80130000u, "the thread goes on with its own sp and gp: %x %x", RD32(out + 4), RD32(out + 8));
    CHECK(b0(0x0f, h, 0, 0) == 1 && b0(0x10, h, 0, 0) == 0, "a closed thread can't be changed to");
    CHECK(b0(0x0e, at, 0, 0) == h && b0(0x0e, at, 0, 0) == 0xff000002u && b0(0x0e, at, 0, 0) == 0xff000003u && b0(0x0e, at, 0, 0) == 0xffffffffu,
          "four threads and no more");
}
/* a VBLANK event's callback turns interrupts on and waits for the next VBLANK, whose own callback run only counts */
static void nested_irq_checks(void) {
    CPU *c = &ps1_cpu;
    const u32 at = 0x80110000u, out = 0x80111000u;
    bios_init();
    const u32 code[] = {
        LUI(8, 0x8011), 0x8d090000u | 0x1000, 0, 0x25290001u, SW(9, 0x1000, 8),      /* count++ */
        LI(10, 2), 0x112a000cu, 0,                                                   /* beq count, 2: done */
        LUI(11, 0x1f80), LI(12, (u32)-2), SW(12, 0x1070, 11),                         /* acknowledge this VBLANK */
        LI(4, 2), 0x0000000cu, 0,                                                    /* ExitCriticalSection */
        0x8d090000u | 0x1000, 0, 0x112a0002u, 0, 0x1000fffbu,                          /* wait until count is 2 */
        0, 0x03e00008u, 0 };
    put(at, code, sizeof code / 4);
    WR32(out, 0);
    irq_stat = 0; irq_mask = 1;
    c->r[7] = at;                                                                     /* the callback is the 4th argument */
    const u32 e = b0(0x08, 0xf0000001u, 0x1000, 0x1000);
    CHECK(e != 0xffffffffu, "OpenEvent");
    b0(0x0c, e, 0, 0);
    c->r[16] = 0xabcd; c->r[29] = 0x801f0000u;
    const int f = ps1_frames;
    c->cop0[12] = 0x401;
    adv((s64)(PS1_LINE_CYCLES * PS1_LINES) + 100);
    c->cop0[12] = 0;
    CHECK(RD32(out) == 2 && ps1_frames >= f + 2, "a VBLANK inside the VBLANK handler: %u, %d fields", RD32(out), ps1_frames - f);
    CHECK(c->r[16] == 0xabcd && c->r[29] == 0x801f0000u && !bios_in_exception, "the interrupted registers are back: %x %x", c->r[16], c->r[29]);
    irq_mask = 0; irq_stat = 0;
}

/* ---------------------------------------------------------------- Stage 3: drawing, by psx-spx's rules */
#define VR(x, y) gpu_vram[(y) * 1024 + (x)]
static void g0(u32 w) { gpu_gp0(w); }
static void draw_reset(void) {
    gpu_gp1(0); g0(0xe3000000u); g0(0xe4000000u | (511u << 10) | 1023u); g0(0xe5000000u);
    memset(gpu_vram, 0, sizeof gpu_vram);
}
static int count_set(int x0, int y0, int x1, int y1) {
    int n = 0;
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) n += VR(x, y) != 0;
    return n;
}

static void draw_checks(void) {
    draw_reset();
    /* flat triangle (0,0) (4,0) (0,4): top-left rule, spans [left, right): 4+3+2+1 pixels */
    g0(0x20ffffffu); g0(0); g0(4); g0(4u << 16);
    CHECK(count_set(0, 0, 8, 8) == 10 && VR(3, 0) && !VR(3, 1) && !VR(0, 4), "flat triangle covers 10 pixels: %d", count_set(0, 0, 8, 8));
    CHECK(VR(0, 0) == 0x7fff, "flat white -> 7fff: %04x", VR(0, 0));
    /* a quad is two triangles: 4x4 square from (10,10) covers 16 pixels */
    g0(0x28000080u); g0(10 | 10u << 16); g0(14 | 10u << 16); g0(10 | 14u << 16); g0(14 | 14u << 16);
    CHECK(count_set(8, 8, 20, 20) == 16 && VR(10, 10) == 0x0010, "4x4 quad: %d pixels, %04x", count_set(8, 8, 20, 20), VR(10, 10));
    /* semi-transparency on a rectangle: background r=16, front 64 (r 8): modes 0-3 -> 12, 24, 8, 18 */
    static const int want[4] = { 12, 24, 8, 18 };
    for (int m = 0; m < 4; m++) {
        VR(100 + m, 0) = 16;
        g0(0xe1000000u | (u32)m << 5);
        g0(0x62000040u); g0(100u + (u32)m); g0(1 | 1u << 16);
        CHECK((VR(100 + m, 0) & 31) == want[m], "semi-transparency mode %d: %d (want %d)", m, VR(100 + m, 0) & 31, want[m]);
    }
    g0(0xe1000000u);
    /* mask: check bit set -> a pixel with bit 15 stays; set bit -> written pixels get bit 15 */
    VR(200, 0) = 0x8001;
    g0(0xe6000002u); g0(0x60ffffffu); g0(200); g0(2 | 1u << 16);
    CHECK(VR(200, 0) == 0x8001 && VR(201, 0) == 0x7fff, "mask check: %04x %04x", VR(200, 0), VR(201, 0));
    g0(0xe6000001u); g0(0x60ffffffu); g0(202); g0(1 | 1u << 16);
    CHECK(VR(202, 0) == 0xffff, "set-mask bit: %04x", VR(202, 0));
    g0(0xe6000000u);
    /* 4-bit texture through a CLUT: page x 64, texel u=1 is index 3 -> CLUT (0,500)[3] */
    VR(64, 0) = 0x0030; VR(3, 500) = 0x7c00;
    g0(0xe1000001u);                                      /* tp x 64, 4-bit */
    g0(0x65000000u); g0(300); g0(1 | (500u << 6) << 16); g0(1 | 1u << 16);
    CHECK(VR(300, 0) == 0x7c00, "4-bit CLUT texel: %04x", VR(300, 0));
    /* 8-bit: u=1 is the high byte of the first halfword */
    VR(64, 1) = 0x0500; VR(5, 501) = 0x03e0;
    g0(0xe1000081u);
    g0(0x65000000u); g0(301); g0(1 | 1u << 8 | (501u << 6) << 16); g0(1 | 1u << 16);
    CHECK(VR(301, 0) == 0x03e0, "8-bit CLUT texel: %04x", VR(301, 0));
    /* texel 0 is transparent */
    VR(302, 0) = 0x1234; VR(65, 2) = 0;
    g0(0xe1000101u); g0(0x65000000u); g0(302); g0(1 | 2u << 8); g0(1 | 1u << 16);
    CHECK(VR(302, 0) == 0x1234, "texel 0 isn't drawn: %04x", VR(302, 0));
    /* modulation of a 15-bit texel r=16: colour 0x80 -> 16, 0x40 -> 8, 0xff -> 31 */
    VR(64, 3) = 16;
    static const u32 col[3] = { 0x80, 0x40, 0xff };
    static const int mod[3] = { 16, 8, 31 };
    for (int i = 0; i < 3; i++) {
        g0(0x64000000u | col[i]); g0(310u + (u32)i); g0(0 | 3u << 8); g0(1 | 1u << 16);
        CHECK((VR(310 + i, 0) & 31) == mod[i], "modulation by %02x: %d (want %d)", col[i], VR(310 + i, 0) & 31, mod[i]);
    }
    /* texture window: mask 1, offset 1 -> u 3 reads texel 11 */
    VR(64 + 11, 4) = 0x0011;
    g0(0xe2000000u | 1u | 1u << 10);
    g0(0x65000000u); g0(320); g0(3 | 4u << 8); g0(1 | 1u << 16);
    CHECK(VR(320, 0) == 0x0011, "texture window: %04x", VR(320, 0));
    g0(0xe2000000u);
    /* rectangle x-flip (E1 bit 12): from u0 + 1 down (ps1-tests texture-flip's console picture) */
    VR(64 + 6, 5) = 0x0006; VR(64 + 5, 5) = 0x0005;
    g0(0xe1001101u);
    g0(0x65000000u); g0(330); g0(5 | 5u << 8); g0(2 | 1u << 16);
    CHECK(VR(330, 0) == 6 && VR(331, 0) == 5, "x-flip: %04x %04x", VR(330, 0), VR(331, 0));
    g0(0xe1000000u);
    /* dithering on a shaded triangle of colour 0x80: (0,0) gets -4 -> 15, (1,0) +0 -> 16 */
    g0(0xe1000200u);
    g0(0x30808080u); g0(0 | 20u << 16); g0(0x808080u); g0(8 | 20u << 16); g0(0x808080u); g0(0 | 28u << 16);
    CHECK((VR(0, 20) & 31) == 15 && (VR(1, 20) & 31) == 16, "dither: %d %d", VR(0, 20) & 31, VR(1, 20) & 31);
    g0(0xe1000000u);
    /* gouraud red 0 -> 255 along x (vertices 0 and 255): the plane at x = 128 is about 128 */
    g0(0x30000000u); g0(0 | 40u << 16); g0(0x0000ffu); g0(255 | 40u << 16); g0(0x000000u); g0(0 | 44u << 16);
    CHECK(abs((VR(128, 40) & 31) - 16) <= 1, "gouraud midpoint: %d", VR(128, 40) & 31);
    /* drawing offset and area */
    g0(0xe5000000u | 10u); g0(0x60ffffffu); g0(0 | 50u << 16); g0(1 | 1u << 16);
    CHECK(VR(10, 50) == 0x7fff && !VR(0, 50), "drawing offset 10");
    g0(0xe5000000u);
    g0(0xe3000000u | 5u | 60u << 10); g0(0xe4000000u | 7u | 61u << 10);
    g0(0x60ffffffu); g0(0 | 58u << 16); g0(20 | 10u << 16);
    CHECK(count_set(0, 55, 30, 70) == 6, "drawing area 5..7 x 60..61: %d pixels", count_set(0, 55, 30, 70));
    g0(0xe3000000u); g0(0xe4000000u | (511u << 10) | 1023u);
    /* lines: a flat line (0,80)-(3,80) has 4 points; a polyline of 3 points 2 segments */
    g0(0x40ffffffu); g0(80u << 16); g0(3 | 80u << 16);
    CHECK(count_set(0, 80, 10, 81) == 4, "line of 4 points: %d", count_set(0, 80, 10, 81));
    g0(0x48ffffffu); g0(82u << 16); g0(4 | 82u << 16); g0(4 | 86u << 16); g0(0x55555555u);
    CHECK(count_set(0, 82, 10, 87) == 9, "polyline (0,82)-(4,82)-(4,86): %d", count_set(0, 82, 10, 87));
    /* fill: x rounded down to 16, width up to 16 */
    g0(0x020000ffu); g0(0x13 | 90u << 16); g0(1 | 1u << 16);
    CHECK(VR(0x10, 90) == 0x001f && VR(0x1f, 90) == 0x001f && !VR(0x20, 90), "fill alignment");
    /* E1 / GP1(09) texture-disable rules (ps1-tests gp0-e1) */
    gpu_gp1(0x09000000u); g0(0xe1000fffu);
    CHECK((gpu_read(0x1f801814) & 0x87ff) == 0x07ff, "E1 ones without texture disable: %04x", gpu_read(0x1f801814) & 0x87ff);
    gpu_gp1(0x09000001u); g0(0xe1000fffu);
    CHECK((gpu_read(0x1f801814) & 0x87ff) == 0x87ff, "E1 ones with texture disable allowed");
    gpu_gp1(0x09000000u); g0(0xe1000000u);
    /* display: 320x240 15-bit from (0, 0) after the usual GP1 setup */
    gpu_gp1(0x08000001u); gpu_gp1(0x06000000u | 0x260u | 0xc60u << 12); gpu_gp1(0x07000000u | 0x10u | 0x100u << 10); gpu_gp1(0x05000000u); gpu_gp1(0x03000000u);
    GpuDisplay d; gpu_display(&d);
    CHECK(d.w == 320 && d.h == 240 && d.enabled && !d.depth24, "display %dx%d en %d 24 %d", d.w, d.h, d.enabled, d.depth24);
}

/* ---------------------------------------------------------------- Stage 3: SIO0 controller and card protocol */
void sio_pad_set(int port, int connected, u16 buttons, const u8 sticks[4]);
void sio_pad_motors(int port, u8 *small, u8 *large);
static int last_ack;
static u8 xfer(u8 b) {
    wr(0x1f801040, b);
    irq_stat = 0;
    adv(8 * 0x88 + 500);
    last_ack = (irq_stat >> 7) & 1;
    wr(0x1f80104a, 0x1013);                          /* acknowledge, stay selected */
    return (u8)rd(0x1f801040);
}
static int seq(const u8 *tx, u8 *rx, int n) {        /* one command; returns how many bytes were acknowledged */
    wr(0x1f80104a, 0x1003);                          /* TX on, /JOY1, ACK IRQ on */
    int acks = 0;
    for (int i = 0; i < n; i++) { rx[i] = xfer(tx[i]); acks += last_ack; }
    wr(0x1f80104a, 0);
    return acks;
}

static void sio_checks(void) {
    irq_mask = 0;
    wr(0x1f80104a, 0x40); wr(0x1f801048, 0x0d); wr(0x1f80104e, 0x88);
    const u8 st[4] = { 0x10, 0x20, 0x30, 0x40 };
    sio_pad_set(0, 1, 0x0008, st);                   /* Start held */
    u8 rx[40];
    const u8 poll[5] = { 0x01, 0x42, 0, 0, 0 };
    int a = seq(poll, rx, 5);
    CHECK(rx[1] == 0x41 && rx[2] == 0x5a && rx[3] == 0xf7 && rx[4] == 0xff && a == 4, "digital poll: %02x %02x %02x %02x, %d acks", rx[1], rx[2], rx[3], rx[4], a);
    const u8 enter[5] = { 0x01, 0x43, 0, 1, 0 }, mode[9] = { 0x01, 0x44, 0, 1, 3, 0, 0, 0, 0 }, leave[9] = { 0x01, 0x43, 0, 0, 0, 0, 0, 0, 0 };
    seq(enter, rx, 5);
    const u8 model[9] = { 0x01, 0x45, 0, 0, 0, 0, 0, 0, 0 };
    seq(model, rx, 9);
    CHECK(rx[1] == 0xf3 && rx[3] == 0x01 && rx[4] == 0x02, "config mode, 0x45: %02x %02x %02x", rx[1], rx[3], rx[4]);
    seq(mode, rx, 9);
    const u8 map[9] = { 0x01, 0x4d, 0, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff };
    seq(map, rx, 9);
    seq(leave, rx, 9);
    const u8 apoll[9] = { 0x01, 0x42, 0, 0x01, 0x80, 0, 0, 0, 0 };
    sio_pad_set(0, 1, 0x0008, st);                   /* again: a field passing (video.c's input) sets the pad too */
    a = seq(apoll, rx, 9);
    u8 sm, lg; sio_pad_motors(0, &sm, &lg);
    CHECK(rx[1] == 0x73 && rx[5] == 0x10 && rx[8] == 0x40 && a == 8, "analog poll: ID %02x rx %02x ly %02x, %d acks", rx[1], rx[5], rx[8], a);
    CHECK(sm == 255 && lg == 0x80, "rumble mapping: small %d large %d", sm, lg);
    /* port 2: nothing answers */
    wr(0x1f80104a, 0x3003);
    const u8 r2 = xfer(0x01);
    CHECK(r2 == 0xff && !last_ack, "port 2 empty: %02x ack %d", r2, last_ack);
    wr(0x1f80104a, 0);
    /* the memory card: id, write a sector, read it back */
    const char *dir = getenv("HW_CARDS") ? getenv("HW_CARDS") : "work/ps1/check/hw/cards";
    char path[512]; snprintf(path, sizeof path, "%s/card1.mcd", dir); remove(path);
    card_set_dir(dir);
    u8 id_tx[10] = { 0x81, 'S' }, id[10];
    seq(id_tx, id, 10);
    CHECK(id[1] == 0x08 && id[2] == 0x5a && id[3] == 0x5d && id[6] == 0x04 && id[9] == 0x80, "card id: flag %02x %02x %02x .. %02x", id[1], id[2], id[3], id[9]);
    u8 w[138] = { 0x81, 'W', 0, 0, 0x00, 0x40 }, chk = 0x00 ^ 0x40;
    for (int i = 0; i < 128; i++) { w[6 + i] = (u8)(i * 7); chk ^= w[6 + i]; }
    w[134] = chk;
    u8 wr_rx[138];
    seq(w, wr_rx, 138);
    CHECK(wr_rx[137] == 0x47, "card write ends 'G': %02x", wr_rx[137]);
    u8 r[140] = { 0x81, 'R', 0, 0, 0x00, 0x40 }, rr[140];
    seq(r, rr, 140);
    int same = 1;
    for (int i = 0; i < 128; i++) same &= rr[10 + i] == (u8)(i * 7);
    CHECK(rr[1] == 0x00 && rr[8] == 0x00 && rr[9] == 0x40 && same && rr[138] == chk && rr[139] == 0x47, "card read back: flag %02x sector %02x%02x data %d chk %02x end %02x", rr[1], rr[8], rr[9], same, rr[138], rr[139]);
    /* the file level */
    const int b = card_create(0, "BISLPS-02020TEST", 2);
    u8 data[300], back[300];
    for (int i = 0; i < 300; i++) data[i] = (u8)(i ^ 0x5a);
    card_rw(0, b, 8190, data, 300, 1);
    card_rw(0, b, 8190, back, 300, 0);
    int it = 1; char nm[21]; u32 sz;
    const int f = card_dir_next(0, &it, "BISLPS*", nm, &sz);
    CHECK(b == 1 && !memcmp(data, back, 300) && f == 1 && sz == 16384 && card_find(0, "BISLPS-02020TEST") == 1, "card file: block %d, found %d size %u", b, f, sz);
    CHECK(card_erase(0, "BISLPS-02020TEST") && card_find(0, "BISLPS-02020TEST") < 0, "card erase");
}

/* Stage 5: the GTE's widescreen hooks and the precision option's float positions (worked by hand: RT = identity,
   TR = 0, V0 = (100, 50, 1000), H = 500, OF = (160, 120) in 16.16: SX = 100*500/1000 + 160 = 210, SY = 145) */
extern s32 ps1_gte_xscale;
extern void (*ps1_gte_project_hook)(CPU *c, s64 *sx, s64 *sy);
int gte_precise_xy(u32 word, float *x, float *y, float *z);
static void shift_hook(CPU *c, s64 *sx, s64 *sy) { (void)c; *sx += 5 << 16; *sy -= 3 << 16; }
static void gte_hook_checks(void) {
    CPU *c = &ps1_cpu;
    for (int r = 0; r < 32; r++) { gte_write_ctrl(c, r, 0); gte_write_data(c, r, 0); }
    gte_write_ctrl(c, 0, 0x1000); gte_write_ctrl(c, 2, 0x1000); gte_write_ctrl(c, 4, 0x1000);    /* RT = I (4.12) */
    gte_write_ctrl(c, 24, 160u << 16); gte_write_ctrl(c, 25, 120u << 16); gte_write_ctrl(c, 26, 500);
    gte_write_data(c, 0, (50u << 16) | 100u); gte_write_data(c, 1, 1000);
    const u32 rtps = 0x0180001; /* sf = 1, RTPS */
    gte_command(c, rtps);
    const u32 plain = gte_read_data(c, 14);
    CHECK((plain & 0xffff) == 210 && (plain >> 16) == 145, "RTPS: SXY2 %08x, want x 210 y 145", plain);
    ps1_gte_xscale = 0xc000;                                       /* 3/4: 16:9 on a 4:3 picture */
    gte_command(c, rtps);
    const u32 wide = gte_read_data(c, 14);
    CHECK((wide & 0xffff) == 197 && (wide >> 16) == 145, "RTPS with X scale 3/4: SXY2 %08x, want x 197 (160 + 37.5) y 145", wide);
    ps1_gte_xscale = 0x10000;
    ps1_gte_project_hook = shift_hook;
    gte_command(c, rtps);
    const u32 hooked = gte_read_data(c, 14);
    CHECK((hooked & 0xffff) == 215 && (hooked >> 16) == 142, "RTPS with the projection hook: SXY2 %08x, want 215, 142", hooked);
    ps1_gte_project_hook = 0;
    /* precision: V0 x 101 gives 210.5 (stored 210) with the half kept */
    ps1_precision = 1;
    gte_write_data(c, 0, (50u << 16) | 101u);
    gte_command(c, rtps);
    const u32 w = gte_read_data(c, 14);
    float fx = 0, fy = 0, fz = 0;
    const int hit = gte_precise_xy(w, &fx, &fy, &fz);
    CHECK(hit && (w & 0xffff) == 210 && fabsf(fx - 210.5f) < 0.01f && fabsf(fy - 145.0f) < 0.01f && fz == 1000.0f,
          "precision: word %08x hit %d x %.3f y %.3f z %.0f, want 210.5, 145, 1000", w, hit, fx, fy, fz);
    CHECK(!gte_precise_xy(w ^ 1, &fx, &fy, &fz), "precision: another word has no float position");
    ps1_precision = 0;
}

/* ---------------------------------------------------------------- CD-ROM */
static int cd_answer(u8 cmd, const u8 *par, int np, u8 *out, int want_irq) {     /* sends a command; its response's length, or -1 */
    cdrom_write(0, 0);
    for (int i = 0; i < np; i++) cdrom_write(2, par[i]);
    cdrom_write(1, cmd);
    for (int t = 0; t < 100; t++) {
        adv(20000);
        cdrom_write(0, 1);
        const int irq = (int)cdrom_read(3) & 7;
        if (!irq) continue;
        int n = 0;
        while (cdrom_read(0) & 0x20) { const u8 v = (u8)cdrom_read(1); if (n < 16) out[n++] = v; }
        cdrom_write(3, 0x1f);
        cdrom_write(0, 0);
        if (irq == want_irq) return n;
    }
    cdrom_write(0, 0);
    return -1;
}
/* GetlocP: the six answers a console gave in ps1-tests' cdrom/getloc (MIT, Copyright (c) 2020 Jakub Czekanski; its psx.log), on a
   disc whose lead-out starts where its lines put it (74:00:03 is 03:34:62 into it: 70:25:16), and the edges of the two rules */
int cd_sectors(int n);
static void cd_checks(const char *dir) {
    static const struct { u8 at[3], want[5]; } c[] = {
        {{0x00, 0x01, 0x68}, {0x01, 0x00, 0x00, 0x00, 0x06}}, {{0x00, 0x02, 0x11}, {0x01, 0x01, 0x00, 0x00, 0x11}},
        {{0x40, 0x00, 0x16}, {0x01, 0x01, 0x39, 0x58, 0x16}}, {{0x00, 0x01, 0x67}, {0x01, 0x00, 0x00, 0x00, 0x07}},
        {{0x00, 0x00, 0x33}, {0x01, 0x00, 0x00, 0x01, 0x41}}, {{0x74, 0x00, 0x03}, {0xaa, 0x01, 0x03, 0x34, 0x62}},
        {{0x00, 0x01, 0x74}, {0x01, 0x00, 0x00, 0x00, 0x00}}, {{0x00, 0x02, 0x00}, {0x01, 0x01, 0x00, 0x00, 0x00}},
        {{0x70, 0x25, 0x15}, {0x01, 0x01, 0x70, 0x23, 0x15}}, {{0x70, 0x25, 0x16}, {0xaa, 0x01, 0x00, 0x00, 0x00}},
    };
    char path[1024];
    snprintf(path, sizeof path, "%s/hw_test_disc_XXXXXX.iso", dir);
    const int fd = mkstemps(path, 4);                  /* a new name each time: never someone's file */
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;                     /* an empty 70:23:16 disc; the file is sparse */
    const long sectors = 70 * 4500 + 23 * 75 + 16;
    int made = 0;
    if (f) { made = !fseek(f, sectors * 2048 - 1, SEEK_SET) && fputc(0, f) == 0; if (fclose(f)) made = 0; }
    else if (fd >= 0) close(fd);
    CHECK(made && cd_open(0, path), "the test disc opens: %s", path);
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        u8 r[16] = { 0 };
        const u8 *a = c[i].at, *w = c[i].want;
        const int seek = cd_answer(0x02, a, 3, r, 3) == 1 && cd_answer(0x15, NULL, 0, r, 2) == 1;      /* Setloc, SeekL */
        const int n = cd_answer(0x11, NULL, 0, r, 3);
        CHECK(seek && n == 8 && !memcmp(r, w, 5) && !memcmp(r + 5, a, 3),
              "GetlocP at %02x:%02x:%02x: %d bytes, track %02x index %02x %02x:%02x:%02x on the disc %02x:%02x:%02x, want %02x %02x %02x:%02x:%02x",
              a[0], a[1], a[2], n, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], w[0], w[1], w[2], w[3], w[4]);
    }
    /* Setloc with digits that aren't BCD: an error, the target stays */
    { u8 r[16] = { 0 }; const u8 good[3] = { 0, 2, 0x20 }, bad[3] = { 0, 0x02, 0x7a };
      cd_answer(0x02, good, 3, r, 3);
      CHECK(cd_answer(0x02, bad, 3, r, 5) == 2 && r[1] == 0x10, "Setloc 7ah: an error %02x %02x", r[0], r[1]);
      cd_answer(0x15, NULL, 0, r, 2); cd_answer(0x11, NULL, 0, r, 3);
      CHECK(r[7] == 0x20, "the target before it stays: %02x", r[7]);
      /* a read: Seek until its first sector, then Read; asking again while it streams keeps the stream; GetlocL waits for a sector */
      CHECK(cd_answer(0x06, NULL, 0, r, 3) == 1 && (r[0] & 0xe0) == 0x40, "ReadN answers Seek: %02x", r[0]);
      CHECK(cd_answer(0x10, NULL, 0, r, 5) == 2 && r[1] == 0x80, "GetlocL while seeking: %02x", r[1]);
      CHECK(cd_answer(0x01, NULL, 0, r, 1) == 1 && (r[0] & 0xe0) == 0x20, "the first sector: Read: %02x", r[0]);
      const u32 at = cd_lba();
      cd_answer(0x06, NULL, 0, r, 1);
      CHECK(cd_lba() > at && cd_lba() < at + 4, "ReadN again goes on: sector %u after %u", cd_lba(), at);
      cd_answer(0x09, NULL, 0, r, 2);
      CHECK(cd_answer(0x1a, NULL, 0, r, 2) == 8 && r[7] == 'I', "GetID on a disc without a boot name: %c", r[7]); }
    if (fd >= 0) remove(path);
    /* a raw image with bytes over at its end is still raw; its boot program names the region */
    char raw[1024];
    snprintf(raw, sizeof raw, "%s/hw_test_raw_XXXXXX.bin", dir);
    const int rfd = mkstemps(raw, 4);
    FILE *rf = rfd >= 0 ? fdopen(rfd, "wb") : NULL;
    CHECK(rf != NULL, "the raw test disc");
    if (!rf) return;
    static u8 img[24 * 2352 + 100];
    for (int s = 0; s < 24; s++) { u8 *q = img + s * 2352; memset(q + 1, 0xff, 10); q[15] = 2; }
#define DATA(s) (img + (s) * 2352 + 24)
    u8 *pvd = DATA(16), *dirs = DATA(18);
    pvd[0] = 1; memcpy(pvd + 1, "CD001", 5); pvd[156 + 2] = 18; pvd[156 + 10 + 1] = 8;
    dirs[0] = 46; dirs[2] = 20; dirs[10] = 40 /* sizeof cnf */; dirs[32] = 12; memcpy(dirs + 33, "SYSTEM.CNF;1", 12);
    static const char cnf[] = "BOOT = cdrom:\\SLES_123.45;1\r\nTCB = 4\r\n";
    memcpy(DATA(20), cnf, sizeof cnf);
    fwrite(img, 1, sizeof img, rf); fclose(rf);
    CHECK(cd_open(1, raw) && cd_sectors(1) == 24, "a raw image with a tail: %d sectors", cd_sectors(1));
    cd_select(1);
    u8 r[16] = { 0 };
    CHECK(cd_answer(0x1a, NULL, 0, r, 2) == 8 && r[7] == 'E', "GetID on a European disc: %c", r[7]);
    cd_select(0);
    remove(raw);
}

int main(int argc, char **argv) {
    memset(&ps1_cpu, 0, sizeof ps1_cpu);
    ps1_cpu.next_event = INT64_MAX;
    timers_reset();
    sched_at(EV_VBLANK, (s64)(PS1_LINE_CYCLES * PS1_LINES));
    if (setjmp(ps1_exit_jmp)) { printf("FAIL: the run stopped\n"); return 1; }
    dma_checks();
    timer_checks();
    irq_checks();
    gpu_checks();
    polyline_checks();
    pal_checks();
    thread_checks();
    nested_irq_checks();
    draw_checks();
    sio_checks();
    gte_hook_checks();
    cd_checks(argc > 1 ? argv[1] : ".");
    printf("ps1 hw check: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
