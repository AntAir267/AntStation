/* Native side of tools/fntest.py: runs translated guest functions with the same states and memory as
   the PSP driver, one test at a time from a pristine image. Hand-written (audit: not generated).
     fn_native DIR probe  OUT.txt             every function x state: did it finish, how long, what it dirtied
     fn_native DIR run    KEEP.txt OUT.bin    the kept tests, writing the records the PSP driver writes
     fn_native DIR lockstep KEEP.txt PSP.bin OUT.txt   (built with FN_TRACE) instruction by instruction */
#define _GNU_SOURCE
#include "cpu.h"
#include <asm/prctl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>
#include <x86intrin.h>
#include "fn_tab.h"

static sigjmp_buf jb;
static volatile int armed;
enum { OK, SEGV, TIMEOUT, UNIMPLD, FELL, RA_CHANGED, FPE };
void guest_syscall(CPU *c, u32 pc) { siglongjmp(jb, UNIMPLD); }
void guest_break(CPU *c, u32 pc, u32 code) { siglongjmp(jb, UNIMPLD); }
void guest_unimpl(u32 pc, u32 w) { siglongjmp(jb, UNIMPLD); }
void guest_felloff(u32 pc) { siglongjmp(jb, FELL); }
guest_fn_t guest_fn_slow(u32 a) { siglongjmp(jb, UNIMPLD); }
const u32 guest_text_start = 0, guest_text_end = 0; const guest_fn_t guest_table[1] = {0};
static void on_sig(int s) {
    if (!armed) { static const char m[] = "signal outside a test\n"; write(2, m, sizeof m - 1); _exit(3); }
    armed = 0;
    siglongjmp(jb, s == SIGSEGV || s == SIGBUS ? SEGV : s == SIGALRM ? TIMEOUT : FPE);
}

/* ---- MD5 (RFC 1321), the same digest PPSSPP's sceKernelUtilsMd5Digest gives */
static const u32 MD5K[64] = {
0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
static const u8 MD5S[64] = {7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
static void md5_block(u32 h[4], const u8 *p) {
    u32 a = h[0], b = h[1], cc = h[2], d = h[3];
    const u32 *m = (const u32 *)p;
    for (int i = 0; i < 64; i++) {
        u32 f; int g;
        if (i < 16) { f = (b & cc) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) & 15; }
        else { f = cc ^ (b | ~d); g = (7 * i) & 15; }
        u32 t = d; d = cc; cc = b;
        u32 x = a + f + MD5K[i] + m[g];
        b = b + ((x << MD5S[i]) | (x >> (32 - MD5S[i])));
        a = t;
    }
    h[0] += a; h[1] += b; h[2] += cc; h[3] += d;
}
static void md5(const u8 *p, size_t n, u32 out[4]) {
    u32 h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    size_t i = 0;
    for (; i + 64 <= n; i += 64) md5_block(h, p + i);
    u8 t[128] = {0};
    size_t r = n - i;
    memcpy(t, p + i, r);
    t[r] = 0x80;
    size_t tl = r < 56 ? 64 : 128;
    u64 bits = (u64)n * 8;
    memcpy(t + tl - 8, &bits, 8);
    md5_block(h, t);
    if (tl == 128) md5_block(h, t + 64);
    memcpy(out, h, 16);
}

/* ---- files and memory */
static u8 *M, *image, *states, *scratch[NSTATES], *datam[NDATA], *state_data[NSTATES];
static u8 *rd(const char *dir, const char *n) {
    char p[512]; snprintf(p, 512, "%s/%s", dir, n);
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, 2); size_t s = ftell(f); rewind(f);
    u8 *b = malloc(s); if (fread(b, 1, s, f) != s) exit(2);
    fclose(f);
    return b;
}
static void reset_mem(int st) {
    memcpy(M + DATA_START, state_data[st], DATA_END - DATA_START);
    memcpy(M + SCRATCH, scratch[st], SCRATCH_SIZE);
}
static CPU c;
static void load_state(int st) {
    const u8 *b = states + st * STATE_SIZE;
    const u32 *w = (const u32 *)b;
    memset(&c, 0, sizeof c);
    for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) c.vi[mc + i * 32] = w[mc * 4 + i];
    memcpy(c.fi, b + 512, 128);
    memcpy(c.r, b + 640, 128);
    c.r[0] = 0; c.r[27] = KBASE; c.r[31] = RET_ADDR;
    memcpy(&c.hi, b + 768, 4); memcpy(&c.lo, b + 772, 4);
    u32 fcr; memcpy(&fcr, b + 776, 4); c.fcr31 = fcr; c.fcc = (fcr >> 23) & 1;
    memcpy(&c.vc[3], b + 780, 4);
}
/* Returns a status; *cyc is the cycles spent in the guest function. */
static int run_one(int fi, int st, u64 *cyc) {
    reset_mem(st);
    load_state(st);
    int r = sigsetjmp(jb, 0);
    if (r) { armed = 0; struct itimerval off = {{0,0},{0,0}}; setitimer(ITIMER_REAL, &off, 0); return r; }
    struct itimerval it = {{0,0},{0,50000}};
    armed = 1;
    setitimer(ITIMER_REAL, &it, 0);
    u64 t0 = __rdtsc();
    FN[fi].fn(&c);
    u64 t1 = __rdtsc();
    armed = 0;
    struct itimerval off = {{0,0},{0,0}};
    setitimer(ITIMER_REAL, &off, 0);
    *cyc = t1 - t0;
    return c.r[31] == RET_ADDR ? OK : RA_CHANGED;
}

