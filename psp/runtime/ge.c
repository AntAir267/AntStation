/* The PSP Graphics Engine: walks display lists, keeps the register state, decodes vertices and
   textures and hands draws to the Vulkan back end. Lists run to completion when enqueued. */
#define _GNU_SOURCE
#include "kernel.h"
#include "vk.h"
#include "ge_game.h"
#include "ui.h"
#include "font_data.h"
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <asm/prctl.h>
#include <vulkan/vulkan_core.h>

static u32 R[256];                 /* last data written to each command */
static float m_world[12], m_view[12], m_proj[16], m_tex[12], m_bone[8][12];
static int n_world, n_view, n_proj, n_tex, n_bone;
static float morph[8];
static u32 base_reg, offset_reg, vaddr, iaddr;
static u32 cb_signal, cb_signal_arg, cb_finish, cb_finish_arg;
/* The finish callback is an interrupt after the list ends. Lists run at once here, so the callback waits until the code that
   queued the list (often the game's own vblank handler) is done: this game's callback works through the same command ring as
   that handler, and run inside it the two skipped the flips between them [verified: ring dump in run r25]. */
#define MAX_FIN 64
static u32 fin_q[MAX_FIN]; static int nfin;
u64 g_ge_finishes;
static void ge_defer_finish(u32 id) { if (nfin < MAX_FIN) fin_q[nfin++] = id; else LOG("GE: finish callbacks overflow"); }
void ge_deliver_callbacks(void) {
    extern int k_in_irq(void);
    if (k_in_irq()) return;
    for (int i = 0; i < nfin; i++) {
        u32 id = fin_q[i];
        g_ge_finishes++;
        if (cb_finish) k_irq_call(cb_finish, id, cb_finish_arg, 0);
    }
    if (nfin) { nfin = 0; extern void k_after_irq(void); k_after_irq(); }
}
static u32 clut[1024];             /* raw CLUT bytes */
static u64 clut_hash;
static u64 g_ndraws, g_nlists;
u64 g_ge_frame;
int g_ge_dump;
static int g_state_dirty = 1; static u64 g_tex_frame = ~0ull; static u64 g_nmerged;
u64 ge_nmerged(void) { return g_nmerged; }

static inline float f24(u32 d) { d <<= 8; float f; memcpy(&f, &d, 4); return f; }
static inline u32 rgb24(u32 d) { return d & 0xffffff; }

/* ---- textures */
typedef struct Tex {
    u32 addr, fmt, w, h, clutfmt; u64 hash, sample, sample_size; u64 frame;
    VkTexRef *ref; struct Tex *next; int levels;
} Tex;
#define TEX_BUCKETS 1024
static Tex *tex_tab[TEX_BUCKETS];
static inline u32 tex_addr(int l) { return (R[0xa0 + l] & 0xffffff) | ((R[0xa8 + l] & 0xff0000) << 8); }
static inline u32 tex_bufw(int l) { return R[0xa8 + l] & 0xffff; }
static u64 mix64(u64 h, u64 v) { return (h ^ v) * 0x9e3779b97f4a7c15ull; }
static u64 hash_range(u32 addr, u32 size) {
    const u8 *p = HP(addr);
    u64 h = size, v;
    for (u32 i = 0; i + 8 <= size; i += 8) { memcpy(&v, p + i, 8); h = mix64(h, v); }
    return h;
}
static const int bpp_x2[11] = {4, 4, 4, 8, 1, 2, 4, 8, 1, 2, 2};
static void unswizzle(const u8 *src, u8 *dst, u32 bytew, u32 h) {
    u32 ybytes = bytew;
    u32 words = (bytew < 16 ? 16 : bytew) / 16;
    u32 rows = (h + 7) / 8;
    (void)ybytes;
    for (u32 by = 0; by < rows; by++)
        for (u32 bx = 0; bx < words; bx++)
            for (u32 l = 0; l < 8; l++) {
                u32 oy = by * 8 + l;
                if (oy >= h) { src += 16; continue; }
                u8 *d = dst + oy * bytew + bx * 16;
                u32 n = bytew >= (bx + 1) * 16 ? 16 : bytew - bx * 16;
                memcpy(d, src, n);
                src += 16;
            }
}
static u32 clut_read(u32 idx, u32 cf) {
    u32 fmt = cf & 3, shift = (cf >> 2) & 31, mask = (cf >> 8) & 255, off = (cf >> 16) & 31;
    idx = ((idx >> shift) & mask) | (off << 4);
    const u8 *cl = (const u8 *)clut;
    u16 p;
    switch (fmt) {
    case 0: memcpy(&p, cl + (idx & 511) * 2, 2); return (p & 31) * 255 / 31 | ((p >> 5) & 63) * 255 / 63 << 8 | (p >> 11) * 255 / 31 << 16 | 0xff000000u;
    case 1: memcpy(&p, cl + (idx & 511) * 2, 2); return (p & 31) * 255 / 31 | ((p >> 5) & 31) * 255 / 31 << 8 | ((p >> 10) & 31) * 255 / 31 << 16 | (p >> 15) * 255u << 24;
    case 2: memcpy(&p, cl + (idx & 511) * 2, 2); return (p & 15) * 17 | ((p >> 4) & 15) * 17 << 8 | ((p >> 8) & 15) * 17 << 16 | (u32)(p >> 12) * 17 << 24;
    default: { u32 v; memcpy(&v, cl + (idx & 255) * 4, 4); return v; }
    }
}
static void dxt_block(const u8 *s, u32 *out, int kind) {
    u32 lines; u16 c0, c1;
    memcpy(&lines, s, 4); memcpy(&c0, s + 4, 2); memcpy(&c1, s + 6, 2);
    u32 pal[4];
#define C565(c) (((c >> 11) & 31) * 255 / 31 | (((c >> 5) & 63) * 255 / 63) << 8 | ((c & 31) * 255 / 31) << 16)
    u32 a = C565(c0), b = C565(c1);
    pal[0] = a; pal[1] = b;
    if (kind != 1 || c0 > c1) {
        pal[2] = ((a & 255) * 2 + (b & 255)) / 3 | (((a >> 8 & 255) * 2 + (b >> 8 & 255)) / 3) << 8 | (((a >> 16 & 255) * 2 + (b >> 16 & 255)) / 3) << 16;
        pal[3] = ((a & 255) + (b & 255) * 2) / 3 | (((a >> 8 & 255) + (b >> 8 & 255) * 2) / 3) << 8 | (((a >> 16 & 255) + (b >> 16 & 255) * 2) / 3) << 16;
    } else {
        pal[2] = ((a & 255) + (b & 255)) / 2 | (((a >> 8 & 255) + (b >> 8 & 255)) / 2) << 8 | (((a >> 16 & 255) + (b >> 16 & 255)) / 2) << 16;
        pal[3] = 0;
    }
    u32 al = 0xff000000u;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            u32 i = (lines >> ((y * 4 + x) * 2)) & 3;
            u32 alpha = 0xff;
            if (kind == 1) { if (c0 <= c1 && i == 3) alpha = 0; }
            else if (kind == 3) { u16 l; memcpy(&l, s + 8 + y * 2, 2); alpha = ((l >> (x * 4)) & 15) * 17; }
            else {
                u8 a0 = s[14], a1 = s[15];
                u32 lo; u16 hi; memcpy(&lo, s + 8, 4); memcpy(&hi, s + 12, 2);
                u64 bits = (u64)lo | (u64)hi << 32;
                int ai = (bits >> ((y * 4 + x) * 3)) & 7;
                if (ai == 0) alpha = a0; else if (ai == 1) alpha = a1;
                else if (a0 > a1) alpha = ((8 - ai) * a0 + (ai - 1) * a1) / 7;
                else if (ai == 6) alpha = 0; else if (ai == 7) alpha = 255;
                else alpha = ((6 - ai) * a0 + (ai - 1) * a1) / 5;
            }
            (void)al;
            out[y * 4 + x] = pal[i] | alpha << 24;
        }
}
static void decode_level(u32 addr, u32 bufw, u32 w, u32 h, u32 fmt, int swizzled, u32 cf, u32 *out) {
    if (fmt >= 8) {
        int kind = fmt == 8 ? 1 : fmt == 9 ? 3 : 5, size = fmt == 8 ? 8 : 16;
        const u8 *p = HP(addr);
        u32 bw = bufw ? bufw : w;
        for (u32 by = 0; by < (h + 3) / 4; by++)
            for (u32 bx = 0; bx < (w + 3) / 4; bx++) {
                u32 b[16];
                dxt_block(p + (by * ((bw + 3) / 4) + bx) * size, b, kind);
                for (u32 y = 0; y < 4 && by * 4 + y < h; y++)
                    for (u32 x = 0; x < 4 && bx * 4 + x < w; x++)
                        out[(by * 4 + y) * w + bx * 4 + x] = b[y * 4 + x];
            }
        return;
    }
    u32 bytew = bufw * bpp_x2[fmt] / 2;
    if (!bytew) bytew = 1;
    const u8 *src = HP(addr);
    u8 *tmp = NULL;
    if (swizzled) {
        tmp = malloc(bytew * h + 64);
        unswizzle(src, tmp, bytew, h);
        src = tmp;
    }
    for (u32 y = 0; y < h; y++) {
        const u8 *r = src + y * bytew;
        u32 *o = out + y * w;
        for (u32 x = 0; x < w; x++) {
            u32 v;
            switch (fmt) {
            case 0: { u16 p; memcpy(&p, r + x * 2, 2); v = (p & 31) * 255 / 31 | ((p >> 5) & 63) * 255 / 63 << 8 | (p >> 11) * 255 / 31 << 16 | 0xff000000u; break; }
            case 1: { u16 p; memcpy(&p, r + x * 2, 2); v = (p & 31) * 255 / 31 | ((p >> 5) & 31) * 255 / 31 << 8 | ((p >> 10) & 31) * 255 / 31 << 16 | (p >> 15) * 255u << 24; break; }
            case 2: { u16 p; memcpy(&p, r + x * 2, 2); v = (p & 15) * 17 | ((p >> 4) & 15) * 17 << 8 | ((p >> 8) & 15) * 17 << 16 | (u32)(p >> 12) * 17 << 24; break; }
            case 3: memcpy(&v, r + x * 4, 4); break;
            case 4: v = clut_read((r[x / 2] >> ((x & 1) * 4)) & 15, cf); break;
            case 5: v = clut_read(r[x], cf); break;
            case 6: { u16 p; memcpy(&p, r + x * 2, 2); v = clut_read(p, cf); break; }
            default: { u32 p; memcpy(&p, r + x * 4, 4); v = clut_read(p, cf); break; }
            }
            o[x] = v;
        }
    }
    free(tmp);
}
static u32 level_bytes(u32 fmt, u32 bufw, u32 w, u32 h) {
    if (fmt >= 8) return ((bufw ? bufw : w) + 3) / 4 * ((h + 3) / 4) * (fmt == 8 ? 8 : 16);
    return bufw * bpp_x2[fmt] / 2 * h;
}
/* ---- Xbox button prompts: the game's PlayStation icons are repainted as textures load.
   Found by content [verified: fixed across a run and addresses], so nothing changes in the game's logic. */
