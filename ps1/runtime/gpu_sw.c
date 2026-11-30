/* PS1 layer: the software GPU renderer, the reference (psx-spx "GPU Render Polygon/Line/Rectangle Commands",
   "GPU Rendering Attributes"). Our own code, written from psx-spx's rules; it is the oracle the Vulkan renderer
   (Stage 5) is compared against.

   Triangles (a quad is the triangles 0-1-2 and 1-2-3): vertices sorted by y, culled when |dx| >= 1024 or
   dy >= 512; edges walked in 32.32 fixed point with the start at x + 1 - 1/2^21 (so a span covers the pixels whose
   left edge lies inside: the top-left rule), spans [left, right) on lines [top, bottom). Colours and texture
   coordinates are planes: per-triangle d/dx and d/dy from the vertex attributes (12 fraction bits, 12 more bits
   of headroom), started at the leftmost vertex + 1/2, so a pixel's value is the plane at its integer
   position, truncated. Lines step k = max(|dx|, |dy|) + 1 points in 32.32 from x + 1/2 (y + 1/2), colours in
   .12. Rectangles step u/v by one texel a pixel (backwards with E1's flip bits: x from u0 + 1, y from v0, as ps1-tests' texture-flip shows), no dithering.
   Per pixel: texel fetch through the texture window (4/8-bit through the CLUT, 15-bit direct; texel 0 is
   transparent), modulation (texel * colour / 128, raw textures not), dithering (the 4x4 table, on shaded or
   modulated polygons and all lines when E1 bit 9 is set), semi-transparency (B/2+F/2, B+F, B-F, B+F/4; on a
   textured primitive only where the texel's bit 15 is set), the mask check and the set-mask bit, the drawing
   area. Not modelled: the texture and CLUT caches (stale cache contents after VRAM writes), interlaced line
   skipping when not drawing to the display area, the "texture disable" bit (textured primitives stay textured). */
#include "gpu.h"

u64 gpu_sw_pixels;

static const s8 dither[4][4] = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };

static inline u16 texel(u32 u, u32 v, u32 clut) {
    const GpuEnv *e = &gpu_env;
    u &= 0xff; v &= 0xff;
    u = (u & ~(e->tw_mask_x * 8)) | ((e->tw_off_x & e->tw_mask_x) * 8);
    v = (v & ~(e->tw_mask_y * 8)) | ((e->tw_off_y & e->tw_mask_y) * 8);
    const u32 row = ((e->tp_y + v) & 511) * 1024;
    switch (e->depth) {
    case 0: {
        const u16 w = gpu_vram[row + ((e->tp_x + (u >> 2)) & 1023)];
        const u32 i = (w >> ((u & 3) * 4)) & 15;
        return gpu_vram[((clut >> 6) & 511) * 1024 + (((clut & 0x3f) * 16 + i) & 1023)];
    }
    case 1: {
        const u16 w = gpu_vram[row + ((e->tp_x + (u >> 1)) & 1023)];
        const u32 i = (w >> ((u & 1) * 8)) & 0xff;
        return gpu_vram[((clut >> 6) & 511) * 1024 + (((clut & 0x3f) * 16 + i) & 1023)];
    }
    default: return gpu_vram[row + ((e->tp_x + u) & 1023)];
    }
}

/* one pixel: c = the 15-bit colour to blend/write (bit 15: semi-transparent for textured ones, kept as written) */
static inline void plot(int x, int y, u16 c, int semi) {
    u16 *p = &gpu_vram[(y & 511) * 1024 + (x & 1023)];
    const u16 b = *p;
    if (gpu_env.mask_check && (b & 0x8000)) return;
    if (semi) {
        int fr = c & 31, fg = (c >> 5) & 31, fb = (c >> 10) & 31;
        const int br = b & 31, bg = (b >> 5) & 31, bb = (b >> 10) & 31;
        switch (gpu_env.abr) {
        case 0: fr = (br + fr) >> 1; fg = (bg + fg) >> 1; fb = (bb + fb) >> 1; break;
        case 1: fr += br; fg += bg; fb += bb; break;
        case 2: fr = br - fr; fg = bg - fg; fb = bb - fb; break;
        default: fr = br + (fr >> 2); fg = bg + (fg >> 2); fb = bb + (fb >> 2); break;
        }
        fr = fr < 0 ? 0 : fr > 31 ? 31 : fr;
        fg = fg < 0 ? 0 : fg > 31 ? 31 : fg;
        fb = fb < 0 ? 0 : fb > 31 ? 31 : fb;
        c = (u16)((c & 0x8000) | fr | (fg << 5) | (fb << 10));
    }
    *p = c | (gpu_env.mask_set ? 0x8000 : 0);
    gpu_sw_pixels++;
}

