/* Drawing one pixel of one primitive, shared by gs_draw.comp (batches, tiles, serial pieces) and gs_wave.comp (triangles that
   read their own output). A port of the software rasterizer (gs_raster.c): the same integer edge test with its tie
   rule, the same double-precision attributes in the same operation order, `precise` against fused multiply-adds.
   Division goes through ddiv (gs_math.glsl), since a GPU's double divide needn't be correctly rounded.
   Not here yet: points and lines (the CPU draws them). */
#extension GL_ARB_gpu_shader_int64 : require
#include "gs_common.glsl"
#include "gs_math.glsl"

layout(std430, set = 0, binding = 3) readonly buffer Setups { uint su[]; };   /* 64 words each */
layout(std430, set = 0, binding = 4) readonly buffer Prims { uint pr[]; };    /* 48 words each: kind, setup, x0, x1,
    y0, y1, a triangle's 1 / area (a double, low word first), then 13 words a vertex (gs_raster.c to_gpu) */
layout(push_constant) uniform PC { uint first, count, x0, y0, w, h, serial, gxo, gyo; } pc;

/* setup fields (gs_vk.c fills them from gs_raster.c's Setup) */
#ifndef S                       /* gs_wave.comp has them in variables */
#define S(i) su[sb + (i)]
#endif
#define IIP 0u
#define TME 1u
#define FGE 2u
#define ABE 3u
#define FST 4u
#define FBP 5u
#define FBW 6u
#define FPSM 7u
#define FBMSK 8u
#define ZBP 9u
#define ZPSM 10u
#define ZMSK 11u
#define ATE 12u
#define DATE 13u
#define DATM 14u
#define ZTE 15u
#define ATST 16u
#define AFAIL 17u
#define ZTST 18u
#define AREF 19u
#define BA 20u
#define BB 21u
#define BC 22u
#define BD 23u
#define FIX 24u
#define PABE 25u
#define COLCLAMP 26u
#define FBA 27u
#define DTHE 28u
#define DIMXLO 29u
#define DIMXHI 30u
#define SCAX0 31u
#define SCAX1 32u
#define SCAY0 33u
#define SCAY1 34u
#define OFX 35u
#define OFY 36u
#define TBP 37u
#define TBW 38u
#define TPSM 39u
#define TW 40u
#define TH 41u
#define CPSM 42u
#define CSA 43u               /* and, from bit 8, which CLUT of the ring (gs_vk.c add_prim) */
#define TCC 44u
#define TFX 45u
#define WMS 46u
#define WMT 47u
#define MINU 49u
#define MAXU 50u
#define MINV 51u
#define MAXV 52u
#define TA0 53u
#define TA1 54u
#define AEM 55u
#define FOGCOL 56u
#define SCANMSK 57u
#define MIP 48u
#define MMAG 58u
#define LODSET 59u            /* LCM 1, MXL 3, MMIN 3, L 2, K 12 (signed, in 1/16) */
#define LEVELS 60u            /* levels 1-6: 14 bits of base, 6 of width */

/* ddiv (gs_math.glsl): a / b correctly rounded [verified: an off-by-one-ulp quotient put texel
   boundaries one texel over in TXR0's 4-bit sprites, gsvk check at VBLANK 187 and 633] */

int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
bool is16(uint psm) { return (psm & 0xfu) == 2u || (psm & 0xfu) == 0xau; }
bool is24(uint psm) { return (psm & 0xfu) == 1u; }

uint expand16(uint c, uint sb) {
    uint r = (c & 0x1fu) << 3, g = ((c >> 5) & 0x1fu) << 3, b = ((c >> 10) & 0x1fu) << 3, a;
    if ((c & 0x8000u) != 0u) a = S(TA1);
    else a = (S(AEM) != 0u && (c & 0x7fffu) == 0u) ? 0u : S(TA0);
    return r | (g << 8) | (b << 16) | (a << 24);
}

