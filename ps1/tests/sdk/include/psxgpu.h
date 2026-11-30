/* The part of psn00bsdk's libgpu interface ps1-tests' GPU programs use: primitive structures in the Psy-Q/libgpu
   layout (a tag word, then the GP0 words), the set* macros, and the calls (libgpu.c). Our own code, written from
   the documented layouts (psx-spx "GPU Render ... Commands") and the programs' use of them. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct RECT { short x, y, w, h; } RECT;
typedef struct P_TAG { unsigned addr : 24; unsigned len : 8; unsigned char r0, g0, b0, code; } P_TAG;

#define TAGHDR uint32_t tag
#define RGBC unsigned char r0, g0, b0, code
typedef struct POLY_F3 { TAGHDR; RGBC; short x0, y0, x1, y1, x2, y2; } POLY_F3;
typedef struct POLY_F4 { TAGHDR; RGBC; short x0, y0, x1, y1, x2, y2, x3, y3; } POLY_F4;
typedef struct POLY_FT3 { TAGHDR; RGBC; short x0, y0; unsigned char u0, v0; unsigned short clut; short x1, y1; unsigned char u1, v1;
    unsigned short tpage; short x2, y2; unsigned char u2, v2; unsigned short pad; } POLY_FT3;
typedef struct POLY_FT4 { TAGHDR; RGBC; short x0, y0; unsigned char u0, v0; unsigned short clut; short x1, y1; unsigned char u1, v1;
    unsigned short tpage; short x2, y2; unsigned char u2, v2; unsigned short pad0; short x3, y3; unsigned char u3, v3; unsigned short pad1; } POLY_FT4;
typedef struct POLY_G3 { TAGHDR; RGBC; short x0, y0; unsigned char r1, g1, b1, p1; short x1, y1; unsigned char r2, g2, b2, p2; short x2, y2; } POLY_G3;
typedef struct POLY_G4 { TAGHDR; RGBC; short x0, y0; unsigned char r1, g1, b1, p1; short x1, y1; unsigned char r2, g2, b2, p2; short x2, y2;
    unsigned char r3, g3, b3, p3; short x3, y3; } POLY_G4;
typedef struct LINE_F2 { TAGHDR; RGBC; short x0, y0, x1, y1; } LINE_F2;
typedef struct LINE_G2 { TAGHDR; RGBC; short x0, y0; unsigned char r1, g1, b1, p1; short x1, y1; } LINE_G2;
typedef struct LINE_F3 { TAGHDR; RGBC; short x0, y0, x1, y1, x2, y2; uint32_t pad; } LINE_F3;
typedef struct LINE_F4 { TAGHDR; RGBC; short x0, y0, x1, y1, x2, y2, x3, y3; uint32_t pad; } LINE_F4;
typedef struct LINE_G3 { TAGHDR; RGBC; short x0, y0; unsigned char r1, g1, b1, p1; short x1, y1; unsigned char r2, g2, b2, p2; short x2, y2; uint32_t pad; } LINE_G3;
typedef struct LINE_G4 { TAGHDR; RGBC; short x0, y0; unsigned char r1, g1, b1, p1; short x1, y1; unsigned char r2, g2, b2, p2; short x2, y2;
    unsigned char r3, g3, b3, p3; short x3, y3; uint32_t pad; } LINE_G4;
typedef struct TILE { TAGHDR; RGBC; short x0, y0, w, h; } TILE;
typedef struct TILE_1 { TAGHDR; RGBC; short x0, y0; } TILE_1;
typedef TILE_1 TILE_8, TILE_16;
typedef struct SPRT { TAGHDR; RGBC; short x0, y0; unsigned char u0, v0; unsigned short clut; short w, h; } SPRT;
typedef struct SPRT_8 { TAGHDR; RGBC; short x0, y0; unsigned char u0, v0; unsigned short clut; } SPRT_8;
typedef SPRT_8 SPRT_16;
typedef struct FILL { TAGHDR; RGBC; short x0, y0, w, h; } FILL;
typedef struct DR_TPAGE { TAGHDR; uint32_t code[1]; } DR_TPAGE;
typedef struct DR_MASK { TAGHDR; uint32_t code[1]; } DR_MASK;
typedef struct DR_ENV { TAGHDR; uint32_t code[15]; } DR_ENV;
typedef struct VRAM2VRAM { TAGHDR; unsigned char p0, p1, p2, code; unsigned short x0, y0, x1, y1, w, h; } VRAM2VRAM;

typedef struct DISPENV { RECT disp, screen; char isinter, isrgb24, reverse, pad; } DISPENV;
typedef struct DRAWENV { RECT clip; short ofs[2]; RECT tw; unsigned short tpage; unsigned char dtd, dfe, isbg, r0, g0, b0; DR_ENV dr_env; } DRAWENV;
typedef struct TIM_IMAGE { uint32_t mode; RECT *crect; uint32_t *caddr; RECT *prect; uint32_t *paddr; } TIM_IMAGE;

#define setlen(p, n) (((P_TAG *)(p))->len = (unsigned char)(n))
#define setaddr(p, a) (((P_TAG *)(p))->addr = (uint32_t)(a))
#define setcode(p, c) (((P_TAG *)(p))->code = (unsigned char)(c))
#define getlen(p) (((P_TAG *)(p))->len)
#define getcode(p) (((P_TAG *)(p))->code)

#define setRGB0(p, r, g, b) ((p)->r0 = (r), (p)->g0 = (g), (p)->b0 = (b))
#define setRGB1(p, r, g, b) ((p)->r1 = (r), (p)->g1 = (g), (p)->b1 = (b))
#define setRGB2(p, r, g, b) ((p)->r2 = (r), (p)->g2 = (g), (p)->b2 = (b))
#define setRGB3(p, r, g, b) ((p)->r3 = (r), (p)->g3 = (g), (p)->b3 = (b))
#define setXY0(p, a, b) ((p)->x0 = (a), (p)->y0 = (b))
#define setXY2(p, a0, b0, a1, b1) (setXY0(p, a0, b0), (p)->x1 = (a1), (p)->y1 = (b1))
#define setXY3(p, a0, b0, a1, b1, a2, b2) (setXY2(p, a0, b0, a1, b1), (p)->x2 = (a2), (p)->y2 = (b2))
#define setXY4(p, a0, b0, a1, b1, a2, b2, a3, b3) (setXY3(p, a0, b0, a1, b1, a2, b2), (p)->x3 = (a3), (p)->y3 = (b3))
#define setUV0(p, a, b) ((p)->u0 = (a), (p)->v0 = (b))
#define setUV3(p, a0, b0, a1, b1, a2, b2) (setUV0(p, a0, b0), (p)->u1 = (a1), (p)->v1 = (b1), (p)->u2 = (a2), (p)->v2 = (b2))
#define setUV4(p, a0, b0, a1, b1, a2, b2, a3, b3) (setUV3(p, a0, b0, a1, b1, a2, b2), (p)->u3 = (a3), (p)->v3 = (b3))
#define setUVWH(p, u, v, w, h) setUV4(p, u, v, (u) + (w), v, u, (v) + (h), (u) + (w), (v) + (h))
#define setWH(p, ww, hh) ((p)->w = (ww), (p)->h = (hh))
#define getClut(x, y) ((unsigned short)(((y) << 6) | (((x) >> 4) & 0x3f)))
#define getTPage(tp, abr, x, y) ((unsigned short)((((x) & 0x3ff) >> 6) | (((y) & 0x100) >> 4) | (((abr) & 3) << 5) | (((tp) & 3) << 7)))
#define setClut(p, x, y) ((p)->clut = getClut(x, y))
#define setTPage(p, tp, abr, x, y) ((p)->tpage = getTPage(tp, abr, x, y))
#define setSemiTrans(p, abe) ((abe) ? setcode(p, getcode(p) | 2) : setcode(p, getcode(p) & ~2))
#define setShadeTex(p, tge) ((tge) ? setcode(p, getcode(p) | 1) : setcode(p, getcode(p) & ~1))

#define setPolyF3(p) (setlen(p, 4), setcode(p, 0x20))
#define setPolyFT3(p) (setlen(p, 7), setcode(p, 0x24))
#define setPolyG3(p) (setlen(p, 6), setcode(p, 0x30))
#define setPolyF4(p) (setlen(p, 5), setcode(p, 0x28))
#define setPolyFT4(p) (setlen(p, 9), setcode(p, 0x2c))
#define setPolyG4(p) (setlen(p, 8), setcode(p, 0x38))
#define setLineF2(p) (setlen(p, 3), setcode(p, 0x40))
#define setLineG2(p) (setlen(p, 4), setcode(p, 0x50))
#define setLineF3(p) (setlen(p, 5), setcode(p, 0x48), (p)->pad = 0x55555555)
#define setLineF4(p) (setlen(p, 6), setcode(p, 0x4c), (p)->pad = 0x55555555)
#define setLineG3(p) (setlen(p, 7), setcode(p, 0x58), (p)->pad = 0x55555555)
#define setLineG4(p) (setlen(p, 9), setcode(p, 0x5c), (p)->pad = 0x55555555)
#define setTile(p) (setlen(p, 3), setcode(p, 0x60))
#define setTile1(p) (setlen(p, 2), setcode(p, 0x68))
#define setTile8(p) (setlen(p, 2), setcode(p, 0x70))
#define setTile16(p) (setlen(p, 2), setcode(p, 0x78))
#define setSprt(p) (setlen(p, 4), setcode(p, 0x64))
#define setSprt8(p) (setlen(p, 3), setcode(p, 0x74))
#define setSprt16(p) (setlen(p, 3), setcode(p, 0x7c))
#define setFill(p) (setlen(p, 3), setcode(p, 0x02))
#define setDrawTPage(p, dfe, dtd, tpage) (setlen(p, 1), (p)->code[0] = 0xe1000000u | (tpage) | ((dtd) ? 0x200 : 0) | ((dfe) ? 0x400 : 0))
#define setDrawMask(p, sb, mt) (setlen(p, 1), (p)->code[0] = 0xe6000000u | ((sb) ? 1 : 0) | ((mt) ? 2 : 0))

void ResetGraph(int mode);
void SetDispMask(int on);
DISPENV *SetDefDispEnv(DISPENV *env, int x, int y, int w, int h);
DRAWENV *SetDefDrawEnv(DRAWENV *env, int x, int y, int w, int h);
void PutDispEnv(DISPENV *env);
void PutDrawEnv(DRAWENV *env);
void DrawPrim(const void *p);
int DrawSync(int mode);
void LoadImage(const RECT *r, const uint32_t *data);
int GetTimInfo(const uint32_t *tim, TIM_IMAGE *info);
uint32_t ReadGPUstat(void);

#ifdef __cplusplus
}
#endif