static inline int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* colour (8-bit r, g, b) to 15 bits, dithered at (x, y) when d */
static inline u16 shade(int x, int y, int r, int g, int b, int d) {
    if (d) { const int k = dither[y & 3][x & 3]; r = clamp8(r + k); g = clamp8(g + k); b = clamp8(b + k); }
    return (u16)((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
}

/* a texel modulated by an 8-bit colour (128 = unchanged), dithered when d; bit 15 kept */
static inline u16 modulate(int x, int y, u16 t, int r, int g, int b, int d) {
    int tr = ((t & 31) * r) >> 4, tg = (((t >> 5) & 31) * g) >> 4, tb = (((t >> 10) & 31) * b) >> 4;
    if (d) { const int k = dither[y & 3][x & 3]; tr += k; tg += k; tb += k; }
    tr = clamp8(tr); tg = clamp8(tg); tb = clamp8(tb);
    return (u16)((t & 0x8000) | (tr >> 3) | ((tg >> 3) << 5) | ((tb >> 3) << 10));
}

/* ---------------------------------------------------------------- triangles */
typedef struct Vtx { s32 x, y, r, g, b, u, v; } Vtx;
typedef struct Plane { u32 r, g, b, u, v; } Plane;

#define FBS 12
#define PAD 12

static inline s64 xfp(s32 x) { return (s64)((u64)(s64)x << 32) + ((1ll << 32) - (1 << 11)); }
static inline s64 xfp_step(s32 dx, s32 dy) {
    s64 d = (s64)((u64)(s64)dx << 32);
    if (d < 0) d -= dy - 1;
    if (d > 0) d += dy - 1;
    return d / dy;
}

static void triangle(Vtx *t, int tex, int gouraud, int semi, int raw, u32 clut) {
    /* sort by y; the "core" vertex is the leftmost one (the planes start there) */
    unsigned cv;
    if (t[1].x <= t[0].x) cv = t[2].x <= t[1].x ? 4 : 2;
    else cv = t[2].x < t[0].x ? 4 : 1;
    Vtx s;
    if (t[2].y < t[1].y) { s = t[2]; t[2] = t[1]; t[1] = s; cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1); }
    if (t[1].y < t[0].y) { s = t[1]; t[1] = t[0]; t[0] = s; cv = ((cv >> 1) & 1) | ((cv << 1) & 2) | (cv & 4); }
    if (t[2].y < t[1].y) { s = t[2]; t[2] = t[1]; t[1] = s; cv = ((cv >> 1) & 2) | ((cv << 1) & 4) | (cv & 1); }
    const unsigned core = cv >> 1;
    if (t[0].y == t[2].y || t[2].y - t[0].y >= 512) return;
    int minx = t[0].x, maxx = t[0].x;
    for (int i = 1; i < 3; i++) { if (t[i].x < minx) minx = t[i].x; if (t[i].x > maxx) maxx = t[i].x; }
    if (maxx - minx >= 1024) return;

    const Vtx *A = &t[0], *B = &t[1], *C = &t[2];
#define CALCIS(p, q) ((s64)(B->p - A->p) * (C->q - B->q) - (s64)(C->p - B->p) * (B->q - A->q))
    const s64 denom = CALCIS(x, y);
    if (!denom) return;
    Plane dx = { 0 }, dy = { 0 }, ig = { 0 };
#define DELTA(a) do { dx.a = (u32)(s32)(CALCIS(a, y) * (1 << FBS) / denom) << PAD; \
                      dy.a = (u32)(s32)(CALCIS(x, a) * (1 << FBS) / denom) << PAD; \
                      ig.a = ((u32)(t[core].a << FBS) + (1u << (FBS - 1))) << PAD; \
                      ig.a -= dx.a * (u32)t[core].x + dy.a * (u32)t[core].y; } while (0)
    if (gouraud) { DELTA(r); DELTA(g); DELTA(b); }
    if (tex) { DELTA(u); DELTA(v); }
#undef DELTA
#undef CALCIS

    const s64 base = xfp(A->x), base_step = xfp_step(C->x - A->x, C->y - A->y);
    s64 us, ls;
    int right;
    if (B->y == A->y) { us = 0; right = B->x > A->x; }
    else { us = xfp_step(B->x - A->x, B->y - A->y); right = us > base_step; }
    ls = B->y == C->y ? 0 : xfp_step(C->x - B->x, C->y - B->y);

    const GpuEnv *e = &gpu_env;
    const int d = e->dither && (gouraud || (tex && !raw));
    const int fr = A->r, fg = A->g, fb = A->b;          /* flat colour (the command's) */
    for (int part = 0; part < 2; part++) {
        s64 xc[2], xs[2];
        int y0, y1;
        if (!part) { y0 = A->y; y1 = B->y; xc[right] = xfp(A->x); xs[right] = us; xc[!right] = base; xs[!right] = base_step; }
        else { y0 = B->y; y1 = C->y; xc[right] = xfp(B->x); xs[right] = ls; xc[!right] = base + (s64)(B->y - A->y) * base_step; xs[!right] = base_step; }
        for (int y = y0; y < y1; y++, xc[0] += xs[0], xc[1] += xs[1]) {
            if (y < e->clip_y0 || y > e->clip_y1) continue;
            int xl = (int)(xc[0] >> 32), xr = (int)(xc[1] >> 32);
            if (xl < e->clip_x0) xl = e->clip_x0;
            if (xr > e->clip_x1 + 1) xr = e->clip_x1 + 1;
            for (int x = xl; x < xr; x++) {
                int r = fr, g = fg, b = fb;
                if (gouraud) {
                    r = (int)((ig.r + dx.r * (u32)x + dy.r * (u32)y) >> 24);
                    g = (int)((ig.g + dx.g * (u32)x + dy.g * (u32)y) >> 24);
                    b = (int)((ig.b + dx.b * (u32)x + dy.b * (u32)y) >> 24);
                }
                if (tex) {
                    const u32 u = (ig.u + dx.u * (u32)x + dy.u * (u32)y) >> 24, v = (ig.v + dx.v * (u32)x + dy.v * (u32)y) >> 24;
                    const u16 tc = texel(u, v, clut);
                    if (!tc) continue;
                    plot(x, y, raw ? tc : modulate(x, y, tc, r, g, b, d), semi && (tc & 0x8000));
                } else {
                    plot(x, y, shade(x, y, r, g, b, d), semi);
                }
            }
        }
    }
}

