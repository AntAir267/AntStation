/* VIF0 / VIF1: the vector units' interfaces. DMA (and EE writes to the FIFOs at 0x10004000 /
   0x10005000) hand them 32-bit words: VIFcodes and their data. Everything runs synchronously, so a
   command is collected whole (across DMA transfers if need be) and then done at once:
   UNPACK into VU data memory (all formats, mask, CL/WL write cycles, row/column modes), MPG into
   micro memory, MSCAL/MSCALF/MSCNT start the VU, DIRECT/DIRECTHL go to the GIF as PATH2, and the
   register commands. Written from Sony's EE User's Manual (VIF chapter) and checked against
   ps2-native-recomp's runtime where noted. VIF1's registers at 0x10003c00 are read here too. */
#include <stddef.h>
#include <string.h>
#include "kernel.h"
#include "dmac.h"
#include "vu.h"

void gif_path2(const u8 *qw, u32 qwc);
void gif_mask_path3(int on);

typedef struct Vif {
    u32 stat, err, mark, cl, wl, mode, num, mask, code, itops, base, ofst, tops, itop, top;
    u32 row[4], col[4];
    int dbf, mskpath3;
    /* the command being collected */
    u32 cmd, need, have;
    u32 buf[0x10000 * 4 + 4];   /* DIRECT can carry 65536 qwords */
} Vif;
static Vif vifs[2];

/* the write cycle as UNPACK uses it: WL 0 means 256, and CL = WL = 0 is a normal write
   [verified 2026-11-18: ps2-native-recomp tests/vif_cycle.cpp cases] */
static void cycle_eff(const Vif *v, u32 *cl, u32 *wl) {
    *wl = v->wl ? v->wl : 256;
    *cl = (v->cl == 0 && v->wl == 0) ? *wl : v->cl;
}

/* words of data that follow a VIFcode (0 for one-word commands) */
static u32 data_words(Vif *v, u32 code, int n) {
    u32 cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff, imm = code & 0xffff;
    if (cmd == 0x20) return 1;                                  /* STMASK */
    if (cmd == 0x30 || cmd == 0x31) return 4;                   /* STROW, STCOL */
    if (cmd == 0x4a) return (num ? num : 256) * 2;              /* MPG */
    if (n == 1 && (cmd == 0x50 || cmd == 0x51)) return (imm ? imm : 65536) * 4;   /* DIRECT(HL) */
    if ((cmd & 0x60) == 0x60) {                                 /* UNPACK */
        u32 vn = (cmd >> 2) & 3, vl = cmd & 3, vecs = num ? num : 256;
        u32 cl, wl; cycle_eff(v, &cl, &wl);
        u32 in = vecs;                                          /* input vectors */
        if (wl > cl) in = (vecs / wl) * cl + (vecs % wl < cl ? vecs % wl : cl);   /* filling write (CL 0: none) */
        u32 bits = (32 >> vl) * (vn + 1);                       /* V4-5: 16 bits */
        if (vn == 3 && vl == 3) bits = 16;
        return (in * bits + 31) / 32;
    }
    return 0;
}

static u32 unpack_elem(const u8 *src, u32 bitpos, int bits, int usn) {
    switch (bits) {
    case 32: { u32 x; memcpy(&x, src + bitpos / 8, 4); return x; }
    case 16: { u16 x; memcpy(&x, src + bitpos / 8, 2); return usn ? x : (u32)(s32)(s16)x; }
    default: { u8 x = src[bitpos / 8]; return usn ? x : (u32)(s32)(s8)x; }
    }
}

