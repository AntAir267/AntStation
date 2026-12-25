/* EE hardware registers (0x10000000-0x1000ffff) and GS privileged registers (0x12000000-...).
   For now a register file that remembers writes and logs the first access to each address; real
   behaviour (DMAC, VIF, GIF, timers, IPU, SIF) is added as the game needs it. */
#include <string.h>
#include "kernel.h"
#include "dmac.h"
#include "vu.h"
#include "gs.h"

int vif_reg_read(u32 phys, u32 *out);
u32 gif_read_local(u8 *dst, u32 qwc);

/* GS privileged registers (0x12000000-0x12001fff): the GS side's gs code takes them over with
   strong gs_priv_read/gs_priv_write (CSR events, IMR, SIGLBLID); until then, a register file. */
static u8 gs_regs[0x2000];
__attribute__((weak)) u64 gs_priv_read(u32 a) { u64 v = 0; memcpy(&v, gs_regs + (a & 0x1ff8), 8); return v; }
__attribute__((weak)) void gs_priv_write(u32 a, u64 v) { memcpy(gs_regs + (a & 0x1ff8), &v, 8); }
int vif_reg_write(u32 phys, u32 val);

static u8 ee_regs[0x10000];
static u8 seen_r[0x12000 / 4], seen_w[0x12000 / 4];
static u32 gs_imr = 0xff00, crt_mode;

void hw_set_crt(u32 interlace, u32 mode, u32 field) { crt_mode = mode; LOG("SetGsCrt(interlace=%u, mode=%#x, field=%u)", interlace, mode, field); gs_set_crt(interlace, mode, field); }
u32 hw_gs_imr(void) { return gs_imr; }
void hw_set_gs_imr(u32 v) { gs_imr = v; }
static void timers_boot(void);
void hw_init(void) { timers_boot(); }
void hw_tick(u64 now_us) { (void)now_us; }          /* CSR VSINT/FIELD are the GS code's (gs_vsync) */

/* EE timers 0-3 at 0x10000000/0800/1000/1800: COUNT +0, MODE +0x10, COMP +0x20, HOLD +0x30.
   The count follows real time from the clock MODE selects (bus 147.456 MHz, /16, /256, or
   HBLANK at 15734 Hz); a compare match or overflow raises INTC 9 + n when
   MODE enables it (CMPE, OVFE), as Play! does (Source/ee/Timer.cpp). */
typedef struct Timer { u32 mode; u64 base_us; u32 base_count;
    u32 flags;                  /* MODE's EQUF (400h) and OVFF (800h) */
    u64 rem;                    /* the part of a tick already gone, in 1/1000000 ticks */
} Timer;
static Timer timers[4];
/* The BIOS leaves timer 2 running (MODE 82h: counting, bus clock / 256); a game may read its count as a random seed without
   setting it up (ps2-native-recomp 20977e6, NOTICE) */
static void timers_boot(void) {
    const u32 mode = 0x82;
    timers[2] = (Timer){ .mode = mode, .base_us = k_now_us() };
    memcpy(ee_regs + 0x1010, &mode, 4);
}
/* PATH3 looks busy in GIF_STAT for the time its data takes on the bus (2 EE cycles a qword): a game may wait to see it start before
   it goes on (ps2-native-recomp 65c95dc, NOTICE). Under a clock that stands still while a game polls, 64 reads at one time end it.
   The first look after a transfer always finds it running: the GS work is done on the spot, so on the wall clock the bus time is often
   over before the game looks, and one that waits to see the start would wait for ever (Thrill Drive 3, 0x1814ff0). */
static u64 p3_until /* EE cycles */, p3_at; static int p3_reads, p3_unseen;
/* the clock in EE cycles. A busy time more than a field ahead of it means nothing: the clock went back under it (an older save state
   was loaded) */