void gpu_sw_polygon(const u32 *w) {
    const u32 cmd = w[0];
    const int gouraud = (cmd >> 28) & 1, quad = (cmd >> 27) & 1, tex = (cmd >> 26) & 1, semi = (cmd >> 25) & 1, raw = (cmd >> 24) & 1;
    const int n = quad ? 4 : 3;
    Vtx v[4];
    u32 clut = 0, c = cmd & 0xffffff;
    int k = 1;
    for (int i = 0; i < n; i++) {
        if (gouraud && i) c = w[k++] & 0xffffff;
        v[i].r = (s32)(c & 0xff); v[i].g = (s32)((c >> 8) & 0xff); v[i].b = (s32)((c >> 16) & 0xff);
        const u32 xy = w[k++];
        v[i].x = gpu_sx11(xy) + gpu_env.off_x;
        v[i].y = gpu_sx11(xy >> 16) + gpu_env.off_y;
        v[i].u = v[i].v = 0;
        if (tex) {
            const u32 uv = w[k++];
            v[i].u = (s32)(uv & 0xff); v[i].v = (s32)((uv >> 8) & 0xff);
            if (i == 0) clut = uv >> 16;
            else if (i == 1) gpu_sw_texpage(uv >> 16);
        }
    }
    /* raw textures: the colour plays no part (modulation off) */
    Vtx t[3] = { v[0], v[1], v[2] };
    triangle(t, tex, gouraud, semi, raw, clut);
    if (quad) { Vtx q[3] = { v[1], v[2], v[3] }; triangle(q, tex, gouraud, semi, raw, clut); }
}

