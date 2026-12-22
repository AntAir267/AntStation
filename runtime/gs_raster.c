/* GS software rasterizer: the reference the Vulkan renderer is checked against. Points, lines,
   triangles (strips and fans arrive here as single triangles) and sprites; Gouraud/flat colour,
   STQ (perspective) and UV texturing, nearest/bilinear filtering with the TEX1 level of detail and
   mipmapping, CLAMP modes, TFX/TCC, TEXA, CLUT, fog, alpha test, destination alpha test, depth
   test, alpha blending with PABE/FBA/COLCLAMP, FBMSK, SCISSOR, SCANMSK and DTHE dithering.

   Adapted from ps2-native-recomp (runtime/src/gs/raster.cpp, its exact software rasterizer, and
   mip_levels from gs.cpp), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; triangle edge functions in exact 64-bit integers on the 12.4
   vertex positions (the original used float, which loses bits once products pass 2^24), each row
   narrowed to the span the edges allow before the per-pixel test; attributes in double; frame
   formats PSMZ* drawn as colour like their CT twins; 16-bit frames dithered when DTHE is on; the
   pixel-history probe left out. Pixels are sampled at integer positions (pixel x covers
   ceil(left) <= x < ceil(right)), with a top-left rule on ties, as in the original. */
#include <math.h>
#include <xmmintrin.h>
#include <string.h>
#include "kernel.h"
#include "gs.h"
#include "gs_vk.h"

typedef struct Setup {
    int iip, tme, fge, abe, fst;
    u32 fbp, fbw, fpsm, fbmsk;
    u32 zbp, zpsm;
    int zmsk, ate, date, datm, zte, atst, afail, ztst;
    u32 aref;
    int a, b, c, d;
    u32 fix;
    int pabe, colclamp, fba, dthe;
    u64 dimx;
    int scax0, scax1, scay0, scay1, ofx, ofy;
    u32 tbp, tbw, tpsm, tw, th, cpsm, csa;
    int tcc, tfx, wms, wmt;
    /* mipmapping (TEX1, MIPTBP1/2): mip is 0 when neither the level nor the filter can change per pixel */
    int mip, lcm, mxl, mmag, mmin, lodl;
    double lodk;
    u32 lbp[7], lbw[7];
    u32 minu, maxu, minv, maxv;
    u32 ta0, ta1;
    int aem;
    u32 fogcol;
    int scanmsk;
} Setup;

typedef struct Attr { double r, g, b, a, s, t, q, f, z; } Attr;

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline int is16(u32 psm) { return (psm & 0xf) == 2 || (psm & 0xf) == 0xa; }   /* CT16, CT16S, Z16, Z16S */
static inline int is24(u32 psm) { return (psm & 0xf) == 1; }                          /* CT24, Z24 */

static u32 expand16(u32 c, const Setup *s) {
    u32 r = (c & 0x1fu) << 3, g = ((c >> 5) & 0x1fu) << 3, b = ((c >> 10) & 0x1fu) << 3, a;
    if (c & 0x8000u) a = s->ta1;
    else a = (s->aem && !(c & 0x7fffu)) ? 0u : s->ta0;
    return r | (g << 8) | (b << 16) | (a << 24);
}

static int wrap_coord(int v, int size, int mode, u32 min, u32 max) {
    switch (mode) {
    case 0: return v & (size - 1);                                              /* REPEAT */
    case 1: return v < 0 ? 0 : v > size - 1 ? size - 1 : v;                     /* CLAMP */
    case 2: return v < (int)min ? (int)min : v > (int)max ? (int)max : v;       /* REGION_CLAMP */
    default: return (int)(((u32)v & min) | max);                                /* REGION_REPEAT: UMSK, UFIX */
    }
}

/* One texel as RGBA8 (TEXA applied to 24- and 16-bit colours, the CLUT to indexed ones). */
static u32 fetch(const Setup *s, int x, int y) {
    x = wrap_coord(x, 1 << s->tw, s->wms, s->minu, s->maxu);
    y = wrap_coord(y, 1 << s->th, s->wmt, s->minv, s->maxv);
    u32 raw = gs_read_pixel(s->tpsm, s->tbp, s->tbw, (u32)x, (u32)y);
    int c32 = s->cpsm == PSMCT32 || s->cpsm == PSMCT24;
    switch (s->tpsm) {
    case PSMCT32: case PSMZ32: return raw;
    case PSMCT24: case PSMZ24: return (raw & 0xffffffu) | (((s->aem && !(raw & 0xffffffu)) ? 0u : s->ta0) << 24);
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(raw, s);
    case PSMT8: case PSMT8H: {
        u32 e = gs_clut_color(s->cpsm, raw & 255u);
        return c32 ? e : expand16(e, s);
    }
    case PSMT4: case PSMT4HL: case PSMT4HH: {
        u32 base = c32 ? (s->csa & 15u) * 16u : s->csa * 16u;
        u32 e = gs_clut_color(s->cpsm, base + (raw & 15u));
        return c32 ? e : expand16(e, s);
    }
    default: return raw;
    }
}

static u32 sample_with(const Setup *s, double u, double v, int bilinear) {
    if (!bilinear) return fetch(s, (int)floor(u), (int)floor(v));
    u -= 0.5; v -= 0.5;
    int x0 = (int)floor(u), y0 = (int)floor(v);
    double fx = u - x0, fy = v - y0;
    u32 c00 = fetch(s, x0, y0), c10 = fetch(s, x0 + 1, y0), c01 = fetch(s, x0, y0 + 1), c11 = fetch(s, x0 + 1, y0 + 1);
    u32 out = 0;
    for (int ch = 0; ch < 32; ch += 8) {
        double a = (c00 >> ch) & 0xffu, b = (c10 >> ch) & 0xffu, c = (c01 >> ch) & 0xffu, d = (c11 >> ch) & 0xffu;
        double top = a + (b - a) * fx, bottom = c + (d - c) * fx, r = top + (bottom - top) * fy + 0.5;
        out |= (u32)(r < 0 ? 0 : r > 255 ? 255 : r) << ch;
    }
    return out;
}

/* Mip level n as the texture sees it: base and width from MIPTBP1/2 (or worked out with MTBA), size
   and the region of clamp modes 2 and 3 shifted by n. */
static Setup level_setup(const Setup *s, int n) {
    Setup l = *s;
    l.tbp = s->lbp[n];
    l.tbw = s->lbw[n];
    l.tw = s->tw > (u32)n ? s->tw - (u32)n : 0u;
    l.th = s->th > (u32)n ? s->th - (u32)n : 0u;
    l.minu = s->minu >> n; l.maxu = s->maxu >> n;
    l.minv = s->minv >> n; l.maxv = s->maxv >> n;
    return l;
}

/* LOD = K with LCM = 1, else (log2(1/|Q|) << L) + K. LOD <= 0 magnifies (MMAG, level 0), LOD > 0
   reduces (MMIN): 0/1 nearest/linear on level 0, 2/4 the nearest level (nearest/linear inside it),
   3/5 a blend of the two levels around LOD, never past MXL (GS manual, TEX1). */