static u64 p3_clock(void) {
    const u64 now = k_now_us() * 295;
    if (p3_until > now + 16683u * 295u) p3_until = 0;
    return now;
}
void hw_path3_sent(u32 qwc) {
    const u64 now = p3_clock();
    p3_until = (p3_until > now ? p3_until : now) + qwc * 2u;
    p3_reads = 0;
    if (qwc) p3_unseen = 1;
}
static u32 path3_busy(void) {
    const u32 busy = 1u << 9 | 3u << 10;                    /* OPH, APATH 3 */
    const int first = p3_unseen;
    p3_unseen = 0;
    const u64 now = p3_clock();
    if (now != p3_at) { p3_at = now; p3_reads = 0; }
    if (now >= p3_until) return first ? busy : 0;
    if (p3_reads++ >= 64) { p3_until = 0; return 0; }
    return busy;
}
static u64 timer_hz(u32 mode) {
    switch (mode & 3) { case 0: return 147456000; case 1: return 9216000; case 2: return 576000; default: return 15734; }
}
static u32 timer_comp(int t) { u32 c; memcpy(&c, ee_regs + t * 0x800 + 0x20, 4); c &= 0xffff; return c ? c : 0x10000; }
/* Bring a timer up to now: its count, the flags for what it passed on the way, and their interrupts. */
static void timer_advance(int t, u64 now) {
    Timer *tm = &timers[t];
    const u64 us = now > tm->base_us ? now - tm->base_us : 0;
    tm->base_us = now;
    if (!(tm->mode & 0x80)) return;                         /* CUE */
    const u64 hz = timer_hz(tm->mode), comp = timer_comp(t), part = us % 1000000 * hz + tm->rem;
    u64 n = tm->base_count + us / 1000000 * hz + part / 1000000;       /* whole seconds apart: no overflow, however long nobody looked */
    u32 hit = 0;
    tm->rem = part % 1000000;
    if (tm->mode & 0x40) {                                  /* ZRET: back to 0 at the compare value */
        if (tm->base_count >= comp && n >= 0x10000) { hit |= 0x800; n -= 0x10000; if (n >= comp) { hit |= 0x400; n %= comp; } }
        else if (tm->base_count < comp && n >= comp) { hit |= 0x400; n %= comp; }
    } else {
        if ((tm->base_count < comp && n >= comp) || n >= 0x10000 + comp) hit |= 0x400;
        if (n >= 0x10000) hit |= 0x800;
    }
    tm->base_count = (u32)n & 0xffff;
    tm->flags |= hit;
    if (hit & (tm->mode & 0x300) << 2) k_irq_raise(9 + t);
}
static u32 timer_count(int t) { timer_advance(t, k_now_us()); return timers[t].base_count; }
void hw_timers_poll(u64 now) { for (int t = 0; t < 4; t++) if (timers[t].mode & 0x300) timer_advance(t, now); }
/* when the next timer interrupt is due (for the idle loop), or ~0 */
u64 hw_timers_next(void) {
    u64 best = ~0ull;
    for (int t = 0; t < 4; t++) {
        const Timer *tm = &timers[t];
        if (!(tm->mode & 0x80) || !(tm->mode & 0x300)) continue;
        const u64 comp = timer_comp(t), at = tm->base_count, hz = timer_hz(tm->mode);
        const u64 to_comp = at < comp ? comp - at : 0x10000 - at + comp, to_end = 0x10000 - at;
        u64 ticks = ~0ull;
        if (tm->mode & 0x100) ticks = to_comp;
        if (tm->mode & 0x200 && to_end < ticks && !(tm->mode & 0x40 && at < comp)) ticks = to_end;
        if (ticks == ~0ull) continue;
        const u64 due = tm->base_us + (ticks * 1000000 - tm->rem + hz - 1) / hz;
        if (due < best) best = due;
    }
    return best;
}
static int timer_reg(u32 phys, int *t) {
    if (phys >= 0x10002000u) return -1;
    *t = (phys >> 11) & 3;
    return phys & 0x7f;
}

static u8 *reg_ptr(u32 a, int *idx) {
    u32 p = a & 0x1fffffffu;
    if (p >= 0x10000000u && p < 0x10010000u) { *idx = (p - 0x10000000u) >> 2; return ee_regs + (p - 0x10000000u); }
    if (p >= 0x12000000u && p < 0x12002000u) { *idx = 0x4000 + ((p - 0x12000000u) >> 2); return gs_regs + (p - 0x12000000u); }
    fatal("hardware access outside known ranges: %08x", a);
}