int g_xbox_prompts = 1;
static u8 *font_a8;
static void font_unpack(void) {
    if (font_a8) return;
    font_a8 = malloc((size_t)FONT_W * FONT_H);
    u8 *o = font_a8;
    for (size_t i = 0; i + 1 < sizeof font_rle; i += 2) { memset(o, font_rle[i + 1], font_rle[i]); o += font_rle[i]; }
}
/* A letter centred by its ink in box (x0,y0,w,h), blended over; col is 0xRRGGBB order r low. */
void paint_text(u32 *t, int tw, const char *s, int x0, int y0, int w, int h, u32 col) {
    font_unpack();
    /* the ink of the whole string, in font pixels from the string's origin */
    int total = 0, ix0 = 1 << 20, ix1 = -1, iy0 = 1 << 20, iy1 = -1;
    for (const char *q = s; *q; q++) for (int g = 0; g < FONT_N; g++) if (font_glyphs[g].cp == (u8)*q) {
        int gw = font_glyphs[g].w, gx = font_glyphs[g].x, gy = font_glyphs[g].y;
        for (int v = 0; v < FONT_LINE; v++) for (int u = 0; u < gw; u++) if (font_a8[(gy + v) * FONT_W + gx + u] > 64) {
            if (total + u < ix0) ix0 = total + u;
            if (total + u > ix1) ix1 = total + u;
            if (v < iy0) iy0 = v;
            if (v > iy1) iy1 = v;
        }
        total += gw;
    }
    if (ix1 < 0) return;
    int iw = ix1 - ix0 + 1, ih = iy1 - iy0 + 1;
    float k = (float)h / ih;
    if (iw * k > w) k = (float)w / iw;
    float ox = x0 + (w - iw * k) / 2 - ix0 * k, oy = y0 + (h - ih * k) / 2 - iy0 * k;
    /* every target pixel averages the font pixels under it */
    for (int y = y0; y < y0 + h; y++) for (int x = x0; x < x0 + w; x++) {
        float sx0 = (x - ox) / k, sx1 = (x + 1 - ox) / k, sy0 = (y - oy) / k, sy1 = (y + 1 - oy) / k;
        if (sx1 <= ix0 || sx0 > ix1 + 1 || sy1 <= iy0 || sy0 > iy1 + 1) continue;
        int a = 0, n = 0, adv = 0;
        for (const char *q = s; *q; q++) for (int g = 0; g < FONT_N; g++) if (font_glyphs[g].cp == (u8)*q) {
            int gw = font_glyphs[g].w, gx = font_glyphs[g].x, gy = font_glyphs[g].y;
            for (int v = (int)floorf(sy0); v <= (int)floorf(sy1 - .001f); v++) for (int u = (int)floorf(sx0) - adv; u <= (int)floorf(sx1 - .001f) - adv; u++)
                if (u >= 0 && u < gw) { if (v >= 0 && v < FONT_LINE) a += font_a8[(gy + v) * FONT_W + gx + u]; n++; }
            adv += gw;
        }
        if (!n || !(a /= n)) continue;
        u32 *d = t + y * tw + x, od = *d, oa = od >> 24;
        u32 r = ((col & 255) * a + (od & 255) * (255 - a)) / 255, gc = ((col >> 8 & 255) * a + (od >> 8 & 255) * (255 - a)) / 255, b = ((col >> 16 & 255) * a + (od >> 16 & 255) * (255 - a)) / 255;
        *d = r | gc << 8 | b << 16 | (a + oa * (255 - a) / 255) << 24;
    }
}
void px_blend(u32 *d, u32 col, float a) {
    if (a <= 0) return;
    u32 od = *d; float oa = (od >> 24) / 255.f, na = a + oa * (1 - a);
    u32 out = 0;
    for (int k = 0; k < 3; k++) {
        float c = (col >> (k * 8) & 255) * a + (od >> (k * 8) & 255) * oa * (1 - a);
        out |= (u32)(c / na + .5f) << (k * 8);
    }
    *d = out | (u32)(na * 255 + .5f) << 24;
}
/* Empties a font cell or icon and draws a round button in it: dark face, light rim, the pad's letter in its colour.
   Coordinates are the PSP texture's, f the factor the texture was enlarged by. */
void paint_button(u32 *t, int tw, int x0, int y0, int w, int h, const char *s, u32 col, int f) {
    int X = x0 * f, Y = y0 * f, W = w * f, H = h * f;
    for (int y = Y - f; y < Y + H + f; y++) for (int x = X - f; x < X + W + f; x++) t[y * tw + x] = 0x00ffffffu;
    float cx = X + W / 2.f, cy = Y + H / 2.f, r = (W < H ? W : H) / 2.f, rim = r * .13f < 1 ? 1 : r * .13f;
    for (int y = Y; y < Y + H; y++) for (int x = X; x < X + W; x++) {
        float d = hypotf(x + .5f - cx, y + .5f - cy);
        px_blend(t + y * tw + x, 0xffc0c0c0u, clamp01(r - d + .5f));
        px_blend(t + y * tw + x, 0xff141414u, clamp01(r - rim - d + .5f));
    }
    int bw = (int)(r * 1.1f), bh = (int)(r * 1.05f);
    paint_text(t, tw, s, (int)(cx - bw / 2.f), (int)(cy - bh / 2.f), bw, bh, col);
}
/* The same for a shoulder or menu button: a dark rounded bar */
void paint_bar(u32 *t, int tw, int x0, int y0, int w, int h, const char *s, int f) {
    int X = x0 * f, Y = y0 * f, W = w * f, H = h * f;
    for (int y = Y - f; y < Y + H + f; y++) for (int x = X - f; x < X + W + f; x++) t[y * tw + x] = 0x00ffffffu;
    float rad = H * .32f, rim = H * .07f < 1 ? 1 : H * .07f;
    for (int y = Y; y < Y + H; y++) for (int x = X; x < X + W; x++) {
        float dx = fabsf(x + .5f - (X + W / 2.f)) - (W / 2.f - rad), dy = fabsf(y + .5f - (Y + H / 2.f)) - (H / 2.f - rad);
        float d = hypotf(dx > 0 ? dx : 0, dy > 0 ? dy : 0) + (dx > dy ? (dx < 0 ? dx : 0) : (dy < 0 ? dy : 0));
        px_blend(t + y * tw + x, 0xffc0c0c0u, clamp01(rad - d + .5f));
        px_blend(t + y * tw + x, 0xff141414u, clamp01(rad - rim - d + .5f));
    }
    int mx = (int)(H * .3f), my = (int)(H * .27f);
    paint_text(t, tw, s, X + mx, Y + my, W - mx * 2, H - my * 2, 0xffffff);
}
/* ---- Menu art at the render scale, without guessing at detail: the page is enlarged with a Catmull-Rom filter, and
   where its alpha is two-level (type and icons) the soft edge the small bitmap leaves is pulled back to a crisp one
   about a screen pixel wide. Off in PC Settings gives the PSP's own pixels. */