typedef struct Pick { int level; double frac; int linear; } Pick;
static Pick pick_level(const Setup *s, double q) {
    double lod = s->lcm ? s->lodk : log2(1.0 / fabs(q)) * (double)(1 << s->lodl) + s->lodk;
    Pick p = { 0, 0.0, 0 };
    if (!(lod > 0.0)) { p.linear = s->mmag != 0; return p; }
    if (s->mmin < 2) { p.linear = (s->mmin & 1) != 0; return p; }
    p.linear = s->mmin >= 4;
    if (s->mxl == 0) return p;
    if (!(s->mmin & 1)) { double l = floor(lod + 0.5); p.level = (int)(l < s->mxl ? l : s->mxl); return p; }
    double whole = floor(lod);
    if (whole >= s->mxl) { p.level = s->mxl; return p; }
    p.level = (int)whole; p.frac = lod - whole;
    return p;
}

static u32 blend_levels(u32 a, u32 b, double f) {
    u32 out = 0;
    for (int ch = 0; ch < 32; ch += 8) {
        double x = (a >> ch) & 0xffu, y = (b >> ch) & 0xffu, r = x + (y - x) * f + 0.5;
        out |= (u32)(r < 0 ? 0 : r > 255 ? 255 : r) << ch;
    }
    return out;
}

/* u, v: texel coordinates of level 0; nu, nv: S/Q and T/Q, which each level scales by its own size */
static u32 sample_level(const Setup *s, int n, double u, double v, double nu, double nv, int linear) {
    if (n == 0) return sample_with(s, u, v, linear);
    Setup l = level_setup(s, n);
    if (s->fst) return sample_with(&l, u / (double)(1 << n), v / (double)(1 << n), linear);
    return sample_with(&l, nu * (double)(1 << l.tw), nv * (double)(1 << l.th), linear);
}

static u32 sample_mip(const Setup *s, double u, double v, double nu, double nv, double q) {
    Pick p = pick_level(s, q);
    u32 c = sample_level(s, p.level, u, v, nu, nv, p.linear);
    return p.frac > 0.0 ? blend_levels(c, sample_level(s, p.level + 1, u, v, nu, nv, p.linear), p.frac) : c;
}

/* The frame pixel as RGBA8 (24-bit: alpha 0x80; 16-bit: the alpha bit as 0x80) */
static u32 read_frame(const Setup *s, int x, int y) {
    u32 raw = gs_read_pixel(s->fpsm, s->fbp, s->fbw, (u32)x, (u32)y);
    if (is24(s->fpsm)) return (raw & 0xffffffu) | 0x80000000u;
    if (is16(s->fpsm))
        return ((raw & 0x1fu) << 3) | (((raw >> 5) & 0x1fu) << 11) | (((raw >> 10) & 0x1fu) << 19) | ((raw & 0x8000u) ? 0x80000000u : 0u);
    return raw;
}

static u32 pack16(u32 v) { return ((v >> 3) & 0x1fu) | (((v >> 11) & 0x1fu) << 5) | (((v >> 19) & 0x1fu) << 10) | ((v & 0x80000000u) ? 0x8000u : 0u); }

/* Writes c except the bits set in mask (FBMSK and the alpha of AFAIL RGB_ONLY) */
static void write_frame(const Setup *s, int x, int y, u32 c, u32 mask) {
    if (is16(s->fpsm)) {
        u32 old = gs_read_pixel(s->fpsm, s->fbp, s->fbw, (u32)x, (u32)y), m16 = pack16(mask);
        gs_write_pixel(s->fpsm, s->fbp, s->fbw, (u32)x, (u32)y, (pack16(c) & ~m16) | (old & m16));
        return;
    }
    if (is24(s->fpsm)) mask |= 0xff000000u;          /* the top byte belongs to whatever else shares the word */
    u32 psm32 = is24(s->fpsm) ? (s->fpsm & 0x30u) : s->fpsm;
    if (mask) {
        u32 old = gs_read_pixel(psm32, s->fbp, s->fbw, (u32)x, (u32)y);
        c = (c & ~mask) | (old & mask);
    }
    gs_write_pixel(psm32, s->fbp, s->fbw, (u32)x, (u32)y, c);
}

static u32 z_max(u32 psm) {
    switch (psm) {
    case PSMZ24: return 0xffffffu;
    case PSMZ16: case PSMZ16S: return 0xffffu;
    default: return 0xffffffffu;
    }
}

