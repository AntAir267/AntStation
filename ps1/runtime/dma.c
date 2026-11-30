/* PS1 layer: the DMA controller (psx-spx "DMA Channels"). Our own code.

   Channels 0 MDEC in, 1 MDEC out, 2 GPU, 3 CD-ROM, 4 SPU, 5 PIO, 6 OTC. A transfer starts when CHCR's start bit (24)
   is set, its channel is enabled in DPCR, and (sync mode 0) the trigger bit 28 is set; it runs to the end at once
   (the CPU waits through a DMA on the console too, and ps1-tests' otc-test reads the results right after the
   start), clears the start/trigger bits and sets DICR's flag for the channel; the interrupt follows DICR's rules
   (bit 31 = force, or master enable and an enabled channel's flag; IRQ3 on its rise). Sync modes: 0 one block of
   BCR words (0 = 0x10000), 1 BCR blocks x size, 2 linked list (GPU; ends at a 0xffffff link, stopped after 2^20
   nodes so a looping list can't hang the run). OTC writes the reverse list whatever its direction/step/sync bits
   say. MDEC out (channel 1) starts only once the decoder holds all the words it asks for: a decode that adds
   output calls dma_kick(1) (a decode finishes at once here, so the order libpress starts DMA0/DMA1 in doesn't
   matter). Not modelled: chopping, DMA priorities, transfer time. */
#include "ps1.h"

static u32 madr[7], bcr[7], chcr[7], dpcr = 0x07654321, dicr;
static u64 words_moved[7], transfers[7];
static int list_aborts;
static u64 mdec_waits;

static void dicr_update(void) {
    const u32 old = dicr & 0x80000000u;
    const int on = (dicr & 0x8000) || ((dicr & 0x800000) && (((dicr >> 16) & (dicr >> 24) & 0x7f) != 0));
    dicr = (dicr & 0x7fffffffu) | (on ? 0x80000000u : 0);
    if (on && !old) irq_raise(IRQ_DMA);
}

static u32 ram_word(u32 a) { u32 v; memcpy(&v, ps1_ram + (a & 0x1ffffc), 4); return v; }
static void ram_store(u32 a, u32 v) { memcpy(ps1_ram + (a & 0x1ffffc), &v, 4); }

static void run(int ch) {
    const u32 c = chcr[ch];
    const int sync = (c >> 9) & 3, from_ram = c & 1, step = (c & 2) ? -4 : 4;
    u32 a = madr[ch] & 0xfffffc;
    u32 n;
    transfers[ch]++;
    if (ch == 6) {                                          /* OTC */
        n = bcr[ch] & 0xffff;
        if (!n) n = 0x10000;
        for (u32 i = 0; i < n; i++, a -= 4) ram_store(a, i == n - 1 ? 0xffffffu : (a - 4) & 0xffffffu);
        words_moved[6] += n;
        goto done;
    }
    if (sync == 2) {                                        /* linked list (GPU) */
        int nodes = 0;
        for (;;) {
            const u32 h = ram_word(a);
            for (u32 i = 1; i <= (h >> 24); i++) gpu_gp0(ram_word(a + 4 * i));
            words_moved[ch] += (h >> 24);
            if ((h & 0x800000) || ++nodes >= (1 << 20)) {
                if (!(h & 0x800000)) list_aborts++;
                a = h & 0xffffff;
                break;
            }
            a = h & 0xfffffc;
        }
        madr[ch] = 0x00ffffff;
        goto done;
    }
    n = sync == 0 ? (bcr[ch] & 0xffff ? bcr[ch] & 0xffff : 0x10000) : (bcr[ch] & 0xffff) * (bcr[ch] >> 16);
    for (u32 i = 0; i < n; i++, a += (u32)step) {
        switch (ch) {
        case 0: mdec_dma_write(ram_word(a)); break;
        case 1: ram_store(a, mdec_dma_read()); break;
        case 2: if (from_ram) gpu_gp0(ram_word(a)); else ram_store(a, gpu_dma_read()); break;
        case 3: if (!from_ram) ram_store(a, cdrom_dma_read()); break;
        case 4: if (from_ram) spu_dma_write(ram_word(a)); else ram_store(a, spu_dma_read()); break;
        default: break;
        }
    }
    words_moved[ch] += n;
    if (sync == 1) { madr[ch] = a & 0xffffff; bcr[ch] &= 0xffff; }
done:
    chcr[ch] &= ~0x11000000u;
    if (dicr & (1u << (16 + ch))) dicr |= 1u << (24 + ch);
    dicr_update();
}

static void maybe_start(int ch) {
    const u32 c = chcr[ch];
    if (!(c & 0x01000000u)) return;
    if (!(dpcr & (8u << (ch * 4)))) return;                 /* channel not enabled: waits */
    const int sync = (c >> 9) & 3;
    if ((ch == 6 || sync == 0) && !(c & 0x10000000u)) return;  /* manual start needs the trigger */
    if (ch == 1) {                                          /* MDEC out: waits until the decoder has the words */
        const u32 n = sync == 0 ? (bcr[1] & 0xffff ? bcr[1] & 0xffff : 0x10000) : (bcr[1] & 0xffff) * (bcr[1] >> 16);
        if (mdec_out_words() < n) { mdec_waits++; return; }
    }
    run(ch);
}
void dma_kick(int ch) { maybe_start(ch); }

u32 dma_read(u32 a) {
    if (a == 0x1f8010f0) return dpcr;
    if (a == 0x1f8010f4) return dicr;
    const int ch = (a >> 4) & 7;
    if (ch > 6) return 0;
    switch (a & 0xf) {
    case 0: return madr[ch];
    case 4: return bcr[ch];
    case 8: return chcr[ch];
    }
    return 0;
}

void dma_write(u32 a, u32 v) {
    if (a == 0x1f8010f0) { dpcr = v; for (int ch = 0; ch < 7; ch++) maybe_start(ch); return; }
    if (a == 0x1f8010f4) {
        dicr = (dicr & 0x7f000000u & ~(v & 0x7f000000u)) | (v & 0x00ff803fu);
        dicr_update();
        return;
    }
    const int ch = (a >> 4) & 7;
    if (ch > 6) return;
    switch (a & 0xf) {
    case 0: madr[ch] = v & 0xffffff; break;
    case 4: bcr[ch] = v; break;
    case 8:
        chcr[ch] = ch == 6 ? ((v & 0x51000000u) | 2u) : (v & 0x71770703u);
        maybe_start(ch);
        break;
    }
}

void dma_event(void) {}

void dma_stats(FILE *f) {
    static const char *nm[7] = { "MDECin", "MDECout", "GPU", "CD", "SPU", "PIO", "OTC" };
    fprintf(f, "dma:");
    for (int ch = 0; ch < 7; ch++) if (transfers[ch]) fprintf(f, " %s %llu (%llu words)", nm[ch], (unsigned long long)transfers[ch], (unsigned long long)words_moved[ch]);
    if (list_aborts) fprintf(f, " looping GPU lists stopped: %d", list_aborts);
    if (mdec_waits) fprintf(f, "; MDEC out waited for the decoder %llu times", (unsigned long long)mdec_waits);
    fprintf(f, "\n");
}
