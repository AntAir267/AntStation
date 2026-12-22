/* VU0 macro-mode operations the translator doesn't write out itself (tools/eec.py VU0_MACRO): the integer ALU, loads and stores of VU0
   data memory, MTIR/MFIR, the random register and calls into VU0 micro programs. Written from the VU User's Manual's instruction
   descriptions; the same results as vu_ops.h's micro-mode ones. The macro registers live in the CPU (c->vf, c->vi). */
#include <string.h>
#include "kernel.h"
#include "vu.h"

enum { VI_STATUS = 16, VI_MAC = 17, VI_CLIP = 18, VI_R = 20, VI_I = 21, VI_Q = 22, VI_CMSAR0 = 27 };

static void set_vi(CPU *c, u32 n, u32 v) { if (n &= 15) c->vi[n] = v & 0xffff; }
static u32 *qword(CPU *c, u32 n) { return (u32 *)(g_vu[0].data + (c->vi[n & 15] & 0xffu) * 16u); }     /* 4 KB, wrapping */

/* a micro program on the macro registers: in, run to its end, out */
static void micro(CPU *c, u32 pc) {
    VU *v = &g_vu[0];
    memcpy(v->vf, c->vf, sizeof v->vf);
    v->acc = c->vacc;
    for (int i = 0; i < 16; i++) v->vi[i] = (u16)c->vi[i];
    v->status = c->vi[VI_STATUS]; v->mac = c->vi[VI_MAC]; v->clip = c->vi[VI_CLIP]; v->r = c->vi[VI_R];
    memcpy(&v->i, &c->vi[VI_I], 4); memcpy(&v->q, &c->vi[VI_Q], 4);
    vu_run(0, pc & (v->micro_size - 1));
    memcpy(c->vf, v->vf, sizeof v->vf);
    c->vacc = v->acc;
    for (int i = 0; i < 16; i++) c->vi[i] = v->vi[i];
    c->vi[VI_STATUS] = v->status; c->vi[VI_MAC] = v->mac; c->vi[VI_CLIP] = v->clip; c->vi[VI_R] = v->r;
    memcpy(&c->vi[VI_I], &v->i, 4); memcpy(&c->vi[VI_Q], &v->q, 4);
}

void vu0_macro(CPU *c, u32 w) {
    const u32 dest = (w >> 21) & 15, ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, fsf = dest & 3, f = w & 63;
    const u32 a = c->vi[fs & 15] & 0xffff, b = c->vi[ft & 15] & 0xffff;
#define LANES for (u32 e = 0; e < 4; e++) if (dest & (8u >> e))
    if (f < 0x3c) switch (f) {
    case 0x30: set_vi(c, fd, a + b); return;                              /* VIADD id, is, it */
    case 0x31: set_vi(c, fd, a - b); return;                              /* VISUB */
    case 0x32: set_vi(c, ft, a + (u32)((s32)(fd << 27) >> 27)); return;   /* VIADDI it, is, imm5 */
    case 0x34: set_vi(c, fd, a & b); return;                              /* VIAND */
    case 0x35: set_vi(c, fd, a | b); return;                              /* VIOR */
    case 0x38: micro(c, ((w >> 6) & 0x7fff) * 8); return;                 /* VCALLMS imm15 */
    case 0x39: micro(c, (c->vi[VI_CMSAR0] & 0xffff) * 8); return;         /* VCALLMSR vi27 */
    }
    else switch ((w & 3) | ((w >> 4) & 0x7c)) {
    case 0x34: { const u32 *m = qword(c, fs); if (ft) LANES c->vf[ft].w[e] = m[e]; set_vi(c, fs, a + 1); return; }      /* VLQI ft, (is++) */
    case 0x35: { u32 *m = qword(c, ft); LANES m[e] = c->vf[fs].w[e]; set_vi(c, ft, b + 1); return; }                    /* VSQI fs, (it++) */
    case 0x36: { set_vi(c, fs, a - 1); const u32 *m = qword(c, fs); if (ft) LANES c->vf[ft].w[e] = m[e]; return; }      /* VLQD ft, (--is) */
    case 0x37: { set_vi(c, ft, b - 1); u32 *m = qword(c, ft); LANES m[e] = c->vf[fs].w[e]; return; }                    /* VSQD fs, (--it) */
    case 0x3c: set_vi(c, ft, c->vf[fs].w[fsf]); return;                                                                /* VMTIR it, fs.fsf */
    case 0x3d: if (ft) LANES c->vf[ft].w[e] = (u32)(s32)(s16)a; return;                                                /* VMFIR ft, is */
    case 0x3e: { const u32 *m = qword(c, fs); LANES { set_vi(c, ft, m[e]); break; } return; }                          /* VILWR it, (is) */
    case 0x3f: { u32 *m = qword(c, fs); LANES m[e] = b; return; }                                                      /* VISWR it, (is) */
    case 0x40: { const u32 x = c->vi[VI_R]; c->vi[VI_R] = 0x3f800000u | (((x << 1) | (((x >> 4) ^ (x >> 22)) & 1)) & 0x7fffffu); }   /* VRNEXT */
        /* fall through */
    case 0x41: if (ft) LANES c->vf[ft].w[e] = c->vi[VI_R]; return;                                                     /* VRGET */
    case 0x42: c->vi[VI_R] = 0x3f800000u | (c->vf[fs].w[fsf] & 0x7fffffu); return;                                     /* VRINIT R, fs.fsf */
    case 0x43: c->vi[VI_R] = 0x3f800000u | ((c->vi[VI_R] ^ c->vf[fs].w[fsf]) & 0x7fffffu); return;                      /* VRXOR */
    }
#undef LANES
    fatal("VU0 macro word %08x not known", w);
}