u64 g_gs_pixels;                        /* PS2_PERF (kernel.c, F&F side): pixels visited (before the scissor test) */
static void shade(const Setup *s, int x, int y, const Attr *at) {
    g_gs_pixels++;
    if (x < s->scax0 || x > s->scax1 || y < s->scay0 || y > s->scay1) return;
    if (s->scanmsk == 2 && !(y & 1)) return;
    if (s->scanmsk == 3 && (y & 1)) return;
    u32 zmax = z_max(s->zpsm);
    double zf = at->z < 0 ? 0 : at->z > (double)zmax ? (double)zmax : at->z;
    u32 z = (u32)zf;

    int r = (int)at->r, g = (int)at->g, b = (int)at->b, a = (int)at->a;
    if (s->tme) {
        double u, v, nu = 0, nv = 0, q = 1;
        if (s->fst) { u = at->s / 16.0; v = at->t / 16.0; }
        else {
            q = at->q != 0.0 ? at->q : 1.0;
            nu = at->s / q; nv = at->t / q;
            u = nu * (double)(1 << s->tw); v = nv * (double)(1 << s->th);
        }
        u32 t = s->mip ? sample_mip(s, u, v, nu, nv, q) : sample_with(s, u, v, s->mmag);
        int tr = (int)(t & 0xffu), tg = (int)((t >> 8) & 0xffu), tb = (int)((t >> 16) & 0xffu), ta = (int)(t >> 24);
        switch (s->tfx) {
        case 0:                                         /* MODULATE */
            r = clamp255((tr * r) >> 7); g = clamp255((tg * g) >> 7); b = clamp255((tb * b) >> 7);
            a = s->tcc ? clamp255((ta * a) >> 7) : a;
            break;
        case 1:                                         /* DECAL */
            r = tr; g = tg; b = tb;
            a = s->tcc ? ta : a;
            break;
        case 2:                                         /* HIGHLIGHT */
            r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a); b = clamp255(((tb * b) >> 7) + a);
            a = s->tcc ? clamp255(ta + a) : a;
            break;
        default:                                        /* HIGHLIGHT2 */
            r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a); b = clamp255(((tb * b) >> 7) + a);
            a = s->tcc ? ta : a;
            break;
        }
    }
    if (s->fge) {
        int f = (int)at->f;
        int fr = (int)(s->fogcol & 0xffu), fg = (int)((s->fogcol >> 8) & 0xffu), fb = (int)((s->fogcol >> 16) & 0xffu);
        r = (f * r + (255 - f) * fr) >> 8;
        g = (f * g + (255 - f) * fg) >> 8;
        b = (f * b + (255 - f) * fb) >> 8;
    }

    int write_fb = 1, write_z = !s->zmsk, write_alpha = 1;
    if (s->ate) {
        u32 av = (u32)a;
        int pass;
        switch (s->atst) {
        case 0: pass = 0; break;                        /* NEVER */
        case 1: pass = 1; break;                        /* ALWAYS */
        case 2: pass = av < s->aref; break;
        case 3: pass = av <= s->aref; break;
        case 4: pass = av == s->aref; break;
        case 5: pass = av >= s->aref; break;
        case 6: pass = av > s->aref; break;
        default: pass = av != s->aref; break;
        }
        if (!pass) {
            switch (s->afail) {
            case 0: return;                             /* KEEP */
            case 1: write_z = 0; break;                 /* FB_ONLY */
            case 2: write_fb = 0; break;                /* ZB_ONLY */
            default: write_z = 0; write_alpha = 0; break;   /* RGB_ONLY */
            }
        }
    }

    u32 dst = 0;
    int have_dst = 0;
    if (s->date) {
        dst = read_frame(s, x, y);
        have_dst = 1;
        if (((dst & 0x80000000u) != 0) != s->datm) return;
    }
    if (s->zte) {
        u32 old = gs_read_pixel(s->zpsm, s->zbp, s->fbw, (u32)x, (u32)y) & zmax;
        int pass;
        switch (s->ztst) {
        case 0: pass = 0; break;
        case 1: pass = 1; break;
        case 2: pass = z >= old; break;
        default: pass = z > old; break;
        }
        if (!pass) return;
    }

    if (write_fb) {
        if (s->abe && (!s->pabe || (a & 0x80))) {
            if (!have_dst) dst = read_frame(s, x, y);
            int cd[3] = { (int)(dst & 0xffu), (int)((dst >> 8) & 0xffu), (int)((dst >> 16) & 0xffu) };
            int cs[3] = { r, g, b };
            int ad = (int)(dst >> 24);
            int cc = s->c == 0 ? a : s->c == 1 ? ad : (int)s->fix;
            int out[3];
            for (int i = 0; i < 3; i++) {
                int av = s->a == 0 ? cs[i] : s->a == 1 ? cd[i] : 0;
                int bv = s->b == 0 ? cs[i] : s->b == 1 ? cd[i] : 0;
                int dv = s->d == 0 ? cs[i] : s->d == 1 ? cd[i] : 0;
                out[i] = (((av - bv) * cc) >> 7) + dv;
            }
            r = out[0]; g = out[1]; b = out[2];
        }
        if (s->dthe && is16(s->fpsm)) {
            /* DIMX: a 4x4 matrix of signed 3-bit values, row y&3 at bits 16*(y&3), column x&3 at 4*(x&3)
               [guess: added after blending, before COLCLAMP, as the manual's pipeline order suggests] */
            int dm = (int)((s->dimx >> (16 * (y & 3) + 4 * (x & 3))) & 7u);
            if (dm & 4) dm -= 8;
            r += dm; g += dm; b += dm;
        }
        if (s->colclamp) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 0xff; g &= 0xff; b &= 0xff; }
        u32 out_a = (u32)(a & 0xff);
        if (s->fba) out_a |= 0x80u;
        u32 mask = s->fbmsk;
        if (!write_alpha) mask |= 0xff000000u;
        write_frame(s, x, y, (u32)r | ((u32)g << 8) | ((u32)b << 16) | (out_a << 24), mask);
    }
    if (write_z && s->zte) gs_write_pixel(s->zpsm, s->zbp, s->fbw, (u32)x, (u32)y, z);
}

/* Base pointer and buffer width of mip levels 0-6 (TEX0, TEX1 MTBA, MIPTBP1/2). MIPTBP1 holds
   levels 1-3, MIPTBP2 levels 4-6, 20 bits a level (14-bit base, 6-bit width). With MTBA the GS
   places levels 1-3 itself: each right after the one before with half the width [guess, as in the
   original: the manual's restrictions on that mode are not checked]. */
static void mip_levels(const GsContext *c, u32 bp[7], u32 bw[7]) {
    bp[0] = (u32)c->tex0 & 0x3fffu;
    bw[0] = (u32)(c->tex0 >> 14) & 0x3fu;
    for (int n = 1; n <= 6; n++) {
        u64 r = n <= 3 ? c->miptbp1 : c->miptbp2;
        int shift = ((n - 1) % 3) * 20;
        bp[n] = (u32)(r >> shift) & 0x3fffu;
        bw[n] = (u32)(r >> (shift + 14)) & 0x3fu;
    }
    if (!((c->tex1 >> 9) & 1u)) return;
    u32 psm = (u32)(c->tex0 >> 20) & 0x3fu;
    u32 tw = (u32)(c->tex0 >> 26) & 0xfu, th = (u32)(c->tex0 >> 30) & 0xfu;
    if (tw > 10) tw = 10;
    if (th > 10) th = 10;
    for (u32 n = 1; n <= 3; n++) {
        u32 w = 1u << (tw > n - 1 ? tw - (n - 1) : 0u), h = 1u << (th > n - 1 ? th - (n - 1) : 0u);
        u32 bytes = w * h * gs_bits_per_pixel(psm) / 8u, blocks = (bytes + 255u) / 256u;
        bp[n] = (bp[n - 1] + (blocks ? blocks : 1u)) & 0x3fffu;
        bw[n] = bw[n - 1] / 2u ? bw[n - 1] / 2u : 1u;
    }
}

