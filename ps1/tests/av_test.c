/* PS1 layer: Stage 4 unit checks (make -f ps1/tests/ps1.mk av-check): the MDEC, XA-ADPCM decoding, the SPU on
   runtime/spu2.c's core through the PS1 register map. Our own code; expected values worked out by hand from
   psx-spx's formulas (shown with each case). */
#include "ps1.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void wr(u32 a, u32 v) { ps1_write32(a, v); }
static u32 rd(u32 a) { return ps1_read32(a); }
static void wr16(u32 a, u32 v) { ps1_write16(a, v); }
static u32 rd16(u32 a) { return ps1_read16(a); }

/* ---------------------------------------------------------------- MDEC */
static void mdec_checks(void) {
    wr(0x1f801824, 0x80000000u);                      /* reset */
    /* quant table (mono): 64 x 1 */
    wr(0x1f801820, 0x40000000u);
    for (int i = 0; i < 16; i++) wr(0x1f801820, 0x01010101u);
    /* one 8-bit mono block, DC only: (q 1, dc 0x100), end. DC = 256 * q[0] = 256; IDCT (default scale 0x5A82):
       pass 1 (256 * (0x5A82 / 8) + 0xfff) / 0x2000 = 90 along the first row, pass 2 (90 * 2896 + 0xfff) / 0x2000 = 32
       everywhere; unsigned: 32 ^ 0x80 = 0xa0 -> 16 words 0xa0a0a0a0 */
    wr(0x1f801820, 0x28000001u);
    wr(0x1f801820, 0xfe000500u);
    int ok = mdec_out_words() == 16;
    for (int i = 0; i < 16; i++) ok &= rd(0x1f801820) == 0xa0a0a0a0u;
    CHECK(ok, "MDEC 8-bit mono DC block -> 0xa0 everywhere (%u words left)", mdec_out_words());
    CHECK(rd(0x1f801824) & 0x80000000u, "MDEC status: out FIFO empty after reading");
    /* 15-bit colour macroblock, six DC-0 blocks: Y = Cr = Cb = 0 -> 0x80 -> 16 a channel -> 0x4210, through DMA:
       DMA1 started first (128 words, waits for the decoder), then the command and data by DMA0 */
    const u32 out = 0x80100000u, in = 0x80101000u;
    WR32(in, 0x38000006u);                               /* decode, depth 3 (15-bit), 6 words */
    for (int i = 0; i < 6; i++) WR32(in + 4 + 4 * (u32)i, 0xfe000400u);
    for (int i = 0; i < 128; i++) WR32(out + 4 * (u32)i, 0);
    wr(0x1f8010f0, 0x0fedcba9u | 0x88u);                  /* DPCR: MDEC in/out on */
    wr(0x1f801824, 0x60000000u);                          /* DMA in/out enabled */
    wr(0x1f801090, out); wr(0x1f801094, (4u << 16) | 32u); wr(0x1f801098, 0x01000200u);   /* DMA1: 4 x 32 words to RAM */
    const int waited = (rd(0x1f801098) & 0x01000000u) != 0;
    wr(0x1f801080, in); wr(0x1f801084, (1u << 16) | 7u); wr(0x1f801088, 0x01000201u);     /* DMA0: 7 words from RAM */
    ok = 1;
    for (int i = 0; i < 128; i++) ok &= RD32(out + 4 * (u32)i) == 0x42104210u;
    CHECK(waited && ok && !(rd(0x1f801098) & 0x01000000u), "MDEC 15-bit grey macroblock by DMA (DMA1 waited %d, data %d)", waited, ok);
}

/* ---------------------------------------------------------------- XA */
void xa_sector(const u8 *sec);
void xa_reset(void);
extern void (*xa_sink)(s16 l, s16 r);
static s16 got[6000][2];
static int n_got;
static void sink(s16 l, s16 r) { if (n_got < 6000) { got[n_got][0] = l; got[n_got][1] = r; } n_got++; }

static void xa_checks(void) {
    u8 sec[2352];
    memset(sec, 0, sizeof sec);
    sec[15] = 2; sec[18] = sec[22] = 0x64; sec[19] = sec[23] = 0x00;    /* real-time audio, mono 37.8 kHz 4-bit */
    /* group 0, unit 0: shift 0, filter 1 (60/64); its first sample nibble 1 -> 0x1000 = 4096, the rest 0:
       sample 1 = (4096 * 60 + 32) >> 6 = 3840, sample 2 = (3840 * 60 + 32) >> 6 = 3600 */
    sec[24 + 4] = 0x10;
    sec[24 + 16] = 0x01;
    xa_sink = sink;
    xa_reset();
    n_got = 0;
    xa_sector(sec);
    /* out at 44.1 kHz from 37.8: steps of 6/7 source samples: out 0 = 4096 (s0), out 1 at s0 + 6/7 of the way to s1
       = 4096 - 256 * 6/7 = 3876.57 -> 3876 */
    CHECK(n_got >= 4700 && n_got <= 4706 && got[0][0] == 4096 && got[1][0] == 3876 && got[0][1] == got[0][0],
          "XA mono 37.8 kHz: %d samples, %d %d", n_got, got[0][0], got[1][0]);
    /* stereo: units alternate; unit 1 (right) first nibble 2 at shift 1 -> (0x2000 >> 1) = 4096 */
    memset(sec + 24, 0, 2304);
    sec[19] = 0x01;
    sec[24 + 4] = 0x00; sec[24 + 5] = 0x01; sec[24 + 16] = 0x23;
    xa_reset();
    n_got = 0;
    xa_sector(sec);
    CHECK(n_got >= 2350 && n_got <= 2353 && got[0][0] == 0x3000 && got[0][1] == 4096, "XA stereo: %d samples, L %d R %d", n_got, got[0][0], got[0][1]);
    xa_sink = 0;
}

