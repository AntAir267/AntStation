/* Devices not written yet: they accept DMA data and count it, so the game's transfers finish. */
#include "kernel.h"
#include "dmac.h"

static u64 counts[4];
void ipu_in(const u8 *qw, u32 qwc) { (void)qw; counts[3] += qwc; }
void ipu_out(u8 *qw, u32 qwc) { (void)qw; (void)qwc; }
void devstub_report(void) {
    LOG("IPU so far: %llu qwords", (unsigned long long)counts[3]);
}