static void make_record(u32 *rec, u32 id) {
    rec[0] = id; rec[1] = 0; rec[2] = 0; rec[3] = 0;
    u32 *g = rec + 4;
    for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) g[mc * 4 + i] = c.vi[mc + i * 32];
    memcpy(g + 128, c.fi, 128);
    memcpy(g + 160, c.r, 128); g[160] = 0; g[160 + 27] = 0;
    g[192] = c.hi; g[193] = c.lo; g[194] = CFC1(&c, 31); g[195] = c.vc[3];
    md5(M + SCRATCH, SCRATCH_SIZE, g + 196);
    md5(M + DATA_START, DATA_END - DATA_START, g + 200);
}

/* ---- lockstep over a trace from the PSP driver (fntest.py trace): before each guest instruction the native registers
   are compared with what PPSSPP had there, reported, and replaced by PPSSPP's, so each difference is an instruction's
   own and memory stays the same on both sides. */
#ifdef FN_TRACE
static const u32 *tr_p, *tr_end; static u32 tr_prev; static FILE *tr_out; static u32 tr_id;
static int compare_regs(const u32 *g, u32 pc, u32 guilty) {
    u32 n[196];
    for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) n[mc * 4 + i] = c.vi[mc + i * 32];
    memcpy(n + 128, c.fi, 128);
    memcpy(n + 160, c.r, 128);
    n[192] = c.hi; n[193] = c.lo; n[194] = CFC1(&c, 31); n[195] = c.vc[3];
    int bad = 0;
    for (int i = 0; i < 196; i++) {
        u32 x = g[i], y = n[i];
        if (i == 160 || i == 160 + 27) continue;
        if (i == 195) { x &= 63; y &= 63; }
        if (x != y) { fprintf(tr_out, "%x %08x reg %d %08x %08x\n", tr_id, guilty, i, x, y); bad = 1; }
    }
    return bad;
}
void TR(CPU *cc, u32 pc) {
    if (tr_p >= tr_end) { if (tr_p) { fprintf(tr_out, "%x %08x trace-ended\n", tr_id, pc); tr_p = 0; } return; }
    if (!tr_p) return;
    if (tr_p[0] != pc) { fprintf(tr_out, "%x %08x path %08x\n", tr_id, pc, tr_p[0]); tr_p = tr_end = 0; return; }
    const u32 *g = tr_p + 4;
    compare_regs(g, pc, tr_prev);
    for (int mc = 0; mc < 32; mc++) for (int i = 0; i < 4; i++) c.vi[mc + i * 32] = g[mc * 4 + i];
    memcpy(c.fi, g + 128, 128);
    u32 r0 = c.r[27]; memcpy(c.r, g + 160, 128); c.r[27] = r0; c.r[0] = 0;
    c.hi = g[192]; c.lo = g[193]; c.fcr31 = g[194]; c.fcc = (g[194] >> 23) & 1; c.vc[3] = g[195];
    tr_prev = pc;
    tr_p += 208;
}
static int lockstep(const char *keepf, const char *pspf, const char *outf) {
    FILE *k = fopen(keepf, "r"), *p = fopen(pspf, "rb");
    tr_out = fopen(outf, "w");
    int fi, st, dump, n = 0, memok = 0, memall = 0;
    static u32 rec[REC_WORDS], me[REC_WORDS], hdr[4];
    u32 *buf = malloc(0x1000000);
    while (fscanf(k, "%d %d %d", &fi, &st, &dump) == 3) {
        if (fread(rec, 4, REC_WORDS, p) != REC_WORDS || fread(hdr, 4, 4, p) != 4) { fprintf(tr_out, "short file\n"); break; }
        if (hdr[0] > 0x1000000 || fread(buf, 1, hdr[0], p) != hdr[0]) { fprintf(tr_out, "short trace\n"); break; }
        tr_id = (u32)fi << 8 | st; tr_p = buf; tr_end = buf + hdr[0] / 4; tr_prev = 0;
        if (rec[0] != tr_id) { fprintf(tr_out, "out of step %x %x\n", rec[0], tr_id); break; }
        u64 cyc;
        int r = run_one(fi, st, &cyc);
        if (r != OK) fprintf(tr_out, "%x status %d\n", tr_id, r);
        if (tr_p) compare_regs(rec + 4, 0, tr_prev);
        tr_p = tr_end = 0;
        make_record(me, tr_id);
        int mok = !memcmp(me + 200, rec + 200, 32);
        memall++; memok += mok;
        fprintf(tr_out, "%x end steps %u memory %s\n", tr_id, hdr[0] / (REC_WORDS * 4), mok ? "same" : "DIFFERENT");
        n++;
    }
    fprintf(tr_out, "tests %d memory same after lockstep %d of %d\n", n, memok, memall);
    fclose(tr_out);
    return 0;
}
#endif