/* ---------------------------------------------------------------- SPU */
void spu_levels(u32 *peak, double *rms);
static void spu_checks(void) {
    spu_init();
    /* an ADPCM block at 0x1000 (bytes): shift 0, filter 0, flags 7 (loop start + end + repeat: loops to itself),
       every nibble 1 -> every sample 4096 */
    wr16(0x1f801da6, 0x1000 / 8);
    wr16(0x1f801da8, 0x0700);
    for (int i = 0; i < 7; i++) wr16(0x1f801da8, 0x1111);
    wr16(0x1f801c00, 0x3fff); wr16(0x1f801c02, 0x3fff);  /* volume L/R */
    wr16(0x1f801c04, 0x1000);                             /* pitch: 44.1 kHz */
    wr16(0x1f801c06, 0x1000 / 8);                         /* start */
    wr16(0x1f801c08, 0x00ff);                             /* attack rate 0 (fastest, linear), decay 15 (slowest), sustain level 15 */
    wr16(0x1f801c0a, 0x1fc0);                             /* sustain rate 0x7f: holds */
    wr16(0x1f801d80, 0x3fff); wr16(0x1f801d82, 0x3fff);  /* main volume */
    wr16(0x1f801daa, 0xc000);                             /* SPU on, unmuted */
    wr16(0x1f801d88, 1);                                  /* key on voice 0 */
    for (int t = 0; t < 40; t++) spu_event();
    u32 peak; double rms;
    spu_levels(&peak, &rms);
    /* a steady 4096 through the Gaussian filter: 12C7h + 59B3h + 1307h - 1, each product >> 15: 600 + 2870 + 608 - 1 = 4077; then
       envelope 0x7fff, volume and main 0x7ffe, each / 0x8000 rounded down: 4074 (other phases of the filter a few apart) */
    CHECK(peak >= 4064 && peak <= 4084, "SPU voice output peak %u (want about 4074)", peak);
    CHECK(rd16(0x1f801d9c) & 1, "ENDX bit 0 after the voice passed its end flag");
    CHECK(rd16(0x1f801c0c) >= 0x7ff0, "ADSR volume at the top: %04x", rd16(0x1f801c0c));
    CHECK((rd16(0x1f801dae) & 0x3f) == 0, "SPUSTAT mode bits follow SPUCNT: %04x", rd16(0x1f801dae));
    /* key off: release (rate 0 from ADSR2 bits 0-4) -> silent soon */
    wr16(0x1f801d8c, 1);
    for (int t = 0; t < 400; t++) spu_event();
    CHECK(rd16(0x1f801c0c) == 0, "released: ADSR volume %04x", rd16(0x1f801c0c));
    /* IRQ9 on the capture buffer: IRQA 0, IRQ enable: within 16 ticks the CD-left capture position comes round to 0 */
    irq_stat = 0;
    wr16(0x1f801da4, 0);
    wr16(0x1f801daa, 0xc040);
    for (int t = 0; t < 17; t++) spu_event();
    CHECK((irq_stat >> 9) & 1 && (rd16(0x1f801dae) & 0x40), "IRQ9 from the capture buffer at IRQA 0 (SPUSTAT %04x)", rd16(0x1f801dae));
    wr16(0x1f801daa, 0xc000);
    CHECK(!(rd16(0x1f801dae) & 0x40), "IRQ flag cleared by SPUCNT bit 6 off");
    /* CD audio in: 32 frames of 8000 at CD volume 0x4000 (half) -> 4000 x main 0x7ffe/0x8000 */
    wr16(0x1f801db0, 0x4000); wr16(0x1f801db2, 0x4000);
    wr16(0x1f801daa, 0xc001);
    for (int i = 0; i < 64; i++) spu_cd_push(8000, 8000);
    u32 p0; spu_levels(&p0, &rms);
    spu_event(); spu_event();
    spu_levels(&peak, &rms);
    CHECK(peak >= 3995 && peak <= 4000, "CD audio through CD volume: peak %u", peak);
}

int main(void) {
    memset(&ps1_cpu, 0, sizeof ps1_cpu);
    ps1_cpu.next_event = INT64_MAX;
    if (setjmp(ps1_exit_jmp)) { printf("FAIL: the run stopped\n"); return 1; }
    mdec_checks();
    xa_checks();
    spu_checks();
    printf("ps1 av check: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