int wrap_coord(int v, int size, uint mode, uint mn, uint mx) {
    if (mode == 0u) return v & (size - 1);
    if (mode == 1u) return v < 0 ? 0 : v > size - 1 ? size - 1 : v;
    if (mode == 2u) return v < int(mn) ? int(mn) : v > int(mx) ? int(mx) : v;
    return int((uint(v) & mn) | mx);
}

/* the mip level being sampled: where it is, its size, and how far its clamp region is shifted */
uint lv_tbp, lv_tbw, lv_tw, lv_th, lv_n;
void set_level(uint sb, uint n) {
    lv_n = n;
    if (n == 0u) { lv_tbp = S(TBP); lv_tbw = S(TBW); lv_tw = S(TW); lv_th = S(TH); return; }
    uint at = (n - 1u) * 20u, i = at / 32u, sh = at % 32u, v = S(LEVELS + i) >> sh;
    if (sh > 12u) v |= S(LEVELS + i + 1u) << (32u - sh);
    lv_tbp = v & 0x3fffu; lv_tbw = (v >> 14) & 0x3fu;
    lv_tw = S(TW) > n ? S(TW) - n : 0u; lv_th = S(TH) > n ? S(TH) - n : 0u;
}
uint fetch(uint sb, int x, int y) {
    x = wrap_coord(x, 1 << lv_tw, S(WMS), S(MINU) >> lv_n, S(MAXU) >> lv_n);
    y = wrap_coord(y, 1 << lv_th, S(WMT), S(MINV) >> lv_n, S(MAXV) >> lv_n);
    uint tpsm = S(TPSM), cpsm = S(CPSM);
    uint raw = read_texel(tpsm, lv_tbp, lv_tbw, uint(x), uint(y));
    bool c32 = cpsm == PSMCT32 || cpsm == PSMCT24;
    switch (tpsm) {
    case PSMCT32: case PSMZ32: return raw;
    case PSMCT24: case PSMZ24: return (raw & 0xffffffu) | (((S(AEM) != 0u && (raw & 0xffffffu) == 0u) ? 0u : S(TA0)) << 24);
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(raw, sb);
    case PSMT8: case PSMT8H: {
        uint e = clut_color(S(CSA) >> 8, cpsm, raw & 255u);
        return c32 ? e : expand16(e, sb);
    }
    case PSMT4: case PSMT4HL: case PSMT4HH: {
        uint base = c32 ? (S(CSA) & 15u) * 16u : (S(CSA) & 31u) * 16u;
        uint e = clut_color(S(CSA) >> 8, cpsm, base + (raw & 15u));
        return c32 ? e : expand16(e, sb);
    }
    default: return raw;
    }
}

/* four texels weighted by fx, fy */
uint blend4(uint c00, uint c10, uint c01, uint c11, double fx, double fy) {
    uint outc = 0u;
    for (uint ch = 0u; ch < 32u; ch += 8u) {
        double a = double((c00 >> ch) & 0xffu), b = double((c10 >> ch) & 0xffu), c = double((c01 >> ch) & 0xffu), d = double((c11 >> ch) & 0xffu);
        precise double top = a + (b - a) * fx;
        precise double bottom = c + (d - c) * fx;
        precise double r = top + (bottom - top) * fy + 0.5LF;
        outc |= uint(r < 0.0LF ? 0.0LF : r > 255.0LF ? 255.0LF : r) << ch;
    }
    return outc;
}
uint sample_with(uint sb, double u, double v, bool bilinear) {
#ifdef FOUND                    /* gs_wave.comp: found_texels() knows the texels already, if FOUND */
    if (FOUND) return found_texels(sb);
#endif
    if (!bilinear) return fetch(sb, int(floor(u)), int(floor(v)));
    precise double uu = u - 0.5LF, vv = v - 0.5LF;
    int x0 = int(floor(uu)), y0 = int(floor(vv));
    precise double fx = uu - double(x0), fy = vv - double(y0);
    return blend4(fetch(sb, x0, y0), fetch(sb, x0 + 1, y0), fetch(sb, x0, y0 + 1), fetch(sb, x0 + 1, y0 + 1), fx, fy);
}

