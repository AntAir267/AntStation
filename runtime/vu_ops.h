/* VU micro-mode instruction semantics, shared by the interpreter (vu1.c) and the programs
   tools/vuc.py translates (gen/vu_progs.c), so the two cannot drift apart: the translated code
   calls these with constant instruction words and the compiler folds the decoding away.
   The timing model is described at the top of vu1.c. */
#pragma once
#include <float.h>
#include <math.h>
#include <string.h>
#include "kernel.h"
#include "vu.h"

void gif_path1(const u8 *vu1_mem, u32 qw_addr);

/* ------------------------------------------------------------------------- floats */
static inline float fin(float x) {
    u32 u; memcpy(&u, &x, 4);
    if ((u & 0x7f800000u) == 0x7f800000u) { u = (u & 0x80000000u) | 0x7f7fffffu; memcpy(&x, &u, 4); }
    return x;
}
#define fout fin
static inline u32 fbits(float x) { u32 u; memcpy(&u, &x, 4); return u; }
static inline float bitsf(u32 u) { float x; memcpy(&x, &u, 4); return x; }

/* ------------------------------------------------------------------------- state per run */
typedef struct Run {
    VU *v;
    u32 pc;                     /* byte address of the pair being run */
    u64 pair;                   /* pairs run so far */
    long steps;                 /* pairs run in this vu_run, translated and interpreted together (4M cap) */
    /* the pipeline clock, in cycles: the cycle the current pair issued at, after its stalls (a pair
       waits for the vector lanes and integer registers it reads, Q and P) [ps2-native-recomp's
       FlagPipe/issue_cycle model, MIT: results are ready 4 cycles after issue, so a stall can make
       one ready for the next pair already] */
    u32 t, vf_rdy[32][4], vi_rdy[16], q_rdy, p_rdy;
    /* flags: what each of the last 8 pairs left behind and the cycle it became set; a read sees
       the newest set at least 4 cycles before */
    u32 mac_h[8], stat_h[8], clip_h[8], flag_ts[8], clip_ts[8];
    int clip_now;               /* FCSET this pair: visible at once */
    u32 cur_mac, cur_stat, cur_clip;
    /* Q and P in flight */
    float q_next, p_next; u32 q_due, p_due; int q_busy, p_busy;
    /* integer registers written by the last 4 pairs' lower ops (0 = latest): register (-1 none),
       its value before, and whether the op is exempt from the branch delay */
    int h_reg[4]; u16 h_old[4]; int h_exempt[4];
    /* XGKICK: the GIF starts reading one pair later, so a store in the next pair is still in the packet (ps2-native-recomp ae0af58, NOTICE) */
    int kick; u32 kick_at;
} Run;
extern int g_vu1_clock;                 /* vu1.c: timing VU1; then a kick's GIF and GS work is taken out */
void vu_kick_timed(const u8 *data, u32 qw);
static inline void vu_kick(VU *v, u32 qw) { extern u64 g_vif_stats[8]; g_vif_stats[7]++; if (g_vu1_clock) vu_kick_timed(v->data, qw); else gif_path1(v->data, qw); }

static inline u32 flags_at(Run *r, const u32 *h, const u32 *ts) {
    for (int k = 1; k <= 8; k++) { u64 i = (r->pair - k) & 7; if (r->pair >= (u64)k && ts[i] + 4 <= r->t) return h[i]; }
    return h[r->pair & 7];                                     /* older than the ring: the oldest kept */
}
#define flags_read(r, h) flags_at((r), (h), (h) == (r)->clip_h ? (r)->clip_ts : (r)->flag_ts)
static inline void q_tick(Run *r) {
    if (r->q_busy && r->t >= r->q_due) { r->v->q = r->q_next; r->q_busy = 0; }
    if (r->p_busy && r->t >= r->p_due) { r->v->p = r->p_next; r->p_busy = 0; }
}

/* Which vector lanes and integer registers a pair reads and writes, and its Q/P waits (a C port of
   ps2-native-recomp's vf_use, MIT; see NOTICE). Lanes are reg * 4 + lane (x = 0). */
