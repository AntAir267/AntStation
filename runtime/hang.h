/* The hang watch shared by the PS2, PSP and PS1 layers (hang.c). */
#ifndef ANTSTATION_HANG_H
#define ANTSTATION_HANG_H
#include <stdint.h>
void hang_start(void);               /* once, before the game runs */
/* every VBLANK, on the game's thread: a number that changes when the game drew or showed something */
void hang_progress(uint64_t drawn);
#endif
