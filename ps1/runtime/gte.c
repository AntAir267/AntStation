/* PS1 layer: the GTE (COP2), the arithmetic core.

   Ported from RecompOne, RecompOne.Runtime/Hardware/Gte.cs (MIT License, Copyright (c) 2026 flaffy, commit 1c28ad4;
   the licence text is in NOTICE): the command set, the UNR division, the saturation and flag rules and the register
   read/write quirks. Its float, camera and frame-interpolation side is left out (ps1/DESIGN.md "Pieces").
   Changed from Gte.cs, each to match ps1-tests' hardware-measured gte/test-all (ps1/DESIGN.md "Stage 2"):
   - every partial sum of a MAC1-3 accumulation is checked against 44 bits and wrapped to them (Gte.cs checks the
     final sum only); the first stage of the depth-cue interpolation sets the MAC flags too;
   - MVMVA with mx = 3 uses the garbage matrix the hardware uses (Gte.cs uses RT);
   - the registers live in CPU.gte_d / gte_c in the form a read returns (so the CPU struct is the whole GTE state).

   Register map (psx-spx "GTE Registers"): data 0-5 V0-V2, 6 RGBC, 7 OTZ, 8-11 IR0-3, 12-15 SXY0-2/SXYP, 16-19
   SZ0-3, 20-22 RGB0-2, 23 RES1, 24-27 MAC0-3, 28 IRGB, 29 ORGB, 30 LZCS, 31 LZCR; control 0-4 RT, 5-7 TR, 8-12 LLM,
   13-15 BK, 16-20 LCM, 21-23 FC, 24-25 OF, 26 H, 27 DQA, 28 DQB, 29 ZSF3, 30 ZSF4, 31 FLAG.

   Stage 5 additions, our own (ps1/DESIGN.md "Stage 5"): two hooks a game uses for widescreen, and the precision
   option's float positions. Both leave the GTE exact when unused (the defaults). Defined weak: gte_test links two
   builds of this file. */
#include "cpu.h"

u32 gte_commands;

/* widescreen: RTPS/RTPT's X is H/SZ * IR1 * xscale (16.16; 0x10000 = off), then the game's hook may change the
   screen X/Y sums (the MAC0 values with OFX/OFY added, 16.16 screen units) */
__attribute__((weak)) s32 ps1_gte_xscale = 0x10000;
__attribute__((weak)) void (*ps1_gte_project_hook)(CPU *c, s64 *sx, s64 *sy);

/* precision (sub-pixel vertices): each projected SXY word with its exact screen position (the MAC0 sums' fraction)
   and depth, looked up by gpu_vk.c when the word arrives as a vertex. Keyed by the word itself: a game that changes
   the word gets the original integer position. Entries older than 65,536 GTE commands don't count. */
__attribute__((weak)) int ps1_precision;
__attribute__((weak)) int ps1_gte_track;   /* a game's 2D/3D classification, SZ and exact positions (ps1_vk_game.h) keep the table too */
/* a game's enhancement (AC3's atmosphere): RTPS/RTPT leave IR0 0, so the depth cue (DPCS/DPCT/NCDS... fading colours to
   the far colour by IR0) never fades; the game's own haze is then drawn by the game's passes. 0 = the original */
__attribute__((weak)) int ps1_gte_no_depthcue;
typedef struct Precise { u32 key, seq; float x, y, z; } Precise;
static Precise prec[8192];
static inline u32 prec_slot(u32 k) { return (k * 2654435761u) >> 19; }
__attribute__((weak)) int gte_precise_xy(u32 word, float *x, float *y, float *z) {
    const Precise *p = &prec[prec_slot(word)];
    if (p->key != word || gte_commands - p->seq > 65536u || !p->seq) return 0;
    *x = p->x; *y = p->y; *z = p->z;
    return 1;
}

static u8 unr[0x101];
static int unr_ready;

static void unr_init(void) {
    for (int i = 0; i < 0x101; i++) {
        int v = (0x40000 / (i + 0x100) + 1) / 2 - 0x101;
        unr[i] = (u8)(v < 0 ? 0 : v > 0xff ? 0xff : v);
    }
    unr_ready = 1;
}