int g_ui_sharp = 1, g_world_sharp = 1;
extern int g_scale;
static inline void cr_weights(float t, float *w) {
    float t2 = t * t, t3 = t2 * t;
    w[0] = -.5f * t3 + t2 - .5f * t; w[1] = 1.5f * t3 - 2.5f * t2 + 1; w[2] = -1.5f * t3 + 2 * t2 + .5f * t; w[3] = .5f * t3 - .5f * t2;
}
static u32 *ui_enlarge(const u32 *src, int w, int h, int f, int sharp) {
    int nz = 0, mid = 0;
    for (int i = 0; i < w * h; i++) { int a = src[i] >> 24; if (a) { nz++; if (a > 40 && a < 215) mid++; } }
    int two_level = nz && mid * 100 < nz * 35 && nz < w * h;
    float *pm = malloc((size_t)w * h * 16);
    for (int i = 0; i < w * h; i++) {
        /* world art can carry colour under zero alpha and be drawn unblended, so it filters straight, as the GPU's own filter does */
        float a = (src[i] >> 24) / 255.f, w8 = sharp ? 1 : a;
        for (int k = 0; k < 3; k++) pm[i * 4 + k] = (src[i] >> (k * 8) & 255) * w8 / 255.f;
        pm[i * 4 + 3] = a;
    }
    if (sharp) {
        /* unsharp mask on the colour: only what is in the texture gets stronger */
        float *b = malloc((size_t)w * h * 16); memcpy(b, pm, (size_t)w * h * 16);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int k = 0; k < 3; k++) {
            int xa = x ? x - 1 : x, xb = x + 1 < w ? x + 1 : x, ya = y ? y - 1 : y, yb = y + 1 < h ? y + 1 : y;
            float n = (b[(y * w + xa) * 4 + k] + b[(y * w + xb) * 4 + k] + b[(ya * w + x) * 4 + k] + b[(yb * w + x) * 4 + k]) / 4;
            float v = b[(y * w + x) * 4 + k]; v += (v - n) * 0.7f;
            pm[(y * w + x) * 4 + k] = v < 0 ? 0 : v;
        }
        free(b);
    }
    int W = w * f, H = h * f;
    u32 *o = malloc((size_t)W * H * 4);
    float hw = .5f / f;
    for (int y = 0; y < H; y++) {
        float sy = (y + .5f) / f - .5f, wy[4]; int iy = (int)floorf(sy); cr_weights(sy - iy, wy);
        for (int x = 0; x < W; x++) {
            float sx = (x + .5f) / f - .5f, wx[4], c[4] = {0, 0, 0, 0}; int ix = (int)floorf(sx); cr_weights(sx - ix, wx);
            for (int j = 0; j < 4; j++) {
                int yy = iy + j - 1; yy = yy < 0 ? 0 : yy >= h ? h - 1 : yy;
                for (int i = 0; i < 4; i++) {
                    int xx = ix + i - 1; xx = xx < 0 ? 0 : xx >= w ? w - 1 : xx;
                    const float *p = pm + (yy * w + xx) * 4; float q = wy[j] * wx[i];
                    c[0] += p[0] * q; c[1] += p[1] * q; c[2] += p[2] * q; c[3] += p[3] * q;
                }
            }
            float a = clamp01(c[3]), na = a;
            if (two_level) { float e = clamp01((a - (.5f - hw)) / (2 * hw)); na = e * e * (3 - 2 * e); }
            u32 v = (u32)(na * 255 + .5f) << 24;
            if (sharp) for (int k = 0; k < 3; k++) v |= (u32)(clamp01(c[k]) * 255 + .5f) << (k * 8);
            else if (a > .004f) for (int k = 0; k < 3; k++) v |= (u32)(clamp01(c[k] / a) * 255 + .5f) << (k * 8);
            else v |= src[(y / f) * w + x / f] & 0xffffffu;
            o[y * W + x] = v;
        }
    }
    free(pm);
    return o;
}
static float g_uvmul[2];
static int g_tex_w, g_tex_h;
static VkTexRef *bind_texture(void) {
    u32 fmt = R[0xc3] & 15, swz = R[0xc2] & 1, maxl = (R[0xc2] >> 16) & 7;
    u32 addr = tex_addr(0);
    int w = 1 << (R[0xb8] & 15), h = 1 << ((R[0xb8] >> 8) & 15);
    g_tex_w = w; g_tex_h = h;
    g_uvmul[0] = g_uvmul[1] = 1;
    if (fmt > 10 || !addr) return NULL;
    if ((addr & 0x1f000000) == 0x04000000) {
        VkTexRef *rt = vk_rt_texture(addr, w, h, g_uvmul);
        if (rt) { return rt; }
    }
    int levels = 1;
    for (u32 l = 1; l <= maxl && l < 8; l++) {
        int lw = w >> l, lh = h >> l;
        if (!lw) lw = 1;
        if (!lh) lh = 1;
        if (!tex_addr(l)) break;
        levels++;
        if (lw == 1 && lh == 1) break;
    }
    u32 key = (addr >> 4) ^ (fmt * 31) ^ (w * 7) ^ (h * 13);
    Tex **slot = &tex_tab[key % TEX_BUCKETS];
    u32 cf = fmt >= 4 && fmt <= 7 ? R[0xc5] : 0;
    Tex *t;
    for (t = *slot; t; t = t->next)
        if (t->addr == addr && t->fmt == fmt && t->w == (u32)w && t->h == (u32)h && t->clutfmt == cf) break;
    u32 bw0 = tex_bufw(0);
    u32 bytes = level_bytes(fmt, bw0, w, h);
    if (t && t->frame == g_ge_frame) return t->ref;
    /* A whole-texture check every frame is costly: big textures check one word in 16, all of it every
       30 frames. Streaming writes whole textures, so a sample sees them at once. */
    u64 hs;
    if (t && bytes > 4096 && (g_ge_frame + addr) % 30) {
        const u8 *p = HP(addr); u64 v; hs = t->sample_size;
        for (u32 i = 0; i + 8 <= bytes; i += 128) { memcpy(&v, p + i, 8); hs = mix64(hs, v); }
        if (fmt >= 4 && fmt <= 7) hs = mix64(hs, clut_hash);
        if (hs == t->sample) { t->frame = g_ge_frame; return t->ref; }
    }
    hs = hash_range(addr, bytes);
    if (fmt >= 4 && fmt <= 7) hs = mix64(hs, clut_hash);
    if (t && t->hash == hs) {
        t->frame = g_ge_frame;
        if (bytes > 4096) { const u8 *p = HP(addr); u64 v, h2 = t->sample_size; for (u32 i = 0; i + 8 <= bytes; i += 128) { memcpy(&v, p + i, 8); h2 = mix64(h2, v); } if (fmt >= 4 && fmt <= 7) h2 = mix64(h2, clut_hash); t->sample = h2; }
        return t->ref;
    }
    /* decode all levels */
    u8 *lv[8];
    int lw = w, lh = h;
    u8 *mem = malloc((size_t)w * h * 4 * 2 + 64);
    u8 *p = mem;
    for (int l = 0; l < levels; l++) {
        lv[l] = p;
        decode_level(tex_addr(l), tex_bufw(l), lw, lh, fmt, swz, cf, (u32 *)p);
        p += (size_t)lw * lh * 4;
        if (lw > 1) lw /= 2;
        if (lh > 1) lh /= 2;
    }
    int ui_f = g_ui_sharp && (R[0x12] >> 23 & 1) && (fmt == 4 || fmt == 5) && levels == 1 ? g_scale : 1;
    game_texture_at(hs, addr);          /* MCLR: the sea's and the car shadow's addresses (a stale one must not flatten what loads there next) */
    /* World art is tiny and has no mip levels (mostly 32 to 128 square across whole buildings), so the GPU's plain linear
       stretch is the blur: it goes through the same filter, with an unsharp mask and mip levels of its own. */
    int world_f = 0;
    if (g_world_sharp && !(R[0x12] >> 23 & 1) && (fmt == 4 || fmt == 5) && levels == 1 && w <= 256 && h <= 256 && w >= 16 && h >= 16)
        world_f = w <= 64 && h <= 64 ? 4 : w <= 128 && h <= 128 ? 2 : 0;
    if (world_f && !vk_upload_room((u32)(w * world_f) * h * world_f * 6)) world_f = 0;      /* a loading burst: the plain texture will do */
    u32 *hi = ui_f > 1 ? ui_enlarge((const u32 *)lv[0], w, h, ui_f, 0) : world_f ? ui_enlarge((const u32 *)lv[0], w, h, world_f, 1) : NULL;
    game_texture(hs, hi ? hi : (u32 *)lv[0], w, h, ui_f > 1 ? ui_f : world_f ? world_f : 1);   /* Xbox prompts and the like: the game's own (game.h) */
    VkTexRef *ref;
    if (hi && world_f) {
        int W = w * world_f, H = h * world_f, nl = 1;
        u8 *mv[10]; mv[0] = (u8 *)hi;
        while (nl < 10 && (W >> nl) >= 4 && (H >> nl) >= 4) {
            int pw = W >> (nl - 1), ph = H >> (nl - 1), cw = pw / 2, ch = ph / 2;
            u8 *m = malloc((size_t)cw * ch * 4), *pr = mv[nl - 1];
            for (int y = 0; y < ch; y++) for (int x = 0; x < cw; x++) for (int k = 0; k < 4; k++) {
                const u8 *a = pr + (y * 2 * pw + x * 2) * 4 + k, *c2 = a + pw * 4;
                m[(y * cw + x) * 4 + k] = (a[0] + a[4] + c2[0] + c2[4] + 2) / 4;
            }
            mv[nl++] = m;
        }
        ref = vk_tex_new(W, H, nl, mv);
        for (int i = 1; i < nl; i++) free(mv[i]);
    } else {
        u8 *hiv[1] = {(u8 *)hi};
        ref = hi ? vk_tex_new(w * ui_f, h * ui_f, 1, hiv) : vk_tex_new(w, h, levels, lv);
    }
    free(hi);
    { const char *dd = genv("TEX_DUMP");
      if (dd) { char pth[600]; snprintf(pth, sizeof pth, "%s/t%08x_h%016llx_f%d_%dx%d.png", dd, addr, (unsigned long long)hs, fmt, w, h); vk_dump_rgba(pth, lv[0], w, h); } }
    free(mem);
    if (t) vk_tex_free(t->ref);
    else {
        t = calloc(1, sizeof *t); t->next = *slot; *slot = t;
        t->addr = addr; t->fmt = fmt; t->w = w; t->h = h; t->clutfmt = cf;
    }
    t->ref = ref; t->hash = hs; t->frame = g_ge_frame; t->levels = levels; t->sample = 0; t->sample_size = bytes;
    return ref;
}

/* ---- per-draw uniform block, laid out as in the shaders: GeUBO in ge_game.h, which a game's draw hooks see */
typedef GeLight Light;
typedef GeUBO UBO;
static void m43(float *o, const float *m) {
    o[0] = m[0]; o[1] = m[1]; o[2] = m[2]; o[3] = 0;
    o[4] = m[3]; o[5] = m[4]; o[6] = m[5]; o[7] = 0;
    o[8] = m[6]; o[9] = m[7]; o[10] = m[8]; o[11] = 0;
    o[12] = m[9]; o[13] = m[10]; o[14] = m[11]; o[15] = 1;
}
static void col3(float *o, u32 d, float a) { o[0] = (d & 255) / 255.f; o[1] = ((d >> 8) & 255) / 255.f; o[2] = ((d >> 16) & 255) / 255.f; o[3] = a; }

static const u8 vk_cmp[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_NOT_EQUAL,
                             VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL};
static const u8 vk_sop[8] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INVERT,
                             VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP};

