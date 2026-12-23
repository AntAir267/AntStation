/* PMFHL.{LW,UW,SLW,LH,SH} and PMTHL.LW against the EE Core Instruction Set Manual's tables;
   and tools/eedis.py's names for them. Build: make -f tests/mmi_hl.mk check */
#include "../runtime/ee.h"
#include <stdio.h>
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static CPU cpu;
int main(void) {
    CPU *c = &cpu;
    c->lo.w[0] = 0x11110000; c->lo.w[1] = 0x22220001; c->lo.w[2] = 0x33330002; c->lo.w[3] = 0x44440003;
    c->hi.w[0] = 0x55550004; c->hi.w[1] = 0x66660005; c->hi.w[2] = 0x77770006; c->hi.w[3] = 0x88880007;
    MMI_PMFHL_LW(c, 1, 0);
    CHECK(c->r[1].w[0] == 0x11110000 && c->r[1].w[1] == 0x55550004 && c->r[1].w[2] == 0x33330002 && c->r[1].w[3] == 0x77770006, "LW");
    MMI_PMFHL_UW(c, 2, 0);
    CHECK(c->r[2].w[0] == 0x22220001 && c->r[2].w[1] == 0x66660005 && c->r[2].w[2] == 0x44440003 && c->r[2].w[3] == 0x88880007, "UW");
    MMI_PMFHL_LH(c, 3, 0);
    u16 lh[8] = {0x0000, 0x0001, 0x0004, 0x0005, 0x0002, 0x0003, 0x0006, 0x0007};
    int ok = 1; for (int i = 0; i < 8; i++) if (c->r[3].h[i] != lh[i]) ok = 0;
    CHECK(ok, "LH");
    /* SH: each word saturated to a halfword */
    c->lo.sw[0] = 100; c->lo.sw[1] = 70000; c->hi.sw[0] = -70000; c->hi.sw[1] = -5;
    c->lo.sw[2] = 32767; c->lo.sw[3] = 32768; c->hi.sw[2] = -32768; c->hi.sw[3] = -32769;
    MMI_PMFHL_SH(c, 4, 0);
    s16 sh[8] = {100, 32767, -32768, -5, 32767, 32767, -32768, -32768};
    ok = 1; for (int i = 0; i < 8; i++) if (c->r[4].sh[i] != sh[i]) ok = 0;
    CHECK(ok, "SH");
    /* SLW: HI.w0:LO.w0 as 64-bit, saturated to 32, sign-extended */
    c->hi.w[0] = 0; c->lo.w[0] = 0x12345678; c->hi.w[2] = 0xffffffff; c->lo.w[2] = 0xfffffff0;
    MMI_PMFHL_SLW(c, 5, 0);
    CHECK(c->r[5].sd[0] == 0x12345678 && c->r[5].sd[1] == -16, "SLW in range");
    c->hi.w[0] = 1; c->lo.w[0] = 0; c->hi.w[2] = 0x80000000; c->lo.w[2] = 0;
    MMI_PMFHL_SLW(c, 5, 0);
    CHECK(c->r[5].sd[0] == 0x7FFFFFFF && c->r[5].sd[1] == -0x80000000ll, "SLW saturated");
    c->hi.w[0] = 0; c->lo.w[0] = 0x80000000;
    MMI_PMFHL_SLW(c, 5, 0);
    CHECK(c->r[5].sd[0] == 0x7FFFFFFF, "SLW 0x80000000 positive saturates");
    /* plzcw: sign-copy bits below the sign bit, per word; the upper half stays */
    c->r[7].d[0] = 0xffffffff00000001ull; c->r[8].d[0] = 5; c->r[8].d[1] = 0x1234;
    MMI_PLZCW(c, 8, 7, 0);
    CHECK(c->r[8].w[0] == 30 && c->r[8].w[1] == 31 && c->r[8].d[1] == 0x1234, "PLZCW 1, -1");
    c->r[7].d[0] = 0x8000000000000000ull;
    MMI_PLZCW(c, 8, 7, 0);
    CHECK(c->r[8].w[0] == 31 && c->r[8].w[1] == 0, "PLZCW 0, 0x80000000");
    /* PMTHL.LW: words 0..3 to LO.w0 HI.w0 LO.w2 HI.w2; w1/w3 kept */
    c->lo.w[1] = 0xaaaa; c->hi.w[3] = 0xbbbb;
    c->r[6].w[0] = 1; c->r[6].w[1] = 2; c->r[6].w[2] = 3; c->r[6].w[3] = 4;
    MMI_PMTHL_LW(c, 0, 6);
    CHECK(c->lo.w[0] == 1 && c->hi.w[0] == 2 && c->lo.w[2] == 3 && c->hi.w[2] == 4 && c->lo.w[1] == 0xaaaa && c->hi.w[3] == 0xbbbb, "PMTHL.LW");
    /* rd = 0 writes nothing */
    c->r[0].d[0] = c->r[0].d[1] = 0; MMI_PMFHL_LW(c, 0, 0);
    CHECK(c->r[0].d[0] == 0 && c->r[0].d[1] == 0, "rd 0");
    printf("mmi_hl test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