static void make_setup(Setup *s) {
    const GsState *st = &g_gs;
    memset(s, 0, sizeof *s);
    u64 attr = st->prim;
    if (!(st->prmodecont & 1u)) attr = (st->prim & 7u) | (st->prmode & ~7ull);
    s->iip = (attr & 0x8u) != 0;
    s->tme = (attr & 0x10u) != 0;
    s->fge = (attr & 0x20u) != 0;
    s->abe = (attr & 0x40u) != 0;
    s->fst = (attr & 0x100u) != 0;
    const GsContext *c = &st->ctx[(attr >> 9) & 1u];
    s->fbp = ((u32)c->frame & 0x1ffu) * 32u;
    s->fbw = (u32)(c->frame >> 16) & 0x3fu;
    s->fpsm = (u32)(c->frame >> 24) & 0x3fu;
    s->fbmsk = (u32)(c->frame >> 32);
    s->zbp = ((u32)c->zbuf & 0x1ffu) * 32u;
    s->zpsm = 0x30u | ((u32)(c->zbuf >> 24) & 0xfu);
    s->zmsk = (c->zbuf >> 32) & 1u;
    s->ate = c->test & 1u;
    s->atst = (int)(c->test >> 1) & 7;
    s->aref = (u32)(c->test >> 4) & 0xffu;
    s->afail = (int)(c->test >> 12) & 3;
    s->date = (c->test >> 14) & 1u;
    s->datm = (c->test >> 15) & 1u;
    s->zte = (c->test >> 16) & 1u;
    s->ztst = (int)(c->test >> 17) & 3;
    s->a = (int)c->alpha & 3;
    s->b = (int)(c->alpha >> 2) & 3;
    s->c = (int)(c->alpha >> 4) & 3;
    s->d = (int)(c->alpha >> 6) & 3;
    s->fix = (u32)(c->alpha >> 32) & 0xffu;
    s->pabe = st->pabe & 1u;
    s->colclamp = st->colclamp & 1u;
    s->dthe = st->dthe & 1u;
    s->dimx = st->dimx;
    s->fba = c->fba & 1u;
    s->scax0 = (int)(c->scissor & 0x7ffu);
    s->scax1 = (int)((c->scissor >> 16) & 0x7ffu);
    s->scay0 = (int)((c->scissor >> 32) & 0x7ffu);
    s->scay1 = (int)((c->scissor >> 48) & 0x7ffu);
    s->ofx = (int)(c->xyoffset & 0xffffu);
    s->ofy = (int)((c->xyoffset >> 32) & 0xffffu);
    s->tbp = (u32)c->tex0 & 0x3fffu;
    s->tbw = (u32)(c->tex0 >> 14) & 0x3fu;
    s->tpsm = (u32)(c->tex0 >> 20) & 0x3fu;
    s->tw = (u32)(c->tex0 >> 26) & 0xfu;
    s->th = (u32)(c->tex0 >> 30) & 0xfu;
    if (s->tw > 10) s->tw = 10;
    if (s->th > 10) s->th = 10;
    s->tcc = (c->tex0 >> 34) & 1u;
    s->tfx = (int)(c->tex0 >> 35) & 3;
    s->cpsm = (u32)(c->tex0 >> 51) & 0xfu;
    s->csa = (u32)(c->tex0 >> 56) & 0x1fu;
    s->lcm = (int)(c->tex1 & 1u);
    s->mxl = (int)(c->tex1 >> 2) & 7;
    if (s->mxl > 6) s->mxl = 6;
    s->mmag = (int)(c->tex1 >> 5) & 1;
    s->mmin = (int)(c->tex1 >> 6) & 7;
    s->lodl = (int)(c->tex1 >> 19) & 3;
    s->lodk = (double)((s32)((u32)(c->tex1 >> 32) << 20) >> 20) / 16.0;   /* K: signed 7.4 */
    int min_linear = s->mmin == 1 || s->mmin >= 4;
    s->mip = s->mmag != min_linear || (s->mxl > 0 && s->mmin >= 2);
    mip_levels(c, s->lbp, s->lbw);
    s->wms = (int)c->clamp & 3;
    s->wmt = (int)(c->clamp >> 2) & 3;
    s->minu = (u32)(c->clamp >> 4) & 0x3ffu;
    s->maxu = (u32)(c->clamp >> 14) & 0x3ffu;
    s->minv = (u32)(c->clamp >> 24) & 0x3ffu;
    s->maxv = (u32)(c->clamp >> 34) & 0x3ffu;
    s->ta0 = (u32)st->texa & 0xffu;
    s->aem = (st->texa >> 15) & 1u;
    s->ta1 = (u32)(st->texa >> 32) & 0xffu;
    s->fogcol = (u32)st->fogcol & 0xffffffu;
    s->scanmsk = (int)st->scanmsk & 3;
}

static void attr_of(const Setup *s, const GsVertex *v, Attr *a) {
    a->r = v->r; a->g = v->g; a->b = v->b; a->a = v->a;
    if (s->fst) { a->s = v->u; a->t = v->v; a->q = 1.0; }
    else { a->s = v->s; a->t = v->t; a->q = v->q; }
    a->f = v->f;
    a->z = (double)v->z;
}

static inline s64 floor_div(s64 a, s64 b) { s64 q = a / b; return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q; }   /* b != 0 */
static inline s64 ceil_div(s64 a, s64 b) { return -floor_div(-a, b); }

/* Edge test with the tie rule: a pixel exactly on an edge belongs to it when the edge's inward
   normal points right, or straight down. */
static inline int edge_in(s64 e, s64 gx, s64 gy) { return e > 0 || (e == 0 && (gx > 0 || (gx == 0 && gy > 0))); }

static void triangle(const Setup *s, const GsVertex *v) {
    s64 X[3], Y[3];
    for (int i = 0; i < 3; i++) { X[i] = (s64)v[i].x - s->ofx; Y[i] = (s64)v[i].y - s->ofy; }
    s64 area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (!area) return;
    Attr a[3];
    for (int i = 0; i < 3; i++) attr_of(s, &v[i], &a[i]);
    if (!s->iip)                                        /* flat: the last vertex's colour */
        for (int i = 0; i < 2; i++) { a[i].r = a[2].r; a[i].g = a[2].g; a[i].b = a[2].b; a[i].a = a[2].a; }
    s64 lx = X[0], hx = X[0], ly = Y[0], hy = Y[0];
    for (int i = 1; i < 3; i++) {
        if (X[i] < lx) lx = X[i];
        if (X[i] > hx) hx = X[i];
        if (Y[i] < ly) ly = Y[i];
        if (Y[i] > hy) hy = Y[i];
    }
    s64 minx = imax(s->scax0, (int)ceil_div(lx, 16)), maxx = imin(s->scax1, (int)ceil_div(hx, 16) - 1);
    s64 miny = imax(s->scay0, (int)ceil_div(ly, 16)), maxy = imin(s->scay1, (int)ceil_div(hy, 16) - 1);
    if (minx > maxx || miny > maxy) return;
    s64 sg = area > 0 ? 1 : -1, A = area * sg;
    /* edge k runs from vertex b to vertex c (k = 0: 1->2, 1: 2->0, 2: 0->1); its value at P is
       (Xb - Px)(Yc - Py) - (Xc - Px)(Yb - Py), times sg so the inside is positive */
    static const int eb[3] = { 1, 2, 0 }, ec[3] = { 2, 0, 1 };
    s64 gx[3], gy[3];
    for (int k = 0; k < 3; k++) { gx[k] = (Y[eb[k]] - Y[ec[k]]) * sg; gy[k] = (X[ec[k]] - X[eb[k]]) * sg; }
    double inv = 1.0 / (double)A;
    for (s64 y = miny; y <= maxy; y++) {
        s64 py = y * 16, px = minx * 16, e0[3];
        s64 lo = minx, hi = maxx;
        for (int k = 0; k < 3; k++) {
            int b = eb[k], c = ec[k];
            e0[k] = ((X[b] - px) * (Y[c] - py) - (X[c] - px) * (Y[b] - py)) * sg;
            s64 step = gx[k] * 16;
            if (step > 0) { s64 l = minx + ceil_div(-e0[k], step); if (l > lo) lo = l; }
            else if (step < 0) { s64 h = minx + floor_div(e0[k], -step); if (h < hi) hi = h; }
            else if (e0[k] < 0) hi = lo - 1;
        }
        for (s64 x = lo; x <= hi; x++) {
            s64 e[3];
            for (int k = 0; k < 3; k++) e[k] = e0[k] + gx[k] * 16 * (x - minx);
            if (!edge_in(e[0], gx[0], gy[0]) || !edge_in(e[1], gx[1], gy[1]) || !edge_in(e[2], gx[2], gy[2])) continue;
            double w1 = (double)e[1] * inv, w2 = (double)e[2] * inv, w0 = (double)e[0] * inv;
            Attr p;
            /* colour, fog and depth as the first vertex plus weighted differences, so a value equal at
               all three vertices comes out exactly (the original's note: God of War II's shadow counts) */
            p.r = a[0].r + (a[1].r - a[0].r) * w1 + (a[2].r - a[0].r) * w2;
            p.g = a[0].g + (a[1].g - a[0].g) * w1 + (a[2].g - a[0].g) * w2;
            p.b = a[0].b + (a[1].b - a[0].b) * w1 + (a[2].b - a[0].b) * w2;
            p.a = a[0].a + (a[1].a - a[0].a) * w1 + (a[2].a - a[0].a) * w2;
            p.f = a[0].f + (a[1].f - a[0].f) * w1 + (a[2].f - a[0].f) * w2;
            p.z = a[0].z + (a[1].z - a[0].z) * w1 + (a[2].z - a[0].z) * w2;
            p.s = a[0].s * w0 + a[1].s * w1 + a[2].s * w2;
            p.t = a[0].t * w0 + a[1].t * w1 + a[2].t * w2;
            p.q = a[0].q * w0 + a[1].q * w1 + a[2].q * w2;
            shade(s, (int)x, (int)y, &p);
        }
    }
}