/* gs_raster.c gs_log2, step for step */
double gs_log2(double x) {
    const double c[12] = double[12](0.043478260869565216LF, 0.047619047619047616LF, 0.05263157894736842LF, 0.058823529411764705LF, 0.06666666666666667LF, 0.07692307692307693LF, 0.09090909090909091LF, 0.1111111111111111LF, 0.14285714285714285LF, 0.2LF, 0.3333333333333333LF, 1.0LF);
    if (!(x < 1.7e308LF)) return 1024.0LF;
    uvec2 w = unpackDouble2x32(x);
    int e = int((w.y >> 20) & 0x7ffu);
    if (e == 0) { w = unpackDouble2x32(x * 18014398509481984.0LF); e = int((w.y >> 20) & 0x7ffu) - 54; }   /* tiny: scaled by 2^54 */
    e -= 1023;
    double m = packDouble2x32(uvec2(w.x, (w.y & 0xfffffu) | 0x3ff00000u));
    if (m > 1.4142135623730951LF) { m = m * 0.5LF; e++; }
    precise double a = m - 1.0LF, b = m + 1.0LF;
    precise double f = ddiv(a, b), s = f * f, p = c[0];
    for (int i = 1; i < 12; i++) p = p * s + c[i];
    precise double q = p * f, t = q * 2.8853900817779268LF, o = double(e) + t;
    return o;
}
uint sample_level(uint sb, uint n, double u, double v, double nu, double nv, bool linear) {
    set_level(sb, n);
    if (n != 0u) {
        if (S(FST) != 0u) { double k = 1.0LF / double(1u << n); u = u * k; v = v * k; }   /* a power of two: exact */
        else { u = nu * double(1 << lv_tw); v = nv * double(1 << lv_th); }
    }
    return sample_with(sb, u, v, linear);
}
/* gs_raster.c pick_level and sample_mip */
uint sample_mip(uint sb, double u, double v, double nu, double nv, double q) {
    uint o = S(LODSET), mxl = (o >> 1) & 7u, mmin = (o >> 4) & 7u, level = 0u;
    double k = double(int(o << 11) >> 20) * 0.0625LF, lod = k, frac = 0.0LF;
    if ((o & 1u) == 0u) { precise double l = gs_log2(ddiv(1.0LF, abs(q))) * double(1u << ((o >> 7) & 3u)) + k; lod = l; }
    bool linear;
    if (!(lod > 0.0LF)) linear = S(MMAG) != 0u;
    else if (mmin < 2u) linear = (mmin & 1u) != 0u;
    else {
        linear = mmin >= 4u;
        if (mxl != 0u) {
            if ((mmin & 1u) == 0u) { precise double h = lod + 0.5LF; double l = floor(h); level = l < double(mxl) ? uint(l) : mxl; }
            else {
                double whole = floor(lod);
                if (whole >= double(mxl)) level = mxl;
                else { level = uint(whole); precise double f = lod - whole; frac = f; }
            }
        }
    }
    uint c = sample_level(sb, level, u, v, nu, nv, linear);
    if (!(frac > 0.0LF)) return c;
    uint d = sample_level(sb, level + 1u, u, v, nu, nv, linear), outc = 0u;
    for (uint ch = 0u; ch < 32u; ch += 8u) {
        double x = double((c >> ch) & 0xffu), y = double((d >> ch) & 0xffu);
        precise double r = x + (y - x) * frac + 0.5LF;
        outc |= uint(r < 0.0LF ? 0.0LF : r > 255.0LF ? 255.0LF : r) << ch;
    }
    return outc;
}

