/* GS local memory: 4 MB, the swizzled pixel layout of every PSM, host <-> local and local -> local
   transfers (BITBLTBUF/TRXPOS/TRXREG/TRXDIR) and CLUT loading.

   Adapted from ps2-native-recomp (runtime/src/gs/gs.cpp: the swizzle tables kBlock32 etc.,
   build_tables, page_address, read_pixel/write_pixel, feed_image, render_read_image, local_copy,
   load_clut), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp). Its tables match Play!'s GsPixelFormats.cpp
   (BSD-2) entry for entry [verified: read side by side]; nothing was copied from Play!.

   Changes from the original: C instead of C++; the local -> local copy runs pixel by pixel in the
   order TRXPOS DIR names (the original read the whole rectangle first and mirrored it for DIR != 0);
   the CLUT is the GS's 512 x 16-bit buffer, so CT32 and CT16 palettes share it as on hardware
   (CT32 colours are split into a low half at i and a high half at 256 + i); CLUT loads happen only
   for indexed texture formats. */
#include <string.h>
#include "kernel.h"
#include "gs.h"
#include "gs_vk.h"
#include "gs_rec.h"

GsState g_gs;
u8 g_gs_mem[GS_MEM_SIZE] __attribute__((aligned(64)));

static u32 off32[32][64], offz32[32][64];
static u32 off16[64][64], off16s[64][64], offz16[64][64], offz16s[64][64];
static u32 off8[64][128], off4[128][128];          /* off4 is in nibbles */

static const int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const int kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
static const int kColumn32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
static const int kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const int kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static const int kBlockZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
static const int kBlockZ16S[8][4] = {{24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3}, {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
static const int kColumn16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};   /* audit: not a key */
static const int kColumnWord[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};

__attribute__((constructor)) static void build_tables(void) {
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 64; x++) {
            int column = (y & 7) / 2, cy = y & 1, cx = x & 7;
            off32[y][x] = (u32)(kBlock32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
            offz32[y][x] = (u32)(kBlockZ32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
        }
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            int column = (y & 7) / 2, cy = y & 1, cx = x & 15;
            int inner = column * 64 + kColumn16[cy][cx] * 2;
            off16[y][x] = (u32)(kBlock16[y / 8][x / 16] * 256 + inner);
            off16s[y][x] = (u32)(kBlock16S[y / 8][x / 16] * 256 + inner);
            offz16[y][x] = (u32)(kBlockZ16[y / 8][x / 16] * 256 + inner);
            offz16s[y][x] = (u32)(kBlockZ16S[y / 8][x / 16] * 256 + inner);
        }
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 128; x++) {
            int block = kBlock32[(y / 16) & 3][(x / 16) & 7];
            int wx = x % 16, wy = y % 16;
            int column = wy / 4;
            wy %= 4;
            u32 table = (u32)((wy & 2) >> 1);
            u32 byte = (u32)(((wx & 8) >> 2) + ((wy & 2) >> 1));
            table ^= (u32)((y / 4) & 1);
            off8[y][x] = (u32)(block * 256 + column * 64 + kColumnWord[table][wy & 1][wx & 7] * 4) + byte;
        }
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++) {
            int block = kBlock16[(y / 16) & 7][(x / 32) & 3];
            int wx = x % 32, wy = y % 16;
            int column = wy / 4;
            wy %= 4;
            u32 shift = (u32)((wx & 0x18) + ((wy & 2) << 1));
            u32 nibble = shift / 4;
            u32 table = (u32)((wy & 2) >> 1);
            table ^= (u32)(column & 1);
            off4[y][x] = (u32)((column * 64 + block * 256 + kColumnWord[table][wy & 1][wx & 7] * 4) * 2) + nibble;
        }
    g_gs.cbp0 = g_gs.cbp1 = ~0u;
}

/* The tables for the Vulkan GS (gs_vk.c), one array: off32, offz32, off16, off16s, offz16, offz16s,
   off8, off4, in that order (offsets the shaders' gs_common.glsl names). */
