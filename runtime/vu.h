/* The vector units' state and memory (VU0: 4 KB micro + 4 KB data; VU1: 16 KB + 16 KB), shared by
   vif.c (which fills them), vu1.c (which runs micro programs) and hw.c (EE access at
   0x11000000: VU0 micro, 0x11004000 VU0 data, 0x11008000 VU1 micro, 0x1100c000 VU1 data). */
#pragma once
#include "ee.h"

typedef struct VU {
    Q vf[32];                   /* vf0 = (0, 0, 0, 1), never written */
    Q acc;
    u16 vi[16];                 /* vi0 = 0 */
    float q, p, i;              /* DIV/SQRT result, EFU result, I register */
    u32 r;                      /* random register (23-bit mantissa) */
    u32 status, mac, clip;
    u8 *micro, *data;
    u32 micro_size, data_size;  /* bytes: 4096 / 16384 */
    u32 tpc;                    /* where MSCNT continues (byte address in micro memory) */
    u32 top, itop;              /* VIF1 TOP / ITOP, read by XTOP / XITOP */
    int n;                      /* 0 or 1 */
} VU;

extern VU g_vu[2];
void vu_init(void);
/* run a micro program from a byte address in micro memory until it ends (E bit) */
void vu_run(int n, u32 pc);
/* a micro program was uploaded (MPG) over [addr, addr + size) */
void vu_micro_written(int n, u32 addr, u32 size);
u8 *vu_mem_ptr(u32 phys);       /* 0x11000000-0x1100ffff -> host pointer, or NULL */