/* ---- vertices */
static GeVert *g_v; static u32 *g_i; static int g_vcap, g_icap;
static void *grow(void *p, int *cap, int need, int esize) {
    if (need <= *cap) return p;
    while (*cap < need) *cap = *cap ? *cap * 2 : 4096;
    return realloc(p, (size_t)*cap * esize);
}
static int vt_size(u32 vt, int *o_w, int *o_t, int *o_c, int *o_n, int *o_p) {
    int tc = vt & 3, co = (vt >> 2) & 7, nr = (vt >> 5) & 3, po = (vt >> 7) & 3, wt = (vt >> 9) & 3, nw = ((vt >> 14) & 7) + 1;
    static const u8 ts[4] = {0, 2, 4, 8}, tals[4] = {0, 1, 2, 4}, cs[8] = {0, 0, 0, 0, 2, 2, 2, 4}, ca[8] = {0, 0, 0, 0, 2, 2, 2, 4},
                    ns[4] = {0, 3, 6, 12}, nals[4] = {0, 1, 2, 4}, ps[4] = {0, 3, 6, 12}, pals[4] = {0, 1, 2, 4}, ws[4] = {0, 1, 2, 4};
    int s = 0, al = 1;
#define ADD(n, a, o) do { int a_ = (a); if (a_) { s = (s + a_ - 1) & ~(a_ - 1); if (a_ > al) al = a_; } *o = s; s += (n); } while (0)
    ADD(ws[wt] * nw, ws[wt], o_w);
    ADD(ts[tc], tals[tc], o_t);
    ADD(cs[co], ca[co], o_c);
    ADD(ns[nr], nals[nr], o_n);
    ADD(ps[po], pals[po], o_p);
    return (s + al - 1) & ~(al - 1);
}
static inline float rd_f(const u8 *p) { float f; memcpy(&f, p, 4); return f; }
static inline s16 rd_s16(const u8 *p) { s16 v; memcpy(&v, p, 2); return v; }
static inline u16 rd_u16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }
static inline __attribute__((always_inline)) void decode_one(GeVert *o, const u8 *v, u32 vt, int through, int ow, int ot, int oc, int on, int op, const float *mw, int size) {
    int tc = vt & 3, co = (vt >> 2) & 7, nr = (vt >> 5) & 3, po = (vt >> 7) & 3, wt = (vt >> 9) & 3, nw = ((vt >> 14) & 7) + 1, nm = ((vt >> 18) & 7) + 1;
    float x = 0, y = 0, z = 0, u = 0, w_v = 0, nx = 0, ny = 0, nz = 0;
    float cr = 0, cg = 0, cb = 0, ca = 0;
    for (int m = 0; m < nm; m++) {
        const u8 *q = v + m * size;
        float k = nm > 1 ? mw[m] : 1.0f, px = 0, py = 0, pz = 0;
        switch (tc) {
        case 1: if (through) { u += k * q[ot]; w_v += k * q[ot + 1]; } else { u += k * q[ot] / 128.f; w_v += k * q[ot + 1] / 128.f; } break;
        case 2: if (through) { u += k * rd_u16(q + ot); w_v += k * rd_u16(q + ot + 2); } else { u += k * rd_u16(q + ot) / 32768.f; w_v += k * rd_u16(q + ot + 2) / 32768.f; } break;
        case 3: u += k * rd_f(q + ot); w_v += k * rd_f(q + ot + 4); break;
        }
        u16 p;
        switch (co) {
        case 4: p = rd_u16(q + oc); cr += k * (p & 31) / 31.f; cg += k * ((p >> 5) & 63) / 63.f; cb += k * (p >> 11) / 31.f; ca += k; break;
        case 5: p = rd_u16(q + oc); cr += k * (p & 31) / 31.f; cg += k * ((p >> 5) & 31) / 31.f; cb += k * ((p >> 10) & 31) / 31.f; ca += k * (p >> 15); break;
        case 6: p = rd_u16(q + oc); cr += k * (p & 15) / 15.f; cg += k * ((p >> 4) & 15) / 15.f; cb += k * ((p >> 8) & 15) / 15.f; ca += k * (p >> 12) / 15.f; break;
        case 7: cr += k * q[oc] / 255.f; cg += k * q[oc + 1] / 255.f; cb += k * q[oc + 2] / 255.f; ca += k * q[oc + 3] / 255.f; break;
        }
        switch (nr) {
        case 1: nx += k * (s8)q[on] / 127.f; ny += k * (s8)q[on + 1] / 127.f; nz += k * (s8)q[on + 2] / 127.f; break;
        case 2: nx += k * rd_s16(q + on) / 32767.f; ny += k * rd_s16(q + on + 2) / 32767.f; nz += k * rd_s16(q + on + 4) / 32767.f; break;
        case 3: nx += k * rd_f(q + on); ny += k * rd_f(q + on + 4); nz += k * rd_f(q + on + 8); break;
        }
        switch (po) {
        case 1: if (through) { px = (s8)q[op]; py = (s8)q[op + 1]; pz = q[op + 2]; } else { px = (s8)q[op] / 127.f; py = (s8)q[op + 1] / 127.f; pz = (s8)q[op + 2] / 127.f; } break;
        case 2: if (through) { px = rd_s16(q + op); py = rd_s16(q + op + 2); pz = rd_u16(q + op + 4); } else { px = rd_s16(q + op) / 32767.f; py = rd_s16(q + op + 2) / 32767.f; pz = rd_s16(q + op + 4) / 32767.f; } break;
        case 3: px = rd_f(q + op); py = rd_f(q + op + 4); pz = rd_f(q + op + 8); break;
        }
        x += k * px; y += k * py; z += k * pz;
    }
    if (wt) {        /* skinning */
        float sx = 0, sy = 0, sz = 0, snx = 0, sny = 0, snz = 0;
        for (int i = 0; i < nw; i++) {
            float w;
            if (wt == 1) w = v[ow + i] / 128.f; else if (wt == 2) w = rd_u16(v + ow + i * 2) / 32768.f; else w = rd_f(v + ow + i * 4);
            if (w == 0) continue;
            const float *b = m_bone[i];
            sx += w * (b[0] * x + b[3] * y + b[6] * z + b[9]);
            sy += w * (b[1] * x + b[4] * y + b[7] * z + b[10]);
            sz += w * (b[2] * x + b[5] * y + b[8] * z + b[11]);
            snx += w * (b[0] * nx + b[3] * ny + b[6] * nz);
            sny += w * (b[1] * nx + b[4] * ny + b[7] * nz);
            snz += w * (b[2] * nx + b[5] * ny + b[8] * nz);
        }
        x = sx; y = sy; z = sz; nx = snx; ny = sny; nz = snz;
    }
    o->x = x; o->y = y; o->z = z; o->u = u; o->v = w_v; o->nx = nx; o->ny = ny; o->nz = nz;
    o->color = co ? (u32)(SAT0(cr) * 255.f + .5f) | (u32)(SAT0(cg) * 255.f + .5f) << 8 | (u32)(SAT0(cb) * 255.f + .5f) << 16 | (u32)(SAT0(ca) * 255.f + .5f) << 24 : 0xffffffffu;
}

/* The three forms that are nearly all of a race's vertices, as SSE: dividing a lane gives exactly what the scalar division does, and the
   colours come from a table built with decode_one's own formula. <prefix>DEC_CHECK compares every vertex with decode_one. */