const u32 *gs_swizzle_tables(size_t *bytes) {
    static u32 all[2048 * 2 + 4096 * 4 + 8192 + 16384];
    u32 *p = all;
    memcpy(p, off32, sizeof off32); p += 2048;
    memcpy(p, offz32, sizeof offz32); p += 2048;
    memcpy(p, off16, sizeof off16); p += 4096;
    memcpy(p, off16s, sizeof off16s); p += 4096;
    memcpy(p, offz16, sizeof offz16); p += 4096;
    memcpy(p, offz16s, sizeof offz16s); p += 4096;
    memcpy(p, off8, sizeof off8); p += 8192;
    memcpy(p, off4, sizeof off4);
    *bytes = sizeof all;
    return all;
}

#define WRAP(a) ((a) & (GS_MEM_SIZE - 1))
static inline u32 get32(u32 a) { u32 v; memcpy(&v, g_gs_mem + WRAP(a), 4); return v; }
static inline u16 get16(u32 a) { u16 v; memcpy(&v, g_gs_mem + WRAP(a), 2); return v; }
static inline void put32(u32 a, u32 v) { memcpy(g_gs_mem + WRAP(a), &v, 4); }
static inline void put16(u32 a, u16 v) { memcpy(g_gs_mem + WRAP(a), &v, 2); }

/* Byte address of the page holding (x, y): pages of pw x ph pixels, bw*64/pw of them in a row. */
static inline u32 page_address(u32 bp, u32 bw, u32 x, u32 y, u32 pw, u32 ph) {
    u32 per_row = bw * 64 / pw;
    if (!per_row) per_row = 1;
    return bp * 256 + ((x / pw) + (y / ph) * per_row) * 8192;
}

/* Bits per pixel of the data a transfer carries (PSMT8H/4HL/4HH: 8/4/4) */
u32 gs_bits_per_pixel(u32 psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}
/* A page's size in pixels as the memory layout has it: PSMT8H/4HL/4HH live in the top byte of 32-bit
   pixels, so they are laid out as those are, whatever a pixel's own bits say */
void gs_page_size(u32 psm, u32 *w, u32 *h) {
    const u32 bits = psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH ? 32 : gs_bits_per_pixel(psm);
    *w = bits <= 8 ? 128 : 64;
    *h = bits == 4 ? 128 : bits == 8 || bits == 16 ? 64 : 32;
}

u32 gs_read_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    switch (psm) {
    case PSMCT32: return get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]);
    case PSMCT24: return get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]) & 0xffffffu;
    case PSMZ32: return get32(page_address(bp, bw, x, y, 64, 32) + offz32[y & 31][x & 63]);
    case PSMZ24: return get32(page_address(bp, bw, x, y, 64, 32) + offz32[y & 31][x & 63]) & 0xffffffu;
    case PSMCT16: return get16(page_address(bp, bw, x, y, 64, 64) + off16[y & 63][x & 63]);
    case PSMCT16S: return get16(page_address(bp, bw, x, y, 64, 64) + off16s[y & 63][x & 63]);
    case PSMZ16: return get16(page_address(bp, bw, x, y, 64, 64) + offz16[y & 63][x & 63]);
    case PSMZ16S: return get16(page_address(bp, bw, x, y, 64, 64) + offz16s[y & 63][x & 63]);
    case PSMT8: return g_gs_mem[WRAP(page_address(bp, bw, x, y, 128, 64) + off8[y & 63][x & 127])];
    case PSMT4: {
        u32 n = off4[y & 127][x & 127];
        u8 b = g_gs_mem[WRAP(page_address(bp, bw, x, y, 128, 128) + n / 2)];
        return (n & 1) ? b >> 4 : b & 15u;
    }
    case PSMT8H: return get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]) >> 24;
    case PSMT4HL: return (get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]) >> 24) & 15u;
    case PSMT4HH: return get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]) >> 28;
    default: return get32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63]);
    }
}

