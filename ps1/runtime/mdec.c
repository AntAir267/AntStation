/* PS1 layer: the MDEC, the movie decoder (psx-spx "MDEC").

   Ported from RecompOne, RecompOne.Runtime/Hardware/Mdec.cs (MIT License, Copyright (c) 2026 flaffy, commit 1c28ad4;
   the licence text is in NOTICE): the command decoder (decode macroblocks, set quant tables, set scale table), the
   run-length decode with the zigzag order and the quantisation, the two-pass IDCT on the scale table, YUV -> RGB
   (Cr, Cb, then four Y blocks; 15-bit with the bit-15 option, 24-bit; monochrome 4/8-bit), the status word.
   Changed from Mdec.cs: C; the output FIFO is a growing array and DMA1 waits for it (dma.c: dma_kick when a
   decode adds words, since our DMA runs to its end at once); the status word also reports the current block (4
   when idle, as the console reads after a reset); rounding as C# Math.Round (to even: rint). Its logging is
   left out. Timing: a decode finishes when its last parameter word arrives. */
#include <math.h>
#include "ps1.h"

static const int zigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
static const s16 default_scale[64] = {
    0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82, 0x5A82,
    0x7D8A, 0x6A6D, 0x471C, 0x18F8, (s16)0xE707, (s16)0xB8E3, (s16)0x9592, (s16)0x8275,
    0x7641, 0x30FB, (s16)0xCF04, (s16)0x89BE, (s16)0x89BE, (s16)0xCF04, 0x30FB, 0x7641,
    0x6A6D, (s16)0xE707, (s16)0x8275, (s16)0xB8E3, 0x471C, 0x7D8A, 0x18F8, (s16)0x9592,
    0x5A82, (s16)0xA57D, (s16)0xA57D, 0x5A82, 0x5A82, (s16)0xA57D, (s16)0xA57D, 0x5A82,
    0x471C, (s16)0x8275, 0x18F8, 0x6A6D, (s16)0x9592, (s16)0xE707, 0x7D8A, (s16)0xB8E3,
    0x30FB, (s16)0x89BE, 0x7641, (s16)0xCF04, (s16)0xCF04, 0x7641, (s16)0x89BE, 0x30FB,
    0x18F8, (s16)0xB8E3, 0x6A6D, (s16)0x8275, 0x7D8A, (s16)0x9592, 0x471C, (s16)0xE707 };

static u8 q_luma[64], q_chroma[64];
static s16 scale[64];
static int depth, sgn, bit15, en_in, en_out, quant_color, scale_ready;
enum { IDLE, DECODE, QUANT, SCALE };
static int mode = IDLE, params = -1;
static u16 *in_hw; static u32 in_n, in_cap, rd_pos;
static u8 table[128]; static u32 table_n;
static u32 *out; static u32 out_n, out_r, out_cap;
static u64 n_cmds, n_blocks, n_words_out;

static void out_push(u32 w) {
    if (out_n == out_cap) { out_cap = out_cap ? out_cap * 2 : 4096; out = realloc(out, out_cap * 4); }
    out[out_n++] = w;
}
static u32 out_avail(void) { return out_n - out_r; }
u32 mdec_out_words(void) { return out_avail(); }
static void out_compact(void) {
    if (out_r && out_r == out_n) { out_r = out_n = 0; return; }
    if (out_r > 65536) { memmove(out, out + out_r, (out_n - out_r) * 4); out_n -= out_r; out_r = 0; }
}

