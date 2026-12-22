/* IOP memory map and hardware as the IOP's modules see it: RAM (and its mirrors below 8 MB), the 1 KB
   scratchpad, the interrupt controller (I_STAT/I_MASK/I_CTRL), the DMA controller's registers (DICR/DICR2,
   channels 0-13; 4 and 7 feed the SPU2 cores), the SPU2 registers at 0x1f900000, the USB host (OHCI) and the
   i.LINK chip as they answer with nothing attached, and a register file for everything else.

   Ported to C from ps2-native-recomp (runtime/src/iop/hw.cpp: read8..write32, hw::reset, raise_interrupt,
   set_interrupt_mask, next_pending_interrupt, acknowledge_interrupt, dma_done, dma_progress, start_dma,
   ohci_read/write, ilink_read/write, read, write), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; no SIO2 (the toolkit answers PADMAN/MCSERV in C), no PS2_WATCH_IOP or DMA
   register traces; the register file is a small table. */
#include "iopcore.h"

static u8 scratchpad[1024];

static int is_ram(u32 p) { return p < 0x00800000u; }
static int is_scratchpad(u32 p) { return (p & ~0x3FFu) == 0x1F800000u; }

u8 iop_read8(u32 a) {
    const u32 p = iop_phys(a);
    if (is_ram(p)) return g_iop_ram[p & (IOP_RAM_SIZE - 1)];
    if (is_scratchpad(p)) return scratchpad[p & 0x3FFu];
    return (u8)iop_hw_read(p, 1);
}
u16 iop_read16(u32 a) {
    const u32 p = iop_phys(a);
    u16 v;
    if (is_ram(p)) { memcpy(&v, g_iop_ram + (p & (IOP_RAM_SIZE - 1)), 2); return v; }
    if (is_scratchpad(p)) { memcpy(&v, scratchpad + (p & 0x3FEu), 2); return v; }
    return (u16)iop_hw_read(p, 2);
}
u32 iop_read32(u32 a) {
    const u32 p = iop_phys(a);
    u32 v;
    if (is_ram(p)) { memcpy(&v, g_iop_ram + (p & (IOP_RAM_SIZE - 1)), 4); return v; }
    if (is_scratchpad(p)) { memcpy(&v, scratchpad + (p & 0x3FCu), 4); return v; }
    return iop_hw_read(p, 4);
}
void iop_write8(u32 a, u8 v) {
    const u32 p = iop_phys(a);
    if (is_ram(p)) { g_iop_ram[p & (IOP_RAM_SIZE - 1)] = v; return; }
    if (is_scratchpad(p)) { scratchpad[p & 0x3FFu] = v; return; }
    iop_hw_write(p, v, 1);
}
void iop_write16(u32 a, u16 v) {
    const u32 p = iop_phys(a);
    if (is_ram(p)) { memcpy(g_iop_ram + (p & (IOP_RAM_SIZE - 1)), &v, 2); return; }
    if (is_scratchpad(p)) { memcpy(scratchpad + (p & 0x3FEu), &v, 2); return; }
    iop_hw_write(p, v, 2);
}
void iop_write32(u32 a, u32 v) {
    const u32 p = iop_phys(a);
    if (is_ram(p)) { memcpy(g_iop_ram + (p & (IOP_RAM_SIZE - 1)), &v, 4); return; }
    if (is_scratchpad(p)) { memcpy(scratchpad + (p & 0x3FCu), &v, 4); return; }
    iop_hw_write(p, v, 4);
}

/* ------------------------------------------------------------------------------- registers */
#define I_STAT 0x1F801070u
#define I_MASK 0x1F801074u
#define I_CTRL 0x1F801078u
#define DICR 0x1F8010F4u
#define DICR2 0x1F801574u

static u32 istat, imask, ictrl = 1, dicr, dicr2;
typedef struct Dma { u32 madr, bcr, chcr, tadr; } Dma;
static Dma dma[14];
static u32 ohci[0x18];
typedef struct Reg { u32 a, v; } Reg;
static Reg regs[512];
static int n_regs;
static u32 reported[256];
static int n_reported;

static u32 *reg_slot(u32 a, int create) {
    for (int i = 0; i < n_regs; i++) if (regs[i].a == a) return &regs[i].v;
    if (!create || n_regs == 512) return NULL;
    regs[n_regs] = (Reg){ a, 0 };
    return &regs[n_regs++].v;
}
static u32 reg_get(u32 a) { u32 *p = reg_slot(a, 0); return p ? *p : 0; }
static void reg_set(u32 a, u32 v) { u32 *p = reg_slot(a, 1); if (p) *p = v; }

static void report(const char *what, u32 a, u32 v) {
    for (int i = 0; i < n_reported; i++) if (reported[i] == a) return;
    if (n_reported < 256) reported[n_reported++] = a;
    LOG("[iop-io] %s %08x = %#x (pc %08x)", what, a, v, g_iop_cpu.pc);
}