void gs_write_pixel(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 value) {
    u32 a;
    switch (psm) {
    case PSMCT32: put32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63], value); break;
    case PSMZ32: put32(page_address(bp, bw, x, y, 64, 32) + offz32[y & 31][x & 63], value); break;
    case PSMCT24:
        a = page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63];
        put32(a, (get32(a) & 0xff000000u) | (value & 0xffffffu));
        break;
    case PSMZ24:
        a = page_address(bp, bw, x, y, 64, 32) + offz32[y & 31][x & 63];
        put32(a, (get32(a) & 0xff000000u) | (value & 0xffffffu));
        break;
    case PSMCT16: put16(page_address(bp, bw, x, y, 64, 64) + off16[y & 63][x & 63], (u16)value); break;
    case PSMCT16S: put16(page_address(bp, bw, x, y, 64, 64) + off16s[y & 63][x & 63], (u16)value); break;
    case PSMZ16: put16(page_address(bp, bw, x, y, 64, 64) + offz16[y & 63][x & 63], (u16)value); break;
    case PSMZ16S: put16(page_address(bp, bw, x, y, 64, 64) + offz16s[y & 63][x & 63], (u16)value); break;
    case PSMT8: g_gs_mem[WRAP(page_address(bp, bw, x, y, 128, 64) + off8[y & 63][x & 127])] = (u8)value; break;
    case PSMT4: {
        u32 n = off4[y & 127][x & 127];
        u8 *b = &g_gs_mem[WRAP(page_address(bp, bw, x, y, 128, 128) + n / 2)];
        *b = (n & 1) ? (u8)((*b & 0x0fu) | ((value & 15u) << 4)) : (u8)((*b & 0xf0u) | (value & 15u));
        break;
    }
    case PSMT8H:
        a = page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63];
        put32(a, (get32(a) & 0x00ffffffu) | (value << 24));
        break;
    case PSMT4HL:
        a = page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63];
        put32(a, (get32(a) & 0xf0ffffffu) | ((value & 15u) << 24));
        break;
    case PSMT4HH:
        a = page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63];
        put32(a, (get32(a) & 0x0fffffffu) | ((value & 15u) << 28));
        break;
    default: put32(page_address(bp, bw, x, y, 64, 32) + off32[y & 31][x & 63], value); break;
    }
}

/* ------------------------------------------------------------------------------ transfers */

static struct Xfer {
    int active, dir;                /* dir: 0 host -> local, 1 local -> host */
    u32 x, y;                       /* next pixel, relative to the rectangle */
    u8 carry[3];                    /* 24-bit pixels split across calls */
    u32 carried;
} xf;

int gs_xfer_active(void) { return xf.active; }

/* Steps to the next pixel of the rectangle; the transfer ends after the last one. */
static void xf_next(u32 rrw, u32 rrh) {
    if (++xf.x >= rrw) {
        xf.x = 0;
        if (++xf.y >= rrh) xf.active = 0;
    }
}

static void put_pixel(u32 value) {
    u64 buf = g_gs.bitbltbuf, pos = g_gs.trxpos, reg = g_gs.trxreg;
    u32 dbp = (u32)(buf >> 32) & 0x3fffu, dbw = (u32)(buf >> 48) & 0x3fu, dpsm = (u32)(buf >> 56) & 0x3fu;
    u32 dsax = (u32)(pos >> 32) & 0x7ffu, dsay = (u32)(pos >> 48) & 0x7ffu;
    u32 rrw = (u32)reg & 0xfffu, rrh = (u32)(reg >> 32) & 0xfffu;
    gs_write_pixel(dpsm, dbp, dbw, (dsax + xf.x) & 0x7ffu, (dsay + xf.y) & 0x7ffu, value);
    xf_next(rrw, rrh);
}

static u32 get_pixel(void) {
    u64 buf = g_gs.bitbltbuf, pos = g_gs.trxpos, reg = g_gs.trxreg;
    u32 sbp = (u32)buf & 0x3fffu, sbw = (u32)(buf >> 16) & 0x3fu, spsm = (u32)(buf >> 24) & 0x3fu;
    u32 ssax = (u32)pos & 0x7ffu, ssay = (u32)(pos >> 16) & 0x7ffu;
    u32 rrw = (u32)reg & 0xfffu, rrh = (u32)(reg >> 32) & 0xfffu;
    u32 v = gs_read_pixel(spsm, sbp, sbw, (ssax + xf.x) & 0x7ffu, (ssay + xf.y) & 0x7ffu);
    xf_next(rrw, rrh);
    return v;
}