uint read_frame(uint sb, uint x, uint y) {
    uint fpsm = S(FPSM);
    uint raw = read_pixel(fpsm, S(FBP), S(FBW), x, y);
    if (is24(fpsm)) return (raw & 0xffffffu) | 0x80000000u;
    if (is16(fpsm))
        return ((raw & 0x1fu) << 3) | (((raw >> 5) & 0x1fu) << 11) | (((raw >> 10) & 0x1fu) << 19) | ((raw & 0x8000u) != 0u ? 0x80000000u : 0u);
    return raw;
}

uint pack16(uint v) { return ((v >> 3) & 0x1fu) | (((v >> 11) & 0x1fu) << 5) | (((v >> 19) & 0x1fu) << 10) | ((v & 0x80000000u) != 0u ? 0x8000u : 0u); }

void write_frame(uint sb, uint x, uint y, uint c, uint mask) {
    uint fpsm = S(FPSM), fbp = S(FBP), fbw = S(FBW);
    if (is16(fpsm)) {
        uint tab = fpsm == PSMCT16 ? OFF16 : fpsm == PSMCT16S ? OFF16S : fpsm == PSMZ16 ? OFFZ16 : OFFZ16S;
        uint a = wrapa(addr16(fbp, fbw, x, y, tab)), sh = (a & 2u) * 8u, m16 = pack16(mask);
        put_bits(a, (~m16 & 0xffffu) << sh, pack16(c) << sh);
        return;
    }
    if (is24(fpsm)) mask |= 0xff000000u;
    uint psm32 = is24(fpsm) ? (fpsm & 0x30u) : fpsm;
    uint tab = (psm32 & 0x30u) == 0x30u ? OFFZ32 : OFF32;
    put_bits(addr32(fbp, fbw, x, y, tab), ~mask, c);
}

uint z_max(uint psm) { return psm == PSMZ24 ? 0xffffffu : (psm == PSMZ16 || psm == PSMZ16S) ? 0xffffu : 0xffffffffu; }

/* The tests that need no colour: scissor, SCANMSK, destination alpha, Z (z: the pixel's, before the clamp). A failure stops
   every write, so they come before the attributes and the texture; the alpha test, which needs the texture's alpha,
   comes after (gs_raster.c has the same order). They read only the pixel's own frame and Z bits. */
struct Seen { uint z, dst; bool have_dst; };       /* the Z to write; the frame's pixel, if DATE has read it */
bool visible(uint sb, int x, int y, double z, out Seen px) {
    px = Seen(0u, 0u, false);
    if (x < int(S(SCAX0)) || x > int(S(SCAX1)) || y < int(S(SCAY0)) || y > int(S(SCAY1))) return false;
    uint scanmsk = S(SCANMSK);
    if (scanmsk == 2u && (y & 1) == 0) return false;
    if (scanmsk == 3u && (y & 1) != 0) return false;
    uint zpsm = S(ZPSM), zmax = z_max(zpsm);
    double zf = z < 0.0LF ? 0.0LF : z > double(zmax) ? double(zmax) : z;
    px.z = uint(zf);
    if (S(DATE) != 0u) {
        px.dst = read_frame(sb, uint(x), uint(y));
        px.have_dst = true;
        if (((px.dst & 0x80000000u) != 0u) != (S(DATM) != 0u)) return false;
    }
    uint zt = S(ZTST);
    if (S(ZTE) == 0u || zt == 1u) return true;
    if (zt == 0u) return false;
    uint old = read_pixel(zpsm, S(ZBP), S(FBW), uint(x), uint(y)) & zmax;
    return zt == 2u ? px.z >= old : px.z > old;
}

struct Attr { double r, g, b, a, s, t, q, f; };