#include <immintrin.h>
static u32 lut5[32], lut6[64];
static void lut_init(void) {
    for (int i = 0; i < 32; i++) lut5[i] = (u32)(SAT0(i / 31.f) * 255.f + .5f);
    for (int i = 0; i < 64; i++) lut6[i] = (u32)(SAT0(i / 63.f) * 255.f + .5f);
}
static inline __m128 div3(int a, int b, int c, __m128 d) { return _mm_div_ps(_mm_cvtepi32_ps(_mm_setr_epi32(a, b, c, 0)), d); }
static void fast_111(GeVert *o, const u8 *q, int n, int ot, int oc, int op, int sz) {       /* u8 uv, 5650 colour, s16 position: city walls */
    const __m128 d = _mm_set1_ps(32767.f);
    for (int i = 0; i < n; i++, q += sz, o++) {
        _mm_storeu_ps(&o->x, div3(rd_s16(q + op), rd_s16(q + op + 2), rd_s16(q + op + 4), d));
        o->u = q[ot] / 128.f; o->v = q[ot + 1] / 128.f;
        u32 p = rd_u16(q + oc);
        o->color = lut5[p & 31] | lut6[(p >> 5) & 63] << 8 | lut5[p >> 11] << 16 | 0xff000000u;
        o->nx = o->ny = o->nz = 0;
    }
}
static void fast_122(GeVert *o, const u8 *q, int n, int ot, int on, int op, int sz) {       /* u16 uv, s8 normal, s16 position */
    const __m128 d = _mm_set1_ps(32767.f), dn = _mm_set1_ps(127.f);
    for (int i = 0; i < n; i++, q += sz, o++) {
        __m128 nn = div3((s8)q[on], (s8)q[on + 1], (s8)q[on + 2], dn);
        _mm_storeu_ps(&o->x, div3(rd_s16(q + op), rd_s16(q + op + 2), rd_s16(q + op + 4), d));
        o->u = rd_u16(q + ot) / 32768.f; o->v = rd_u16(q + ot + 2) / 32768.f;
        o->color = 0xffffffffu;
        float t[4]; _mm_storeu_ps(t, nn); o->nx = t[0]; o->ny = t[1]; o->nz = t[2];
    }
}
static void fast_a1(GeVert *o, const u8 *q, int n, int ot, int on, int op, int sz) {        /* u8 uv, s8 normal, s8 position */
    const __m128 dn = _mm_set1_ps(127.f);
    for (int i = 0; i < n; i++, q += sz, o++) {
        __m128 nn = div3((s8)q[on], (s8)q[on + 1], (s8)q[on + 2], dn);
        _mm_storeu_ps(&o->x, div3((s8)q[op], (s8)q[op + 1], (s8)q[op + 2], dn));
        o->u = q[ot] / 128.f; o->v = q[ot + 1] / 128.f;
        o->color = 0xffffffffu;
        float t[4]; _mm_storeu_ps(t, nn); o->nx = t[0]; o->ny = t[1]; o->nz = t[2];
    }
}
/* The forms the game uses most, each compiled with its format known (decode_one is always inlined) */
static void decode_range(GeVert *o, const u8 *vb, int n, u32 vt, int through, int ow, int ot, int oc, int on, int op, int size_all, int vs) {
#define RANGE(VT) for (int i = 0; i < n; i++) decode_one(o + i, vb + i * size_all, VT, (VT) >> 23 & 1, ow, ot, oc, on, op, morph, vs)
    static int chk = -1; if (chk < 0) { chk = genv("DEC_CHECK") != NULL; lut_init(); }
    if (chk && (vt == 0x111 || vt == 0x122 || vt == 0xa1)) {
        static GeVert *a; static int ac; a = grow(a, &ac, n + 4, sizeof(GeVert));
        if (vt == 0x111) fast_111(a, vb, n, ot, oc, op, size_all); else if (vt == 0x122) fast_122(a, vb, n, ot, on, op, size_all); else fast_a1(a, vb, n, ot, on, op, size_all);
        static u64 tot, bad;
        for (int i = 0; i < n; i++) { GeVert b; decode_one(&b, vb + i * size_all, vt, 0, ow, ot, oc, on, op, morph, vs); tot++; if (memcmp(&b, a + i, sizeof b)) { if (bad++ < 5) LOG("dec differs vt %x", vt); } }
        static u64 lastl; if (tot - lastl > 20000000) { lastl = tot; LOG("dec check %llu vertices, %llu differ", (unsigned long long)tot, (unsigned long long)bad); }
    }
    switch (vt) {
    case 0x000111: fast_111(o, vb, n, ot, oc, op, size_all); break;
    case 0x000122: fast_122(o, vb, n, ot, on, op, size_all); break;
    case 0x0000a1: fast_a1(o, vb, n, ot, on, op, size_all); break;
    case 0x000113: RANGE(0x000113); break;
    case 0x00019f: RANGE(0x00019f); break;
    case 0x80011e: RANGE(0x80011e); break;
    case 0x800102: RANGE(0x800102); break;
    default: for (int i = 0; i < n; i++) decode_one(o + i, vb + i * size_all, vt, through, ow, ot, oc, on, op, morph, vs);
    }
}
static int g_fbw, g_fbh;
static void draw(u32 prim, u32 count) {
    if (!count) return;
    u32 vt = R[0x12];
    int through = (vt >> 23) & 1, ixf = (vt >> 11) & 3;
    int ow = 0, ot = 0, oc = 0, on = 0, op = 0;
    int vs = vt_size(vt, &ow, &ot, &oc, &on, &op);
    int nm = ((vt >> 18) & 7) + 1;
    int size_all = vs * nm;

    /* which vertices */
    u32 lo = 0, hi = count - 1;
    if (ixf) {
        lo = 0xffffffffu; hi = 0;
        for (u32 i = 0; i < count; i++) {
            u32 x = ixf == 1 ? RD8(iaddr + i) : ixf == 2 ? RD16(iaddr + i * 2) : RD32(iaddr + i * 4);
            if (x < lo) lo = x;
            if (x > hi) hi = x;
        }
    }
    int nverts = hi - lo + 1;
    if (nverts > 2000000) { LOG("absurd vertex range %d", nverts); return; }
    int rect = prim == 6;
    int total_v = rect ? (count / 2) * 4 : nverts;
    g_v = grow(g_v, &g_vcap, total_v + 4, sizeof(GeVert));
    int icount = 0;
    switch (prim) {
    case 0: icount = count; break;
    case 1: icount = count & ~1u; break;
    case 2: icount = (count - 1) * 2; break;
    case 3: icount = count / 3 * 3; break;
    case 4: case 5: icount = count >= 3 ? (count - 2) * 3 : 0; break;
    case 6: icount = (count / 2) * 6; break;
    }
    g_i = grow(g_i, &g_icap, icount + 8, 4);

    const u8 *vb = HP(vaddr);
    u32 vstart = vaddr, istart = ixf ? iaddr : 0;
#define IDX(i) (ixf == 1 ? (u32)RD8(iaddr + (i)) : ixf == 2 ? (u32)RD16(iaddr + (i) * 2) : ixf == 3 ? RD32(iaddr + (i) * 4) : (u32)(i))
    if (rect) {
        for (u32 i = 0; i + 1 < count; i += 2) {
            GeVert a, b;
            decode_one(&a, vb + IDX(i) * size_all, vt, through, ow, ot, oc, on, op, morph, vs);
            decode_one(&b, vb + IDX(i + 1) * size_all, vt, through, ow, ot, oc, on, op, morph, vs);
            GeVert *o = g_v + (i / 2) * 4;
            /* flat colour and depth of the second corner */
            for (int k = 0; k < 4; k++) { o[k] = b; }
            o[0].x = a.x; o[0].y = a.y; o[0].u = a.u; o[0].v = a.v;
            o[1].x = b.x; o[1].y = a.y; o[1].u = b.u; o[1].v = a.v;
            o[2].x = b.x; o[2].y = b.y; o[2].u = b.u; o[2].v = b.v;
            o[3].x = a.x; o[3].y = b.y; o[3].u = a.u; o[3].v = b.v;
            u32 *d = g_i + (i / 2) * 6, base = (i / 2) * 4;
            d[0] = base; d[1] = base + 1; d[2] = base + 2; d[3] = base; d[4] = base + 2; d[5] = base + 3;
        }
    } else {
        decode_range(g_v, vb + lo * size_all, nverts, vt, through, ow, ot, oc, on, op, size_all, vs);
        u32 *d = g_i;
        switch (prim) {
        case 0: case 1: case 3: for (int i = 0; i < icount; i++) d[i] = IDX(i) - lo; break;
        case 2: for (u32 i = 0; i + 1 < count; i++) { *d++ = IDX(i) - lo; *d++ = IDX(i + 1) - lo; } break;
        case 4: for (u32 i = 0; i + 2 < count; i++) {
                    u32 a = IDX(i) - lo, b = IDX(i + 1) - lo, c2 = IDX(i + 2) - lo;
                    if (i & 1) { *d++ = b; *d++ = a; *d++ = c2; } else { *d++ = a; *d++ = b; *d++ = c2; }
                } break;
        case 5: for (u32 i = 0; i + 2 < count; i++) { *d++ = IDX(0) - lo; *d++ = IDX(i + 1) - lo; *d++ = IDX(i + 2) - lo; } break;
        }
    }
    if (ixf) iaddr += count * (ixf == 1 ? 1 : ixf == 2 ? 2 : 4);
    else vaddr += count * size_all;

    /* target */
    u32 fb = (R[0x9c] & 0xffffff) | 0x04000000, stride = R[0x9d] & 0xffff, fmt = R[0xd2] & 3;
    { static u32 seen[16]; static int ns; int k; for (k = 0; k < ns && seen[k] != fb; k++); if (k == ns && ns < 16) { seen[ns++] = fb; TRACE("GE target %#x stride %d fmt %d (first at vblank %llu)", fb, stride, fmt, (unsigned long long)g_vblanks); } }
    int rx2 = R[0x16] & 0x3ff, ry2 = (R[0x16] >> 10) & 0x3ff, sx2 = R[0xd5] & 0x3ff, sy2 = (R[0xd5] >> 10) & 0x3ff;
    int nw = rx2 + 1, nh = ry2 + 1;
    if (nw > 512) nw = 512;
    if (nh > 512) nh = 512;
    if (sx2 + 1 > nw) nw = sx2 + 1;
    if (sy2 + 1 > nh) nh = sy2 + 1;
    if (nw > 512) nw = 512;
    if (nh > 512) nh = 512;
    if (fb == 0x04000000 && 0) nw = 480;
    (void)g_fbw; (void)g_fbh;

    int clear = R[0xd3] & 1;
    /* the game's draw hooks (game.h; MCLR's renderer additions) */
    GeDraw G = {prim, count, vt, through, clear, g_v, total_v, vstart, istart, R, m_world, m_view, m_proj, tex_addr(0),
                (R[0xb0] & 0xffffff) | ((R[0xb1] & 0xff0000) << 8), fb, stride, fmt, nw, nh, sx2, sy2};
    if (!game_ge_draw_begin(&G)) return;
    fb = G.fb; stride = G.stride; fmt = G.fmt; nw = G.nw; nh = G.nh; sx2 = G.sx2; sy2 = G.sy2;
    /* Nothing changed since the last draw and the same kind of primitive: its state and texture still
       hold, and the back end may merge the two. */
    static int last_class = -1, last_keep;
    int cls = rect ? 3 : prim == 0 ? 0 : prim <= 2 ? 1 : 2;
    static int no_merge = -1;
    if (no_merge < 0) no_merge = genv("NO_MERGE") != NULL;   /* for old-vs-new frame comparisons */
    if (!no_merge && !g_state_dirty && last_keep && cls == last_class && !clear && g_tex_frame == g_ge_frame) {
        vk_draw(NULL, NULL, 0, NULL, g_v, total_v, g_i, icount);
        g_ndraws++; g_nmerged++;
        return;
    }
    last_class = cls; last_keep = !clear; g_state_dirty = 0; g_tex_frame = g_ge_frame;
    int use_tex = (R[0x1e] & 1) && !clear;
    /* target first, so a texture inside it is recognised and copied */
    vk_set_target(fb, stride, fmt, nw, nh);
    VkTexRef *tex = NULL; int keep_tex = 1;
    if (use_tex) {
        tex = bind_texture();
        G.use_tex = 1; G.tex = tex; G.tex_w = g_tex_w; G.tex_h = g_tex_h; G.uvmul[0] = g_uvmul[0]; G.uvmul[1] = g_uvmul[1];
        keep_tex = game_ge_draw_texture(&G);
        tex = G.tex; g_tex_w = G.tex_w; g_tex_h = G.tex_h; g_uvmul[0] = G.uvmul[0]; g_uvmul[1] = G.uvmul[1];
        /* a texture in VRAM may be what is being drawn on: each draw must see the one before */
        if ((tex_addr(0) & 0x1f000000) == 0x04000000) last_keep = 0;
        int mf = R[0xc6] & 7, magf = (R[0xc6] >> 8) & 1;
        if (g_world_sharp && !through && tex && vk_tex_w(tex) > g_tex_w && (tex_addr(0) & 0x1f000000) != 0x04000000) vk_sampler(1, 1, 3, R[0xc7] & 1, (R[0xc7] >> 8) & 1);
        else vk_sampler(mf & 1, magf, mf >= 4 ? ((mf & 2) ? 3 : 1) : 0, R[0xc7] & 1, (R[0xc7] >> 8) & 1);
    }
    if (!keep_tex) return;

    /* state */
    static UBO U;
    UBO *u = &U;
    memset(u, 0, sizeof *u);
    m43(u->world, m_world); m43(u->view, m_view); memcpy(u->proj, m_proj, sizeof m_proj); m43(u->texm, m_tex);
    float rtw, rth; vk_rt_size(&rtw, &rth);
    for (int i = 0; i < 3; i++) { u->vp_scale[i] = f24(R[0x42 + i]); u->vp_center[i] = f24(R[0x45 + i]); }
    /* Depth is scale x z/w + centre over 65535, and near 1 those two all but cancel: done in the shader's floats, far objects came out
       within rounding of each other (about 1.5 m at 1500 m [computed]) and drew in the wrong order. So the cancelling is done here, in
       double: depth x w = a z + b, in view space. (From the MCLR port 546689b.) */
    { double S = u->vp_scale[2], C = u->vp_center[2];
      u->vp_scale[3] = (float)((S * m_proj[10] + C * m_proj[11]) / 65535.0);
      u->vp_center[3] = (float)((S * m_proj[14] + C * m_proj[15]) / 65535.0); }
    u->rt[0] = rtw; u->rt[1] = rth; u->rt[2] = (R[0x4c] & 0xffff) / 16.f; u->rt[3] = (R[0x4d] & 0xffff) / 16.f;
    u->uvso[0] = f24(R[0x48]); u->uvso[1] = f24(R[0x49]); u->uvso[2] = f24(R[0x4a]); u->uvso[3] = f24(R[0x4b]);
    u->tex_inv[0] = 1.f / (g_tex_w ? g_tex_w : 1); u->tex_inv[1] = 1.f / (g_tex_h ? g_tex_h : 1); u->tex_inv[2] = g_uvmul[0]; u->tex_inv[3] = g_uvmul[1];
    if (!use_tex || !tex) { u->tex_inv[2] = u->tex_inv[3] = 1; }
    int fl = 0;
    if (through) fl |= 1;
    if ((vt >> 2) & 7) fl |= 2;
    if (!through && (R[0x17] & 1)) fl |= 4;
    if ((vt >> 5) & 3) fl |= 8;
    if (!through && (R[0x1f] & 1) && !clear) fl |= 16;
    if (R[0x51] & 1) fl |= 32;
    if (tex) fl |= 64;
    if (clear) fl |= 128;
    for (int i = 0; i < 4; i++) if (R[0x18 + i] & 1) fl |= 256 << i;
    u->flags[0] = fl;
    u->flags[1] = R[0xc0] & 3;
    u->flags[2] = (R[0xc0] >> 8) & 3;
    u->flags[3] = R[0x53] & 7;
    u->ls[0] = R[0xc1] & 3; u->ls[1] = R[0x5e] & 1; u->ls[2] = (R[0xc9] & 7) | ((R[0xc9] >> 8) & 1) << 3 | ((R[0xc9] >> 16) & 1) << 4; u->ls[3] = (R[0xc1] >> 8) & 3;
    col3(u->mat_amb, R[0x55], (R[0x58] & 255) / 255.f);
    col3(u->mat_dif, R[0x56], 1);
    col3(u->mat_spc, R[0x57], f24(R[0x5b]));
    col3(u->mat_emi, R[0x54], 1);
    col3(u->amb, R[0x5c], (R[0x5d] & 255) / 255.f);
    for (int i = 0; i < 4; i++) {
        Light *L = &u->l[i];
        u32 ty = R[0x5f + i];
        int kind = (ty >> 8) & 3;
        L->pos[0] = f24(R[0x63 + i * 3]); L->pos[1] = f24(R[0x64 + i * 3]); L->pos[2] = f24(R[0x65 + i * 3]); L->pos[3] = (float)kind;
        L->dir[0] = f24(R[0x6f + i * 3]); L->dir[1] = f24(R[0x70 + i * 3]); L->dir[2] = f24(R[0x71 + i * 3]); L->dir[3] = f24(R[0x87 + i]);
        L->att[0] = f24(R[0x7b + i * 3]); L->att[1] = f24(R[0x7c + i * 3]); L->att[2] = f24(R[0x7d + i * 3]); L->att[3] = f24(R[0x8b + i]);
        col3(L->amb, R[0x8f + i * 3], 0); col3(L->dif, R[0x90 + i * 3], 0);
        col3(L->spc, R[0x91 + i * 3], (ty & 3) != 0 ? 1.f : 0.f);
    }
    col3(u->fogc, R[0xcf], 1);
    u->fog[0] = f24(R[0xcd]); u->fog[1] = f24(R[0xce]);
    col3(u->env, R[0xca], 1);
    /* alpha test */
    u->ref[0] = (R[0xdb] >> 8) & 255; u->ref[1] = (R[0xdb] >> 16) & 255; u->ref[2] = (R[0x22] & 1) && !clear ? (float)(R[0xdb] & 7) : -1.f;
    u->fixa[0] = u->fixa[1] = u->fixa[2] = 1; u->fixa[3] = 1;

    DrawState d = {0};
    d.sc_x1 = R[0xd4] & 0x3ff; d.sc_y1 = (R[0xd4] >> 10) & 0x3ff; d.sc_x2 = sx2; d.sc_y2 = sy2;
    d.key.topo = prim == 0 ? 2 : prim <= 2 ? 1 : 0;
    d.key.kill = u->ref[2] >= 0 && u->ref[2] != 1;     /* the shader may discard: an alpha test that can fail (else none, so hidden pixels are rejected early) */
    if (clear) {
        int cc = (R[0xd3] >> 8) & 1, ca = (R[0xd3] >> 9) & 1, cz = (R[0xd3] >> 10) & 1;
        d.key.mask = (cc ? 7 : 0) | (ca ? 8 : 0);
        d.zwrite = cz; d.ztest = 0;
        if (ca) {
            d.stest = 1; d.sfunc = VK_COMPARE_OP_ALWAYS; d.sfail = d.szfail = d.spass = VK_STENCIL_OP_REPLACE;
            d.smask = 0xff; d.swrite = 0xff; d.sref = g_v[0].color >> 24;
        }
    } else {
        d.cull = (R[0x1d] & 1) ? ((R[0x9b] & 1) ? 1 : 2) : 0;
        if (prim == 6 || prim <= 2 || through) d.cull = 0;
        d.ztest = R[0x23] & 1;
        d.zfunc = vk_cmp[R[0xde] & 7];
        d.zwrite = d.ztest && !(R[0xe7] & 1);
        if (R[0x24] & 1) {
            d.stest = 1; d.sfunc = vk_cmp[R[0xdc] & 7]; d.sref = (R[0xdc] >> 8) & 255; d.smask = (R[0xdc] >> 16) & 255;
            d.sfail = vk_sop[R[0xdd] & 7]; d.szfail = vk_sop[(R[0xdd] >> 8) & 7]; d.spass = vk_sop[(R[0xdd] >> 16) & 7];
            d.swrite = 0xff;
        }
        u32 maskrgb = R[0xe8] & 0xffffff;
        d.key.mask = (maskrgb & 0xff ? 0 : 1) | (maskrgb & 0xff00 ? 0 : 2) | (maskrgb & 0xff0000 ? 0 : 4);
        if (R[0x21] & 1) {
            u32 sf = R[0xdf] & 15, df = (R[0xdf] >> 4) & 15, eq = (R[0xdf] >> 8) & 7;
            static const u8 srcs[11] = {VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR};
            static const u8 dsts[11] = {VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR};
            static const u8 eqs[8] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD};
            if (sf > 10) sf = 10;
            if (df > 10) df = 10;
            u32 fa = R[0xe0] & 0xffffff, fb2 = R[0xe1] & 0xffffff;
            int s = srcs[sf], dd = dsts[df];
            float *bc = d.blend_const;
            col3(bc, fb2, 1);
            if (sf == 10) {
                if (fa == 0xffffff) s = VK_BLEND_FACTOR_ONE;
                else if (fa == 0) s = VK_BLEND_FACTOR_ZERO;
                else if (df == 10 && fb2 != 0 && fb2 != 0xffffff) {
                    /* two fixed colours: the shader multiplies the source by A */
                    s = VK_BLEND_FACTOR_ONE; col3(u->fixa, fa, 1);
                } else { col3(bc, fa, 1); }
            }
            if (df == 10) {
                if (fb2 == 0xffffff) dd = VK_BLEND_FACTOR_ONE;
                else if (fb2 == 0) dd = VK_BLEND_FACTOR_ZERO;
            }
            if (sf == 6 || sf == 8) u->fixa[3] = 2;
            d.key.blend = 1; d.key.src = s; d.key.dst = dd; d.key.eq = eqs[eq];
        }
        /* logic operation (enable 28h, operation E6h; the numbers are Vulkan's too; 3 copies: nothing to do). Vulkan does no blending
           beside one, the GE blends first: a draw with both is said once */
        if ((R[0x28] & 1) && (R[0xe6] & 15) != 3) {
            static int said;
            if (d.key.blend && !said++) LOG("GE: a logic operation (%u) with blending on: drawn without the blending", R[0xe6] & 15);
            d.key.logic = (u8)((R[0xe6] & 15) + 1);
        }
    }
    G.use_tex = use_tex; G.tex = tex;
    if (!game_ge_draw(&G, u, &d)) { g_state_dirty = 1; last_keep = 0; return; }
    tex = G.tex;
    vk_draw(&d, u, sizeof *u, tex, g_v, total_v, g_i, icount);
    g_ndraws++;
    if (g_ge_dump) {
        LOG("draw prim=%u n=%u vt=%06x thr=%d fb=%x tex=%x clear=%d z=%d/%d blend=%d world t=(%.2f %.2f %.2f) r0=(%.2f %.2f %.2f) v0=(%.3f %.3f %.3f) light=%d view t=(%.2f %.2f %.2f) r=(%.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f) p00=%.2f",
            prim, count, vt, through, fb, use_tex ? tex_addr(0) : 0, clear, d.ztest, d.zwrite, d.key.blend, m_world[9], m_world[10], m_world[11], m_world[0], m_world[1], m_world[2], g_v[0].x, g_v[0].y, g_v[0].z, !!(fl & 4), m_view[9], m_view[10], m_view[11], m_view[0], m_view[1], m_view[2], m_view[3], m_view[4], m_view[5], m_view[6], m_view[7], m_view[8], m_proj[0]);
    }
}

