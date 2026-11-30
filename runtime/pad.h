#pragma once
#include "ee.h"
/* One DualShock 2's state as the game sees it. buttons: PS2 bit order (bit set = pressed):
   0 Select, 1 L3, 2 R3, 3 Start, 4 Up, 5 Right, 6 Down, 7 Left, 8 L2, 9 R2, 10 L1, 11 R1,
   12 Triangle, 13 Circle, 14 Cross, 15 Square. Sticks 0..255 (128 = centre). Pressure order:
   right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2. */
typedef struct PadState { int connected; u16 buttons; u8 lx, ly, rx, ry; u8 pressure[12]; } PadState;
void pad_set_state(int port, const PadState *s);
void pad_vsync(void);