/* ---------------------------------------------------------------- register fields */
#define D (c->gte_d)
#define C (c->gte_c)
#define LO16(x) ((s32)(s16)(x))
#define HI16(x) ((s32)(s16)((x) >> 16))

static inline s32 VX(CPU *c, int n) { return LO16(D[n * 2]); }
static inline s32 VY(CPU *c, int n) { return HI16(D[n * 2]); }
static inline s32 VZ(CPU *c, int n) { return LO16(D[n * 2 + 1]); }
/* a 3x3 matrix at control register base (RT 0, LLM 8, LCM 16): element (row, col) */
static inline s32 MX(CPU *c, int base, int i) {
    const u32 w = C[base + (i >> 1)];
    return (i & 1) ? HI16(w) : LO16(w);
}
#define IR0 ((s32)D[8])
#define IR1 ((s32)D[9])
#define IR2 ((s32)D[10])
#define IR3 ((s32)D[11])
#define FLAG C[31]

static inline void flag(CPU *c, int bit) { FLAG |= 1u << bit; }

/* MAC1-3: one partial sum, checked against 44 bits and wrapped to them */
static inline s64 mac_chk(CPU *c, int n, s64 v) {
    if (v >= ((s64)1 << 43)) flag(c, 31 - n);
    else if (v < -((s64)1 << 43)) flag(c, 28 - n);
    return (s64)((u64)v << 20) >> 20;
}
static inline s64 mac0_chk(CPU *c, s64 v) {
    if (v > 0x7fffffffll) flag(c, 16);
    else if (v < -0x80000000ll) flag(c, 15);
    return v;
}
/* GTE_RECOMPONE builds Gte.cs's own rules (final sums checked only, mx = 3 as RT, no MAC flags in the depth cue's
   first stage, lm in the FC bug's flags) so ps1/tests/gte_test.c can measure both against the hardware results. */
#ifdef GTE_RECOMPONE
#define STEP(c, n, v) (v)
#else
#define STEP(c, n, v) mac_chk(c, n, v)
#endif
static inline s32 sat_ir(CPU *c, int n, s32 v, int lm) {
    const s32 lo = lm ? 0 : -0x8000;
    if (v < lo) { flag(c, 25 - n); return lo; }
    if (v > 0x7fff) { flag(c, 25 - n); return 0x7fff; }
    return v;
}
static inline void set_mac_ir(CPU *c, int n, s64 v, int sf, int lm) {
    v = mac_chk(c, n, v);
    const s32 m = (s32)(v >> sf);
    D[24 + n] = (u32)m;
    D[8 + n] = (u32)sat_ir(c, n, m, lm);
}
static inline s32 sat_color(CPU *c, int n, s32 v) {
    if (v < 0) { flag(c, 21 - n); return 0; }
    if (v > 0xff) { flag(c, 21 - n); return 0xff; }
    return v;
}
static inline s32 sat_sz(CPU *c, s64 v) {
    if (v < 0) { flag(c, 18); return 0; }
    if (v > 0xffff) { flag(c, 18); return 0xffff; }
    return (s32)v;
}

/* MAC = (T << 12) + M * v, each partial sum checked (the hardware's order) */
static void mat_vec(CPU *c, const s32 m[9], const s32 t[3], s32 vx, s32 vy, s32 vz, int sf, int lm) {
    for (int n = 0; n < 3; n++) {
        s64 a = STEP(c, n + 1, (s64)t[n] << 12);
        a = STEP(c, n + 1, a + (s64)m[n * 3] * vx);
        a = STEP(c, n + 1, a + (s64)m[n * 3 + 1] * vy);
        a = a + (s64)m[n * 3 + 2] * vz;
        set_mac_ir(c, n + 1, a, sf, lm);
    }
}

static void load_mx(CPU *c, int base, s32 m[9]) { for (int i = 0; i < 9; i++) m[i] = MX(c, base, i); }
static void load_vec(CPU *c, int base, s32 t[3]) { t[0] = (s32)C[base]; t[1] = (s32)C[base + 1]; t[2] = (s32)C[base + 2]; }