static int dma_channel(u32 a, u32 *reg) {
    if (a >= 0x1F801080u && a < 0x1F8010F0u) { *reg = (a & 0xFu) >> 2; return (int)((a - 0x1F801080u) >> 4); }
    if (a >= 0x1F801500u && a < 0x1F801570u) { *reg = (a & 0xFu) >> 2; return 7 + (int)((a - 0x1F801500u) >> 4); }
    return -1;
}

static void dma_done_job(const IopJob *j) { iop_hw_dma_done(j->a); }

static void start_dma(unsigned ch) {
    Dma *d = &dma[ch];
    if (g_iop_trace) LOG("[iop-dma] start ch %u madr %08x bcr %08x chcr %08x", ch, d->madr, d->bcr, d->chcr);
    const u32 words = (d->bcr & 0xFFFFu) * ((d->bcr >> 16) ? (d->bcr >> 16) : 1u);
    if (ch == 4 || ch == 7) { spu2_dma(ch == 4 ? 0 : 1, d->madr, words, (d->chcr & 1u) != 0, (int)ch); return; }
    LOG("[iop-dma] channel %u start madr %08x bcr %08x chcr %08x (not emulated)", ch, d->madr, d->bcr, d->chcr);
    iop_hw_dma_done(ch);
}

void iop_hw_reset(void) {
    iop_register_job(IOP_JOB_DMA_DONE, dma_done_job);
    istat = imask = dicr = dicr2 = 0;
    ictrl = 1;
    n_regs = n_reported = 0;
    memset(dma, 0, sizeof dma);
    memset(scratchpad, 0, sizeof scratchpad);
    memset(ohci, 0, sizeof ohci);
    spu2_reset();
}

void iop_hw_raise(unsigned line) { if (line < 32) istat |= 1u << line; }

/* lines 32-38 are DMA channels 0-6 (DICR), 40-45 channels 7-12 (DICR2) */
void iop_hw_set_mask(unsigned line, int enabled) {
    if (line < 32) {
        if (enabled) imask |= 1u << line; else imask &= ~(1u << line);
        return;
    }
    if (enabled) { imask |= 8u; dicr |= 0x800000u; }
    if (line < 39) {
        const u32 bit = 1u << (16 + line - 32);
        if (enabled) dicr |= bit; else dicr &= ~bit;
    } else if (line >= 40 && line < 46) {
        const u32 bit = 1u << (16 + line - 40);
        if (enabled) dicr2 |= bit; else dicr2 &= ~bit;
    }
}

int iop_hw_next_pending(void) {
    if (!ictrl) return -1;
    const u32 pending = istat & imask;
    if (pending & 8u) {
        const u32 flags = (dicr >> 24) & (dicr >> 16) & 0x7Fu;
        if (flags) return 32 + __builtin_ctz(flags);
        const u32 flags2 = (dicr2 >> 24) & (dicr2 >> 16) & 0x3Fu;
        if (flags2) return 40 + __builtin_ctz(flags2);
        istat &= ~8u;
    }
    const u32 rest = istat & imask & ~8u;
    return rest ? __builtin_ctz(rest) : -1;
}

void iop_hw_ack(unsigned line) {
    if (line < 32) { istat &= ~(1u << line); return; }
    if (line < 39) dicr &= ~(1u << (24 + line - 32));
    else if (line >= 40) dicr2 &= ~(1u << (24 + line - 40));
    if (!(((dicr >> 24) & 0x7Fu) | ((dicr2 >> 24) & 0x3Fu))) istat &= ~8u;
}

void iop_hw_dma_done(unsigned ch) {
    if (ch >= 14 || !(dma[ch].chcr & 0x01000000u)) return;   /* a transfer the driver stopped never completes */
    dma[ch].chcr &= ~0x01000000u;
    if (ch < 7) dicr |= 1u << (24 + ch); else dicr2 |= 1u << (24 + ch - 7);
    istat |= 8u;
}

void iop_hw_dma_progress(unsigned ch, u32 madr) { if (ch < 14 && (dma[ch].chcr & 0x01000000u)) dma[ch].madr = madr; }

static u32 ohci_read(u32 a) {
    const u32 reg = (a - 0x1F801600u) >> 2;
    switch (reg) {
    case 0x00: return 0x110u;
    case 0x02: return ohci[reg] & ~1u;
    case 0x0E: return (u32)(iop_now() / 36864u) & 0xFFFFu;
    case 0x12: return 0x00000202u;
    default: return reg < 0x18 ? ohci[reg] : 0u;
    }
}
static void ohci_write(u32 a, u32 v) {
    const u32 reg = (a - 0x1F801600u) >> 2;
    if (reg >= 0x18) return;
    if (reg == 0x03) ohci[reg] &= ~v;
    else if (reg == 0x05) ohci[0x04] &= ~v;
    else if (reg == 0x04) ohci[reg] |= v;
    else ohci[reg] = v;
}