static void note(u32 a, int write, u64 v, int size) {
    int idx;
    reg_ptr(a, &idx);
    u8 *seen = write ? seen_w : seen_r;
    if (!seen[idx]) {
        seen[idx] = 1;
        CPU *c = k_cur_cpu();
        LOG("hw %s%d %08x %s %#llx  (ra %08x)", write ? "W" : "R", size * 8, a, write ? "<-" : "", (unsigned long long)v, c ? (u32)c->r[31].d[0] : 0);
    }
}

static u64 rd(u32 a, int size) {
    u8 *vm = vu_mem_ptr(a & 0x1fffffffu);
    if (vm) { u64 v = 0; memcpy(&v, vm, size); return v; }     /* VU memory (vu.h) */
    if ((a & 0x1fffe000u) == 0x12000000u) {                     /* GS privileged registers */
        u64 v = gs_priv_read(a & 0x1fffffffu);
        if (size < 8) v >>= (a & 4) * 8;
        return size == 8 ? v : v & ((1ull << (size * 8)) - 1);
    }
    if ((a & 0x1ffff000u) == 0x10005000u) {                     /* VIF1 FIFO read: GS readback, a qword at a time */
        static u64 q[2]; u32 o = a & 15;
        if (o == 0) { q[0] = q[1] = 0; gif_read_local((u8 *)q, 1); }
        u64 v = 0; memcpy(&v, (u8 *)q + o, size); return v;
    }
    { u32 r; if (size == 4 && vif_reg_read(a & 0x1fffffffu, &r)) { note(a, 0, r, size); return r; } }
    int idx;
    u8 *p = reg_ptr(a, &idx);
    u32 phys = a & 0x1fffffffu;
    u64 v = 0;
    int t, tr = timer_reg(phys, &t);
    if (tr == 0x00) v = timer_count(t);
    else if (tr == 0x10) { timer_advance(t, k_now_us()); v = timers[t].mode | timers[t].flags; }
    else if (phys == 0x10003020u) { u32 gif_stat(void); v = gif_stat(); if (!(v & 2)) v |= path3_busy(); }   /* GIF_STAT: PATH3 mask and FIFO (gif.c) */
    else if (phys == 0x1000f000u) v = k_intc_stat();
    else if (phys == 0x1000f010u) v = k_intc_mask();
    else memcpy(&v, p, size);
    note(a, 0, v, size);
    k_poll();
    return v;
}