static u16 next_hw(void) { return rd_pos < in_n ? in_hw[rd_pos++] : 0xfe00; }
static int signed10(u16 n) { const int v = n & 0x3ff; return (v & 0x200) ? v - 0x400 : v; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void idct(int *blk) {
    long long tmp[64];
    for (int pass = 0; pass < 2; pass++) {
        for (int x = 0; x < 8; x++)
            for (int y = 0; y < 8; y++) {
                long long sum = 0;
                for (int z = 0; z < 8; z++) sum += (long long)blk[y + z * 8] * (scale[x + z * 8] / 8);
                tmp[x + y * 8] = (sum + 0xfff) / 0x2000;
            }
        for (int i = 0; i < 64; i++) blk[i] = (int)tmp[i];
    }
}

static int decode_block(const u8 *qt, int *blk) {
    memset(blk, 0, 64 * sizeof *blk);
    u16 n = next_hw();
    while (n == 0xfe00 && rd_pos < in_n) n = next_hw();
    if (n == 0xfe00) return 0;
    const int qs = (n >> 10) & 0x3f;
    int val = signed10(n) * qt[0], k = 0;
    for (;;) {
        if (qs == 0) val = signed10(n) * 2;
        val = clampi(val, -0x400, 0x3ff);
        blk[zigzag[k]] = val;
        n = next_hw();
        if (n == 0xfe00) break;
        k += ((n >> 10) & 0x3f) + 1;
        if (k > 63) break;
        val = (signed10(n) * qt[k] * qs + 4) / 8;
    }
    idct(blk);
    n_blocks++;
    return 1;
}

static void yuv_rgb(const int *cr, const int *cb, const int *y, int xx, int yy, u8 *dst) {
    for (int py = 0; py < 8; py++)
        for (int px = 0; px < 8; px++) {
            const int c = (px + xx) / 2 + (py + yy) / 2 * 8;
            double r = cr[c], b = cb[c];
            const double g = -0.3437 * b - 0.7143 * r;
            r = 1.402 * r;
            b = 1.772 * b;
            const int yv = y[px + py * 8];
            int ri = clampi((int)rint(yv + r), -128, 127), gi = clampi((int)rint(yv + g), -128, 127), bi = clampi((int)rint(yv + b), -128, 127);
            if (!sgn) { ri ^= 0x80; gi ^= 0x80; bi ^= 0x80; }
            u8 *o = dst + (px + xx + (py + yy) * 16) * 3;
            o[0] = (u8)ri; o[1] = (u8)gi; o[2] = (u8)bi;
        }
}

static void pack_bytes(const u8 *b, int n) {
    for (int i = 0; i < n; i += 4) out_push((u32)b[i] | (u32)b[i + 1] << 8 | (u32)b[i + 2] << 16 | (u32)b[i + 3] << 24);
}

static void decode_all(void) {
    rd_pos = 0;
    const int color = depth >= 2;
    int cr[64], cb[64], yb[64];
    const u32 before = out_avail();
    while (rd_pos < in_n) {
        if (color) {
            u8 rgb[256 * 3];
            if (!decode_block(q_chroma, cr)) break;
            decode_block(q_chroma, cb);
            for (int q = 0; q < 4; q++) { decode_block(q_luma, yb); yuv_rgb(cr, cb, yb, (q & 1) * 8, (q >> 1) * 8, rgb); }
            if (depth == 3) {
                for (int i = 0; i < 256; i += 2) {
                    u32 w = 0;
                    for (int k = 0; k < 2; k++) {
                        const u8 *p = rgb + (i + k) * 3;
                        u32 v = (u32)(p[0] >> 3) | (u32)(p[1] >> 3) << 5 | (u32)(p[2] >> 3) << 10;
                        if (bit15) v |= 0x8000;
                        w |= v << (16 * k);
                    }
                    out_push(w);
                }
            } else pack_bytes(rgb, 256 * 3);
        } else {
            if (!decode_block(q_luma, yb)) break;
            u8 b[64];
            const int nb = depth == 0 ? 32 : 64;
            memset(b, 0, sizeof b);
            for (int i = 0; i < 64; i++) {
                int v = clampi(yb[i], -128, 127);
                if (!sgn) v ^= 0x80;
                if (depth == 1) b[i] = (u8)v;
                else if (!(i & 1)) b[i / 2] = (u8)((v & 0xff) >> 4);
                else b[i / 2] |= (u8)(((v & 0xff) >> 4) << 4);
            }
            pack_bytes(b, nb);
        }
    }
    n_words_out += out_avail() - before;
    if (ps1_verbose) ps1_logf("mdec: decode depth %d signed %d bit15 %d: %u halfwords in, %u used, %u words out\n", depth, sgn, bit15, in_n, rd_pos, out_avail() - before);
}

static void begin(u32 w) {
    n_cmds++;
    switch ((w >> 29) & 7) {
    case 1:
        depth = (int)((w >> 27) & 3); sgn = (w >> 26) & 1; bit15 = (w >> 25) & 1;
        params = (int)(w & 0xffff);
        in_n = 0;
        mode = DECODE;
        break;
    case 2:
        quant_color = w & 1;
        params = quant_color ? 32 : 16;
        table_n = 0;
        mode = QUANT;
        break;
    case 3:
        params = 32;
        table_n = 0;
        mode = SCALE;
        break;
    default:
        depth = (int)((w >> 27) & 3); sgn = (w >> 26) & 1; bit15 = (w >> 25) & 1;
        break;
    }
    if (mode != IDLE && params <= 0) { mode = IDLE; params = -1; }
}

static void write0(u32 w) {
    if (mode == IDLE) { begin(w); return; }
    if (mode == DECODE) {
        if (in_n + 2 > in_cap) { in_cap = in_cap ? in_cap * 2 : 65536; in_hw = realloc(in_hw, in_cap * 2); }
        in_hw[in_n++] = (u16)w;
        in_hw[in_n++] = (u16)(w >> 16);
    } else {
        for (int k = 0; k < 4 && table_n < sizeof table; k++) table[table_n++] = (u8)(w >> (8 * k));
    }
    if (--params > 0) return;
    if (mode == DECODE) { out_compact(); decode_all(); }
    else if (mode == QUANT) { memcpy(q_luma, table, 64); if (quant_color) memcpy(q_chroma, table + 64, 64); }
    else { for (int i = 0; i < 64; i++) scale[i] = (s16)(table[i * 2] | table[i * 2 + 1] << 8); scale_ready = 1; }
    mode = IDLE;
    params = -1;
    dma_kick(1);
}

static u32 status(void) {
    if (!scale_ready) { memcpy(scale, default_scale, sizeof scale); scale_ready = 1; }
    u32 s = 0;
    if (!out_avail()) s |= 1u << 31;
    if (mode != IDLE) s |= 1u << 29;
    if (en_in && params > 0) s |= 1u << 28;
    if (en_out && out_avail()) s |= 1u << 27;
    s |= (u32)(depth & 3) << 25;
    if (sgn) s |= 1u << 24;
    if (bit15) s |= 1u << 23;
    if (mode == IDLE) s |= 4u << 16;
    s |= (params > 0 ? (u32)(params - 1) : 0xffffu) & 0xffff;
    return s;
}

u32 mdec_read(u32 a) {
    if (a == 0x1f801824) return status();
    return mdec_dma_read();
}

void mdec_write(u32 a, u32 v) {
    if (!scale_ready) { memcpy(scale, default_scale, sizeof scale); scale_ready = 1; }
    if (a == 0x1f801820) { write0(v); return; }
    if (v & 0x80000000u) {                          /* reset */
        mode = IDLE; params = -1; in_n = 0; table_n = 0; out_n = out_r = 0; en_in = en_out = 0;
        return;
    }
    en_in = (v >> 30) & 1;
    en_out = (v >> 29) & 1;
}

void mdec_dma_write(u32 w) {
    if (!scale_ready) { memcpy(scale, default_scale, sizeof scale); scale_ready = 1; }
    write0(w);
}
u32 mdec_dma_read(void) { return out_avail() ? out[out_r++] : 0; }

void mdec_stats(FILE *f) {
    fprintf(f, "mdec: %llu commands, %llu blocks decoded, %llu words out, %u waiting\n", (unsigned long long)n_cmds,
            (unsigned long long)n_blocks, (unsigned long long)n_words_out, out_avail());
}