/* Local -> local: pixel by pixel, in the order TRXPOS DIR gives (bit 0: right to left, bit 1:
   bottom to top), so an overlapping copy behaves as a sequential one would [guess: the GS copies
   in this order; the manual names DIR as the transmission direction for overlapping areas]. */
static void local_copy(void) {
    gs_touched();
    u64 buf = g_gs.bitbltbuf, pos = g_gs.trxpos, reg = g_gs.trxreg;
    u32 sbp = (u32)buf & 0x3fffu, sbw = (u32)(buf >> 16) & 0x3fu, spsm = (u32)(buf >> 24) & 0x3fu;
    u32 dbp = (u32)(buf >> 32) & 0x3fffu, dbw = (u32)(buf >> 48) & 0x3fu, dpsm = (u32)(buf >> 56) & 0x3fu;
    u32 ssax = (u32)pos & 0x7ffu, ssay = (u32)(pos >> 16) & 0x7ffu;
    u32 dsax = (u32)(pos >> 32) & 0x7ffu, dsay = (u32)(pos >> 48) & 0x7ffu, dir = (u32)(pos >> 59) & 3u;
    u32 rrw = (u32)reg & 0xfffu, rrh = (u32)(reg >> 32) & 0xfffu;
    if (g_gsvk) gsvk_copy(sbp, sbw, spsm, ssax, ssay, dbp, dbw, dpsm, dsax, dsay, rrw, rrh, dir);
    if (g_gsvk == 1) return;
    for (u32 j = 0; j < rrh; j++) {
        u32 y = (dir & 2) ? rrh - 1 - j : j;
        for (u32 i = 0; i < rrw; i++) {
            u32 x = (dir & 1) ? rrw - 1 - i : i;
            u32 v = gs_read_pixel(spsm, sbp, sbw, (ssax + x) & 0x7ffu, (ssay + y) & 0x7ffu);
            gs_write_pixel(dpsm, dbp, dbw, (dsax + x) & 0x7ffu, (dsay + y) & 0x7ffu, v);
        }
    }
}

void gs_xfer_start(void) {
    gsvk_init();
    u32 dir = (u32)g_gs.trxdir & 3u;
    if (dir == 1 && g_gsvk == 1) gsvk_sync();      /* local -> host reads the CPU's copy: bring it up to date */
    u32 rrw = (u32)g_gs.trxreg & 0xfffu, rrh = (u32)(g_gs.trxreg >> 32) & 0xfffu;
    memset(&xf, 0, sizeof xf);
    if (!rrw || !rrh) return;
    if (dir == 2) { local_copy(); return; }
    if (dir == 3) return;
    xf.active = 1;
    xf.dir = (int)dir;
}

/* Pixel i of a call's data, bits (4, 8, 16 or 32) a pixel, the first lowest. These divide the 8-byte units data comes in, so
   no pixel straddles two calls. */
static u32 packed_pixel(const u8 *data, u32 bits, u32 i) {
    u32 v = 0;
    if (bits == 4) return (data[i / 2] >> (i % 2 * 4)) & 15u;
    memcpy(&v, data + (size_t)i * (bits / 8), bits / 8);
    return v;
}

/* A call's data for the Vulkan GS, stepping xf as the CPU's loop in gs_xfer_write does. The bytes go as they are and the GPU
   unpacks them; 24-bit pixels, which straddle words and calls, go as a word each. */
