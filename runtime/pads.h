#pragma once
/* Controllers for the PS2 games (pads.c): every connected controller, by the rules in
   the ports' goals, "Every controller works". The keyboard and test scripts are merged on
   top by the caller (video.c). 2026-11-18. */
#include <stdint.h>

/* Once, after SDL is up (or headless). Opens the gamepad subsystem; a headless run opens it only
   when PS2_VPADS is set, and then takes only its own virtual pads. */
void pads_init(int headless);
/* Once per VBLANK, before pads_read: picks up controllers plugged in or out, runs PS2_VPADS. */
void pads_tick(uint64_t vblank);
/* One port's state. buttons in pad.h's bit order (bit set = pressed: 0 Select, 1 L3, 2 R3, 3 Start,
   4 Up, 5 Right, 6 Down, 7 Left, 8 L2, 9 R2, 10 L1, 11 R1, 12 Triangle, 13 Circle, 14 Cross,
   15 Square); sticks rx, ry, lx, ly with 128 = centre; pressure in pad.h's order (right, left, up,
   down, triangle, circle, cross, square, L1, R1, L2, R2). Returns 1 if the port has a controller.
   With one player every controller drives port 0 (merged: buttons held on any, each stick from the
   controller pushing it furthest); port 1 then reads as unplugged. */
int pads_read(int port, uint16_t *buttons, uint8_t sticks[4], uint8_t pressure[12]);
/* PADS_PEDALS=1: how a game wants a trigger's pull (0-255; brake 1 = Square, 0 = Cross) as button
   pressure. Games often count a light press as full, so a game whose curve is known undoes it here and the
   trigger's whole travel counts. NULL (default): the pull itself. */
extern uint8_t (*pads_pedal_curve)(int brake, int pull);
/* a stick reading (-32768..32767 each axis) stretched from the pad's round gate to a console pad's square one */
void pads_square(int *x, int *y);
/* Split screen: n players (1 or 2). Going to 2 gives each used controller (one that has pressed a
   button or pushed a stick: a handheld's silent extra devices never take a slot) its slot in the order
   the computer lists them, tied to that controller's identity: unplugging one doesn't move the
   others, a late one takes the first free slot, an unplugged one's slot waits for it. Back to 1:
   every controller drives port 0 again. */
void pads_set_players(int n);
/* Rumble on every controller of that port (0..65535 each motor), for duration_ms. */
void pads_rumble(int port, uint16_t small, uint16_t large, uint32_t duration_ms);