static void wr(u32 a, u64 v, int size) {
    u32 ph = a & 0x1fffffffu;
    u8 *vm = vu_mem_ptr(ph);
    if (vm) {
        memcpy(vm, &v, size);
        void vu_micro_written(int n, u32 addr, u32 size);   /* VU1's program memory written by the EE itself: as an upload does */
        if (ph - 0x11008000u < 0x4000u) vu_micro_written(1, ph - 0x11008000u, (u32)size);
        return;
    }
    if ((ph & 0x1fffe000u) == 0x12000000u) {                    /* GS privileged registers (64-bit) */
        if (size == 8) gs_priv_write(ph, v);
        else {
            u32 sh = (ph & 7) * 8; u64 m = (size == 8 ? ~0ull : ((1ull << (size * 8)) - 1)) << sh;
            /* CSR's event bits are write-1-to-clear: merging the current value would write them back
               as 1s and clear them, so a partial CSR write carries only its own bytes */
            if ((ph & ~7u) == 0x12001000u) gs_priv_write(ph & ~7u, (v << sh) & m);
            else { u64 o = gs_priv_read(ph & ~7u); gs_priv_write(ph & ~7u, (o & ~m) | ((v << sh) & m)); }
        }
        return;
    }
    if (ph >= 0x10004000u && ph < 0x10006000u) {                       /* VIF0 / VIF1 FIFO */
        u32 w[2] = { (u32)v, (u32)(v >> 32) };
        vif_write(ph >= 0x10005000u, w, size == 8 ? 2 : 1);
        return;
    }
    if (ph >= 0x10006000u && ph < 0x10007000u && size == 8) {          /* GIF FIFO: PATH3, a qword in two halves */
        static u64 half; static int odd;
        if (!odd) { half = v; odd = 1; return; }
        u64 q[2] = { half, v }; odd = 0;
        gif_write_path3((const u8 *)q, 1);
        return;
    }
    if (size == 4 && vif_reg_write(ph, (u32)v)) { note(a, 1, v, size); return; }
    int idx;
    u8 *p = reg_ptr(a, &idx);
    u32 phys = a & 0x1fffffffu;
    if (size < 4 && phys >= 0x10008000u && phys < 0x1000f000u) {       /* a byte or halfword of a DMA register (CHCR's start bit is in
                                                                          byte 1): the word with that part changed (ps2-native-recomp
                                                                          ebf1697, NOTICE); D_STAT's bits act when written as 1, so
                                                                          there only the written part */
        const u32 sh = (phys & 3) * 8, m = ((1u << (size * 8)) - 1) << sh;
        u32 o = 0;
        if ((phys & ~3u) != 0x1000e010u) memcpy(&o, p - (phys & 3), 4);
        wr(a & ~3u, (o & ~m) | (((u32)v << sh) & m), 4);
        return;
    }
    note(a, 1, v, size);
    if (phys == 0x1000f000u) { k_intc_ack((u32)v); return; }
    int t, tr = timer_reg(phys, &t);
    if (tr == 0x00) { timer_advance(t, k_now_us()); timers[t].base_count = (u32)v & 0xffff; timers[t].rem = 0; return; }
    if (tr == 0x10) {                                                  /* the two flags clear where a 1 is written */
        timer_advance(t, k_now_us());
        timers[t].mode = (u32)v & 0x3ff; timers[t].flags &= ~(u32)v;
        return;
    }
    if (tr == 0x20) timer_advance(t, k_now_us());
    if (phys == 0x1000e010u) {                                         /* D_STAT: clear status bits, toggle mask bits */
        u32 *st = (u32 *)(ee_regs + 0xe010), w = (u32)v;
        *st = (*st & ~(w & 0xffff)) ^ (w & 0xffff0000u);
        return;
    }
    if (phys >= 0x10008000u && phys < 0x1000e000u && (phys & 0xff) == 0) {   /* a channel's CHCR */
        int ch = dmac_channel(phys - 0x10000000u);
        if (ch >= 0) {
            memcpy(p, &v, size);
            if (v & 0x100) dmac_start(ee_regs, ch);
            return;
        }
    }
    if (phys == 0x1000f180u) { fputc((int)v, stderr); return; }       /* EE serial port: game debug text */
    memcpy(p, &v, size);
}

u8 hw_read8(u32 a) { return (u8)rd(a, 1); }
u16 hw_read16(u32 a) { return (u16)rd(a, 2); }
u32 hw_read32(u32 a) { return (u32)rd(a, 4); }
u64 hw_read64(u32 a) { return rd(a, 8); }
void hw_read128(u32 a, Q *q) { q->d[0] = rd(a, 8); q->d[1] = rd(a + 8, 8); }
void hw_write8(u32 a, u8 v) { wr(a, v, 1); }
void hw_write16(u32 a, u16 v) { wr(a, v, 2); }
void hw_write32(u32 a, u32 v) { wr(a, v, 4); }
void hw_write64(u32 a, u64 v) { wr(a, v, 8); }
void hw_write128(u32 a, const Q *q) { wr(a, q->d[0], 8); wr(a + 8, q->d[1], 8); }

int vu0_busy(CPU *c) { (void)c; return 0; }
u32 vu0_cfc2(CPU *c, int n) {
    if (n == 29) return 0;              /* VPU-STAT: VU0/VU1 idle [guess until VU1 exists] */
    return c->vi[n];
}
void vu0_ctc2(CPU *c, int n, u32 v) {
    if (n == 18) v &= 0xffffff;
    if (n == 28) { TRACE("FBRST %#x", v); return; }
    if (n == 31) LOG("CMSAR1 %#x: VU1 start (not implemented)", v);
    c->vi[n] = v;
}