static void vk_xfer_write(const u8 *data, u32 bytes, u32 bits) {
    static u32 vals[4096];
    const u64 buf = g_gs.bitbltbuf, pos = g_gs.trxpos, reg = g_gs.trxreg;
    const u32 dbp = (u32)(buf >> 32) & 0x3fffu, dbw = (u32)(buf >> 48) & 0x3fu, dpsm = (u32)(buf >> 56) & 0x3fu;
    const u32 dsax = (u32)(pos >> 32) & 0x7ffu, dsay = (u32)(pos >> 48) & 0x7ffu;
    u32 rrw = (u32)reg & 0xfffu, rrh = (u32)(reg >> 32) & 0xfffu;
    if (!rrw) rrw = 1;                                  /* TRXREG changed under the transfer: xf_next takes 0 as it takes 1 */
    if (!rrh) rrh = 1;
    const u8 *const end = data + bytes;
    const u32 have = (u32)(((bits == 24 ? xf.carried : 0) + (u64)bytes) * 8 / bits);
    for (u32 done = 0, n; done < have && xf.active; done += n) {
        if (xf.x < rrw) {
            const u32 left = (xf.y < rrh ? rrh - xf.y : 1) * rrw - xf.x;    /* below the rectangle (TRXREG again) the row still ends */
            n = have - done < left ? have - done : left;
            gsvk_write_rect(dbp, dbw, dpsm, dsax, dsay, rrw, xf.y * rrw + xf.x, n);
        } else {                                        /* right of it: one pixel, then the next row */
            n = 1;
            gsvk_write_rect(dbp, dbw, dpsm, (dsax + xf.x) & 0x7ffu, (dsay + xf.y) & 0x7ffu, 1, 0, 1);
        }
        if (bits != 24 && !done) gsvk_write(data, n, bits);
        else for (u32 i = 0, k; i < n; i += k) {
            for (k = 0; k < sizeof vals / 4 && i + k < n; k++) {
                if (bits != 24) { vals[k] = packed_pixel(data, bits, done + i + k); continue; }
                while (xf.carried < 3) xf.carry[xf.carried++] = *data++;
                vals[k] = xf.carry[0] | ((u32)xf.carry[1] << 8) | ((u32)xf.carry[2] << 16);
                xf.carried = 0;
            }
            gsvk_write(vals, k, 32);
        }
        if (xf.x < rrw) { xf.y += (xf.x + n) / rrw; xf.x = (xf.x + n) % rrw; } else { xf.x = 0; xf.y++; }
        if (!xf.x && xf.y >= rrh) xf.active = 0;
    }
    if (bits == 24 && xf.active) while (data < end) xf.carry[xf.carried++] = *data++;
}

void gs_xfer_write(const u8 *data, u32 bytes) {
    gs_touched();
    if (!xf.active || xf.dir != 0) return;
    u32 bits = gs_bits_per_pixel((u32)(g_gs.bitbltbuf >> 56) & 0x3fu);
    if (g_gsvk) {
        const struct Xfer was = xf;
        vk_xfer_write(data, bytes, bits);
        if (g_gsvk == 1) return;
        xf = was;                                       /* check: the CPU writes the same pixels its own way */
    }
    if (bits == 24) {
        for (u32 i = 0; i < bytes && xf.active; i++) {
            xf.carry[xf.carried++] = data[i];
            if (xf.carried == 3) {
                put_pixel(xf.carry[0] | ((u32)xf.carry[1] << 8) | ((u32)xf.carry[2] << 16));
                xf.carried = 0;
            }
        }
        return;
    }
    for (u32 i = 0, n = bytes * 8 / bits; i < n && xf.active; i++) put_pixel(packed_pixel(data, bits, i));
}

u32 gs_xfer_read(u8 *dst, u32 qwc) {
    u32 bytes = qwc * 16, used = 0;
    memset(dst, 0, bytes);
    if (!(xf.active || xf.carried) || xf.dir != 1) return 0;
    u32 bits = gs_bits_per_pixel((u32)(g_gs.bitbltbuf >> 24) & 0x3fu);
    if (bits == 24) {
        for (u32 i = 0; i < bytes && (xf.active || xf.carried); i++) {
            if (!xf.carried) {
                u32 v = get_pixel();
                xf.carry[0] = (u8)v; xf.carry[1] = (u8)(v >> 8); xf.carry[2] = (u8)(v >> 16);
                xf.carried = 3;
            }
            dst[i] = xf.carry[3 - xf.carried--];
            used = i + 1;
        }
    } else {
        for (u32 bit = 0; bit + bits <= bytes * 8 && xf.active; bit += bits) {
            u32 v = get_pixel();
            if (bits == 4) dst[bit / 8] |= (u8)((v & 15u) << (bit & 4));
            else memcpy(dst + bit / 8, &v, bits / 8);
            used = (bit + bits + 7) / 8;
        }
    }
    return (used + 15) / 16;
}

