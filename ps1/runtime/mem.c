/* PS1 layer: the memory map (psx-spx "Memory Map", "I/O Map"). Our own code.

   RAM (2 MB, mirrored over the first 8 MB of KUSEG/KSEG0/KSEG1) and the scratchpad are reached inline by
   cpu.h; this file answers everything else: the hardware registers at 0x1f801000-0x1f802fff (memory control,
   SIO, interrupts, DMA, timers, CD-ROM, GPU, MDEC, SPU), expansion regions 1-3 (nothing there: reads 0xff..), the
   BIOS ROM region (no BIOS image: reads 0, see bios.c) and the cache control register at 0xfffe0130.
   A 16- or 8-bit access to a 32-bit register reads/writes the register's low bits (writes as a 32-bit store of
   the value, which ps1-tests' io-access-bitwidth shows most registers do); the SPU and CD-ROM take their own sizes. */
#include "ps1.h"

/* 4 bytes over: a misaligned access at the very end (no address errors are raised) stays inside */
static u8 ram[PS1_RAM_SIZE + 4];
u8 *ps1_ram = ram;
u8 ps1_scratch[1024 + 4];
u8 *ps1_scratch_ptr = ps1_scratch;
static u32 memctrl[9], ram_size = 0x00000b88, cache_ctrl;
static u32 exp2_post;
static int unmapped_logged;

static u32 io_read(u32 p, int size) {
    if (p < 0x1f801024) return memctrl[(p - 0x1f801000) >> 2];
    if (p >= 0x1f801040 && p < 0x1f801060) return sio_read(p, size);
    if (p == 0x1f801060) return ram_size;
    if (p == 0x1f801070) return irq_stat;
    if (p == 0x1f801074) return irq_mask;
    if (p >= 0x1f801080 && p < 0x1f801100) return dma_read(p & ~3u);
    if (p >= 0x1f801100 && p < 0x1f801130) return timers_read(p & ~3u);
    if (p >= 0x1f801800 && p < 0x1f801804) return cdrom_read(p);
    if (p == 0x1f801810 || p == 0x1f801814) return gpu_read(p);
    if (p == 0x1f801820 || p == 0x1f801824) return mdec_read(p);
    if (p >= 0x1f801c00 && p < 0x1f802000) return spu_read(p, size);
    if (p >= 0x1f802000 && p < 0x1f803000) return 0xffffffffu;          /* expansion 2 (DTL, POST) */
    if (unmapped_logged < 32) { unmapped_logged++; ps1_logf("ps1: read of unmapped I/O %08x\n", p); }
    return 0;
}

static void io_write(u32 p, u32 v, int size) {
    if (p < 0x1f801024) { memctrl[(p - 0x1f801000) >> 2] = v; return; }
    if (p >= 0x1f801040 && p < 0x1f801060) { sio_write(p, v, size); return; }
    if (p == 0x1f801060) { ram_size = v; return; }
    if (p == 0x1f801070) { irq_stat &= v; return; }                     /* writing 0 acknowledges */
    if (p == 0x1f801074) { irq_mask = v & 0x7ff; ps1_check_irq(&ps1_cpu); return; }
    if (p >= 0x1f801080 && p < 0x1f801100) { dma_write(p & ~3u, v); return; }
    if (p >= 0x1f801100 && p < 0x1f801130) { timers_write(p & ~3u, v); return; }
    if (p >= 0x1f801800 && p < 0x1f801804) { cdrom_write(p, v & 0xff); return; }
    if (p == 0x1f801810 || p == 0x1f801814) { gpu_write(p, v); return; }
    if (p == 0x1f801820 || p == 0x1f801824) { mdec_write(p, v); return; }
    if (p >= 0x1f801c00 && p < 0x1f802000) { spu_write(p, v, size); return; }
    if (p >= 0x1f802000 && p < 0x1f803000) { if (p == 0x1f802041) exp2_post = v; return; }
    if (unmapped_logged < 32) { unmapped_logged++; ps1_logf("ps1: write of unmapped I/O %08x = %08x\n", p, v); }
}

static u32 rd(u32 a, int size) {
    if (a == 0xfffe0130u) return cache_ctrl;
    const u32 p = a & 0x1fffffffu;
    if (p >= 0x1f801000 && p < 0x1f803000) {
        const u32 sh = size < 4 ? (p & 3) * 8 : 0;
        if (p >= 0x1f801c00 && p < 0x1f802000) return spu_read(p, size);
        if (p >= 0x1f801040 && p < 0x1f801060) return sio_read(p, size);     /* 8/16-bit registers */
        if (p >= 0x1f801800 && p < 0x1f801804) {
            u32 v = cdrom_read(p);
            if (size >= 2) v |= cdrom_read(p) << 8;            /* the CD-ROM's 8-bit port, read twice for 16 bits */
            if (size == 4) v |= (cdrom_read(p) << 16) | (cdrom_read(p) << 24);
            return v;
        }
        return io_read(p & ~3u, size) >> sh;
    }
    if (p >= 0x1f000000 && p < 0x1f800000) return 0xffffffffu;         /* expansion 1: nothing plugged in */
    if (p >= 0x1fa00000 && p < 0x1fc00000) return 0xffffffffu;         /* expansion 3 */
    if (p >= 0x1fc00000 && p < 0x1fc80000) return 0;                   /* BIOS ROM: none (HLE) */
    if (unmapped_logged < 32) { unmapped_logged++; ps1_logf("ps1: read of unmapped %08x\n", a); }
    return 0;
}

static void wr(u32 a, u32 v, int size) {
    if (a == 0xfffe0130u) { cache_ctrl = v; return; }
    const u32 p = a & 0x1fffffffu;
    if (p >= 0x1f801000 && p < 0x1f803000) {
        if (p >= 0x1f801c00 && p < 0x1f802000) { spu_write(p, v, size); return; }
        if (p >= 0x1f801800 && p < 0x1f801804) { cdrom_write(p, v & 0xff); return; }
        if (p >= 0x1f801040 && p < 0x1f801060) { sio_write(p, v, size); return; }
        io_write(size == 4 ? p : (p & ~3u), size == 4 ? v : v << ((p & 3) * 8), size);
        return;
    }
    if (p >= 0x1fc00000 && p < 0x1fc80000) return;                     /* ROM */
    if (p >= 0x1f000000 && p < 0x1f800000) return;
    if (p >= 0x1fa00000 && p < 0x1fc00000) return;
    if (unmapped_logged < 32) { unmapped_logged++; ps1_logf("ps1: write of unmapped %08x = %08x\n", a, v); }
}

u32 ps1_read8(u32 a) { return rd(a, 1) & 0xffu; }
u32 ps1_read16(u32 a) { return rd(a, 2) & 0xffffu; }
u32 ps1_read32(u32 a) { return rd(a, 4); }
void ps1_write8(u32 a, u32 v) { wr(a, v & 0xff, 1); }
void ps1_write16(u32 a, u32 v) { wr(a, v & 0xffff, 2); }
void ps1_write32(u32 a, u32 v) { wr(a, v, 4); }