static void push_color(CPU *c) {
    const s32 r = sat_color(c, 0, (s32)D[25] >> 4), g = sat_color(c, 1, (s32)D[26] >> 4), b = sat_color(c, 2, (s32)D[27] >> 4);
    D[20] = D[21];
    D[21] = D[22];
    D[22] = (u32)r | ((u32)g << 8) | ((u32)b << 16) | (D[6] & 0xff000000u);
}

/* depth cue: IR = (FC << 12) - in (saturated, never lm), then MAC = IR * IR0 + in */
static void interp(CPU *c, s64 in1, s64 in2, s64 in3, int sf, int lm) {
    const s64 in[3] = { in1, in2, in3 };
#ifdef GTE_RECOMPONE
    for (int n = 0; n < 3; n++) D[9 + n] = (u32)sat_ir(c, n + 1, (s32)((((s64)(s32)C[21 + n] << 12) - in[n]) >> sf), 0);
#else
    for (int n = 0; n < 3; n++) set_mac_ir(c, n + 1, ((s64)(s32)C[21 + n] << 12) - in[n], sf, 0);
#endif
    for (int n = 0; n < 3; n++) set_mac_ir(c, n + 1, (s64)(s32)D[9 + n] * IR0 + in[n], sf, lm);
    push_color(c);
}

static inline s64 col_ir(CPU *c, int n) { return ((s64)((D[6] >> (8 * n)) & 0xff) * (s32)D[9 + n]) << 4; }

static void modulate(CPU *c, int sf, int lm) {
    const s64 r = col_ir(c, 0), g = col_ir(c, 1), b = col_ir(c, 2);
    set_mac_ir(c, 1, r, sf, lm);
    set_mac_ir(c, 2, g, sf, lm);
    set_mac_ir(c, 3, b, sf, lm);
    push_color(c);
}

/* the UNR reciprocal division (H / SZ3, 17-bit result) */
static u32 divide(CPU *c, u32 h, u32 sz3) {
    if (h >= sz3 * 2) { flag(c, 17); return 0x1ffff; }
    const int z = __builtin_clz(sz3 | 1) - 16;
    const u64 n = (u64)h << z;
    u64 d = (u64)sz3 << z;
    int idx = (int)((s64)(d - 0x7fc0) >> 7);
    if (idx < 0) idx = 0;
    else if (idx > 0x100) idx = 0x100;
    const u64 u = (u64)unr[idx] + 0x101;
    d = (0x2000080ull - d * u) >> 8;
    d = (0x0000080ull + d * u) >> 8;
    const u64 r = (n * d + 0x8000) >> 16;
    return r > 0x1ffff ? 0x1ffffu : (u32)r;
}