/* ------------------------------------------------------------------------------------ CLUT */

static int indexed(u32 psm) { return psm == PSMT8 || psm == PSMT8H || psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH; }

/* CLD: 0 no load, 1 load, 2 load and CBP0 = CBP, 3 load and CBP1 = CBP, 4 load if CBP != CBP0 then
   CBP0 = CBP, 5 likewise with CBP1 (GS manual, TEX0). */
void gs_load_clut(u64 tex0) {
    u32 psm = (u32)(tex0 >> 20) & 0x3fu;
    if (!indexed(psm)) return;
    u32 cld = (u32)(tex0 >> 61) & 7u, cbp = (u32)(tex0 >> 37) & 0x3fffu;
    switch (cld) {
    case 1: break;
    case 2: g_gs.cbp0 = cbp; break;
    case 3: g_gs.cbp1 = cbp; break;
    case 4: if (g_gs.cbp0 == cbp) return; g_gs.cbp0 = cbp; break;
    case 5: if (g_gs.cbp1 == cbp) return; g_gs.cbp1 = cbp; break;
    default: return;
    }
    u32 cpsm = (u32)(tex0 >> 51) & 0xfu, csm = (u32)(tex0 >> 55) & 1u, csa = (u32)(tex0 >> 56) & 0x1fu;
    int eight = psm == PSMT8 || psm == PSMT8H;
    gsvk_init();
    if (g_gsvk) gsvk_clut(cbp, cpsm, csm, csa, eight, (u32)g_gs.texclut);
    if (g_gsvk == 1) return;
    u32 entries = eight ? 256u : 16u;
    int c32 = cpsm == PSMCT32 || cpsm == PSMCT24;
    u32 rpsm = c32 ? PSMCT32 : cpsm == PSMCT16S ? PSMCT16S : PSMCT16;
    /* where the entries go: 4-bit palettes at CSA * 16 (CT32: CSA 0-15 of 256, CT16: 0-31 of 512) */
    u32 base = eight ? 0 : c32 ? (csa & 15u) * 16u : csa * 16u;
    u32 texclut = (u32)g_gs.texclut;
    for (u32 i = 0; i < entries; i++) {
        u32 x, y, bw = 1;
        if (csm) {                                      /* CSM2: a line at (COU*16, COV), CBW wide [guess: CSA as in CSM1] */
            bw = texclut & 0x3fu;
            x = ((texclut >> 6) & 0x3fu) * 16 + i;
            y = (texclut >> 12) & 0x3ffu;
        } else if (eight) {                             /* CSM1, 16x16: entries 8-15 and 16-23 of each 32 swap places */
            u32 j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = j & 15u; y = j >> 4;
        } else { x = i & 7u; y = i >> 3; }              /* CSM1, 8x2 */
        u32 c = gs_read_pixel(rpsm, cbp, bw, x, y);
        if (c32) {
            u32 slot = (base + i) & 255u;
            g_gs.clut[slot] = (u16)c;
            g_gs.clut[256 + slot] = (u16)(c >> 16);
        } else g_gs.clut[(base + i) & 511u] = (u16)c;
    }
}

/* The CLUT entry for an index that already includes the CSA offset. */
u32 gs_clut_color(u32 cpsm, u32 index) {
    if (cpsm == PSMCT32 || cpsm == PSMCT24) {
        u32 i = index & 255u;
        return g_gs.clut[i] | ((u32)g_gs.clut[256 + i] << 16);
    }
    return g_gs.clut[index & 511u];
}

void gs_mem_reset(void) {                /* also gs_reset */
    gs_touched();
    memset(g_gs_mem, 0, sizeof g_gs_mem);
    memset(&xf, 0, sizeof xf);
}

/* Recorder and replayer (gs_rec.c): the transfer under way and local memory */
void gs_mem_state(GsIo io) {
    gs_touched();                       /* io may be loading it */
    io(&xf.active, 4); io(&xf.dir, 4); io(&xf.x, 4); io(&xf.y, 4); io(xf.carry, 3); io(&xf.carried, 4);
    io(g_gs_mem, GS_MEM_SIZE);
}