/* Sprite: colour, depth, fog (and Q) of the second vertex; S/T or U/V interpolated across. */
static void sprite(const Setup *s, const GsVertex *v) {
    s64 X0 = (s64)v[0].x - s->ofx, Y0 = (s64)v[0].y - s->ofy, X1 = (s64)v[1].x - s->ofx, Y1 = (s64)v[1].y - s->ofy;
    Attr a, b;
    attr_of(s, &v[0], &a);
    attr_of(s, &v[1], &b);
    s64 left = X0 < X1 ? X0 : X1, right = X0 < X1 ? X1 : X0, top = Y0 < Y1 ? Y0 : Y1, bottom = Y0 < Y1 ? Y1 : Y0;
    int minx = imax(s->scax0, (int)ceil_div(left, 16)), maxx = imin(s->scax1, (int)ceil_div(right, 16) - 1);
    int miny = imax(s->scay0, (int)ceil_div(top, 16)), maxy = imin(s->scay1, (int)ceil_div(bottom, 16) - 1);
    if (minx > maxx || miny > maxy) return;
    double dx = (double)(X1 - X0), dy = (double)(Y1 - Y0);
    Attr at = b;
    if (s->fst) at.q = 1.0;
    for (int y = miny; y <= maxy; y++) {
        double ty = dy != 0 ? ((double)y * 16 - (double)Y0) / dy : 0;
        at.t = a.t + (b.t - a.t) * ty;
        for (int x = minx; x <= maxx; x++) {
            double tx = dx != 0 ? ((double)x * 16 - (double)X0) / dx : 0;
            at.s = a.s + (b.s - a.s) * tx;
            shade(s, x, y, &at);
        }
    }
}

/* Line: one pixel per step along the longer axis, the end pixel left out [guess: the GS's exact
   line rule (diamond exit) is not modelled]. Flat lines take the second vertex's colour. */
static void line(const Setup *s, const GsVertex *v) {
    double x0 = ((double)v[0].x - s->ofx) / 16.0, y0 = ((double)v[0].y - s->ofy) / 16.0;
    double x1 = ((double)v[1].x - s->ofx) / 16.0, y1 = ((double)v[1].y - s->ofy) / 16.0;
    if (v[0].x == v[1].x && v[0].y == v[1].y) return;   /* its first pixel is its last, which is left out (ps2-native-recomp b043ad5, NOTICE) */
    Attr a, b;
    attr_of(s, &v[0], &a);
    attr_of(s, &v[1], &b);
    if (!s->iip) { a.r = b.r; a.g = b.g; a.b = b.b; a.a = b.a; }
    int steps = (int)fmax(fabs(x1 - x0), fabs(y1 - y0));
    for (int i = 0; i < (steps > 1 ? steps : 1); i++) {
        double t = steps ? (double)i / steps : 0;
        Attr p;
        p.r = a.r + (b.r - a.r) * t; p.g = a.g + (b.g - a.g) * t; p.b = a.b + (b.b - a.b) * t; p.a = a.a + (b.a - a.a) * t;
        p.s = a.s + (b.s - a.s) * t; p.t = a.t + (b.t - a.t) * t; p.q = a.q + (b.q - a.q) * t;
        p.f = a.f + (b.f - a.f) * t; p.z = a.z + (b.z - a.z) * t;
        shade(s, (int)lround(x0 + (x1 - x0) * t), (int)lround(y0 + (y1 - y0) * t), &p);
    }
}

/* PS2_VCLOCK (kernel.c) sets this to charge virtual time for each primitive's pixels; NULL
   otherwise, so the normal path does nothing extra */
void (*g_gs_fill_hook)(u64 pixels);

/* ---- the Vulkan GS (gs_vk.c): this draw's Setup and primitive as the shader reads them ---- */
static void pack_setup(const Setup *s, u32 o[64]) {
    memset(o, 0, 256);
    u32 f[] = { (u32)s->iip, (u32)s->tme, (u32)s->fge, (u32)s->abe, (u32)s->fst, s->fbp, s->fbw, s->fpsm, s->fbmsk,
        s->zbp, s->zpsm, (u32)s->zmsk, (u32)s->ate, (u32)s->date, (u32)s->datm, (u32)s->zte, (u32)s->atst, (u32)s->afail,
        (u32)s->ztst, s->aref, (u32)s->a, (u32)s->b, (u32)s->c, (u32)s->d, s->fix, (u32)s->pabe, (u32)s->colclamp,
        (u32)s->fba, (u32)s->dthe, (u32)s->dimx, (u32)(s->dimx >> 32), (u32)s->scax0, (u32)s->scax1, (u32)s->scay0,
        (u32)s->scay1, (u32)s->ofx, (u32)s->ofy, s->tbp, s->tbw, s->tpsm, s->tw, s->th, s->cpsm, s->csa, (u32)s->tcc,
        (u32)s->tfx, (u32)s->wms, (u32)s->wmt, (u32)s->mip, s->minu, s->maxu, s->minv, s->maxv, s->ta0, s->ta1,
        (u32)s->aem, s->fogcol, (u32)s->scanmsk, (u32)s->mmag };
    memcpy(o, f, sizeof f);
}
static void pack_vertex(const GsVertex *v, u32 *o) {
    o[0] = v->x; o[1] = v->y; o[2] = v->z; o[3] = v->u; o[4] = v->v;
    o[5] = v->r; o[6] = v->g; o[7] = v->b; o[8] = v->a; o[9] = v->f;
    memcpy(&o[10], &v->q, 4); memcpy(&o[11], &v->s, 4); memcpy(&o[12], &v->t, 4);
}
/* bytes of the frame/Z rows 0..maxy, or a texture's 1<<th rows, whole pages */
static void span_of(u32 bp, u32 bw, u32 psm, u32 rows, u32 *lo, u32 *hi) {
    u32 bits = gs_bits_per_pixel(psm);
    u32 pw = bits <= 8 ? 128 : 64, ph = bits == 4 ? 128 : bits == 8 || bits == 16 ? 64 : 32;
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    *lo = bp * 256; *hi = *lo + ((rows + ph - 1) / ph) * per_row * 8192;
}
/* The bytes one row of a w-pages-wide buffer can touch: the page row holding y, plus one page for
   a base pointer that isn't page aligned (a superset; geometry as span_of) */