typedef struct VfUse { u8 rd[16], wr[8]; u8 nr, nw, vi_load, q_wait, q_set, p_wait, p_set; u16 vi_reads; } VfUse;
static inline void use_rd(VfUse *u, unsigned r, unsigned m) { if (r) for (unsigned l = 0; l < 4; l++) if (m & (8u >> l)) u->rd[u->nr++] = (u8)(r * 4 + l); }
static inline void use_wr(VfUse *u, unsigned r, unsigned m) { if (r) for (unsigned l = 0; l < 4; l++) if (m & (8u >> l)) u->wr[u->nw++] = (u8)(r * 4 + l); }
static inline void use_vi(VfUse *u, unsigned r) { u->vi_reads |= (u16)((1u << (r & 15)) & ~1u); }
static void vf_use(VfUse *u, u32 lo, u32 hi) {
    memset(u, 0, sizeof *u);
    unsigned dest = (hi >> 21) & 15, ft = (hi >> 16) & 31, fs = (hi >> 11) & 31, fd = (hi >> 6) & 31, bc = 8u >> (hi & 3), funct = hi & 63;
    if (funct < 0x3c) {
        if (funct < 0x1c) { use_rd(u, fs, dest); use_rd(u, ft, bc); }
        else if (funct < 0x28) use_rd(u, fs, dest);
        else if (funct == 0x2e) { use_rd(u, fs, 0xe); use_rd(u, ft, 0xe); }
        else { use_rd(u, fs, dest); use_rd(u, ft, dest); }
        use_wr(u, fd, funct == 0x2e ? 0xe : dest);
    } else {
        unsigned ix = ((hi >> 6) & 31) * 4 + (funct & 3);
        if (ix < 0x10 || (ix >= 0x18 && ix < 0x1c)) { use_rd(u, fs, dest); use_rd(u, ft, bc); }
        else if (ix < 0x18 || ix == 0x1d) { use_rd(u, fs, dest); use_wr(u, ft, dest); }
        else if (ix == 0x1f) { use_rd(u, fs, 0xe); use_rd(u, ft, 1); }
        else if (ix < 0x28) use_rd(u, fs, dest);
        else if (ix == 0x2e) { use_rd(u, fs, 0xe); use_rd(u, ft, 0xe); }
        else if (ix < 0x2f) { use_rd(u, fs, dest); use_rd(u, ft, dest); }
    }
    if (hi & 0x80000000u) return;
    unsigned ldest = (lo >> 21) & 15, lft = (lo >> 16) & 31, lfs = (lo >> 11) & 31, fsf = 8u >> ((lo >> 21) & 3), ftf = 8u >> ((lo >> 23) & 3);
    unsigned it = (lo >> 16) & 15, is = (lo >> 11) & 15, major = lo >> 25;
    if (major == 0x00 || major == 0x08 || major == 0x09 || major == 0x18 || major == 0x1a || major == 0x1b || major == 0x24 || major == 0x25 || (major >= 0x2c && major <= 0x2f)) use_vi(u, is);
    if (major == 0x01) use_vi(u, it);
    if (major == 0x04 || major == 0x05 || major == 0x28 || major == 0x29) use_vi(u, is);
    if (major == 0x05 || major == 0x28 || major == 0x29) use_vi(u, it);
    if (major == 0x04) u->vi_load = (u8)it;
    unsigned lix = ((lo >> 6) & 31) * 4 + (lo & 3);
    if (major == 0x40 && (lo & 0x3c) != 0x3c) {
        unsigned f = lo & 0x3f;
        if (f == 0x30 || f == 0x31 || f == 0x32 || f == 0x34 || f == 0x35) use_vi(u, is);
        if (f == 0x30 || f == 0x31 || f == 0x34 || f == 0x35) use_vi(u, it);
    }
    if (major == 0x40 && (lo & 0x3c) == 0x3c) {
        if (lix == 0x34 || lix == 0x36 || lix == 0x3d || lix == 0x3e || lix == 0x3f || lix == 0x6c) use_vi(u, is);
        if (lix == 0x35 || lix == 0x37 || lix == 0x3f) use_vi(u, it);
        if (lix == 0x3e) u->vi_load = (u8)it;
    }
    if (major == 0x00) use_wr(u, lft, ldest);
    else if (major == 0x01) use_rd(u, lfs, ldest);
    else if (major == 0x40 && (lo & 0x3c) == 0x3c) switch (lix) {
        case 0x30: use_rd(u, lfs, ldest); use_wr(u, lft, ldest); break;
        case 0x31: use_rd(u, lfs, ((ldest >> 1) | (ldest << 3)) & 15); use_wr(u, lft, ldest); break;
        case 0x34: case 0x36: case 0x3d: case 0x40: case 0x41: case 0x64: use_wr(u, lft, ldest); break;
        case 0x35: case 0x37: use_rd(u, lfs, ldest); break;
        case 0x38: case 0x3a: use_rd(u, lfs, fsf); use_rd(u, lft, ftf); break;
        case 0x39: use_rd(u, lft, ftf); break;
        case 0x3c: case 0x42: case 0x43: use_rd(u, lfs, fsf); break;
        default: if (lix >= 0x70) use_rd(u, lfs, 0xf); break;
    }
    if (major == 0x40 && (lo & 0x3c) == 0x3c) {
        u->q_set = (lix == 0x38 || lix == 0x39) ? 7 : lix == 0x3a ? 13 : 0;
        static const u8 plat[16] = { 11, 18, 18, 24, 54, 54, 12, 0, 12, 18, 12, 0, 29, 54, 44, 0 };   /* 0x70-0x7f (audit: not a key) */
        if (lix >= 0x70 && plat[lix - 0x70]) u->p_set = (u8)(plat[lix - 0x70] - 1);
    }
    u->q_wait = u->q_set || (major == 0x40 && (lo & 0x3f) == 0x3f && ((lo >> 6) & 31) == 0x0e);   /* WAITQ */
    u->p_wait = u->p_set || (major == 0x40 && (lo & 0x3f) == 0x3f && ((lo >> 6) & 31) == 0x1e);   /* WAITP */
}
/* the cycle the pair issues at (it may not before `cycle`), then its results' ready cycles */
static inline u32 vu_issue(Run *r, const VfUse *u, u32 cycle) {
    const u32 *lanes = &r->vf_rdy[0][0];
    for (unsigned i = 0; i < u->nr; i++) if (lanes[u->rd[i]] > cycle) cycle = lanes[u->rd[i]];
    for (unsigned m = u->vi_reads; m; m &= m - 1) if (r->vi_rdy[__builtin_ctz(m)] > cycle) cycle = r->vi_rdy[__builtin_ctz(m)];
    if (u->p_wait && r->p_rdy > cycle) cycle = r->p_rdy;
    if (u->q_wait && r->q_rdy > cycle) cycle = r->q_rdy;
    return cycle;
}
static inline void vu_retire(Run *r, const VfUse *u) {
    u32 *lanes = &r->vf_rdy[0][0];
    for (unsigned i = 0; i < u->nw; i++) lanes[u->wr[i]] = r->t + 4;
    if (u->vi_load) r->vi_rdy[u->vi_load] = r->t + 4;
    if (u->p_set) r->p_rdy = r->t + u->p_set;
}