/* ---- block transfers: guest memory copies, also applied between targets */
static void transfer(void) {
    u32 src = (R[0xb2] & 0xfffff0) | ((R[0xb3] & 0xff0000) << 8), sw = R[0xb3] & 0x7ff;
    u32 dst = (R[0xb4] & 0xfffff0) | ((R[0xb5] & 0xff0000) << 8), dw = R[0xb5] & 0x7ff;
    u32 sx = R[0xeb] & 0x3ff, sy = (R[0xeb] >> 10) & 0x3ff, dx = R[0xec] & 0x3ff, dy = (R[0xec] >> 10) & 0x3ff;
    u32 w = (R[0xee] & 0x3ff) + 1, h = ((R[0xee] >> 10) & 0x3ff) + 1;
    u32 bpp = (R[0xea] & 1) ? 4 : 2;
    u8 *s = HP(src), *d = HP(dst);
    for (u32 y = 0; y < h; y++)
        memmove(d + ((dy + y) * dw + dx) * bpp, s + ((sy + y) * sw + sx) * bpp, w * bpp);
    TRACE("GE transfer %#x -> %#x %ux%u", src, dst, w, h);
}

/* ---- the list walker */
#define MAX_STACK 32
static int r_async, sig_n; static u32 sig_a[32];
static void run_list(u32 start, u32 stall, u32 cbarg) {
    u32 pc = start, stack[MAX_STACK]; int sp = 0, finished = 0;
    u32 signal_pending = 0;
    (void)signal_pending;
    for (;;) {
        if (stall && pc == stall) { TRACE("list stalled at %#x", pc); return; }
        u32 w = RD32(pc);
        u32 op = w >> 24, data = w & 0xffffff;
        pc += 4;
        switch (op) {
        case 0x00: if (data && game_ge_marker(data)) g_state_dirty = 1; continue;     /* a game's own marker (MCLR: its passes, city lights) */
        case 0x01: vaddr = (base_reg | data) + offset_reg; break;
        case 0x02: iaddr = (base_reg | data) + offset_reg; break;
        case 0x04: draw((data >> 16) & 7, data & 0xffff); break;
        case 0x05: case 0x06: TRACE("GE patch %x unhandled", op); break;
        case 0x07: break;
        case 0x08: pc = ((base_reg | data) + offset_reg) & 0xfffffffc; break;
        case 0x09: break;       /* conditional jump on bounding box: always inside */
        case 0x0a: {
            u32 tgt = ((base_reg | data) + offset_reg) & 0xfffffffc;
            if (sp < MAX_STACK) stack[sp++] = pc;
            pc = tgt;
            break;
        }
        case 0x0b: if (sp) pc = stack[--sp]; break;
        case 0x0c:
            if (finished) {
                if (cb_finish && !r_async) ge_defer_finish(finished - 1);   /* on the GE's thread the finish fired at hand-over */
                return;
            }
            return;
        case 0x0e: {            /* signal: the next word holds the rest */
            u32 next = RD32(pc); pc += 4;
            u32 behav = (data >> 16) & 255, a = data & 0xffff, b = next & 0xffff;
            TRACE("GE signal behav=%#x %#x %#x", behav, a, b);
            if (behav == 0x10) { /* call */
                if (sp < MAX_STACK) stack[sp++] = pc;
                pc = ((a << 16 | b) + 0) & 0xfffffffc;
            } else if (behav == 0x11) { pc = ((a << 16 | b)) & 0xfffffffc; }
            else if (behav == 0x12) { if (sp) pc = stack[--sp]; }
            else if (r_async) { if (sig_n < 32) sig_a[sig_n++] = a; }     /* on the GE's thread: delivered at the next sceGeDrawSync */
            else if (cb_signal) k_irq_call(cb_signal, a, cb_signal_arg, 0);
            break;
        }
        case 0x0f: finished = (data & 0xffff) + 1; break;
        case 0x10: base_reg = (data & 0x0f0000) << 8; break;
        case 0x13: offset_reg = data << 8; break;
        case 0x14: offset_reg = pc - 4; break;
        case 0x2a: n_bone = data & 127; break;
        case 0x2b: g_state_dirty = 1; if (n_bone < 96) { m_bone[n_bone / 12][n_bone % 12] = f24(data); n_bone++; } break;
        case 0x2c: case 0x2d: case 0x2e: case 0x2f: case 0x30: case 0x31: case 0x32: case 0x33: g_state_dirty = 1; morph[op - 0x2c] = f24(data); break;
        case 0x3a: n_world = data & 15; break;
        case 0x3b: g_state_dirty = 1; if (n_world < 12) m_world[n_world++] = f24(data); break;
        case 0x3c: n_view = data & 15; break;
        case 0x3d: g_state_dirty = 1; if (n_view < 12) m_view[n_view++] = f24(data); break;
        case 0x3e: n_proj = data & 15; break;
        case 0x3f: g_state_dirty = 1; if (n_proj < 16) m_proj[n_proj++] = f24(data); break;
        case 0x40: n_tex = data & 15; break;
        case 0x41: g_state_dirty = 1; if (n_tex < 12) m_tex[n_tex++] = f24(data); break;
        case 0xc4: {            /* load CLUT */
            g_state_dirty = 1;
            u32 a = (R[0xb0] & 0xffffff) | ((R[0xb1] & 0xff0000) << 8);
            u32 n = (data & 63) * 32;
            if (n > sizeof clut) n = sizeof clut;
            memcpy(clut, HP(a), n);
            clut_hash = hash_range(a, n);
            break;
        }
        case 0xea: R[op] = data; transfer(); break;
        default:
            /* a state register: only a real change matters. Addresses, jumps and draws never do. */
            if (R[op] != data && op != 0xcb && op != 0xcc) g_state_dirty = 1;
            break;
        }
        R[op] = data;
    }
}

