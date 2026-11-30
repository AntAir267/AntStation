#pragma once
#include "mem.h"
#include <stdio.h>
#include <stdlib.h>

extern int g_log_level;
void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) log_line(__VA_ARGS__)
#define TRACE(...) do { if (g_log_level > 1) LOG(__VA_ARGS__); } while (0)
_Noreturn void fatal(const char *fmt, ...);

#define A0 ((u32)c->r[4].d[0])
#define A1 ((u32)c->r[5].d[0])
#define A2 ((u32)c->r[6].d[0])
#define A3 ((u32)c->r[7].d[0])
#define T0 ((u32)c->r[8].d[0])
#define T1 ((u32)c->r[9].d[0])
#define RET(v) (c->r[2].d[0] = SX32((u32)(v)))

/* kernel.c */
void k_init(u32 entry);
_Noreturn void k_run(void);
CPU *k_cur_cpu(void);
void k_irq_raise(int cause);          /* INTC cause (0 GS, 1 SBUS, 2 VBLANK start, 3 VBLANK end, ...) */
void k_dmac_raise(int ch);
void k_poll(void);                    /* deliver due events (called from hardware polls) */
u64 k_now_us(void);

/* hw.c */
void hw_init(void);
void hw_tick(u64 now_us);
void hw_set_crt(u32 interlace, u32 mode, u32 field);
u32 hw_gs_imr(void);
void hw_set_gs_imr(u32 v);
u32 k_intc_mask(void);
u32 k_intc_stat(void);
void k_intc_ack(u32 bits);

/* sif.c: the EE side's link to the I/O processor (HLE) */
u32 sif_set_dma(u32 list, u32 count);
s32 sif_dma_stat(u32 id);
void sif_set_reg(u32 reg, u32 v);
u32 sif_get_reg(u32 reg);
