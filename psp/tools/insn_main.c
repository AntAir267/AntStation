/* Runs insntest.py's native.c with the same states and memory as test.elf, writing the same records. */
#define _GNU_SOURCE
#include "cpu.h"
#include <asm/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
extern const u32 NTESTS, test_words[]; extern const unsigned char test_state[];
typedef void (*tf)(CPU *); extern const tf test_fn[];
void guest_syscall(CPU *c, u32 pc) {} void guest_break(CPU *c, u32 pc, u32 code) {}
void guest_unimpl(u32 pc, u32 w) { fprintf(stderr, "unimplemented %08x\n", w); exit(1); }
void guest_felloff(u32 pc) { exit(1); }
static u8 *rd(const char *dir, const char *n, size_t *sz) { char p[512]; snprintf(p, 512, "%s/%s", dir, n); FILE *f = fopen(p, "rb"); fseek(f, 0, 2); *sz = ftell(f); rewind(f); u8 *b = malloc(*sz); fread(b, 1, *sz, f); fclose(f); return b; }
int main(int argc, char **argv) {
    u8 *M = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    mprotect(M + 0x08000000, 0x02000000, PROT_READ | PROT_WRITE);
    syscall(SYS_arch_prctl, ARCH_SET_GS, M);
    size_t ds, bs; u8 *data = rd(argv[1], "data.bin", &ds), *buf = rd(argv[1], "buf.bin", &bs);
    memcpy(M + 0x09000000, buf, bs);
    FILE *o = fopen(argv[2], "wb");
    static CPU c;
    for (u32 t = 0; t < NTESTS; t++) {
        const u8 *st = data + test_state[t] * 1024;
        u32 *w = (u32 *)st;
        for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) c.vi[mc + i * 32] = w[mc * 4 + i];
        memcpy(c.fi, st + 512, 128);
        memcpy(c.r, st + 640, 128);
        c.r[27] = 0x08f00000 + 0x4000;
        memcpy(&c.hi, st + 768, 4); memcpy(&c.lo, st + 772, 4);
        u32 fcr; memcpy(&fcr, st + 776, 4); c.fcr31 = fcr; c.fcc = (fcr >> 23) & 1;
        memcpy(&c.vc[3], st + 780, 4);
        test_fn[t](&c);
        u32 rec[196];
        for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) rec[mc * 4 + i] = c.vi[mc + i * 32];
        memcpy(rec + 128, c.fi, 128);
        memcpy(rec + 160, c.r, 128); rec[160] = 0; rec[160 + 27] = 0;
        rec[192] = c.hi; rec[193] = c.lo; rec[194] = CFC1(&c, 31); rec[195] = c.vc[3];
        fwrite(rec, 4, 196, o);
    }
    fclose(o);
    return 0;
}
