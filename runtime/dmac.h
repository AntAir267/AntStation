#pragma once
#include "ee.h"
int dmac_channel(u32 off);
void dmac_start(u8 *ee_regs, int ch);
/* devices fed by DMA (gs.c / vif.c / ipu.c; stubs for now) */
void vif_write(int n, const u32 *words, u32 count);
void gif_write_path3(const u8 *qw, u32 qwc);
void ipu_in(const u8 *qw, u32 qwc);
void ipu_out(u8 *qw, u32 qwc);