/* MAC/status for the lanes an FMAC op wrote: zero 3..0, sign 7..4, underflow 11..8,
   overflow 15..12 (x is the high bit of each group) */
static inline void set_flags(Run *r, int dest, const float *res, const u32 *ovf) {
    u32 m = 0;
    for (int e = 0; e < 4; e++) if (dest & (8 >> e)) {
        u32 b = fbits(res[e]);
        if ((b & 0x7fffffffu) == 0) m |= 1u << (3 - e);
        if (b >> 31) m |= 1u << (7 - e);
        if (ovf && ovf[e]) m |= 1u << (15 - e);
    }
    u32 s = r->cur_stat & 0xfc0;
    if (m & 0x000f) s |= 1;
    if (m & 0x00f0) s |= 2;
    if (m & 0x0f00) s |= 4;
    if (m & 0xf000) s |= 8;
    s |= (s & 0xf) << 6;                                        /* sticky */
    r->cur_mac = m; r->cur_stat = (r->cur_stat & 0x30) | s | ((r->cur_stat & 0x30) << 6);
}

/* ------------------------------------------------------------------------- upper ops */
typedef struct Upper { int write; int fd; int acc; int dest; float res[4]; } Upper;

static inline __attribute__((always_inline)) void upper_body(Run *r, u32 w, Upper *u) {
    VU *v = r->v;
    int dest = (w >> 21) & 15, ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, bc = w & 3;
    u32 f = w & 63;
    float s[4], t[4], a[4];
    u->write = 0; u->dest = dest;
    for (int e = 0; e < 4; e++) { s[e] = fin(v->vf[fs].f[e]); a[e] = fin(v->acc.f[e]); }
    int op, acc = 0;
    if (f < 0x3c) {
        op = f;
    } else {
        op = 0x40 | ((w & 3) | (((w >> 6) & 0x1f) << 2));      /* special: ft, fs only */
        acc = 1;
    }
    /* the second operand: broadcast field, Q, I or the whole register */
    int kind = 0;   /* 0 vector, 1 bc, 2 q, 3 i */
    int base = -1;  /* 0 add 1 sub 2 madd 3 msub 4 max 5 mini 6 mul */
    if (!acc) {
        if (op < 0x1c) { kind = 1; base = (int)(op >> 2); if (base == 5) base = 5; }
        else switch (op) {
            case 0x1c: kind = 2; base = 6; break; case 0x1d: kind = 3; base = 4; break;
            case 0x1e: kind = 3; base = 6; break; case 0x1f: kind = 3; base = 5; break;
            case 0x20: kind = 2; base = 0; break; case 0x21: kind = 2; base = 2; break;
            case 0x22: kind = 3; base = 0; break; case 0x23: kind = 3; base = 2; break;
            case 0x24: kind = 2; base = 1; break; case 0x25: kind = 2; base = 3; break;
            case 0x26: kind = 3; base = 1; break; case 0x27: kind = 3; base = 3; break;
            case 0x28: base = 0; break; case 0x29: base = 2; break; case 0x2a: base = 6; break;
            case 0x2b: base = 4; break; case 0x2c: base = 1; break; case 0x2d: base = 3; break;
            case 0x2f: base = 5; break;
            case 0x2e: {                                        /* OPMSUB */
                float tt[4]; for (int e = 0; e < 4; e++) tt[e] = fin(v->vf[ft].f[e]);
                float res[4] = { fout(a[0] - s[1] * tt[2]), fout(a[1] - s[2] * tt[0]), fout(a[2] - s[0] * tt[1]), 0 };
                memcpy(u->res, res, 16); u->write = 1; u->fd = fd; u->acc = 0; u->dest = 14;
                set_flags(r, 14, res, NULL);
                return;
            }
            default: return;
        }
        /* bc ops 0x00-0x1b: add sub madd msub max mini mul in groups of 4 */
        if (op < 0x1c) { static const int map[7] = {0, 1, 2, 3, 4, 5, 6}; base = map[op >> 2]; }
    } else {
        int s2 = op & 0x3f;
        if (s2 < 0x10) { kind = 1; base = s2 >> 2; }                       /* ADDA SUBA MADDA MSUBA bc */
        else if (s2 < 0x14 || (s2 >= 0x14 && s2 < 0x18)) {                 /* ITOF / FTOI */
            static const float sc[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
            float res[4]; memcpy(res, v->vf[ft].f, 16);
            for (int e = 0; e < 4; e++) if (dest & (8 >> e)) {
                if (s2 < 0x14) res[e] = (float)(s32)v->vf[fs].w[e] / sc[s2 & 3];
                else {
                    float x = s[e] * sc[s2 & 3];
                    s32 i = x >= 2147483647.0f ? 0x7fffffff : x <= -2147483648.0f ? (s32)0x80000000 : (s32)x;
                    memcpy(&res[e], &i, 4);
                }
            }
            memcpy(u->res, res, 16); u->write = 1; u->fd = ft; u->acc = 0;
            return;                                             /* no flags */
        }
        else if (s2 < 0x1c) { kind = 1; base = 6; }                          /* MULA bc */
        else switch (s2) {
            case 0x1c: kind = 2; base = 6; break;               /* MULAq */
            case 0x1d: {                                        /* ABS */
                float res[4]; memcpy(res, v->vf[ft].f, 16);
                for (int e = 0; e < 4; e++) if (dest & (8 >> e)) res[e] = fabsf(s[e]);
                memcpy(u->res, res, 16); u->write = 1; u->fd = ft; u->acc = 0;
                return;
            }
            case 0x1e: kind = 3; base = 6; break;               /* MULAi */
            case 0x1f: {                                        /* CLIP fs.xyz against |ft.w| */
                float wv = fabsf(fin(v->vf[ft].f[3]));
                u32 c = (s[0] > wv) | (s[0] < -wv) << 1 | (s[1] > wv) << 2 | (s[1] < -wv) << 3 | (s[2] > wv) << 4 | (s[2] < -wv) << 5;
                r->cur_clip = ((r->cur_clip << 6) | c) & 0xffffff;
                return;
            }
            case 0x20: kind = 2; base = 0; break; case 0x21: kind = 2; base = 2; break;
            case 0x22: kind = 3; base = 0; break; case 0x23: kind = 3; base = 2; break;
            case 0x24: kind = 2; base = 1; break; case 0x25: kind = 2; base = 3; break;
            case 0x26: kind = 3; base = 1; break; case 0x27: kind = 3; base = 3; break;
            case 0x28: base = 0; break; case 0x29: base = 2; break; case 0x2a: base = 6; break;
            case 0x2c: base = 1; break; case 0x2d: base = 3; break;
            case 0x2e: {                                        /* OPMULA */
                float tt[4]; for (int e = 0; e < 4; e++) tt[e] = fin(v->vf[ft].f[e]);
                float res[4] = { fout(s[1] * tt[2]), fout(s[2] * tt[0]), fout(s[0] * tt[1]), 0 };
                memcpy(u->res, res, 16); u->write = 1; u->acc = 1; u->dest = 14;
                set_flags(r, 14, res, NULL);
                return;
            }
            case 0x2f: return;                                  /* NOP */
            default: return;
        }
    }
    for (int e = 0; e < 4; e++)
        t[e] = kind == 0 ? fin(v->vf[ft].f[e]) : kind == 1 ? fin(v->vf[ft].f[bc]) : kind == 2 ? fin(v->q) : fin(v->i);
    float res[4]; u32 ovf[4] = {0};
    memcpy(res, acc ? v->acc.f : v->vf[fd].f, 16);
    for (int e = 0; e < 4; e++) if (dest & (8 >> e)) {
        if (base == 4 || base == 5) {   /* MAX/MINI: the raw bits compared as sign-magnitude integers, the
                                           chosen operand's raw bits kept (denormals and integers held in vf
                                           registers come out as they went in), ties (+0/-0) to the first
                                           operand; no flags. As ps2-native-recomp's fpu.hpp vu_max/vu_min
                                           (MIT; Tekken 5 builds GIF tags with MAXi on small integers) and
                                           Play!'s VUShared MAX_base/MINI_base [verified: both read 2026-11-30] */
            u32 bs = fbits(v->vf[fs].f[e]);
            u32 bt = fbits(kind == 0 ? v->vf[ft].f[e] : kind == 1 ? v->vf[ft].f[bc] : kind == 2 ? v->q : v->i);
            s32 ks = (bs & 0x80000000u) ? -(s32)(bs & 0x7fffffffu) : (s32)(bs & 0x7fffffffu);
            s32 kt = (bt & 0x80000000u) ? -(s32)(bt & 0x7fffffffu) : (s32)(bt & 0x7fffffffu);
            u32 pick = (base == 4 ? ks >= kt : ks <= kt) ? bs : bt;
            memcpy(&res[e], &pick, 4);
            continue;
        }
        double x;
        switch (base) {
        case 0: x = (double)s[e] + t[e]; break;
        case 1: x = (double)s[e] - t[e]; break;
        case 2: x = (double)a[e] + (double)(s[e] * t[e]); break;
        case 3: x = (double)a[e] - (double)(s[e] * t[e]); break;
        default: x = (double)s[e] * t[e]; break;
        }
        float y = (float)x;
        if (fabsf(y) > FLT_MAX || isinf(y)) { ovf[e] = 1; y = copysignf(FLT_MAX, y); }
        res[e] = fout(y);
    }
    memcpy(u->res, res, 16);
    u->write = 1; u->acc = acc; u->fd = fd;
    if (base != 4 && base != 5) set_flags(r, dest, res, ovf);
}

/* ------------------------------------------------------------------------- lower ops */
static inline int exempt_op(u32 w) {                                   /* ops whose VI write a following branch sees */
    u32 op = w >> 25;
    if (op == 0x04) return 1;                                   /* ILW */
    if (op >= 0x10 && op <= 0x1c) return 1;                     /* flag ops */
    if (op == 0x21 || op == 0x25) return 1;                     /* BAL, JALR */
    if (op == 0x40) {
        u32 s = (w & 3) | (((w >> 6) & 0x1f) << 2);
        if ((w & 0x3c) == 0x3c && (s == 0x3e || s == 0x68 || s == 0x69)) return 1;   /* ILWR, XTOP, XITOP */
    }
    return 0;
}

/* A branch sees an integer register as it was before the run of (up to 4) consecutive
   non-exempt lower ops that just wrote it [verified 2026-11-18: ps2-native-recomp's
   test_vu_regression SQI loop, vi2 = 256 / vi3 = 251] */
static inline u16 vi_branch(Run *r, int reg) {
    u16 val = r->v->vi[reg];
    for (int k = 0; k < 4; k++) {
        if (r->h_reg[k] != reg || r->h_exempt[k]) break;
        val = r->h_old[k];
    }
    return val;
}
static inline void vi_history(Run *r, int reg, u16 old, int exempt) {
    for (int k = 3; k > 0; k--) { r->h_reg[k] = r->h_reg[k - 1]; r->h_old[k] = r->h_old[k - 1]; r->h_exempt[k] = r->h_exempt[k - 1]; }
    r->h_reg[0] = reg; r->h_old[0] = old; r->h_exempt[0] = exempt;
}

static inline float efu(int op, const float *s, int fsf, float *latency) {
    float x = s[fsf];
    switch (op) {
    case 0x70: *latency = 11; return s[0] * s[0] + s[1] * s[1] + s[2] * s[2];              /* ESADD */
    case 0x71: *latency = 18; return 1.0f / (s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);     /* ERSADD */
    case 0x72: *latency = 18; return sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);       /* ELENG */
    case 0x73: *latency = 24; return 1.0f / sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);/* ERLENG */
    case 0x74: *latency = 54; return atan2f(s[1], s[0]);                                   /* EATANxy */
    case 0x75: *latency = 54; return atan2f(s[2], s[0]);                                   /* EATANxz */
    case 0x76: *latency = 12; return s[0] + s[1] + s[2] + s[3];                            /* ESUM */
    case 0x78: *latency = 12; return sqrtf(fabsf(x));                                      /* ESQRT */
    case 0x79: *latency = 18; return 1.0f / sqrtf(fabsf(x));                               /* ERSQRT */
    case 0x7a: *latency = 12; return 1.0f / x;                                             /* ERCPR */
    case 0x7c: *latency = 29; return sinf(x);                                              /* ESIN */
    case 0x7d: *latency = 54; return atanf(x);                                             /* EATAN */
    case 0x7e: *latency = 44; return expf(-x);                                             /* EEXP */
    }
    *latency = 1; return 0;
}

