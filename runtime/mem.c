/* Guest address space: a 4 GB reservation reached through the GS segment (runtime/ee.h).

   Main RAM (32 MB, one memfd) is mapped at every address the game can use for it: 0x00000000
   (cached), 0x20000000 (uncached), 0x30000000 (uncached accelerated), 0x80000000 (kseg0) and
   0xa0000000 (kseg1). Scratchpad (16 KB) at 0x70000000. Everything else stays unmapped, so a
   stray access faults instead of reading garbage. Hardware registers never reach the GS
   segment: the RD/WR macros send them to hw_read/hw_write. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <asm/prctl.h>
#include <sys/syscall.h>
#include "mem.h"

u8 *g_mem;          /* host address of guest address 0 */
u8 *g_ram;          /* = g_mem; RAM at guest 0 */
u8 *g_spr;          /* scratchpad */

static const u32 ram_views[] = { 0x00000000, 0x20000000, 0x30000000, 0x80000000, 0xa0000000 };

static void map_at(u32 guest, size_t size, int fd) {
    void *p = mmap(g_mem + guest, size, PROT_READ | PROT_WRITE,
                   MAP_FIXED | (fd >= 0 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS), fd, 0);
    if (p == MAP_FAILED) { perror("mem: mmap"); exit(1); }
}

void mem_init(void) {
    g_mem = mmap(NULL, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g_mem == MAP_FAILED) { perror("mem: reserve"); exit(1); }
    int fd = memfd_create("ps2-ram", 0);
    if (fd < 0 || ftruncate(fd, RAM_SIZE) < 0) { perror("mem: memfd"); exit(1); }
    for (unsigned i = 0; i < sizeof ram_views / sizeof *ram_views; i++)
        map_at(ram_views[i], RAM_SIZE, fd);
    map_at(SPR_BASE, SPR_SIZE, -1);
    g_ram = g_mem;
    g_spr = g_mem + SPR_BASE;
    mem_bind_thread();
}

/* The GS base is per host thread: call this on every thread that runs guest code. */
void mem_bind_thread(void) {
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)g_mem) != 0) { perror("mem: ARCH_SET_GS"); exit(1); }
}

void *guest_ptr(u32 a) {
    for (unsigned i = 0; i < sizeof ram_views / sizeof *ram_views; i++)
        if (a - ram_views[i] < RAM_SIZE) return g_mem + a;
    if (a - SPR_BASE < SPR_SIZE) return g_mem + a;
    return NULL;
}