static void row_span(u32 bp, u32 bw, u32 psm, u32 y0, u32 y1, u32 *lo, u32 *hi) {
    u32 bits = gs_bits_per_pixel(psm);
    u32 pw = bits <= 8 ? 128 : 64, ph = bits == 4 ? 128 : bits == 8 || bits == 16 ? 64 : 32;
    u32 per_row = bw * 64 / pw; if (!per_row) per_row = 1;
    u32 r = per_row * 8192;
    *lo = bp * 256 + (y0 / ph) * r; *hi = bp * 256 + (y1 / ph + 1) * r + 8192;
}
/* [lo, hi) byte ranges; one running past 4 MB wraps to 0 in GS memory, so it meets everything */
static int ranges_meet(u32 a_lo, u32 a_hi, u32 b_lo, u32 b_hi) {
    if (a_hi > GS_MEM_SIZE || b_hi > GS_MEM_SIZE) return 1;
    return a_lo < b_hi && b_lo < a_hi;
}
/* the largest texel coordinate one axis can reach (wrap_coord): CLAMP and REPEAT stay inside the
   size; REGION_CLAMP reaches MIN or MAX, REGION_REPEAT (v & MIN) | MAX, whatever the size says */
static u32 tex_reach(int mode, u32 size, u32 min, u32 max) {
    if (mode == 2) return min > max ? min : max;
    if (mode == 3) return min | max;
    return size - 1;
}
/* Z is read for the test (GEQUAL, GREATER) or written (ZMSK 0), with ZTE on; ALWAYS with ZMSK 1
   touches no Z, wherever ZBP points */
static int z_used(const Setup *s) { return s->zte && (s->ztst >= 2 || !s->zmsk); }

/* A sprite that reads its own output (TXR0's flipped self-copy) in row bands instead of one
   invocation for the whole sprite. The CPU draws rows top to bottom. A band is a run of rows whose
   texel reads (all of them, as page rows) never touch what the band itself writes (frame and Z page
   rows). So every texel a band reads is either written by an earlier band, which has finished (a
   barrier follows every dispatch), or not written until after the band; that is exactly what the
   CPU reads there. A row whose reads meet its own writes is drawn serially, in the CPU's pixel order.
   The texel rows of a screen row are a superset: t at the row's top and bottom edge, 2 texels more
   each side (bilinear's neighbour, rounding), wrapped as the sampler does or the whole texture.
   Returns the band count (0: leave it serial). PS2_GSVK_NOBAND=1 keeps the all-serial path. */
static int self_bands(const Setup *s, const GsVertex *v, int miny, int maxy, u32 *rows, int max) {
    static int noband = -1;
    if (noband < 0) noband = getenv("PS2_GSVK_NOBAND") != NULL;
    if (noband) return 0;
    s64 Y0 = (s64)v[0].y - s->ofy, Y1 = (s64)v[1].y - s->ofy;
    double dy = (double)(Y1 - Y0);
    Attr a, b;
    attr_of(s, &v[0], &a);
    attr_of(s, &v[1], &b);
    double q = s->fst ? 1.0 : (b.q != 0.0 ? b.q : 1.0);
    int th = 1 << s->th;
    /* a texture whose reach is wider than its buffer reads outside its page rows: all serial */
    if (tex_reach(s->wms, 1u << s->tw, s->minu, s->maxu) + 1 > (s->tbw ? s->tbw : 1u) * 64u) return 0;
    int vreach = (int)tex_reach(s->wmt, 1u << s->th, s->minv, s->maxv), zu = z_used(s);
    int n = 0, open = 0;
    u32 bf_lo = 0, bf_hi = 0, bz_lo = 0, bz_hi = 0, br_lo = 0, br_hi = 0;
    for (int y = miny; y <= maxy; y++) {
        double vv[2];
        for (int k = 0; k < 2; k++) {
            double ty = dy != 0 ? ((double)(y + k) * 16 - (double)Y0) / dy : 0;
            double t = a.t + (b.t - a.t) * ty;
            vv[k] = s->fst ? t / 16.0 : t / q * (double)th;
        }
        double vlo = vv[0] < vv[1] ? vv[0] : vv[1], vhi = vv[0] < vv[1] ? vv[1] : vv[0];
        if (!(vlo > -1e9 && vhi < 1e9)) return 0;           /* NaN or huge: leave it serial */
        int t0 = (int)floor(vlo) - 2, t1 = (int)floor(vhi) + 2;
        if (s->wmt == 1) {                /* CLAMP: both ends into the texture; all above it reads row 0, all below it the last */
            t0 = t0 < 0 ? 0 : t0 > th - 1 ? th - 1 : t0;
            t1 = t1 < 0 ? 0 : t1 > th - 1 ? th - 1 : t1;
        }
        else if (!(s->wmt == 0 && t0 >= 0 && t1 < th)) { t0 = 0; t1 = vreach; }
        u32 r_lo, r_hi, f_lo, f_hi, z_lo = 0, z_hi = 0;
        row_span(s->tbp, s->tbw, s->tpsm, (u32)t0, (u32)t1, &r_lo, &r_hi);
        row_span(s->fbp, s->fbw, s->fpsm, (u32)y, (u32)y, &f_lo, &f_hi);
        if (zu) row_span(s->zbp, s->fbw, s->zpsm, (u32)y, (u32)y, &z_lo, &z_hi);
        int own = ranges_meet(r_lo, r_hi, f_lo, f_hi) || (zu && ranges_meet(r_lo, r_hi, z_lo, z_hi));
        if (open) {
            u32 nr_lo = r_lo < br_lo ? r_lo : br_lo, nr_hi = r_hi > br_hi ? r_hi : br_hi;
            u32 nf_lo = f_lo < bf_lo ? f_lo : bf_lo, nf_hi = f_hi > bf_hi ? f_hi : bf_hi;
            u32 nz_lo = z_lo < bz_lo ? z_lo : bz_lo, nz_hi = z_hi > bz_hi ? z_hi : bz_hi;
            if (!own && !ranges_meet(nr_lo, nr_hi, nf_lo, nf_hi) && !(zu && ranges_meet(nr_lo, nr_hi, nz_lo, nz_hi))) {
                br_lo = nr_lo; br_hi = nr_hi; bf_lo = nf_lo; bf_hi = nf_hi; bz_lo = nz_lo; bz_hi = nz_hi;
                rows[3 * (n - 1) + 1] = (u32)y;
                continue;
            }
            open = 0;
        }
        if (own && n && rows[3 * n - 1] && rows[3 * n - 2] == (u32)y - 1) { rows[3 * n - 2] = (u32)y; continue; }
        if (n == max) return 0;
        rows[3 * n] = (u32)y; rows[3 * n + 1] = (u32)y; rows[3 * n + 2] = (u32)own; n++;
        if (!own) { open = 1; br_lo = r_lo; br_hi = r_hi; bf_lo = f_lo; bf_hi = f_hi; bz_lo = z_lo; bz_hi = z_hi; }
    }
    return n;
}