/* returns: 0 go on, 1 branch taken (target in *to) */
static inline __attribute__((always_inline)) int lower_body_h(Run *r, u32 w, u32 *to, int hist) {
    VU *v = r->v;
    u32 op = w >> 25;
    int dest = (w >> 21) & 15, it = (w >> 16) & 31, is = (w >> 11) & 31, id = (w >> 6) & 31;
    int ft = it, fs = is;
    s32 imm11 = (s32)(w << 21) >> 21;
    u32 qmask = v->data_size / 16 - 1;
    u16 old_vi = 0; int wrote_vi = -1;
#define SETVI(reg, val) do { if ((reg) & 15) { wrote_vi = (reg) & 15; old_vi = v->vi[wrote_vi]; v->vi[wrote_vi] = (u16)(val); } } while (0)
#define QW(a) ((float *)(v->data + (((u32)(a)) & qmask) * 16))
    int taken = 0;
    if (op == 0x40) {
        u32 f = w & 63;
        if ((f & 0x3c) != 0x3c) {
            switch (f) {
            case 0x30: SETVI(id, v->vi[is & 15] + v->vi[it & 15]); break;              /* IADD */
            case 0x31: SETVI(id, v->vi[is & 15] - v->vi[it & 15]); break;              /* ISUB */
            case 0x32: SETVI(it, v->vi[is & 15] + ((s32)(id << 27) >> 27)); break;     /* IADDI */
            case 0x34: SETVI(id, v->vi[is & 15] & v->vi[it & 15]); break;              /* IAND */
            case 0x35: SETVI(id, v->vi[is & 15] | v->vi[it & 15]); break;              /* IOR */
            default: LOG("VU%d: lower %08x at %04x not handled", v->n, w, r->pc);
            }
        } else {
            u32 s = (w & 3) | (((w >> 6) & 0x1f) << 2);
            int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3;
            switch (s) {
            case 0x30: if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].f[e] = v->vf[fs].f[e]; break;          /* MOVE */
            case 0x31: if (ft) { Q t = v->vf[fs]; for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].f[e] = t.f[(e + 1) & 3]; } break;   /* MR32 */
            case 0x34: case 0x36: {                                                      /* LQI, LQD */
                if (s == 0x36) SETVI(is, v->vi[is & 15] - 1);
                const float *m = QW(v->vi[is & 15]);
                if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].f[e] = m[e];
                if (s == 0x34) SETVI(is, v->vi[is & 15] + 1);
                break;
            }
            case 0x35: case 0x37: {                                                      /* SQI, SQD */
                if (s == 0x37) SETVI(it, v->vi[it & 15] - 1);
                float *m = QW(v->vi[it & 15]);
                for (int e = 0; e < 4; e++) if (dest & (8 >> e)) m[e] = v->vf[fs].f[e];
                if (s == 0x35) SETVI(it, v->vi[it & 15] + 1);
                break;
            }
            case 0x38: case 0x39: case 0x3a: {                                           /* DIV, SQRT, RSQRT */
                float a = fin(v->vf[fs].f[fsf]), b = fin(v->vf[ft].f[ftf]), q;
                if (s == 0x39) q = sqrtf(fabsf(b));
                else {
                    float d = s == 0x3a ? sqrtf(fabsf(b)) : b;
                    if (d == 0.0f) q = copysignf(FLT_MAX, (fbits(a) ^ fbits(b)) & 0x80000000u ? -1.0f : 1.0f);
                    else q = a / d;
                }
                if (r->q_busy) v->q = r->q_next;                /* a second DIV waits for the first */
                r->q_next = fout(q); r->q_due = r->t + (s == 0x3a ? 13 : 7); r->q_rdy = r->q_due; r->q_busy = 1;
                break;
            }
            case 0x3b: if (r->q_busy) { v->q = r->q_next; r->q_busy = 0; } break;    /* WAITQ */
            case 0x3c: SETVI(it, fbits(v->vf[fs].f[fsf]) & 0xffff); break;                /* MTIR */
            case 0x3d: if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].w[e] = (u32)(s32)(s16)v->vi[is & 15]; break;   /* MFIR */
            case 0x3e: {                                                                 /* ILWR */
                const u32 *m = (const u32 *)QW(v->vi[is & 15]);
                for (int e = 0; e < 4; e++) if (dest & (8 >> e)) { SETVI(it, m[e] & 0xffff); break; }
                break;
            }
            case 0x3f: {                                                                 /* ISWR */
                u32 *m = (u32 *)QW(v->vi[is & 15]);
                for (int e = 0; e < 4; e++) if (dest & (8 >> e)) m[e] = v->vi[it & 15];
                break;
            }
            case 0x40: case 0x41: {                                                      /* RNEXT, RGET */
                if (s == 0x40) {
                    u32 x = v->r, bit = ((x >> 4) ^ (x >> 22)) & 1;
                    v->r = 0x3f800000u | (((x << 1) | bit) & 0x7fffffu);
                }
                if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].w[e] = v->r;
                break;
            }
            case 0x42: v->r = 0x3f800000u | (fbits(v->vf[fs].f[fsf]) & 0x7fffffu); break;  /* RINIT */
            case 0x43: v->r = 0x3f800000u | ((v->r ^ fbits(v->vf[fs].f[fsf])) & 0x7fffffu); break;   /* RXOR */
            case 0x64: if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].f[e] = v->p; break;   /* MFP */
            case 0x68: SETVI(it, v->top); break;                                          /* XTOP */
            case 0x69: SETVI(it, v->itop); break;                                         /* XITOP */
            case 0x6c: if (v->n == 1) { r->kick = 1; r->kick_at = v->vi[is & 15] & 0x3ff; } break;  /* XGKICK */
            case 0x7b: if (r->p_busy) { v->p = r->p_next; r->p_busy = 0; } break;        /* WAITP */
            default:
                if (s >= 0x70 && s <= 0x7e) {                                            /* EFU */
                    float sv[4], lat; for (int e = 0; e < 4; e++) sv[e] = fin(v->vf[fs].f[e]);
                    float p = efu((int)s, sv, fsf, &lat);
                    if (r->p_busy) v->p = r->p_next;
                    r->p_next = fout(p); r->p_due = r->t + (u32)lat; r->p_busy = 1;
                } else LOG("VU%d: lower special %#x (%08x) at %04x not handled", v->n, s, w, r->pc);
            }
        }
    } else switch (op) {
        case 0x00: {                                                                     /* LQ */
            const float *m = QW(v->vi[is & 15] + imm11);
            if (ft) for (int e = 0; e < 4; e++) if (dest & (8 >> e)) v->vf[ft].f[e] = m[e];
            break;
        }
        case 0x01: {                                                                     /* SQ */
            float *m = QW(v->vi[it & 15] + imm11);
            for (int e = 0; e < 4; e++) if (dest & (8 >> e)) m[e] = v->vf[fs].f[e];
            break;
        }
        case 0x04: {                                                                     /* ILW */
            const u32 *m = (const u32 *)QW(v->vi[is & 15] + imm11);
            for (int e = 0; e < 4; e++) if (dest & (8 >> e)) { SETVI(it, m[e] & 0xffff); break; }
            break;
        }
        case 0x05: {                                                                     /* ISW */
            u32 *m = (u32 *)QW(v->vi[is & 15] + imm11);
            for (int e = 0; e < 4; e++) if (dest & (8 >> e)) m[e] = v->vi[it & 15];
            break;
        }
        case 0x08: case 0x09: {                                                          /* IADDIU, ISUBIU */
            u32 imm15 = ((w >> 10) & 0x7800) | (w & 0x7ff);
            SETVI(it, op == 0x08 ? v->vi[is & 15] + imm15 : v->vi[is & 15] - imm15);
            break;
        }
        case 0x10: SETVI(1, (flags_read(r, r->clip_h) & 0xffffff) == (w & 0xffffff)); break;          /* FCEQ */
        case 0x11: r->cur_clip = w & 0xffffff; r->clip_now = 1; break;                                 /* FCSET: visible at once */
        case 0x12: SETVI(1, (flags_read(r, r->clip_h) & w & 0xffffff) != 0); break;                    /* FCAND */
        case 0x13: SETVI(1, ((flags_read(r, r->clip_h) | w) & 0xffffff) == 0xffffff); break;           /* FCOR */
        case 0x14: case 0x15: case 0x16: case 0x17: {                                                  /* FSEQ FSSET FSAND FSOR */
            u32 imm12 = ((w >> 10) & 0x800) | (w & 0x7ff), st = flags_read(r, r->stat_h) & 0xfff;
            if (op == 0x14) SETVI(it, st == imm12);
            else if (op == 0x15) r->cur_stat = (r->cur_stat & 0x3f) | (imm12 & 0xfc0);
            else if (op == 0x16) SETVI(it, st & imm12);
            else SETVI(it, (st | imm12) == 0xfff);
            break;
        }
        case 0x18: SETVI(it, (flags_read(r, r->mac_h) & 0xffff) == v->vi[is & 15]); break;            /* FMEQ */
        case 0x1a: SETVI(it, flags_read(r, r->mac_h) & v->vi[is & 15]); break;                         /* FMAND */
        case 0x1b: SETVI(it, ((flags_read(r, r->mac_h) | v->vi[is & 15]) & 0xffff) == 0xffff); break;  /* FMOR */
        case 0x1c: SETVI(it, flags_read(r, r->clip_h) & 0xfff); break;                                 /* FCGET */
        case 0x20: case 0x21:                                                                          /* B, BAL */
            if (op == 0x21) SETVI(it, (r->pc + 16) / 8);
            *to = r->pc + 8 + imm11 * 8; taken = 1;
            break;
        case 0x24: case 0x25: {                                                                        /* JR, JALR */
            /* JR/JALR read the register as it is now: the old-value rule below is for the
               conditional branches only [verified 2026-11-18: TXR0's VU1 code at 0x340-0x350 does
               IAND vi5; IADDIU vi5, vi5, 45; JR vi5 into a table of B's at 0x168-0x1d8 (index
               (vi3 & 14) + 45); the old value (96, from 0x310) looped it at 0x300 forever. Its
               compiler leaves a spacer pair before every conditional branch on a fresh VI,
               never before JR. PCSX2's microVU agrees: its JR/JALR analysis doesn't use the
               VI-backup path its conditional branches use (read only, GPL, 2026-11-18)] */
            u32 target = (u32)v->vi[is & 15] * 8;
            if (op == 0x25) SETVI(it, (r->pc + 16) / 8);
            *to = target; taken = 1;
            break;
        }
        case 0x28: case 0x29: {                                                                        /* IBEQ, IBNE */
            u16 a = vi_branch(r, it & 15), b = vi_branch(r, is & 15);
            if ((a == b) == (op == 0x28)) { *to = r->pc + 8 + imm11 * 8; taken = 1; }
            break;
        }
        case 0x2c: case 0x2d: case 0x2e: case 0x2f: {                                                  /* IBLTZ IBGTZ IBLEZ IBGEZ */
            s16 a = (s16)vi_branch(r, is & 15);
            int c = op == 0x2c ? a < 0 : op == 0x2d ? a > 0 : op == 0x2e ? a <= 0 : a >= 0;
            if (c) { *to = r->pc + 8 + imm11 * 8; taken = 1; }
            break;
        }
        default: LOG("VU%d: lower %08x at %04x not handled", v->n, w, r->pc);
    }
    if (hist) vi_history(r, wrote_vi, old_vi, exempt_op(w));    /* a scheduled program (vuc.py) knows its own */