/* i.LINK with no cable: SOK follows LPSEn, resets clear at once, PHY reads answer 0 and raise IRQ 24 when unmasked (intr0/1/2 at
   +20/28/30, masks beside them); NodeID is valid (local bus) once the link is on (ps2-native-recomp 91eed64, NOTICE) */
#define ILINK_LINE 24u
#define ILINK 0x1F808400u
#define ILINK_END 0x1F808600u
static u32 ilink_read(u32 a) {
    const u32 v = reg_get(a);
    if (a == ILINK) return (reg_get(ILINK + 0x10u) & 2u) ? ((v ? v : 0xFFC00000u) | 1u) : v;
    if (a == ILINK + 0x08u) return v & ~0x03000000u;
    if (a == ILINK + 0x10u) return (v & 2u) ? (v | 8u) : v;
    if (a == ILINK + 0x14u) return v & ~0xC0000000u;
    return v;
}
static void ilink_irq(void) { for (u32 r = 0x20u; r <= 0x30u; r += 8) if (reg_get(ILINK + r) & reg_get(ILINK + r + 4)) { iop_hw_raise(ILINK_LINE); return; } }
static void ilink_write(u32 a, u32 v) {
    if (a == ILINK + 0x20u || a == ILINK + 0x28u || a == ILINK + 0x30u) { reg_set(a, reg_get(a) & ~v); return; }
    if (a == ILINK + 0x14u && (v & 0x80000000u)) { reg_set(a, ((v >> 24) & 0xFu) << 8); reg_set(ILINK + 0x20u, reg_get(ILINK + 0x20u) | 0x40000000u); ilink_irq(); return; }
    if (a == ILINK + 0x14u) { reg_set(a, 0); return; }
    reg_set(a, v);
    if (a == ILINK + 0x24u || a == ILINK + 0x2Cu || a == ILINK + 0x34u) ilink_irq();
}

u32 iop_hw_read(u32 a, unsigned size) {
    if (a >= 0x1F900000u && a < 0x1F900800u) return spu2_read(a, size);
    if (a >= 0x1F801600u && a < 0x1F801660u) return ohci_read(a);
    if (a >= ILINK && a < ILINK_END) { const u32 v = ilink_read(a & ~3u) >> ((a & 3u) * 8); report("read", a, v); return v; }
    if (a == I_STAT) return istat;
    if (a == I_MASK) return imask;
    if (a == I_CTRL) { const u32 v = ictrl; ictrl = 0; return v; }
    if (a == DICR) return dicr;
    if (a == DICR2) return dicr2;
    u32 reg = 0;
    const int ch = dma_channel(a, &reg);
    if (ch >= 0) {
        const Dma *d = &dma[ch];
        return (reg == 0 ? d->madr : reg == 1 ? d->bcr : reg == 2 ? d->chcr : d->tadr) >> ((a & 3u) * 8);
    }
    /* root counters: the count reads the IOP clock */
    if (((a >= 0x1F801100u && a < 0x1F801130u) || (a >= 0x1F801480u && a < 0x1F8014B0u)) && (a & 0xFu) == 0) return (u32)iop_now();
    const u32 v = reg_get(a);
    report("read", a, v);
    return v;
}

void iop_hw_write(u32 a, u32 v, unsigned size) {
    if (a >= 0x1F900000u && a < 0x1F900800u) { spu2_write(a, v, size); return; }
    if (a >= 0x1F801600u && a < 0x1F801660u) { ohci_write(a, v); return; }
    if (a >= ILINK && a < ILINK_END) { report("write", a, v); ilink_write(a & ~3u, v); return; }
    if (a == I_STAT) { istat &= v; return; }
    if (a == I_MASK) { imask = v; return; }
    if (a == I_CTRL) { ictrl = v & 1u; return; }
    if (a == DICR) { dicr = (dicr & 0x7F000000u & ~(v & 0x7F000000u)) | (v & 0x00FFFFFFu); return; }
    if (a == DICR2) { dicr2 = (dicr2 & 0x7F000000u & ~(v & 0x7F000000u)) | (v & 0x00FFFFFFu); return; }
    u32 reg = 0;
    const int ch = dma_channel(a, &reg);
    if (ch >= 0) {
        Dma *d = &dma[ch];
        u32 *target = reg == 0 ? &d->madr : reg == 1 ? &d->bcr : reg == 2 ? &d->chcr : &d->tadr;
        const unsigned shift = (a & 3u) * 8;
        const u32 mask = size >= 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u) << shift;
        const int was_running = (d->chcr & 0x01000000u) != 0;
        *target = (*target & ~mask) | ((v << shift) & mask);
        if (reg == 2 && (mask & 0x01000000u)) {
            if (d->chcr & 0x01000000u) start_dma((unsigned)ch);
            /* the start bit cleared on a running sound channel stops it: the SPU2 drops its queued blocks */
            else if (was_running && (ch == 4 || ch == 7)) spu2_dma_stop(ch == 4 ? 0 : 1);
        }
        return;
    }
    report("write", a, v);
    reg_set(a, v);
}