/* 1: the GPU took it (or there was nothing to draw); 0: the CPU must draw it */
static int to_gpu(const Setup *s, const GsVertex *v, int count) {
    u32 prim = g_gs.prim & 7u, kind;
    s64 minx, maxx, miny, maxy;
    if (s->mip) return 0;
    if (prim >= 3 && prim <= 5 && count >= 3) {
        kind = 2;
        s64 X[3], Y[3];
        for (int i = 0; i < 3; i++) { X[i] = (s64)v[i].x - s->ofx; Y[i] = (s64)v[i].y - s->ofy; }
        s64 lx = X[0], hx = X[0], ly = Y[0], hy = Y[0];
        for (int i = 1; i < 3; i++) { if (X[i] < lx) lx = X[i]; if (X[i] > hx) hx = X[i]; if (Y[i] < ly) ly = Y[i]; if (Y[i] > hy) hy = Y[i]; }
        minx = imax(s->scax0, (int)ceil_div(lx, 16)); maxx = imin(s->scax1, (int)ceil_div(hx, 16) - 1);
        miny = imax(s->scay0, (int)ceil_div(ly, 16)); maxy = imin(s->scay1, (int)ceil_div(hy, 16) - 1);
    } else if (prim == 6) {
        kind = 3;
        s64 X0 = (s64)v[0].x - s->ofx, Y0 = (s64)v[0].y - s->ofy, X1 = (s64)v[1].x - s->ofx, Y1 = (s64)v[1].y - s->ofy;
        s64 left = X0 < X1 ? X0 : X1, right = X0 < X1 ? X1 : X0, top = Y0 < Y1 ? Y0 : Y1, bottom = Y0 < Y1 ? Y1 : Y0;
        minx = imax(s->scax0, (int)ceil_div(left, 16)); maxx = imin(s->scax1, (int)ceil_div(right, 16) - 1);
        miny = imax(s->scay0, (int)ceil_div(top, 16)); maxy = imin(s->scay1, (int)ceil_div(bottom, 16) - 1);
    } else return 0;                    /* points, lines */
    if (minx > maxx || miny > maxy) return 1;
    /* x past the frame buffer's width reaches the next page row, so two pixels of one dispatch could
       share a word; the CPU draws such a draw (rare: a scissor wider than FBW) */
    if ((u32)maxx >= s->fbw * 64u) return 0;
    u32 su[64], pr[48] = { 0 };
    pack_setup(s, su);
    pr[0] = kind; pr[2] = (u32)minx; pr[3] = (u32)maxx; pr[4] = (u32)miny; pr[5] = (u32)maxy;
    for (int i = 0; i < (kind == 2 ? 3 : 2); i++) pack_vertex(&v[i], &pr[8 + 13 * i]);
    int zu = z_used(s);
    /* batches keep one Z use: a draw that touches no Z never shares a batch with one that does */
    u32 key[5] = { s->fbp, s->fbw, s->fpsm, zu ? s->zbp : ~0u, zu ? s->zpsm : ~0u };
    u32 wlo, whi, zlo = 0, zhi = 0, tlo = 0, thi = 0;
    span_of(s->fbp, s->fbw, s->fpsm, (u32)maxy + 1, &wlo, &whi);      /* fbp, zbp: in 256-byte blocks */
    if (zu) span_of(s->zbp, s->fbw, s->zpsm, (u32)maxy + 1, &zlo, &zhi);
    /* the CPU draws these, where two pixels of one dispatch can share a word: a frame or Z range
       longer than GS memory (it meets itself), or Z meeting the frame (one pixel's Z word is
       another's colour) */
    if (whi - wlo > GS_MEM_SIZE || (zu && (zhi - zlo > GS_MEM_SIZE || ranges_meet(wlo, whi, zlo, zhi)))) return 0;
    if (zu) {
        if (zlo < wlo) wlo = zlo;
        if (zhi > whi) whi = zhi;
    }
    if (s->tme) {
        /* the rows and width the sampler can reach (region clamp and repeat go past TW x TH) */
        u32 ur = tex_reach(s->wms, 1u << s->tw, s->minu, s->maxu), vr = tex_reach(s->wmt, 1u << s->th, s->minv, s->maxv);
        span_of(s->tbp, s->tbw, s->tpsm, vr + 1, &tlo, &thi);
        /* a texture reaching wider than its buffer reads past its page rows: may read anything */
        if (ur + 1 > (s->tbw ? s->tbw : 1u) * 64u) { tlo = 0; thi = GS_MEM_SIZE; }
    }
    if (kind == 3 && thi > tlo && ranges_meet(tlo, thi, wlo, whi)) {     /* reads what it writes */
        static u32 rows[3 * 2048];
        int n = maxy - miny < 2048 ? self_bands(s, v, (int)miny, (int)maxy, rows, 2048) : 0;
        static int bandlog = -1;
        if (bandlog < 0) bandlog = getenv("PS2_GSVK_BANDLOG") != NULL;
        if (bandlog) LOG("gsvk: self sprite rows %d-%d in %d bands", (int)miny, (int)maxy, n);
        gsvk_draw_rows(su, pr, rows, n);
        return 1;
    }
    gsvk_draw(su, pr, key, wlo, whi, tlo, thi);
    return 1;
}

/* PS2_GS_CHECK_EACH: the first pixel of a sprite where the GPU's frame differs, and what the CPU's
   sampling gives there */