static void rtp(CPU *c, int v, int sf, int lm, int last) {
    s32 m[9], t[3];
    load_mx(c, 0, m);
    load_vec(c, 5, t);
    const s32 vx = VX(c, v), vy = VY(c, v), vz = VZ(c, v);
    s64 s[3];
    for (int n = 0; n < 3; n++) {
        s64 a = STEP(c, n + 1, (s64)t[n] << 12);
        a = STEP(c, n + 1, a + (s64)m[n * 3] * vx);
        a = STEP(c, n + 1, a + (s64)m[n * 3 + 1] * vy);
        s[n] = mac_chk(c, n + 1, a + (s64)m[n * 3 + 2] * vz);
    }
    D[25] = (u32)(s32)(s[0] >> sf);
    D[26] = (u32)(s32)(s[1] >> sf);
    D[27] = (u32)(s32)(s[2] >> sf);
    D[9] = (u32)sat_ir(c, 1, (s32)D[25], lm);
    D[10] = (u32)sat_ir(c, 2, (s32)D[26], lm);
    /* IR3: the flag follows MAC3 >> 12 whatever sf is; the value is MAC3 saturated without a flag */
    const s64 z12 = s[2] >> 12;
    if (z12 < -0x8000 || z12 > 0x7fff) flag(c, 22);
    {
        const s32 m3 = (s32)D[27], lo = lm ? 0 : -0x8000;
        D[11] = (u32)(m3 < lo ? lo : m3 > 0x7fff ? 0x7fff : m3);
    }
    D[16] = D[17];
    D[17] = D[18];
    D[18] = D[19];
    D[19] = (u32)sat_sz(c, z12);
    const u32 q = divide(c, C[26] & 0xffffu, D[19]);
    s64 qx = (s64)q * IR1;
    if (ps1_gte_xscale != 0x10000) qx = (qx * ps1_gte_xscale) >> 16;
    s64 sxm = qx + (s32)C[24], sym = (s64)q * IR2 + (s32)C[25];
    if (ps1_gte_project_hook) ps1_gte_project_hook(c, &sxm, &sym);
    const s64 sx = mac0_chk(c, sxm);
    const s64 sy = mac0_chk(c, sym);
    s32 x = (s32)(sx >> 16), y = (s32)(sy >> 16);
    if (x < -0x400) { x = -0x400; flag(c, 14); } else if (x > 0x3ff) { x = 0x3ff; flag(c, 14); }
    if (y < -0x400) { y = -0x400; flag(c, 13); } else if (y > 0x3ff) { y = 0x3ff; flag(c, 13); }
    D[12] = D[13];
    D[13] = D[14];
    D[14] = ((u32)x & 0xffffu) | ((u32)y << 16);
    if (ps1_precision || ps1_gte_track) {
        Precise *p = &prec[prec_slot(D[14])];
        float fx = (float)((double)sx / 65536.0), fy = (float)((double)sy / 65536.0);
        p->key = D[14]; p->seq = gte_commands ? gte_commands : 1;
        p->x = fx < -1024.0f ? -1024.0f : fx > 1023.0f ? 1023.0f : fx;
        p->y = fy < -1024.0f ? -1024.0f : fy > 1023.0f ? 1023.0f : fy;
        p->z = (float)D[19];
    }
    if (last) {
        const s64 dq = mac0_chk(c, (s64)q * LO16(C[27]) + (s32)C[28]);
        D[24] = (u32)(s32)dq;
        s64 i0 = dq >> 12;
        if (i0 < 0) { i0 = 0; flag(c, 12); } else if (i0 > 0x1000) { i0 = 0x1000; flag(c, 12); }
        D[8] = ps1_gte_no_depthcue ? 0 : (u32)i0;
    }
}

static void ncs(CPU *c, int v, int sf, int lm) {
    s32 m[9], t[3] = { 0, 0, 0 }, bk[3];
    load_mx(c, 8, m);
    mat_vec(c, m, t, VX(c, v), VY(c, v), VZ(c, v), sf, lm);
    load_mx(c, 16, m);
    load_vec(c, 13, bk);
    mat_vec(c, m, bk, IR1, IR2, IR3, sf, lm);
}

static void mvmva(CPU *c, int sf, int lm, int mx, int vn, int cv) {
    s32 m[9], t[3] = { 0, 0, 0 };
#ifdef GTE_RECOMPONE
    if (mx == 3) mx = 0;
#endif
    if (mx == 3) {
        /* the "garbage" matrix (psx-spx): -R<<4, R<<4, IR0 / RT13 x3 / RT22 x3 */
        const s32 r = (s32)(D[6] & 0xff) << 4, rt13 = MX(c, 0, 2), rt22 = MX(c, 0, 4);
        const s32 g[9] = { -r, r, IR0, rt13, rt13, rt13, rt22, rt22, rt22 };
        memcpy(m, g, sizeof m);
    } else {
        load_mx(c, mx * 8, m);
    }
    s32 vx, vy, vz;
    if (vn < 3) { vx = VX(c, vn); vy = VY(c, vn); vz = VZ(c, vn); }
    else { vx = IR1; vy = IR2; vz = IR3; }
    if (cv == 2) {
        /* the FC bug: the first column with FC is worked out for its flags only; the result is the other two */
        for (int n = 0; n < 3; n++) {
            s64 a = STEP(c, n + 1, (s64)(s32)C[21 + n] << 12);
            a = STEP(c, n + 1, a + (s64)m[n * 3] * vx);
#ifdef GTE_RECOMPONE
            (void)sat_ir(c, n + 1, (s32)(a >> sf), lm);
#else
            (void)sat_ir(c, n + 1, (s32)(a >> sf), 0);
#endif
        }
        for (int n = 0; n < 3; n++) {
            s64 a = STEP(c, n + 1, (s64)m[n * 3 + 1] * vy);
            set_mac_ir(c, n + 1, a + (s64)m[n * 3 + 2] * vz, sf, lm);
        }
        return;
    }
    if (cv == 0) load_vec(c, 5, t);
    else if (cv == 1) load_vec(c, 13, t);
    mat_vec(c, m, t, vx, vy, vz, sf, lm);
}