/* a textured pixel's place in the texture, in texels of level 0; nu, nv, q: S/Q, T/Q and Q for the mip levels (STQ only) */
struct Uv { double u, v, nu, nv, q; };
Uv uv_of(uint sb, Attr at) {
    Uv t = Uv(0.0LF, 0.0LF, 0.0LF, 0.0LF, 1.0LF);
    if (S(FST) != 0u) { t.u = at.s * 0.0625LF; t.v = at.t * 0.0625LF; return t; }
    t.q = at.q != 0.0LF ? at.q : 1.0LF;
    t.nu = ddiv(at.s, t.q); t.nv = ddiv(at.t, t.q);
    precise double uu = t.nu * double(1 << S(TW));
    precise double vv = t.nv * double(1 << S(TH));
    t.u = uu; t.v = vv;
    return t;
}

/* A pixel that visible() let through (px), from its attributes on.
   have_uv: uv is uv_of(sb, at), worked out before; else it is worked out here */
void shade(uint sb, int x, int y, Attr at, Seen px, bool have_uv, Uv uv) {
    int r = int(at.r), g = int(at.g), b = int(at.b), a = int(at.a);
    if (S(TME) != 0u) {
        if (!have_uv) uv = uv_of(sb, at);
        uint t;
        if (S(MIP) != 0u) t = sample_mip(sb, uv.u, uv.v, uv.nu, uv.nv, uv.q);
        else { set_level(sb, 0u); t = sample_with(sb, uv.u, uv.v, S(MMAG) != 0u); }
        int tr = int(t & 0xffu), tg = int((t >> 8) & 0xffu), tb = int((t >> 16) & 0xffu), ta = int(t >> 24);
        uint tfx = S(TFX); bool tcc = S(TCC) != 0u;
        if (tfx == 0u) { r = clamp255((tr * r) >> 7); g = clamp255((tg * g) >> 7); b = clamp255((tb * b) >> 7); a = tcc ? clamp255((ta * a) >> 7) : a; }
        else if (tfx == 1u) { r = tr; g = tg; b = tb; a = tcc ? ta : a; }
        else if (tfx == 2u) { r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a); b = clamp255(((tb * b) >> 7) + a); a = tcc ? clamp255(ta + a) : a; }
        else { r = clamp255(((tr * r) >> 7) + a); g = clamp255(((tg * g) >> 7) + a); b = clamp255(((tb * b) >> 7) + a); a = tcc ? ta : a; }
    }
    if (S(FGE) != 0u) {
        int f = int(at.f);
        uint fc = S(FOGCOL);
        int fr = int(fc & 0xffu), fg = int((fc >> 8) & 0xffu), fb = int((fc >> 16) & 0xffu);
        r = (f * r + (255 - f) * fr) >> 8;
        g = (f * g + (255 - f) * fg) >> 8;
        b = (f * b + (255 - f) * fb) >> 8;
    }
    bool write_fb = true, write_z = S(ZMSK) == 0u, write_alpha = true;
    if (S(ATE) != 0u) {
        uint av = uint(a), aref = S(AREF), atst = S(ATST);
        bool pass;
        if (atst == 0u) pass = false; else if (atst == 1u) pass = true;
        else if (atst == 2u) pass = av < aref; else if (atst == 3u) pass = av <= aref;
        else if (atst == 4u) pass = av == aref; else if (atst == 5u) pass = av >= aref;
        else if (atst == 6u) pass = av > aref; else pass = av != aref;
        if (!pass) {
            uint af = S(AFAIL);
            if (af == 0u) return;
            if (af == 1u) write_z = false;
            else if (af == 2u) write_fb = false;
            else { write_z = false; write_alpha = false; }
        }
    }
    if (write_fb) {
        if (S(ABE) != 0u && (S(PABE) == 0u || (a & 0x80) != 0)) {
            uint dst = px.have_dst ? px.dst : read_frame(sb, uint(x), uint(y));
            int cd[3] = int[3](int(dst & 0xffu), int((dst >> 8) & 0xffu), int((dst >> 16) & 0xffu));
            int cs[3] = int[3](r, g, b);
            int ad = int(dst >> 24);
            uint bc = S(BC);
            int cc = bc == 0u ? a : bc == 1u ? ad : int(S(FIX));
            int o[3];
            for (int i = 0; i < 3; i++) {
                uint ba = S(BA), bb = S(BB), bd = S(BD);
                int av = ba == 0u ? cs[i] : ba == 1u ? cd[i] : 0;
                int bv = bb == 0u ? cs[i] : bb == 1u ? cd[i] : 0;
                int dv = bd == 0u ? cs[i] : bd == 1u ? cd[i] : 0;
                o[i] = (((av - bv) * cc) >> 7) + dv;
            }
            r = o[0]; g = o[1]; b = o[2];
        }
        if (S(DTHE) != 0u && is16(S(FPSM))) {
            uint sh = 16u * uint(y & 3) + 4u * uint(x & 3);
            uint word = sh < 32u ? S(DIMXLO) >> sh : S(DIMXHI) >> (sh - 32u);
            int dm = int(word & 7u);
            if ((dm & 4) != 0) dm -= 8;
            r += dm; g += dm; b += dm;
        }
        if (S(COLCLAMP) != 0u) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 0xff; g &= 0xff; b &= 0xff; }
        uint out_a = uint(a & 0xff);
        if (S(FBA) != 0u) out_a |= 0x80u;
        uint mask = S(FBMSK);
        if (!write_alpha) mask |= 0xff000000u;
        write_frame(sb, uint(x), uint(y), uint(r) | (uint(g) << 8) | (uint(b) << 16) | (out_a << 24), mask);
    }
    if (write_z && S(ZTE) != 0u) write_pixel(S(ZPSM), S(ZBP), S(FBW), uint(x), uint(y), px.z);
}