#undef SETVI
#undef QW
    return taken;
}
static inline __attribute__((always_inline)) int lower_body(Run *r, u32 w, u32 *to) { return lower_body_h(r, w, to, 1); }


/* one instruction pair, as the interpreter runs it; returns 1 when the program ends */
/* The interpreter's decoders: one out-of-line copy each. Translated programs (tools/vuc.py) call one
   small function per distinct instruction word instead (up_XXXXXXXX / lw_XXXXXXXX), each the body
   above with its word a constant, so clang folds the decoding away; inlining the bodies into every
   pair of one big program function had taken clang over 10 minutes. */
typedef void (*UpFn)(Run *r, Upper *u);
typedef int (*LwFn)(Run *r, u32 *to);
static __attribute__((noinline, unused)) void upper(Run *r, u32 w, Upper *u) { upper_body(r, w, u); }
static __attribute__((noinline, unused)) int lower(Run *r, u32 w, u32 *to) { return lower_body(r, w, to); }

/* vf_use per micro-memory pair, cached: a pair's register usage changes only when its instruction
   words do (MPG), so the key is the words themselves [profile 2026-11-30: vf_use was 5.7% of F&F's
   race]. One cache per VU per translation unit. */
static inline const VfUse *vf_use_cached(int n, u32 pc, u32 lo, u32 hi) {
    static VfUse cache[2][2048]; static u64 key[2][2048]; static u8 ok[2][2048];
    u32 i = (pc >> 3) & 2047; u64 k = (u64)hi << 32 | lo; n &= 1;
    if (!ok[n][i] || key[n][i] != k) { vf_use(&cache[n][i], lo, hi); key[n][i] = k; ok[n][i] = 1; }
    return &cache[n][i];
}
#ifdef VU_TRACE
/* tests/vu_prog_check --state: one line per pair, the same for translated and interpreted runs */
void vu_trace_line(const Run *r, u32 pc, u32 lo, u32 hi);
#endif
static inline __attribute__((always_inline)) int vu_pair(Run *r, u32 lo, u32 hi, u32 *pc, u32 *npc, int *ending, u32 mmask, UpFn upf, LwFn lwf, const VfUse *use) {
    VU *v = r->v;
#ifdef VU_TRACE
    vu_trace_line(r, *pc, lo, hi);
#endif
    r->pc = *pc;
    if (!use) use = vf_use_cached(v->n, *pc, lo, hi);           /* a translated program knows it: a constant */
    r->t = vu_issue(r, use, r->t + 1);
    vu_retire(r, use);
    q_tick(r);
    u32 clip_before = r->cur_clip;
    const int kick = r->kick; const u32 kick_at = r->kick_at;    /* the pair before kicked: after this one's stores */
    r->kick = 0;
    Upper u;
    if (upf) upf(r, &u); else upper(r, hi, &u);
    u32 to = 0; int taken = 0;
    if (hi & 0x80000000u) { v->i = bitsf(lo); vi_history(r, -1, 0, 0); }   /* I bit: the lower word is the I register */
    else taken = lwf ? lwf(r, &to) : lower(r, lo, &to);
    if (u.write) {
        float *d = u.acc ? v->acc.f : (u.fd ? v->vf[u.fd].f : NULL);
        if (d) for (int e = 0; e < 4; e++) if (u.dest & (8 >> e)) d[e] = u.res[e];
    }
    {   /* this pair's flags, stamped with its cycle (FCSET's at once); unchanged clip keeps its old stamp */
        u64 i = r->pair & 7, pi = (r->pair - 1) & 7;
        r->mac_h[i] = r->cur_mac; r->stat_h[i] = r->cur_stat; r->flag_ts[i] = r->t;
        r->clip_h[i] = r->cur_clip;
        r->clip_ts[i] = r->clip_now ? r->t - 4 : (r->cur_clip == clip_before && r->pair ? r->clip_ts[pi] : r->t);
        r->clip_now = 0;
    }
    if (kick) vu_kick(v, kick_at);
    r->pair++;
    if (*ending) { v->tpc = *npc; return 1; }
    if (hi & 0x40000000u) *ending = 1;                          /* E bit: one more pair (the delay slot) */
    *pc = *npc;
    *npc = taken ? (to & mmask) : ((*npc + 8) & mmask);
    return 0;
}

