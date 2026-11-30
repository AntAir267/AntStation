/* PS1 layer, stage 1: a stand-in GTE with plain registers, so translated code links and the instruction check can
   compare moves to and from COP2. Commands only count.
   Stage 2 replaces this file with gte.c (ported from RecompOne's Gte.cs, MIT; ps1/DESIGN.md). Our own code. */
#include "cpu.h"

u32 gte_commands;

u32 gte_read_data(CPU *c, int r) { return c->gte_d[r & 31]; }
u32 gte_read_ctrl(CPU *c, int r) { return c->gte_c[r & 31]; }
void gte_write_data(CPU *c, int r, u32 v) { c->gte_d[r & 31] = v; }
void gte_write_ctrl(CPU *c, int r, u32 v) { c->gte_c[r & 31] = v; }
void gte_command(CPU *c, u32 cmd) { (void)c; (void)cmd; gte_commands++; }