/* ---- drawing for the native screens: through-mode rectangles and text */
static VkTexRef *font_tex;
void ge_textures_changed(void) {
    for (int i = 0; i < TEX_BUCKETS; i++) for (Tex *t = tex_tab[i]; t; t = t->next) { t->hash = t->sample = 0; t->frame = ~0ull; }
}
static void ovl_ubo(UBO *u, int tex) {
    float rtw, rth; vk_rt_size(&rtw, &rth);
    memset(u, 0, sizeof *u);
    u->rt[0] = rtw; u->rt[1] = rth;
    u->tex_inv[0] = 1.f / FONT_W; u->tex_inv[1] = 1.f / FONT_H; u->tex_inv[2] = u->tex_inv[3] = 1;
    u->flags[0] = 1 | 2 | (tex ? 64 : 0);
    u->ls[2] = 0 | 8;            /* modulate, with texture alpha */
    u->ref[2] = -1;
    u->fixa[0] = u->fixa[1] = u->fixa[2] = u->fixa[3] = 1;
}
static void ovl_draw(const GeVert *v, int nv, const u32 *idx, int ni, int tex) {
    static UBO u;
    ovl_ubo(&u, tex);
    DrawState d = {0};
    d.sc_x2 = 511; d.sc_y2 = 511;
    d.key.mask = 7; d.key.blend = 1; d.key.eq = VK_BLEND_OP_ADD;
    d.key.src = VK_BLEND_FACTOR_SRC_ALPHA; d.key.dst = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    vk_sampler(1, 1, 0, 1, 1);
    vk_draw(&d, &u, sizeof u, tex ? font_tex : NULL, v, nv, idx, ni);
}
void ovl_rect(float x0, float y0, float x1, float y1, u32 c) {
    GeVert v[4] = {{x0, y0, 0, 0, 0, c}, {x1, y0, 0, 0, 0, c}, {x1, y1, 0, 0, 0, c}, {x0, y1, 0, 0, 0, c}};
    static const u32 idx[6] = {0, 1, 2, 0, 2, 3};
    ovl_draw(v, 4, idx, 6, 0);
}
static int glyph_of(const char **ps) {
    const u8 *s = (const u8 *)*ps;
    u32 cp = *s++;
    if (cp >= 0xf0) { cp = (cp & 7) << 18 | (s[0] & 63) << 12 | (s[1] & 63) << 6 | (s[2] & 63); s += 3; }
    else if (cp >= 0xe0) { cp = (cp & 15) << 12 | (s[0] & 63) << 6 | (s[1] & 63); s += 2; }
    else if (cp >= 0xc0) { cp = (cp & 31) << 6 | (s[0] & 63); s += 1; }
    *ps = (const char *)s;
    for (int i = 0; i < FONT_N; i++) if (font_glyphs[i].cp == cp) return i;
    for (int i = 0; i < FONT_N; i++) if (font_glyphs[i].cp == '?') return i;
    return 0;
}
float ovl_text_width(float h, const char *s) {
    float w = 0, k = h / FONT_LINE;
    while (*s) w += font_glyphs[glyph_of(&s)].w * k;
    return w;
}
void ovl_text(float x, float y, float h, u32 c, const char *s) {
    if (!font_tex) {
        u8 *rgba = malloc((size_t)FONT_W * FONT_H * 4), *o = rgba;
        for (size_t i = 0; i + 1 < sizeof font_rle; i += 2)
            for (int k = 0; k < font_rle[i]; k++) { o[0] = o[1] = o[2] = 255; o[3] = font_rle[i + 1]; o += 4; }
        u8 *const lv[1] = {rgba};
        font_tex = vk_tex_new(FONT_W, FONT_H, 1, lv);
        free(rgba);
    }
    float k = h / FONT_LINE;
    static GeVert v[1024]; static u32 idx[1536];
    int n = 0;
    while (*s && n < 256) {
        int g = glyph_of(&s);
        float w = font_glyphs[g].w, gx = font_glyphs[g].x, gy = font_glyphs[g].y;
        GeVert *q = v + n * 4;
        q[0] = (GeVert){x, y, 0, gx, gy, c}; q[1] = (GeVert){x + w * k, y, 0, gx + w, gy, c};
        q[2] = (GeVert){x + w * k, y + h, 0, gx + w, gy + FONT_LINE, c}; q[3] = (GeVert){x, y + h, 0, gx, gy + FONT_LINE, c};
        u32 *d = idx + n * 6, b = n * 4;
        d[0] = b; d[1] = b + 1; d[2] = b + 2; d[3] = b; d[4] = b + 2; d[5] = b + 3;
        x += w * k; n++;
    }
    if (n) ovl_draw(v, n * 4, idx, n * 6, 1);
}

