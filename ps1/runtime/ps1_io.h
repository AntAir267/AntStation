/* PS1 layer: the part of the runtime's shared interface that needs no CPU type, for spu.c (which compiles
   runtime/spu2.c's voice core in, and with it the PS2 headers' own CPU type). ps1.h includes it. Our own code. */
#pragma once
#include <stdint.h>
#include <stdio.h>

enum { EV_VBLANK, EV_TIMER, EV_CDROM, EV_DMA, EV_SPU, EV_SIO, EV_MDEC, EV_STOP, EV_COUNT };
enum { IRQ_VBLANK = 0, IRQ_GPU = 1, IRQ_CDROM = 2, IRQ_DMA = 3, IRQ_T0 = 4, IRQ_T1 = 5, IRQ_T2 = 6, IRQ_SIO0 = 7,
       IRQ_SIO1 = 8, IRQ_SPU = 9, IRQ_PIO = 10 };
void sched_at(int ev, int64_t when);     /* when <= 0: off */
void irq_raise(int n);
int64_t ps1_now(void);                   /* CPU cycles (33.8688 MHz) */
extern int64_t sched_due;                /* when the event now running was due (hw.c): periodic events count from it */
void ps1_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *ps1_genv(const char *name);
extern int ps1_headless;

/* spu.c: the SPU (one SPU2 core of runtime/spu2.c behind the PS1 register map) */
void spu_init(void);
uint32_t spu_read(uint32_t a, int size);
void spu_write(uint32_t a, uint32_t v, int size);
void spu_dma_write(uint32_t w);
uint32_t spu_dma_read(void);
void spu_event(void);
void spu_set_wav(const char *path);
void spu_cd_push(int16_t l, int16_t r);  /* one 44.1 kHz stereo frame of CD audio (XA, after the CD volume matrix) */
void spu_stats(FILE *f);
void spu_close(void);