/* ---------------------------------------------------------------- rectangles */
void gpu_sw_rect(const u32 *w) {
    const u32 cmd = w[0];
    const int size = (cmd >> 27) & 3, tex = (cmd >> 26) & 1, semi = (cmd >> 25) & 1, raw = (cmd >> 24) & 1;
    const GpuEnv *e = &gpu_env;
    int k = 1;
    const u32 xy = w[k++];
    const int x0 = gpu_sx11((xy & 0xffff) + (u32)e->off_x), y0 = gpu_sx11((xy >> 16) + (u32)e->off_y);
    u32 u0 = 0, v0 = 0, clut = 0;
    if (tex) { const u32 uv = w[k++]; u0 = uv & 0xff; v0 = (uv >> 8) & 0xff; clut = uv >> 16; }
    int ww, hh;
    if (size == 0) { ww = (int)(w[k] & 0x3ff); hh = (int)((w[k] >> 16) & 0x1ff); }
    else ww = hh = size == 1 ? 1 : size == 2 ? 8 : 16;
    const int r = (int)(cmd & 0xff), g = (int)((cmd >> 8) & 0xff), b = (int)((cmd >> 16) & 0xff);
    const u16 flat = shade(0, 0, r, g, b, 0);
    for (int dy = 0; dy < hh; dy++) {
        const int y = y0 + dy;
        if (y < e->clip_y0 || y > e->clip_y1) continue;
        const u32 v = e->flip_y ? v0 - (u32)dy : v0 + (u32)dy;
        for (int dx = 0; dx < ww; dx++) {
            const int x = x0 + dx;
            if (x < e->clip_x0 || x > e->clip_x1) continue;
            if (tex) {
                const u32 u = e->flip_x ? u0 + 1 - (u32)dx : u0 + (u32)dx;   /* x flipped: from u0 + 1, y from v0 [ps1-tests texture-flip] */
                const u16 tc = texel(u, v, clut);
                if (!tc) continue;
                plot(x, y, raw ? tc : modulate(x, y, tc, r, g, b, 0), semi && (tc & 0x8000));
            } else {
                plot(x, y, flat, semi);
            }
        }
    }
}

/* ---------------------------------------------------------------- lines */
static inline s64 line_div(s32 delta, s32 k) {
    s64 d = (s64)((u64)(s64)delta << 32);
    if (d < 0) d -= k - 1;
    if (d > 0) d += k - 1;
    return d / k;
}

void gpu_sw_line(int x0, int y0, u32 c0, int x1, int y1, u32 c1, int gouraud, int semi) {
    const GpuEnv *e = &gpu_env;
    int adx = abs(x1 - x0), ady = abs(y1 - y0);
    if (adx >= 1024 || ady >= 512) return;
    const int k = adx > ady ? adx : ady;
    if (x0 >= x1 && k) { int t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; u32 c = c0; c0 = c1; c1 = c; }
    if (!gouraud) c1 = c0;
    const int r0 = (int)(c0 & 0xff), g0 = (int)((c0 >> 8) & 0xff), b0 = (int)((c0 >> 16) & 0xff);
    const int r1 = (int)(c1 & 0xff), g1 = (int)((c1 >> 8) & 0xff), b1 = (int)((c1 >> 16) & 0xff);
    s64 sx = 0, sy = 0;
    s32 sr = 0, sg = 0, sb = 0;
    if (k) {
        sx = line_div(x1 - x0, k); sy = line_div(y1 - y0, k);
        sr = ((r1 - r0) << 12) / k; sg = ((g1 - g0) << 12) / k; sb = ((b1 - b0) << 12) / k;
    }
    s64 cx = (s64)((u64)(s64)x0 << 32) | (1ll << 31), cy = (s64)((u64)(s64)y0 << 32) | (1ll << 31);
    cx -= 1024;
    if (sy < 0) cy -= 1024;
    s32 cr = (r0 << 12) | (1 << 11), cg = (g0 << 12) | (1 << 11), cb = (b0 << 12) | (1 << 11);
    const int d = e->dither;                 /* flat lines too [ps1-tests gpu/lines] */
    for (int i = 0; i <= k; i++) {
        const int x = gpu_sx11((u32)(cx >> 32)), y = gpu_sx11((u32)(cy >> 32));
        if (x >= e->clip_x0 && x <= e->clip_x1 && y >= e->clip_y0 && y <= e->clip_y1)
            plot(x, y, shade(x, y, cr >> 12, cg >> 12, cb >> 12, d), semi);
        cx += sx; cy += sy;
        cr += sr; cg += sg; cb += sb;
    }
}