void shade(uint sb, int x, int y, Attr at, Seen px) { shade(sb, x, y, at, px, false, Uv(0.0LF, 0.0LF, 0.0LF, 0.0LF, 1.0LF)); }

/* a vertex's attributes (gs_raster.c attr_of), but for its Z, word 2; v: the vertex's first word */
Attr attr_of(uint sb, uint v) {
    Attr t;
    t.r = double(pr[v + 5u]); t.g = double(pr[v + 6u]); t.b = double(pr[v + 7u]); t.a = double(pr[v + 8u]);
    if (S(FST) != 0u) { t.s = double(pr[v + 3u]); t.t = double(pr[v + 4u]); t.q = 1.0LF; }
    else { t.s = double(uintBitsToFloat(pr[v + 11u])); t.t = double(uintBitsToFloat(pr[v + 12u])); t.q = double(uintBitsToFloat(pr[v + 10u])); }
    t.f = double(pr[v + 9u]);
    return t;
}

bool edge_in(int64_t e, int64_t gx, int64_t gy) { return e > 0l || (e == 0l && (gx > 0l || (gx == 0l && gy > 0l))); }

/* A triangle at one pixel, in two steps with visible() between them. Neither reads GS memory.
   tri_covers: does it draw there, with which weights, and at what Z? */
