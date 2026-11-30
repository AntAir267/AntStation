/* What clang's code may call for struct copies and clears, plus the few helpers ps1-tests' programs use. Our own code. */
#include <stddef.h>
#include <stdint.h>
void *memcpy(void *d, const void *s, size_t n) { char *a = d; const char *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, size_t n) { char *a = d; while (n--) *a++ = (char)c; return d; }
void *memmove(void *d, const void *s, size_t n) {
    char *a = d; const char *b = s;
    if (a < b) while (n--) *a++ = *b++; else while (n--) a[n] = b[n];
    return d;
}
int memcmp(const void *x, const void *y, size_t n) {
    const unsigned char *a = x, *b = y;
    for (; n--; a++, b++) if (*a != *b) return *a - *b;
    return 0;
}
__attribute__((weak)) void initVideo(int w, int h) { (void)w; (void)h; }
void exit(int);
__attribute__((weak)) void clearScreen(void) {}
void VSync(int n) { (void)n; exit(0); }      /* the programs end in a VSync loop: stop there */
/* ps1-tests' common/io.c */
uint32_t read32(uint32_t a) { return *(volatile uint32_t *)a; }
uint16_t read16(uint32_t a) { return *(volatile uint16_t *)a; }
uint8_t read8(uint32_t a) { return *(volatile uint8_t *)a; }
void write32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
void write16(uint32_t a, uint16_t v) { *(volatile uint16_t *)a = v; }
void write8(uint32_t a, uint8_t v) { *(volatile uint8_t *)a = v; }
struct TEST { _Bool quiet; int failedAssertions; int passedAssertions; } __test;
/* psn00bsdk's rand (an LCG, the top 15 bits) [guess: its constants; ps1-tests' rectangles and clipping use it] */
static unsigned int seed;
int rand(void) { seed = seed * 1103515245u + 12345u; return (int)((seed >> 16) & 0x7fff); }
void srand(unsigned int s) { seed = s; }
int abs(int v) { return v < 0 ? -v : v; }

/* Single-precision soft float for the few float operations ps1-tests' programs make (gpu/triangle): add, sub, mul,
   int conversions, round to nearest even. Normal numbers and zero only (no infinities, NaNs or denormals). */
typedef union { float f; uint32_t u; } F32;
static float mkf(uint32_t sign, int exp, uint64_t man, int shift) {
    /* value = man * 2^(exp - shift); normalise man to 24 bits with rounding */
    F32 r;
    if (!man) { r.u = sign << 31; return r.f; }
    int top = 63;
    while (!((man >> top) & 1)) top--;
    int e = exp - shift + top;                         /* unbiased exponent of the leading bit */
    uint64_t m;
    if (top > 23) {
        const int d = top - 23;
        const uint64_t rem = man & ((1ull << d) - 1), half = 1ull << (d - 1);
        m = man >> d;
        if (rem > half || (rem == half && (m & 1))) { m++; if (m >> 24) { m >>= 1; e++; } }
    } else m = man << (23 - top);
    if (e + 127 <= 0) { r.u = sign << 31; return r.f; }
    r.u = (sign << 31) | ((uint32_t)(e + 127) << 23) | ((uint32_t)m & 0x7fffff);
    return r.f;
}
static void unpack(float f, uint32_t *s, int *e, uint64_t *m) {
    F32 a; a.f = f;
    *s = a.u >> 31;
    const int ex = (int)((a.u >> 23) & 255);
    if (!ex) { *e = 0; *m = 0; return; }
    *e = ex - 127; *m = (a.u & 0x7fffff) | 0x800000;   /* value = m * 2^(e - 23) */
}
float __mulsf3(float a, float b) {
    uint32_t sa, sb; int ea, eb; uint64_t ma, mb;
    unpack(a, &sa, &ea, &ma); unpack(b, &sb, &eb, &mb);
    return mkf(sa ^ sb, ea + eb, ma * mb, 46);
}
float __addsf3(float a, float b) {
    uint32_t sa, sb; int ea, eb; uint64_t ma, mb;
    unpack(a, &sa, &ea, &ma); unpack(b, &sb, &eb, &mb);
    if (!ma) return b;
    if (!mb) return a;
    if (eb > ea) { uint32_t ts = sa; sa = sb; sb = ts; int te = ea; ea = eb; eb = te; uint64_t tm = ma; ma = mb; mb = tm; }
    const int d = ea - eb;
    ma <<= 30;
    mb = d >= 60 ? (mb ? 1 : 0) : ((mb << 30) >> d) | (((mb << 30) & ((1ull << d) - 1)) ? 1 : 0);
    if (sa == sb) return mkf(sa, ea, ma + mb, 53);
    if (ma >= mb) return mkf(sa, ea, ma - mb, 53);
    return mkf(sb, ea, mb - ma, 53);
}
float __subsf3(float a, float b) { F32 x; x.f = b; x.u ^= 0x80000000u; return __addsf3(a, x.f); }
float __floatsisf(int i) {
    const uint32_t s = i < 0;
    const uint64_t m = s ? (uint64_t)(-(int64_t)i) : (uint64_t)i;
    return mkf(s, 0, m, 0);
}
int __fixsfsi(float f) {
    uint32_t s; int e; uint64_t m;
    unpack(f, &s, &e, &m);
    if (!m || e < 0) return 0;
    const int64_t v = e >= 23 ? (int64_t)(m << (e - 23)) : (int64_t)(m >> (23 - e));
    return (int)(s ? -v : v);
}