static void unpack(Vif *v, int n, u32 code, const u32 *data) {
    VU *vu = &g_vu[n];
    u32 cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff, imm = code & 0xffff;
    u32 vn = (cmd >> 2) & 3, vl = cmd & 3, masked = (cmd >> 4) & 1;
    int usn = (imm >> 14) & 1;
    u32 addr = imm & 0x3ff;
    if (n == 1 && (imm & 0x8000)) addr += v->tops;              /* FLG: relative to TOPS */
    u32 qmask = vu->data_size / 16 - 1;
    u32 vecs = num ? num : 256, cl, wl;
    cycle_eff(v, &cl, &wl);
    int elems = (int)vn + 1, bits = 32 >> vl, v45 = vn == 3 && vl == 3;
    const u8 *src = (const u8 *)data;
    u32 bitpos = 0, cycle = 0;
    for (u32 k = 0; k < vecs; k++) {
        /* write cycles: skipping (CL >= WL) writes WL of every CL qwords; filling (CL < WL)
           takes data for the first CL of every WL and writes the rest without data */
        int have_data = !(wl > cl && cycle >= cl);
        u32 val[4] = {0, 0, 0, 0};
        if (have_data) {
            if (v45) {
                u16 x; memcpy(&x, src + bitpos / 8, 2); bitpos += 16;
                val[0] = (x & 0x1f) << 3; val[1] = ((x >> 5) & 0x1f) << 3; val[2] = ((x >> 10) & 0x1f) << 3; val[3] = ((x >> 15) & 1) << 7;
            } else {
                for (int e = 0; e < elems; e++) { val[e] = unpack_elem(src, bitpos, bits, usn); bitpos += bits; }
                if (elems == 1) val[1] = val[2] = val[3] = val[0];            /* S-x: all four */
                /* V2: z, w and V3: w are indeterminate on the chip [guess: left as unpacked
                   (0); ps2-native-recomp does the same] */
            }
        }
        u32 *dst = (u32 *)(vu->data + ((addr & qmask) * 16));
        int r = cycle < 3 ? (int)cycle : 3;
        for (int e = 0; e < 4; e++) {
            u32 m = masked ? (v->mask >> ((r * 4 + e) * 2)) & 3 : 0;
            if (!have_data && !masked) m = 1;                   /* filling without a mask: ROW [guess] */
            u32 x;
            switch (m) {
            case 0:
                x = val[e];
                if (v->mode == 1) x += v->row[e];
                else if (v->mode == 2) { x += v->row[e]; v->row[e] = x; }
                break;
            case 1: x = v->row[e]; break;
            case 2: x = v->col[r]; break;
            default: continue;                                  /* write-protected */
            }
            dst[e] = x;
        }
        addr++;
        cycle++;
        if (cl >= wl) {                                         /* skipping: after WL written, skip CL - WL */
            if (cycle == wl) { addr += cl - wl; cycle = 0; }
        } else if (cycle == wl) cycle = 0;
    }
    v->num = 0;
}

/* PS2_GS_STATS counters for VIF1 (logged by kernel.c every 300 VBLANKs): [0] words in, [1] MSCAL/
   MSCALF/MSCNT, [2] MPG, [3] UNPACK, [4] DIRECT/DIRECTHL; vu1.c adds [5] VU1 runs by a translated
   program, [6] VU1 runs in the interpreter; vu_ops.h [7] XGKICKs */
u64 g_vif_stats[8];

static void execute(Vif *v, int n, u32 code, const u32 *data) {
    u32 cmd = (code >> 24) & 0x7f, num = (code >> 16) & 0xff, imm = code & 0xffff;
    v->code = code;
    if (n == 1) {
        extern int giflog_on(void);                         /* PS2_GIFLOG: VIF1's path-3 and sync commands too */
        if (giflog_on() && (cmd == 0x06 || cmd == 0x10 || cmd == 0x11 || cmd == 0x13 || cmd == 0x14 || cmd == 0x15 || cmd == 0x17 || cmd == 0x50 || cmd == 0x51))
            LOG("giflog VIF1 %s %#x", cmd == 0x06 ? "MSKPATH3" : cmd == 0x13 ? "FLUSHA" : cmd >= 0x50 ? "DIRECT" : cmd >= 0x14 ? "MSCAL" : "FLUSH", imm);
        if (cmd == 0x14 || cmd == 0x15 || cmd == 0x17) g_vif_stats[1]++;
        else if (cmd == 0x4a) g_vif_stats[2]++;
        else if ((cmd & 0x60) == 0x60) g_vif_stats[3]++;
        else if (cmd == 0x50 || cmd == 0x51) g_vif_stats[4]++;
    }
    switch (cmd) {
    case 0x00: break;                                           /* NOP */
    case 0x01: v->cl = imm & 0xff; v->wl = (imm >> 8) & 0xff; break;   /* STCYCL */
    case 0x02: if (n == 1) { v->ofst = imm & 0x3ff; v->dbf = 0; v->tops = v->base; } break;   /* OFFSET */
    case 0x03: if (n == 1) v->base = imm & 0x3ff; break;        /* BASE */
    case 0x04: v->itops = imm & 0x3ff; break;                   /* ITOP */
    case 0x05: v->mode = imm & 3; break;                        /* STMOD */
    case 0x06: if (n == 1) { v->mskpath3 = (imm >> 15) & 1; gif_mask_path3(v->mskpath3); } break;   /* MSKPATH3 */
    case 0x07: v->mark = imm; break;                            /* MARK */
    case 0x10: case 0x11: case 0x13: break;                     /* FLUSHE, FLUSH, FLUSHA: VU and GIF are done already */
    case 0x14: case 0x15: case 0x17: {                          /* MSCAL, MSCALF, MSCNT */
        VU *vu = &g_vu[n];
        vu->itop = v->itops;
        if (n == 1) {                                           /* double buffer: TOP = TOPS, then swap */
            vu->top = v->tops; v->top = v->tops; v->itop = v->itops;
            v->dbf ^= 1;
            v->tops = v->base + (v->dbf ? v->ofst : 0);
        }
        vu_run(n, cmd == 0x17 ? vu->tpc : (u32)imm * 8);
        break;
    }
    case 0x20: v->mask = data[0]; break;                        /* STMASK */
    case 0x30: memcpy(v->row, data, 16); break;                 /* STROW */
    case 0x31: memcpy(v->col, data, 16); break;                 /* STCOL */
    case 0x4a: {                                                /* MPG */
        VU *vu = &g_vu[n];
        u32 bytes = (num ? num : 256) * 8, at = ((u32)imm * 8) & (vu->micro_size - 1);
        for (u32 o = 0; o < bytes; o += 8)
            memcpy(vu->micro + ((at + o) & (vu->micro_size - 1)), (const u8 *)data + o, 8);
        vu_micro_written(n, at, bytes);
        break;
    }
    case 0x50: case 0x51:                                       /* DIRECT, DIRECTHL -> PATH2 */
        if (n == 1) gif_path2((const u8 *)data, imm ? imm : 65536);
        break;
    default:
        if ((cmd & 0x60) == 0x60) { unpack(v, n, code, data); break; }
        LOG("VIF%d: unknown command %08x", n, code);
    }
    if (code & 0x80000000u) {                                   /* I bit: interrupt after the command */
        v->stat |= 0x800;
        k_irq_raise(4 + n);                                     /* INTC VIF0 / VIF1 */
    }
}

