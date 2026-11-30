/* SPU2 (spu2.c): the PS2's sound chip as the IOP core's modules drive it. Output is 48 kHz 16-bit stereo:
   to an SDL3 audio stream when a window is up, and to a WAV file when PS2_SPU2_WAV=path is set (headless
   checks). Internal functions are in iopcore.h. */
#pragma once
#include "ee.h"

typedef struct Spu2Stats {
    u64 frames;              /* stereo samples made */
    u64 key_ons, key_offs, upload_bytes, adma_bytes;
    u32 peak;                /* largest |sample| out */
    double sum_squares;      /* for RMS: sum of sample^2 over both channels */
} Spu2Stats;

const Spu2Stats *spu2_stats(void);
/* every batch of output samples (interleaved L/R) also goes here when set (tests) */
extern void (*g_spu2_sink)(const s16 *samples, u32 frames);