/* translated programs (gen/vu_progs.c, tools/vuc.py): run() returns 0 if pc isn't one of its
   pairs, else runs to the end (leaving its code through vu_interp_from) */
/* a routine the game swaps in behind a program (config VU1_OVERLAYS): its place in micro memory and its code */
typedef struct VuOver { u32 at, size; const u32 *code; } VuOver;
typedef struct VuProg { u32 start, size; u64 hash; int (*run)(Run *r, u32 pc); const VuOver *over; int nover; } VuProg;
u32 vu_over(u32 addr);                  /* which of the current program's overlays is loaded at addr, from 1; 0: none it knows */
void vu_over_find(const VuProg *p);     /* looks at micro memory for them; vu1.c does it before the first run after an upload */
void vu_interp_from(Run *r, u32 pc, u32 npc, int ending);

/* ---- Scheduled programs (tools/vuc.py schedule()). A run starts with nothing pending (vu_run_begin), and when
   each result, flag, Q and P is ready depends only on the pairs run before, so vuc.py follows every
   path from every entry and writes code per (pair, pipeline state): no ready times are kept. */
static inline void vu_put(VU *v, const Upper *u) {
    if (!u->write) return;               /* CLIP and NOP leave the rest unset */
    float *d = u->acc ? v->acc.f : (u->fd ? v->vf[u->fd].f : NULL);
    if (d) for (int e = 0; e < 4; e++) if (u->dest & (8 >> e)) d[e] = u->res[e];
}
/* the pipeline state where a scheduled program leaves for code it didn't foresee (a computed jump): what is
   still pending, as cycles from now; ages of the flag writes, newest first, the last being one any read sees */