int main(int argc, char **argv) {
    const char *dir = argv[1], *mode = argv[2];
    M = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    syscall(SYS_arch_prctl, ARCH_SET_GS, M);
    image = rd(dir, "image.bin");
    states = rd(dir, "states.bin");
    for (int i = 0; i < NSTATES; i++) { char n[32]; snprintf(n, 32, "scratch%d.bin", i); scratch[i] = rd(dir, n); }
    for (int i = 0; i < NDATA; i++) { char n[32]; snprintf(n, 32, "data%d.bin", i); datam[i] = rd(dir, n); }
    for (int i = 0; i < NSTATES; i++) { u32 a; memcpy(&a, states + i * STATE_SIZE + 788, 4); state_data[i] = datam[(a - MASTER_DATA) / (DATA_END - DATA_START)]; }
    /* Only what the PSP side also has at the same place: code and read-only data can't be written (a test writing
       them is dropped, since native code wouldn't see the change), and the driver and everything else is unmapped. */
    mprotect(M + TEXT_START, DATA_START - TEXT_START, PROT_READ | PROT_WRITE);
    memcpy(M + TEXT_START, image, DATA_START - TEXT_START);
    mprotect(M + TEXT_START, DATA_START - TEXT_START, PROT_READ);
    mprotect(M + DATA_START, SCRATCH + SCRATCH_SIZE - DATA_START, PROT_READ | PROT_WRITE);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig; sa.sa_flags = SA_NODEFER;
    static const int sigs[] = {SIGSEGV, SIGBUS, SIGALRM, SIGFPE, SIGILL};
    for (int i = 0; i < 5; i++) sigaction(sigs[i], &sa, 0);

    if (!strcmp(mode, "probe")) {
        FILE *o = fopen(argv[3], "w");
        for (int fi = 0; fi < NFN; fi++) {
            for (int st = FN[fi].first_state; st < FN[fi].end_state; st++) {
                u64 cyc = ~0ull, best = ~0ull;
                int r = run_one(fi, st, &cyc);
                int dd = 0, ds = 0;
                if (r == OK) {
                    best = cyc;
                    dd = memcmp(M + DATA_START, state_data[st], DATA_END - DATA_START) != 0;
                    ds = memcmp(M + SCRATCH, scratch[st], SCRATCH_SIZE) != 0;
                    for (int k = 0; k < 2; k++) if (run_one(fi, st, &cyc) == OK && cyc < best) best = cyc;
                }
                fprintf(o, "%d %d %d %llu %d %d\n", fi, st, r, r == OK ? (unsigned long long)best : 0ull, dd, ds);
            }
        }
        fclose(o);
        return 0;
    }
    if (!strcmp(mode, "run")) {
        /* KEEP.txt lines: fi state 0 */
        FILE *k = fopen(argv[3], "r"), *o = fopen(argv[4], "wb");
        u32 rec[REC_WORDS];
        int fi, st, dump;
        while (fscanf(k, "%d %d %d", &fi, &st, &dump) == 3) {
            u64 cyc;
            int r = run_one(fi, st, &cyc);
            if (r != OK) { fprintf(stderr, "kept test %d %d now gives status %d\n", fi, st, r); }
            make_record(rec, (u32)fi << 8 | st);
            fwrite(rec, 4, REC_WORDS, o);
        }
        reset_mem(0);
        u32 tail[12];
        md5(M + TEXT_START, TEXT_CHECK_END - TEXT_START, tail);
        md5(M + DATA_START, DATA_END - DATA_START, tail + 4);
        md5(M + SCRATCH, SCRATCH_SIZE, tail + 8);
        fwrite(tail, 4, 4, o); /* the driver's final check: code and read-only data untouched */
        fclose(o);
        return 0;
    }
#ifdef FN_TRACE
    if (!strcmp(mode, "lockstep")) return lockstep(argv[3], argv[4], argv[5]);
#endif
    return 2;
}