void gte_command(CPU *c, u32 cmd) {
    if (!unr_ready) unr_init();
    gte_commands++;
    const int sf = (cmd & (1u << 19)) ? 12 : 0, lm = (cmd >> 10) & 1;
    const int mx = (cmd >> 17) & 3, vn = (cmd >> 15) & 3, cv = (cmd >> 13) & 3;
    s32 m[9], t[3];
    FLAG = 0;
    switch (cmd & 0x3f) {
    case 0x01: rtp(c, 0, sf, lm, 1); break;                                  /* RTPS */
    case 0x06: {                                                             /* NCLIP */
        const s64 x0 = LO16(D[12]), y0 = HI16(D[12]), x1 = LO16(D[13]), y1 = HI16(D[13]), x2 = LO16(D[14]), y2 = HI16(D[14]);
        D[24] = (u32)(s32)mac0_chk(c, x0 * (y1 - y2) + x1 * (y2 - y0) + x2 * (y0 - y1));
        break;
    }
    case 0x0c: {                                                             /* OP: cross product with RT's diagonal */
        const s64 d1 = MX(c, 0, 0), d2 = MX(c, 0, 4), d3 = MX(c, 0, 8);
        const s64 i1 = IR1, i2 = IR2, i3 = IR3;
        set_mac_ir(c, 1, d2 * i3 - d3 * i2, sf, lm);
        set_mac_ir(c, 2, d3 * i1 - d1 * i3, sf, lm);
        set_mac_ir(c, 3, d1 * i2 - d2 * i1, sf, lm);
        break;
    }
    case 0x10: interp(c, (s64)(D[6] & 0xff) << 16, (s64)((D[6] >> 8) & 0xff) << 16, (s64)((D[6] >> 16) & 0xff) << 16, sf, lm); break; /* DPCS */
    case 0x11: interp(c, (s64)IR1 << 12, (s64)IR2 << 12, (s64)IR3 << 12, sf, lm); break;                  /* INTPL */
    case 0x12: mvmva(c, sf, lm, mx, vn, cv); break;                                                     /* MVMVA */
    case 0x13: ncs(c, 0, sf, lm); interp(c, col_ir(c, 0), col_ir(c, 1), col_ir(c, 2), sf, lm); break;   /* NCDS */
    case 0x14:                                                                                          /* CDP */
        load_mx(c, 16, m); load_vec(c, 13, t);
        mat_vec(c, m, t, IR1, IR2, IR3, sf, lm);
        interp(c, col_ir(c, 0), col_ir(c, 1), col_ir(c, 2), sf, lm);
        break;
    case 0x16:                                                                                          /* NCDT */
        for (int v = 0; v < 3; v++) { ncs(c, v, sf, lm); interp(c, col_ir(c, 0), col_ir(c, 1), col_ir(c, 2), sf, lm); }
        break;
    case 0x1b: ncs(c, 0, sf, lm); modulate(c, sf, lm); break;                                           /* NCCS */
    case 0x1c:                                                                                          /* CC */
        load_mx(c, 16, m); load_vec(c, 13, t);
        mat_vec(c, m, t, IR1, IR2, IR3, sf, lm);
        modulate(c, sf, lm);
        break;
    case 0x1e: ncs(c, 0, sf, lm); push_color(c); break;                                                 /* NCS */
    case 0x20: for (int v = 0; v < 3; v++) { ncs(c, v, sf, lm); push_color(c); } break;                 /* NCT */
    case 0x28:                                                                                          /* SQR */
        for (int n = 1; n <= 3; n++) { const s64 i = (s32)D[8 + n]; set_mac_ir(c, n, i * i, sf, lm); }
        break;
    case 0x29: interp(c, col_ir(c, 0), col_ir(c, 1), col_ir(c, 2), sf, lm); break;                      /* DCPL */
    case 0x2a:                                                                                          /* DPCT */
        for (int k = 0; k < 3; k++) {
            const u32 rgb = D[20];
            interp(c, (s64)(rgb & 0xff) << 16, (s64)((rgb >> 8) & 0xff) << 16, (s64)((rgb >> 16) & 0xff) << 16, sf, lm);
        }
        break;
    case 0x2d: {                                                                                        /* AVSZ3 */
        const s64 v = mac0_chk(c, (s64)LO16(C[29]) * (s64)((D[17] & 0xffff) + (D[18] & 0xffff) + (D[19] & 0xffff)));
        D[24] = (u32)(s32)v;
        D[7] = (u32)sat_sz(c, v >> 12);
        break;
    }
    case 0x2e: {                                                                                        /* AVSZ4 */
        const s64 v = mac0_chk(c, (s64)LO16(C[30]) * (s64)((D[16] & 0xffff) + (D[17] & 0xffff) + (D[18] & 0xffff) + (D[19] & 0xffff)));
        D[24] = (u32)(s32)v;
        D[7] = (u32)sat_sz(c, v >> 12);
        break;
    }
    case 0x30: rtp(c, 0, sf, lm, 0); rtp(c, 1, sf, lm, 0); rtp(c, 2, sf, lm, 1); break;                 /* RTPT */
    case 0x3d:                                                                                          /* GPF */
        for (int n = 1; n <= 3; n++) set_mac_ir(c, n, (s64)IR0 * (s32)D[8 + n], sf, lm);
        push_color(c);
        break;
    case 0x3e:                                                                                          /* GPL */
        for (int n = 1; n <= 3; n++) {
            const s64 a = STEP(c, n, (s64)(s32)D[24 + n] << sf);
            set_mac_ir(c, n, a + (s64)IR0 * (s32)D[8 + n], sf, lm);
        }
        push_color(c);
        break;
    case 0x3f: for (int v = 0; v < 3; v++) { ncs(c, v, sf, lm); modulate(c, sf, lm); } break;           /* NCCT */
    default: break;
    }
    if (FLAG & 0x7f87e000u) FLAG |= 0x80000000u;
}