typedef struct VuSt { u8 nv, ni, q_rdy, q_due, p_rdy, p_due, nm, nc, vreg; struct { u8 l, c; } vf[96]; struct { u8 r, c; } vi[8]; u8 fa[5], ca[5]; } VuSt;
/* a run that started at, or jumped (from != to) to, an address its scheduled program has no code for: counted for PS2_GS_STATS (vu1.c) */
void vu_miss(u64 hash, u32 from, u32 to);
static __attribute__((noinline, unused)) void vu_leave(Run *r, const VuSt *s, u32 t, long steps, const u32 *m, const u32 *st, const u32 *c, u16 vo) {
    memset(r->vf_rdy, 0, sizeof r->vf_rdy); memset(r->vi_rdy, 0, sizeof r->vi_rdy);
    for (int i = 0; i < s->nv; i++) r->vf_rdy[s->vf[i].l >> 2][s->vf[i].l & 3] = t + s->vf[i].c;
    for (int i = 0; i < s->ni; i++) r->vi_rdy[s->vi[i].r] = t + s->vi[i].c;
    r->q_rdy = t + s->q_rdy; r->q_due = t + s->q_due; r->p_rdy = t + s->p_rdy; r->p_due = t + s->p_due;
    r->t = t; r->steps += steps; r->pair = 16; r->clip_now = 0;
    for (int k = 1; k <= 8; k++) {
        int i = (16 - k) & 7, a = k <= s->nm ? k - 1 : s->nm - 1, b = k <= s->nc ? k - 1 : s->nc - 1;
        r->mac_h[i] = a ? m[a] : r->cur_mac; r->stat_h[i] = a ? st[a] : r->cur_stat; r->flag_ts[i] = t - (a == s->nm - 1 ? 8 : s->fa[a]);
        r->clip_h[i] = b ? c[b] : r->cur_clip; r->clip_ts[i] = t - (b == s->nc - 1 ? 8 : s->ca[b]);
    }
    for (int k = 0; k < 4; k++) { r->h_reg[k] = -1; r->h_exempt[k] = 0; }
    if (s->vreg) { r->h_reg[0] = s->vreg; r->h_old[0] = vo; }
}

static inline void vu_run_begin(Run *r, VU *v) {
    memset(r, 0, sizeof *r);
    r->v = v; for (int k = 0; k < 4; k++) r->h_reg[k] = -1;
    r->t = 16;                                                  /* flags from before the run read as set long ago */
    r->cur_mac = v->mac; r->cur_stat = v->status; r->cur_clip = v->clip;
    for (int k = 0; k < 8; k++) { r->mac_h[k] = v->mac; r->stat_h[k] = v->status; r->clip_h[k] = v->clip; }
}
static inline void vu_run_end(Run *r, VU *v) {
    if (r->kick) { r->kick = 0; vu_kick(v, r->kick_at); }      /* a kick in the last pair */
    if (r->q_busy) v->q = r->q_next;
    if (r->p_busy) v->p = r->p_next;
    v->mac = r->cur_mac; v->status = r->cur_stat; v->clip = r->cur_clip;
}
