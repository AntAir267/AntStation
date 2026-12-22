/* What the IOP core needs from the EE side of the toolkit, for tests that run it alone (no EE game):
   IOP memory and its allocator (sif.c's in a game), a fake EE memory, the SIF hooks (packets to the EE are
   collected in a queue), a virtual clock and the log. Include in exactly one test file. */
#pragma once
#include <stdarg.h>
#include "iopcore.h"
#include "spu2.h"

u8 g_iop_ram[0x200000];
static u32 stub_alloc_ptr = 0x00080000;
void iop_alloc_reset(void) { stub_alloc_ptr = 0x00080000; }
u32 iop_alloc(u32 size) {
    u32 a = stub_alloc_ptr;
    stub_alloc_ptr = (stub_alloc_ptr + size + 63) & ~63u;
    if (stub_alloc_ptr > 0x200000) { fprintf(stderr, "IOP memory full\n"); exit(1); }
    return a;
}

static u8 *stub_ee_ram;                 /* 32 MB */
void *guest_ptr(u32 a) {
    if (!stub_ee_ram) stub_ee_ram = calloc(1, 32u << 20);
    a &= 0x1FFFFFFFu;
    return a < (32u << 20) ? stub_ee_ram + a : NULL;
}
void sif_ee_write(u32 ee_addr, const void *src, u32 size) { u8 *p = guest_ptr(ee_addr); if (p && (ee_addr & 0x1FFFFFFF) + size <= (32u << 20)) memcpy(p, src, size); }

/* IOP -> EE packets, kept for the test to read */
typedef struct StubPacket { u32 size; u8 b[128]; } StubPacket;
static StubPacket stub_out[4096];
static int stub_out_n;
void sif_ee_send(const void *pkt, u32 size) {
    if (stub_out_n < 4096) { stub_out[stub_out_n].size = size; memcpy(stub_out[stub_out_n].b, pkt, size < 128 ? size : 128); stub_out_n++; }
}
void sif_ee_packet(const u32 pkt[8]) { sif_ee_send(pkt, 32); }

static u32 stub_rpc_sids[64], stub_cmd_cids[64];
static int stub_n_sids, stub_n_cids;
void sif_route_rpc(u32 sid) { if (stub_n_sids < 64) stub_rpc_sids[stub_n_sids++] = sid; }
void sif_route_cmd(u32 cid) { if (stub_n_cids < 64) stub_cmd_cids[stub_n_cids++] = cid; }

static u64 stub_now_us;
u64 k_now_us(void) { return stub_now_us; }

int g_log_level = 1;
int g_vclock;                       /* kernel.c's PS2_VCLOCK switch: off (the wall clock's catch-up cap applies) */
static FILE *stub_log;
void log_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stub_log ? stub_log : stderr, fmt, ap);
    fputc('\n', stub_log ? stub_log : stderr);
    va_end(ap);
}
_Noreturn void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}