/* ---------------------------------------------------------------- moves (mfc2/mtc2/cfc2/ctc2, lwc2/swc2) */
u32 gte_read_data(CPU *c, int r) {
    r &= 31;
    if (r == 15) return D[14];
    if (r == 28 || r == 29) {
        u32 o = 0;
        for (int n = 0; n < 3; n++) {
            s32 v = (s32)D[9 + n] >> 7;
            v = v < 0 ? 0 : v > 0x1f ? 0x1f : v;
            o |= (u32)v << (5 * n);
        }
        return o;
    }
    return D[r];
}

void gte_write_data(CPU *c, int r, u32 v) {
    r &= 31;
    switch (r) {
    case 1: case 3: case 5: case 8: case 9: case 10: case 11: D[r] = (u32)LO16(v); break;
    case 7: case 16: case 17: case 18: case 19: D[r] = v & 0xffffu; break;
    case 15: D[12] = D[13]; D[13] = D[14]; D[14] = v; break;
    case 28:
        D[28] = v & 0x7fffu;
        D[9] = (v & 0x1f) << 7;
        D[10] = ((v >> 5) & 0x1f) << 7;
        D[11] = ((v >> 10) & 0x1f) << 7;
        break;
    case 29: case 31: break;                      /* ORGB, LZCR: read only */
    case 30: {
        D[30] = v;
        const u32 t = (v & 0x80000000u) ? ~v : v;
        D[31] = t ? (u32)__builtin_clz(t) : 32u;
        break;
    }
    default: D[r] = v; break;
    }
}

u32 gte_read_ctrl(CPU *c, int r) { return C[r & 31]; }

void gte_write_ctrl(CPU *c, int r, u32 v) {
    r &= 31;
    switch (r) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30: C[r] = (u32)LO16(v); break;   /* H reads sign-extended */
    case 31: C[31] = v & 0x7ffff000u; if (C[31] & 0x7f87e000u) C[31] |= 0x80000000u; break;
    default: C[r] = v; break;
    }
}