struct Cover { double w0, w1, w2, z; };
bool tri_covers(uint p, uint sb, int px_, int py_, out Cover c) {
    int64_t X[3], Y[3];
    for (uint i = 0u; i < 3u; i++) {
        uint v = p + 8u + i * 13u;
        X[i] = int64_t(pr[v]) - int64_t(S(OFX));
        Y[i] = int64_t(pr[v + 1u]) - int64_t(S(OFY));
    }
    int64_t area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0l) return false;
    int64_t sg = area > 0l ? 1l : -1l;
    const int eb[3] = int[3](1, 2, 0), ec[3] = int[3](2, 0, 1);
    int64_t pxs = int64_t(px_) * 16l, pys = int64_t(py_) * 16l;
    int64_t e[3], gx[3], gy[3];
    for (int k = 0; k < 3; k++) {
        int b = eb[k], c = ec[k];
        gx[k] = (Y[b] - Y[c]) * sg; gy[k] = (X[c] - X[b]) * sg;
        e[k] = ((X[b] - pxs) * (Y[c] - pys) - (X[c] - pxs) * (Y[b] - pys)) * sg;
        if (!edge_in(e[k], gx[k], gy[k])) return false;
    }
    double inv = packDouble2x32(uvec2(pr[p + 6u], pr[p + 7u]));
    precise double w1 = double(e[1]) * inv, w2 = double(e[2]) * inv, w0 = double(e[0]) * inv;
    double z0 = double(pr[p + 10u]), z1 = double(pr[p + 23u]), z2 = double(pr[p + 36u]);
    precise double z = z0 + (z1 - z0) * w1 + (z2 - z0) * w2;
    c = Cover(w0, w1, w2, z);
    return true;
}
/* its other attributes there */
Attr tri_attrs(uint p, uint sb, Cover c) {
    Attr a0 = attr_of(sb, p + 8u), a1 = attr_of(sb, p + 21u), a2 = attr_of(sb, p + 34u), q;
    if (S(IIP) == 0u) { a0.r = a2.r; a0.g = a2.g; a0.b = a2.b; a0.a = a2.a; a1.r = a2.r; a1.g = a2.g; a1.b = a2.b; a1.a = a2.a; }
    double w0 = c.w0, w1 = c.w1, w2 = c.w2;
    precise double t;
    t = a0.r + (a1.r - a0.r) * w1 + (a2.r - a0.r) * w2; q.r = t;
    t = a0.g + (a1.g - a0.g) * w1 + (a2.g - a0.g) * w2; q.g = t;
    t = a0.b + (a1.b - a0.b) * w1 + (a2.b - a0.b) * w2; q.b = t;
    t = a0.a + (a1.a - a0.a) * w1 + (a2.a - a0.a) * w2; q.a = t;
    t = a0.f + (a1.f - a0.f) * w1 + (a2.f - a0.f) * w2; q.f = t;
    t = a0.s * w0 + a1.s * w1 + a2.s * w2; q.s = t;
    t = a0.t * w0 + a1.t * w1 + a2.t * w2; q.t = t;
    t = a0.q * w0 + a1.q * w1 + a2.q * w2; q.q = t;
    return q;
}
void triangle(uint p, uint sb, int x, int y) {
    Cover c; Seen px;
    if (tri_covers(p, sb, x, y, c) && visible(sb, x, y, c.z, px)) shade(sb, x, y, tri_attrs(p, sb, c), px);
}

void sprite(uint p, uint sb, int x, int y) {
    Seen px;
    if (!visible(sb, x, y, double(pr[p + 23u]), px)) return;        /* the second vertex's Z */
    int64_t X0 = int64_t(pr[p + 8u]) - int64_t(S(OFX)), Y0 = int64_t(pr[p + 9u]) - int64_t(S(OFY));
    int64_t X1 = int64_t(pr[p + 21u]) - int64_t(S(OFX)), Y1 = int64_t(pr[p + 22u]) - int64_t(S(OFY));
    Attr a = attr_of(sb, p + 8u), b = attr_of(sb, p + 21u);
    double dx = double(X1 - X0), dy = double(Y1 - Y0);
    Attr t = b;
    if (S(FST) != 0u) t.q = 1.0LF;
    precise double ty = dy != 0.0LF ? ddiv(double(y) * 16.0LF - double(Y0), dy) : 0.0LF;
    precise double tt = a.t + (b.t - a.t) * ty; t.t = tt;
    precise double tx = dx != 0.0LF ? ddiv(double(x) * 16.0LF - double(X0), dx) : 0.0LF;
    precise double ss = a.s + (b.s - a.s) * tx; t.s = ss;
    shade(sb, x, y, t, px);
}

/* the pixels a primitive can touch (gs_raster.c to_gpu) */
bool in_box(uint p, int x, int y) { return x >= int(pr[p + 2u]) && x <= int(pr[p + 3u]) && y >= int(pr[p + 4u]) && y <= int(pr[p + 5u]); }
