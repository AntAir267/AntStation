/* EE DMA controller. A transfer runs to completion as soon as the game sets CHCR.STR: normal,
   source-chain (refe/cnt/next/ref/refs/call/ret/end, with TTE and tag interrupts) and the
   scratchpad interleave mode. Data goes to the device functions (vif_write, gif_write, ipu_*);
   scratchpad channels copy. Then STR clears, D_STAT gets the channel bit and the kernel runs
   the channel's DMAC handler. Register layout from the EE User's Manual. */
#include <string.h>
#include "kernel.h"
#include "dmac.h"

static const u32 ch_base[10] = { 0x8000, 0x9000, 0xa000, 0xb000, 0xb400, 0xc000, 0xc400, 0xc800, 0xd000, 0xd400 };
static u32 *reg(u8 *ee_regs, int ch, int off) { return (u32 *)(ee_regs + ch_base[ch] + off); }
#define CHCR 0x00
#define MADR 0x10
#define QWC  0x20
#define TADR 0x30
#define ASR0 0x40
#define ASR1 0x50
#define SADR 0x80

int dmac_channel(u32 off) {
    for (int ch = 0; ch < 10; ch++) if (off >= ch_base[ch] && off < ch_base[ch] + 0x100) return ch;
    return -1;
}

/* Host pointer for a DMA address: bit 31 selects the scratchpad, otherwise main RAM. */
static u8 *dma_ptr(u32 a, u32 bytes) {
    if (a & 0x80000000u) { a &= 0x3ff0; if (a + bytes > SPR_SIZE) fatal("DMA past scratchpad end %08x+%x", a, bytes); return g_spr + a; }
    a &= 0x01fffff0u;
    if (a + bytes > RAM_SIZE) fatal("DMA past RAM end %08x+%x", a, bytes);
    return g_ram + a;
}

/* Test switch PS2_GIFLOG=N: during VBLANK N log every GIF DMA (channel 2) piece and, from the GIF
   tags in it, the transfer registers (BITBLTBUF/TRXPOS/TRXREG/TRXDIR, A+D) and IMAGE sizes. */
long g_giflog_frame = -2;               /* the VBLANK PS2_GIFLOG logs; a game may set it (e.g. after a screen appears) */
int giflog_on(void) {
    extern u64 g_gs_frame;
    if (g_giflog_frame == -2) { const char *e = getenv("PS2_GIFLOG"); g_giflog_frame = e ? atol(e) : -1; }
    return g_giflog_frame >= 0 && (long)g_gs_frame == g_giflog_frame;
}
static void giflog(const u8 *p, u32 qwc) {
    static int lines; static u32 left, image, nreg, regi; static u64 regs;
    if (!giflog_on() || lines > 20000) return;
    for (u32 q = 0; q < qwc; q++, p += 16) {
        u64 lo, hi; memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
        if (image) { image--; continue; }
        if (left) {
            u32 r = nreg ? (u32)(regs >> (4 * (regi % nreg))) & 15u : 0;
            if (r == 0xe && (hi & 0xff) >= 0x50 && (hi & 0xff) <= 0x53) { LOG("giflog   A+D %02x = %016llx", (u32)(hi & 0xff), (unsigned long long)lo); lines++; }
            regi++;
            if (regi % (nreg ? nreg : 16) == 0) left--;
            continue;
        }
        u32 nloop = (u32)lo & 0x7fff, flg = (u32)(lo >> 58) & 3;
        nreg = (u32)(lo >> 60) & 15; if (!nreg) nreg = 16;
        regs = hi; regi = 0;
        if (flg == 0) left = nloop;
        else if (flg == 1) image = (nloop * nreg + 1) / 2;
        else { image = nloop; if (lines++ < 20000) LOG("giflog   IMAGE %u qwords", nloop); }
    }
}

static void to_device(int ch, const u8 *p, u32 qwc) {
    if (ch == 2) { giflog(p, qwc); }
    switch (ch) {
    case 0: case 1: vif_write(ch, (const u32 *)p, qwc * 4); break;
    case 2: { void hw_path3_sent(u32 qwc); hw_path3_sent(qwc); gif_write_path3(p, qwc); break; }
    case 4: ipu_in(p, qwc); break;
    default: LOG("DMA ch%d: %u qwords to an unhandled device", ch, qwc);
    }
}

/* The MFIFO (D_CTRL.MFD 2: VIF1, 3: GIF): channel 8 fills a ring in main memory (D_RBOR, D_RBSR) and the drain channel's chain runs out
   of it, waiting while the ring holds less than the next tag and its data. Transfers here finish at once, so a drain whose STR is
   still set is one that waits: it goes on when the next channel 8 transfer ends (after ps2-native-recomp's dmac.cpp up to 4be59c6, NOTICE). Stall control (D_CTRL.STS/STD) is
   not done. */