static void diagnose(const Setup *s, const GsVertex *v, int count) {
    const u8 *gm = gsvk_gpu_mem();
    if (!gm || (g_gs.prim & 7u) != 6 || count < 2) return;
    static u8 save[GS_MEM_SIZE];
    s64 X0 = (s64)v[0].x - s->ofx, Y0 = (s64)v[0].y - s->ofy, X1 = (s64)v[1].x - s->ofx, Y1 = (s64)v[1].y - s->ofy;
    int minx = imax(s->scax0, (int)ceil_div(X0 < X1 ? X0 : X1, 16)), maxx = imin(s->scax1, (int)ceil_div(X0 < X1 ? X1 : X0, 16) - 1);
    int miny = imax(s->scay0, (int)ceil_div(Y0 < Y1 ? Y0 : Y1, 16)), maxy = imin(s->scay1, (int)ceil_div(Y0 < Y1 ? Y1 : Y0, 16) - 1);
    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            u32 c = gs_read_pixel(s->fpsm, s->fbp, s->fbw, (u32)x, (u32)y);
            memcpy(save, g_gs_mem, GS_MEM_SIZE); memcpy(g_gs_mem, gm, GS_MEM_SIZE);
            u32 g = gs_read_pixel(s->fpsm, s->fbp, s->fbw, (u32)x, (u32)y);
            memcpy(g_gs_mem, save, GS_MEM_SIZE);
            if (c == g) continue;
            Attr a, b; attr_of(s, &v[0], &a); attr_of(s, &v[1], &b);
            double dx = (double)(X1 - X0), dy = (double)(Y1 - Y0);
            double ty = dy != 0 ? ((double)y * 16 - (double)Y0) / dy : 0, tx = dx != 0 ? ((double)x * 16 - (double)X0) / dx : 0;
            double ss = a.s + (b.s - a.s) * tx, tt = a.t + (b.t - a.t) * ty;
            double u = s->fst ? ss / 16.0 : ss, vv = s->fst ? tt / 16.0 : tt;
            int tu = (int)floor(u), tv = (int)floor(vv);
            u32 raw = gs_read_pixel(s->tpsm, s->tbp, s->tbw, (u32)wrap_coord(tu, 1 << s->tw, s->wms, s->minu, s->maxu), (u32)wrap_coord(tv, 1 << s->th, s->wmt, s->minv, s->maxv));
            LOG("gsvk check:   first differing pixel %d,%d: cpu %08x gpu %08x; cpu samples u %.17g v %.17g texel %d,%d raw %u texel color %08x; aref %u ta0 %u ta1 %u aem %d minu %u maxu %u minv %u maxv %u",
                x, y, c, g, u, vv, tu, tv, raw, fetch(s, tu, tv), s->aref, s->ta0, s->ta1, s->aem, s->minu, s->maxu, s->minv, s->maxv);
            LOG("gsvk check:   X0 %lld X1 %lld dx %a num %a tx %a a.s %a b.s %a ss %a ofx %d", (long long)X0, (long long)X1, dx,
                (double)x * 16 - (double)X0, tx, a.s, b.s, ss, s->ofx);
            return;
        }
}

static void cpu_draw(const Setup *sp, const GsVertex *v, int count);
static void draw(const GsVertex *v, int count);

/* With the GPU GS on (vk or check), the drawing maths runs in round-to-nearest without
   flush-to-zero, as the GPU's does: the game thread keeps MXCSR in the EE FPU's round-toward-zero
   (main.c), which rounds the attribute maths down, e.g. 4095 * (32 / 4095) = 31.999999999999996, a
   texel to the left, and a GPU can't round that way [verified 2026-11-30: TXR0's PS2_GS=check, the
   first differing pixel's u]. The software GS alone (PS2_GS=soft, the default) keeps the game
   thread's rounding, so its pictures stay as before: nearest moves TXR0's menu text a pixel left in
   places, and which one a PS2 draws is open (a PCSX2 software-renderer comparison decides it). */
void gs_draw(const GsVertex *v, int count) {
    gsvk_init();
    if (!g_gsvk) { draw(v, count); return; }
    unsigned csr = _mm_getcsr();
    _mm_setcsr(0x1f80);                 /* all exceptions masked, round to nearest, no FTZ/DAZ */
    draw(v, count);
    _mm_setcsr(csr);
}

static void draw(const GsVertex *v, int count) {
    Setup s;
    make_setup(&s);
    gsvk_init();
    if (g_gs_fill_hook) {               /* area from the vertices (12.4 fixed): triangles half the box */
        u32 p = g_gs.prim & 7u;
        double w = 0, h = 0;
        if (p == 6 || ((p == 3 || p == 4 || p == 5) && count >= 3)) {
            int n = p == 6 ? 2 : 3;
            double x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
            for (int i = 1; i < n; i++) { if (v[i].x < x0) x0 = v[i].x; if (v[i].x > x1) x1 = v[i].x; if (v[i].y < y0) y0 = v[i].y; if (v[i].y > y1) y1 = v[i].y; }
            w = (x1 - x0) / 16; h = (y1 - y0) / 16;
            if (w > 2048) w = 2048;
            if (h > 2048) h = 2048;
            if (p != 6) { w /= 2; }
        }
        g_gs_fill_hook((u64)(w * h) + 1);
    }
    if (g_gsvk) {
        if (to_gpu(&s, v, count)) { if (g_gsvk == 1) return; }
        else {                          /* the CPU draws it: on memory brought up to date, then handed back */
            gsvk_sync();
            cpu_draw(&s, v, count);
            gsvk_upload();
            return;
        }
    }
    cpu_draw(&s, v, count);
    if (g_gsvk == 2 && gsvk_check_each()) {
        static int told;
        if (told++ < 12) {
            LOG("gsvk check: this draw differs: prim %u tme %d fst %d abe %d alpha %d%d%d%d fix %u tfx %d tcc %d mmag %d fge %d iip %d "
                "frame %u/%u/%#x zbuf %u/%#x zte %d ztst %d ate %d atst %d tex %u/%u/%#x %ux%u cpsm %#x wms %d wmt %d date %d pabe %d fba %d colclamp %d",
                (u32)g_gs.prim & 7u, s.tme, s.fst, s.abe, s.a, s.b, s.c, s.d, s.fix, s.tfx, s.tcc, s.mmag, s.fge, s.iip,
                s.fbp, s.fbw, s.fpsm, s.zbp, s.zpsm, s.zte, s.ztst, s.ate, s.atst, s.tbp, s.tbw, s.tpsm, 1u << s.tw, 1u << s.th,
                s.cpsm, s.wms, s.wmt, s.date, s.pabe, s.fba, s.colclamp);
            for (int i = 0; i < count && i < 3; i++)
                LOG("gsvk check:   v%d x %u y %u z %u rgba %u,%u,%u,%u stq %g %g %g uv %u %u f %u", i, v[i].x, v[i].y, v[i].z,
                    v[i].r, v[i].g, v[i].b, v[i].a, v[i].s, v[i].t, v[i].q, v[i].u, v[i].v, v[i].f);
            diagnose(&s, v, count);
        }
    }
}

static void cpu_draw(const Setup *sp, const GsVertex *v, int count) {
    Setup s = *sp;
    switch (g_gs.prim & 7u) {
    case 0: {                                           /* point: the pixel its position falls in [guess] */
        Attr a;
        attr_of(&s, &v[0], &a);
        shade(&s, (int)floor_div((s64)v[0].x - s.ofx, 16), (int)floor_div((s64)v[0].y - s.ofy, 16), &a);
        break;
    }
    case 1: case 2: line(&s, v); break;
    case 3: case 4: case 5: if (count >= 3) triangle(&s, v); break;
    case 6: sprite(&s, v); break;
    default: break;
    }
}
