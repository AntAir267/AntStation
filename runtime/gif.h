/* GIF: the three paths into the GS (gif.c). All calls are synchronous and in order; each path keeps
   its packet state, so a packet may continue across calls (PATH2, PATH3).

   Adapted in part from ps2-native-recomp (runtime/src/gs/gif.hpp), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp). */
#pragma once
#include "ee.h"

/* PATH1, VU1 XGKICK: GIF tags from VU1 data memory (16 KB) from qword qw_addr, wrapping at 1024
   qwords, until the packet whose tag has EOP has had all its data. */
void gif_path1(const u8 *vu1_mem, u32 qw_addr);
/* PATH2, VIF1 DIRECT/DIRECTHL: whole qwords */
void gif_path2(const u8 *qw, u32 qwc);
/* PATH3, the GIF DMA channel (and GIF FIFO writes) */
void gif_write_path3(const u8 *qw, u32 qwc);
/* VIF1 MSKPATH3: stored, no effect yet (PATH3 data is never held back) */
void gif_mask_path3(int on);
/* GS -> EE readback (TRXDIR = 1): fills qwc qwords, returns how many carried pixel data */
u32 gif_read_local(u8 *dst, u32 qwc);
void gif_reset(void);