static int mfifo_channel(const u8 *ee_regs) { const u32 mfd = *(const u32 *)(ee_regs + 0xe000) >> 2 & 3; return mfd == 2 ? 1 : mfd == 3 ? 2 : -1; }
static int ring_full;            /* set while a waiting drain is restarted after a transfer that filled the ring to the last qword:
                                    the write address then equals TADR, as when it's empty */
static u32 ring(const u8 *ee_regs, u32 a) { return *(const u32 *)(ee_regs + 0xe050) | (a & *(const u32 *)(ee_regs + 0xe040)); }

/* one qword to the scratchpad where channel 9's SADR stands, which moves on */
static void spr_put(u8 *ee_regs, const u8 *qw) {
    u32 *sadr = reg(ee_regs, 9, SADR);
    memcpy(g_spr + (*sadr & 0x3ff0), qw, 16);
    *sadr = (*sadr + 16) & 0x3ff0;
}
static void spr_copy(u8 *ee_regs, int ch, u32 madr, u32 qwc) {
    u32 *sadr = reg(ee_regs, ch, SADR);
    if (ch == 8 && mfifo_channel(ee_regs) >= 0) {
        for (u32 i = 0; i < qwc; i++) { memcpy(dma_ptr(ring(ee_regs, madr + i * 16), 16), g_spr + (*sadr & 0x3ff0), 16); *sadr = (*sadr + 16) & 0x3ff0; }
        return;
    }
    u8 *ram = dma_ptr(madr, qwc * 16);
    for (u32 i = 0; i < qwc; i++) {
        u8 *s = g_spr + (*sadr & 0x3ff0);
        if (ch == 8) memcpy(ram + i * 16, s, 16); else memcpy(s, ram + i * 16, 16);
        *sadr = (*sadr + 16) & 0x3ff0;
    }
}

u32 gif_read_local(u8 *dst, u32 qwc);   /* GS -> EE readback through VIF1 (the GS side's gif.c; weak.c default) */

static void transfer_normal(u8 *ee_regs, int ch) {
    u32 madr = *reg(ee_regs, ch, MADR), qwc = *reg(ee_regs, ch, QWC) & 0xffff;
    if (ch == 8 || ch == 9) spr_copy(ee_regs, ch, madr, qwc);
    else if (ch == 1 && !(*reg(ee_regs, ch, CHCR) & 1)) gif_read_local(dma_ptr(madr, qwc * 16), qwc);   /* VIF1 DIR = 0: from the GS */
    else if (ch == 3) ipu_out(dma_ptr(madr, qwc * 16), qwc);
    else to_device(ch, dma_ptr(madr, qwc * 16), qwc);
    madr += qwc * 16;
    *reg(ee_regs, ch, MADR) = ch == 8 && mfifo_channel(ee_regs) >= 0 ? ring(ee_regs, madr) : madr;      /* a game reads it for the room left */
    *reg(ee_regs, ch, QWC) = 0;
}

static void transfer_interleave(u8 *ee_regs, int ch) {
    u32 sqwc = *(u32 *)(ee_regs + 0xe030);
    u32 skip = sqwc & 0xff, tqwc = (sqwc >> 16) & 0xff;
    u32 madr = *reg(ee_regs, ch, MADR), qwc = *reg(ee_regs, ch, QWC) & 0xffff;
    if (!tqwc) tqwc = qwc;
    while (qwc) {
        u32 n = qwc < tqwc ? qwc : tqwc;
        spr_copy(ee_regs, ch, madr, n);
        madr += (n + skip) * 16;
        qwc -= n;
    }
    *reg(ee_regs, ch, MADR) = madr;
    *reg(ee_regs, ch, QWC) = 0;
}

