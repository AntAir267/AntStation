/* The libgpu/libgte calls ps1-tests' GPU programs use (psxgpu.h, psxgte.h), done with plain GP0/GP1 writes.
   Our own code (Unlicense), written from psx-spx's register descriptions; not psn00bsdk's implementation. */
#include <stdint.h>
#include <psxgpu.h>
#include <psxgte.h>

#define GP0 (*(volatile uint32_t *)0x1f801810)
#define GP1 (*(volatile uint32_t *)0x1f801814)

uint32_t ReadGPUstat(void) { return GP1; }
static void wait_cmd(void) { while (!(GP1 & (1u << 26))) {} }

void ResetGraph(int mode) { (void)mode; GP1 = 0x00000000u; GP1 = 0x01000000u; }
void SetDispMask(int on) { GP1 = 0x03000000u | (on ? 0 : 1); }

DISPENV *SetDefDispEnv(DISPENV *e, int x, int y, int w, int h) {
    e->disp.x = (short)x; e->disp.y = (short)y; e->disp.w = (short)w; e->disp.h = (short)h;
    e->screen.x = e->screen.y = e->screen.w = e->screen.h = 0;
    e->isinter = e->isrgb24 = e->reverse = 0;
    return e;
}
/* the defaults: drawing area and offset at the given rectangle, dithering on, no texture window, no clear */
DRAWENV *SetDefDrawEnv(DRAWENV *e, int x, int y, int w, int h) {
    e->clip.x = (short)x; e->clip.y = (short)y; e->clip.w = (short)w; e->clip.h = (short)h;
    e->ofs[0] = (short)x; e->ofs[1] = (short)y;
    e->tw.x = e->tw.y = e->tw.w = e->tw.h = 0;
    e->tpage = 0x0a; e->dtd = 1; e->dfe = 0; e->isbg = 0; e->r0 = e->g0 = e->b0 = 0;
    return e;
}

void PutDispEnv(DISPENV *e) {
    int mode = 1, div = 8;
    if (e->disp.w > 512) { mode = 3; div = 4; }
    else if (e->disp.w > 320) { mode = 2; div = 5; }
    else if (e->disp.w <= 256) { mode = 0; div = 10; }
    if (e->disp.h > 256) mode |= 0x24;
    if (e->isrgb24) mode |= 0x10;
    if (e->isinter) mode |= 0x20;
    const int h = e->disp.h > 256 ? e->disp.h / 2 : e->disp.h;
    GP1 = 0x05000000u | ((uint32_t)e->disp.y << 10) | ((uint32_t)e->disp.x & 0x3ff);
    GP1 = 0x06000000u | 0x260u | ((0x260u + (uint32_t)(e->disp.w * div)) << 12);
    GP1 = 0x07000000u | 0x10u | ((0x10u + (uint32_t)h) << 10);
    GP1 = 0x08000000u | (uint32_t)mode;
}

void PutDrawEnv(DRAWENV *e) {
    wait_cmd();
    GP0 = 0xe1000000u | (e->tpage & 0x1ff) | (e->dtd ? 0x200 : 0) | (e->dfe ? 0x400 : 0);
    GP0 = 0xe2000000u;
    GP0 = 0xe3000000u | ((uint32_t)e->clip.y << 10) | ((uint32_t)e->clip.x & 0x3ff);
    GP0 = 0xe4000000u | ((uint32_t)(e->clip.y + e->clip.h - 1) << 10) | ((uint32_t)(e->clip.x + e->clip.w - 1) & 0x3ff);
    GP0 = 0xe5000000u | (((uint32_t)e->ofs[1] & 0x7ff) << 11) | ((uint32_t)e->ofs[0] & 0x7ff);
    if (e->isbg) {
        GP0 = 0x02000000u | e->r0 | ((uint32_t)e->g0 << 8) | ((uint32_t)e->b0 << 16);
        GP0 = ((uint32_t)e->clip.y << 16) | (uint32_t)e->clip.x;
        GP0 = ((uint32_t)e->clip.h << 16) | (uint32_t)e->clip.w;
    }
}

void DrawPrim(const void *p) {
    const uint32_t *w = (const uint32_t *)p;
    const uint32_t n = w[0] >> 24;
    wait_cmd();
    for (uint32_t i = 1; i <= n; i++) GP0 = w[i];
}
int DrawSync(int mode) { (void)mode; return 0; }

void LoadImage(const RECT *r, const uint32_t *data) {
    wait_cmd();
    GP0 = 0xa0000000u;
    GP0 = ((uint32_t)(uint16_t)r->y << 16) | (uint16_t)r->x;
    GP0 = ((uint32_t)(uint16_t)r->h << 16) | (uint16_t)r->w;
    const uint32_t words = ((uint32_t)r->w * (uint32_t)r->h + 1) / 2;
    for (uint32_t i = 0; i < words; i++) GP0 = data[i];
}

/* TIM: id 0x10, flags (bit 3: a CLUT block), then blocks of (length, x/y, w/h, data) */
int GetTimInfo(const uint32_t *tim, TIM_IMAGE *t) {
    if ((tim[0] & 0xff) != 0x10) return 1;
    t->mode = tim[1];
    const uint32_t *b = tim + 2;
    if (t->mode & 8) {
        t->crect = (RECT *)(b + 1); t->caddr = (uint32_t *)(b + 3);
        b += b[0] / 4;
    } else { t->crect = 0; t->caddr = 0; }
    t->prect = (RECT *)(b + 1); t->paddr = (uint32_t *)(b + 3);
    return 0;
}

/* libgte's sine in 4096ths of a turn, scaled by 4096: a quarter-wave table worked out with a Taylor series
   [guess: psn00bsdk's own table may round differently; ps1-tests' gpu/lines draws a circle with it] */
static short qsin[1025];
void InitGeom(void) {
    static const int inv[8] = { 0, 174763, 52429, 24966, 14564, 9533, 6721, 4993 };   /* 2^20 / ((2k)(2k+1)) */
    for (int i = 0; i <= 1024; i++) {
        const int x = (int)(((long long)i * 6588397) >> 12);    /* i * 2 pi / 4096, in 2^-20 */
        const int x2 = (int)(((long long)x * x) >> 20);
        int term = x, sum = x;
        for (int k = 1; k < 8; k++) {
            term = (int)(((long long)-term * x2) >> 20);
            term = (int)(((long long)term * inv[k]) >> 20);
            sum += term;
        }
        qsin[i] = (short)((sum + 128) >> 8);                    /* 2^-20 -> 4096ths */
    }
}
int isin(int a) {
    a &= 4095;
    if (a < 1024) return qsin[a];
    if (a < 2048) return qsin[2048 - a];
    if (a < 3072) return -qsin[a - 2048];
    return -qsin[4096 - a];
}
int icos(int a) { return isin(a + 1024); }