/* words from DMA (channels 0/1) or EE writes to the FIFO */
void vif_write(int n, const u32 *words, u32 count) {
    Vif *v = &vifs[n];
    if (n == 1) g_vif_stats[0] += count;
    if (!g_vu[0].micro) vu_init();                              /* VU memory before the first MPG/UNPACK */
    for (u32 i = 0; i < count; ) {
        if (!v->need && !v->have) {                             /* a new VIFcode */
            u32 code = words[i++];
            u32 need = data_words(v, code, n);
            if (!need) { execute(v, n, code, NULL); continue; }
            v->cmd = code; v->need = need; v->have = 0;
            continue;
        }
        u32 take = v->need - v->have;
        if (take > count - i) take = count - i;
        memcpy(v->buf + v->have, words + i, take * 4);
        v->have += take; i += take;
        if (v->have == v->need) {
            u32 code = v->cmd;
            v->need = v->have = 0;
            execute(v, n, code, v->buf);
        }
    }
}

/* VIFn registers (VIF0 0x10003800, VIF1 0x10003c00): 0 STAT, 10 FBRST, 20 ERR, 30 MARK, 40
   CYCLE, 50 MODE, 60 NUM, 70 MASK, 80 CODE, 90 ITOPS, a0 BASE, b0 OFST, c0 TOPS, d0 ITOP,
   e0 TOP, 100-130 R0-R3, 140-170 C0-C3. Returns 1 if handled. */
int vif_reg_read(u32 phys, u32 *out) {
    if (phys < 0x10003800u || phys >= 0x10004000u) return 0;
    Vif *v = &vifs[phys >= 0x10003c00u];
    u32 o = phys & 0x3f0;
    switch (o) {
    case 0x000: *out = v->stat | (v->need ? 0x3 : 0) | ((u32)v->dbf << 7); return 1;
    case 0x020: *out = v->err; return 1;
    case 0x030: *out = v->mark; return 1;
    case 0x040: *out = v->cl | (v->wl << 8); return 1;
    case 0x050: *out = v->mode; return 1;
    case 0x060: *out = v->num; return 1;
    case 0x070: *out = v->mask; return 1;
    case 0x080: *out = v->code; return 1;
    case 0x090: *out = v->itops; return 1;
    case 0x0a0: *out = v->base; return 1;
    case 0x0b0: *out = v->ofst; return 1;
    case 0x0c0: *out = v->tops; return 1;
    case 0x0d0: *out = v->itop; return 1;
    case 0x0e0: *out = v->top; return 1;
    }
    if (o >= 0x100 && o < 0x140) { *out = v->row[(o - 0x100) >> 4]; return 1; }
    if (o >= 0x140 && o < 0x180) { *out = v->col[(o - 0x140) >> 4]; return 1; }
    return 0;
}
int vif_reg_write(u32 phys, u32 val) {
    if (phys < 0x10003800u || phys >= 0x10004000u) return 0;
    int n = phys >= 0x10003c00u;
    Vif *v = &vifs[n];
    u32 o = phys & 0x3f0;
    if (o == 0x010) {                                           /* FBRST: RST, FBK, STP, STC */
        if (val & 1) { memset(v, 0, offsetof(Vif, buf)); }
        if (val & 8) v->stat &= ~0xf00u;                        /* STC: clear stall/interrupt bits */
        return 1;
    }
    if (o == 0x020) { v->err = val; return 1; }
    if (o == 0x030) { v->mark = val; return 1; }
    return 1;                                                   /* the rest are read-only */
}