/* 1: the chain ended; 0: it waits for the MFIFO */
static int transfer_chain(u8 *ee_regs, int ch) {
    u32 *chcr = reg(ee_regs, ch, CHCR);
    u32 tadr = *reg(ee_regs, ch, TADR);
    int asp = (*chcr >> 4) & 3;
    int tte = (*chcr >> 6) & 1, tie = (*chcr >> 7) & 1;
    /* a chain may start with data left over from a previous tag (QWC != 0) */
    if (*reg(ee_regs, ch, QWC) & 0xffff) transfer_normal(ee_regs, ch);
    const int mfifo = ch == mfifo_channel(ee_regs);
    for (int guard = 0; guard < 1000000; guard++) {
        if (mfifo) tadr = ring(ee_regs, tadr);
        const u8 *t = dma_ptr(tadr, 16);
        u64 tag; memcpy(&tag, t, 8);
        u32 qwc = tag & 0xffff, id = (tag >> 28) & 7, irq = (tag >> 31) & 1;
        const int in_ring = mfifo && id != 0 && id != 3 && id != 4;       /* refe, ref and refs point outside the ring */
        if (mfifo) {
            const u32 last = *(u32 *)(ee_regs + 0xe040) | 15;
            u32 held = (ring(ee_regs, *reg(ee_regs, 8, MADR)) - tadr) & last;
            if (!held && ring_full) held = last + 1;
            ring_full = 0;
            if (!held || held < 16 + (in_ring ? qwc * 16 : 0)) {
                *reg(ee_regs, ch, TADR) = tadr;
                *reg(ee_regs, ch, QWC) = 0;
                *chcr = (*chcr & ~0x30u) | (u32)asp << 4;
                *(u32 *)(ee_regs + 0xe010) |= 1u << 14;                   /* D_STAT.MEIS: the MFIFO ran empty */
                return 0;
            }
        }
        u32 addr = (u32)(tag >> 32) & 0x7ffffff0u;
        if (tag >> 63) addr |= 0x80000000u;
        *chcr = (*chcr & 0xffff) | (u32)(tag & 0xffff0000u);      /* the last tag shows in CHCR's upper half */
        if (tte && (ch == 0 || ch == 1)) vif_write(ch, (const u32 *)(t + 8), 2);
        else if (tte && ch == 9) spr_put(ee_regs, t);              /* toSPR: the whole tag goes ahead of its data (ps2-native-recomp
                                                                      04a9d02, NOTICE; PCSX2 SPR.cpp does the same) */
        u32 data = tadr + 16, next = 0;
        int end = 0;
        switch (id) {
        case 0: data = addr; next = tadr + 16; end = 1; break;     /* refe */
        case 1: next = tadr + 16 + qwc * 16; break;                /* cnt */
        case 2: next = addr; break;                                /* next */
        case 3: case 4: data = addr; next = tadr + 16; break;      /* ref, refs */
        case 5:                                                    /* call */
            if (asp >= 2) fatal("DMA ch%d call stack overflow", ch);
            *reg(ee_regs, ch, asp ? ASR1 : ASR0) = tadr + 16 + qwc * 16;
            asp++;
            next = addr;
            break;
        case 6:                                                    /* ret */
            if (asp) { asp--; next = *reg(ee_regs, ch, asp ? ASR1 : ASR0); }
            else { next = tadr; end = 1; }
            break;
        case 7: next = tadr; end = 1; break;                       /* end: TADR stays on the tag (Play! Dmac_Channel.cpp) */
        }
        if (ch == 2 && giflog_on()) LOG("giflog tag id %u qwc %u addr %08x (at %08x)", id, qwc, data, tadr);
        if (qwc) {
            if (ch == 9) spr_copy(ee_regs, ch, data, qwc);
            else if (in_ring) for (u32 i = 0; i < qwc; i++) to_device(ch, dma_ptr(ring(ee_regs, data + i * 16), 16), 1);
            else to_device(ch, dma_ptr(data, qwc * 16), qwc);
        }
        *reg(ee_regs, ch, MADR) = data + qwc * 16;
        tadr = next;
        if (end || (tie && irq)) break;
    }
    *reg(ee_regs, ch, TADR) = tadr;
    *reg(ee_regs, ch, QWC) = 0;
    *chcr = (*chcr & ~0x30u) | (u32)asp << 4;
    return 1;
}

void dmac_start(u8 *ee_regs, int ch) {
    u32 *chcr = reg(ee_regs, ch, CHCR);
    u32 mode = (*chcr >> 2) & 3;
    const u32 from = *reg(ee_regs, ch, MADR), sent = *reg(ee_regs, ch, QWC) & 0xffff;
    if (*(u32 *)(ee_regs + 0xe000) & 1 || 1) {              /* D_CTRL.DMAE [guess: always on] */
        if ((mode == 1 || mode == 3) && ch != 8) {                /* 3 is reserved and runs as a chain (ps2-native-recomp ebf1697, NOTICE) */
            if (!transfer_chain(ee_regs, ch)) return;             /* waits for the MFIFO: STR stays set, no interrupt yet */
        }
        else if (mode == 2) transfer_interleave(ee_regs, ch);
        else transfer_normal(ee_regs, ch);
    }
    *chcr &= ~0x100u;
    if (ch == 1) { void gif_vif1_idle(void); gif_vif1_idle(); }   /* VIF1's list ended: PATH3 held behind the mask may go */
    *(u32 *)(ee_regs + 0xe010) |= 1u << ch;                  /* D_STAT channel done */
    k_dmac_raise(ch);
    if (ch == 8) {
        const int drain = mfifo_channel(ee_regs);
        if (drain >= 0 && (*reg(ee_regs, drain, CHCR) & 0x100u)) {
            const u32 last = *(u32 *)(ee_regs + 0xe040) | 15;
            ring_full = ((from - ring(ee_regs, *reg(ee_regs, drain, TADR))) & last) + sent * 16 == last + 1;
            dmac_start(ee_regs, drain);
            ring_full = 0;
        }
    }
}
