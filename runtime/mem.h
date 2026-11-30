#pragma once
#include "ee.h"

#define RAM_SIZE 0x02000000u
#define SPR_BASE 0x70000000u
#define SPR_SIZE 0x4000u

extern u8 *g_mem, *g_ram, *g_spr;
void mem_init(void);
void mem_bind_thread(void);
void *guest_ptr(u32 a);     /* host pointer for RAM/scratchpad addresses, NULL otherwise */