#include <time.h>
double t_list, t_pres, t_sync, t_fence;   /* --perf: milliseconds on the GE thread, and the game's wait for it */
double t_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }
/* ---- API */
static u32 list_id;
/* The GE's own thread, as on the PSP, where it runs apart from the CPU (from the MCLR port 54220a5, where races use it): the game hands over
   each finished list and carries on building the next; sceGeDrawSync waits for the lists. Only while game_ge_async() says so (default never):
   everywhere else lists run on the game's thread and the queue is empty. Anything else that touches Vulkan from the game's thread calls
   ge_sync() first. Finish fires on hand-over; signals wait for the next sync. A game keeps its own per-list state through game_ge_snap/apply. */
int g_ge_thread = 1;
enum { OP_LIST, OP_PRESENT };
typedef struct { int op; u32 a, b, c; char shot[640]; } GeOp;
#define GE_Q 16
static GeOp ge_q[GE_Q];
static u64 ge_head, ge_tail, ge_lists_in, ge_lists_out, g_work;
static pthread_t ge_tid; static int ge_started;
static pthread_mutex_t ge_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ge_work_cv = PTHREAD_COND_INITIALIZER, ge_done_cv = PTHREAD_COND_INITIALIZER;
static void *ge_thread(void *arg) {
    (void)arg;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, M)) { perror("arch_prctl"); exit(1); }
    for (;;) {
        pthread_mutex_lock(&ge_mu);
        while (ge_tail == ge_head) pthread_cond_wait(&ge_work_cv, &ge_mu);
        GeOp *o = &ge_q[ge_tail % GE_Q];
        int slot = (int)(ge_tail % GE_Q);
        pthread_mutex_unlock(&ge_mu);
        { double t0 = t_now();
        if (o->op == OP_LIST) { game_ge_apply(slot); r_async = 1; run_list(o->a, o->b, 0); r_async = 0; t_list += t_now() - t0; }
        else { if (o->shot[0]) vk_shot(o->shot); vk_present(o->a, o->b, o->c); g_ge_frame++; t_pres += t_now() - t0; } }
        pthread_mutex_lock(&ge_mu);
        if (o->op == OP_LIST) ge_lists_out++;
        ge_tail++;
        pthread_cond_broadcast(&ge_done_cv);
        pthread_mutex_unlock(&ge_mu);
    }
    return NULL;
}
static GeOp *op_begin(void) {
    if (!ge_started) { ge_started = 1; pthread_create(&ge_tid, NULL, ge_thread, NULL); }
    pthread_mutex_lock(&ge_mu);
    while (ge_head - ge_tail >= GE_Q) pthread_cond_wait(&ge_done_cv, &ge_mu);
    pthread_mutex_unlock(&ge_mu);
    return &ge_q[ge_head % GE_Q];
}
static void op_end(GeOp *o) {
    pthread_mutex_lock(&ge_mu);
    if (o->op == OP_LIST) ge_lists_in++;
    ge_head++;
    pthread_cond_signal(&ge_work_cv);
    pthread_mutex_unlock(&ge_mu);
}
void ge_sync(void) {
    if (!ge_started) return;
    pthread_mutex_lock(&ge_mu);
    while (ge_tail != ge_head) pthread_cond_wait(&ge_done_cv, &ge_mu);
    pthread_mutex_unlock(&ge_mu);
}
static int ge_async(void) {
    extern int ui_active(void);
    if (!g_ge_thread || ui_active()) return 0;
    return game_ge_async();
}
/* Shows a frame from the GE's thread: 0 if it isn't in use, and then the queue is empty and the caller may use Vulkan itself */
int ge_present(u32 addr, u32 stride, u32 fmt, const char *shot) {
    if (!ge_async()) { ge_sync(); return 0; }
    GeOp *o = op_begin();
    o->op = OP_PRESENT; o->a = addr; o->b = stride; o->c = fmt;
    snprintf(o->shot, sizeof o->shot, "%s", shot ? shot : "");
    op_end(o);
    return 1;
}
/* lists that drew something, wherever they ran: a new picture to present */
u64 ge_work(void) { return g_work; }
/* A list queued while one is running (from its finish or signal callback, as Rock Band Unplugged chains its lists) waits until that
   one is done, as on a PSP where the callback is an interrupt after the list: running it at once recursed without end
   [verified: rbu run r12]. */
#define MAX_PENDING 64
static u32 pending[MAX_PENDING][2]; static int npending, ge_running;
void hle_sceGeListEnQueue(CPU *c) {
    u32 list = A0, stall = A1;
    g_nlists++;
    TRACE("GE list %#x stall %#x cb %d", list, stall, A2);
    if (ge_running) {
        if (npending < MAX_PENDING) { pending[npending][0] = list; pending[npending][1] = stall; npending++; }
        else LOG("GE: too many lists queued from callbacks");
        V0 = ++list_id;
        return;
    }
    if (ge_async()) {
        GeOp *o = op_begin();
        o->op = OP_LIST; o->a = list; o->b = stall; game_ge_snap((int)(ge_head % GE_Q));
        op_end(o);
        g_work++;
        if (cb_finish) ge_defer_finish(0);
        V0 = ++list_id;
        ge_deliver_callbacks();
        c->r[2] = list_id;
        return;
    }
    ge_sync();
    game_ge_snap(GE_Q); game_ge_apply(GE_Q);      /* on this thread: slot GE_Q */
    CPU saved = *c;
    u64 was = g_ndraws;
    ge_running = 1;
    run_list(list, stall, 0);
    for (int i = 0; i < npending; i++) run_list(pending[i][0], pending[i][1], 0);
    npending = 0;
    ge_running = 0;
    if (g_ndraws != was) g_work++;
    *c = saved;
    V0 = ++list_id;
    ge_deliver_callbacks();
    c->r[2] = list_id;
}
void hle_sceGeDrawSync(CPU *c) {
    if (ge_started) {
        double t0 = t_now();
        pthread_mutex_lock(&ge_mu);
        while (ge_lists_out != ge_lists_in) pthread_cond_wait(&ge_done_cv, &ge_mu);
        pthread_mutex_unlock(&ge_mu);
        t_sync += t_now() - t0;
        for (int i = 0; i < sig_n; i++) if (cb_signal) { CPU saved = *c; k_irq_call(cb_signal, sig_a[i], cb_signal_arg, 0); *c = saved; }
        sig_n = 0;
    }
    ge_deliver_callbacks();
    V0 = 0;
}
/* lists run to completion when queued (or are waited for here), so any list asked about is done (PSP_GE_LIST_COMPLETED = 0) */
void hle_sceGeListSync(CPU *c) { ge_sync(); ge_deliver_callbacks(); V0 = 0; }
void hle_sceGeSetCallback(CPU *c) {
    u32 d = A0;
    cb_signal = RD32(d); cb_signal_arg = RD32(d + 4); cb_finish = RD32(d + 8); cb_finish_arg = RD32(d + 12);
    TRACE("GeSetCallback sig %#x finish %#x", cb_signal, cb_finish);
    V0 = 1;
}
void hle_sceGeUnsetCallback(CPU *c) { cb_signal = cb_finish = 0; V0 = 0; }
void hle_sceGeEdramGetAddr(CPU *c) { V0 = 0x04000000; }
void hle_sceGeEdramGetSize(CPU *c) { V0 = 0x00200000; }
u64 ge_ndraws(void) { return g_ndraws; }
u64 ge_nlists(void) { return g_nlists; }
/* Lists here run whole when queued, so a list at the head of the queue is simply queued (nothing is waiting).
   Stall addresses, break and continue are not supported: a game that streams a list while it is still being
   written needs a GE that runs lists in steps. Burnout Legends imports these but never calls them [verified by
   its chat: no jal, no data pointer to the stubs]; a call is logged so a game that does use them shows up. */
void hle_sceGeListEnQueueHead(CPU *c) { hle_sceGeListEnQueue(c); }
void hle_sceGeListUpdateStallAddr(CPU *c) { LOG("UNSUPPORTED sceGeListUpdateStallAddr(%#x, %#x)", A0, A1); V0 = 0; }
void hle_sceGeBreak(CPU *c) { LOG("UNSUPPORTED sceGeBreak(%#x)", A0); V0 = 0; }
void hle_sceGeContinue(CPU *c) { LOG("UNSUPPORTED sceGeContinue"); V0 = 0; }
