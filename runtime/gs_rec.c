/* GS recorder: see gs_rec.h. Our own code. The recording is kept in memory and written at its end, so the disk
   doesn't slow the game down meanwhile; the recorder's own work is left out of the times it stores. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xmmintrin.h>
#include "kernel.h"
#include "gs.h"
#include "gs_vk.h"
#include "movie.h"
#include "gs_rec.h"

extern u64 g_gs_frame;                  /* gs.c: VBLANKs */
static char path[1024];
static u64 from, to;

/* the file so far, in chunks: growing one buffer would copy it all in the middle of a picture */
#define CHUNK (16u << 20)
static u8 **chunks; static size_t nchunks, cap; static size_t used = CHUNK, total;
static void put(const void *p, size_t n) {
    const u8 *s = p;
    while (n) {
        if (used == CHUNK) {
            if (nchunks == cap) { cap = cap ? cap * 2 : 64; chunks = realloc(chunks, cap * sizeof *chunks); }
            if (!chunks || !(chunks[nchunks++] = malloc(CHUNK))) fatal("gs recorder: out of memory at %zu MB", total >> 20);
            used = 0;
        }
        const size_t k = n < CHUNK - used ? n : CHUNK - used;
        memcpy(chunks[nchunks - 1] + used, s, k);
        used += k; total += k; s += k; n -= k;
    }
}
static void pad16(size_t n) { static const u8 zero[16]; put(zero, (16 - n % 16) % 16); }

static u64 ns(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static u32 sat(u64 v) { return v > 0xffffffffull ? 0xffffffffu : (u32)v; }
static u64 last_wall, last_cpu, events;
static int depth;                       /* a call the GS code makes itself, inside one being recorded, isn't an event */
typedef struct Stamp { u64 wall, cpu; } Stamp;
static Stamp enter(void) { depth++; Stamp s = { ns(CLOCK_MONOTONIC), ns(CLOCK_THREAD_CPUTIME_ID) }; return s; }
static void leave(Stamp s, u32 type, u32 arg, u64 val, const void *data, u32 bytes) {
    const u64 w = ns(CLOCK_MONOTONIC), c = ns(CLOCK_THREAD_CPUTIME_ID);
    if (--depth) return;
    GsRecEvent e = { .type = type, .arg = arg, .val = val, .bytes = bytes, .gap_ns = sat(s.wall - last_wall), .gap_cpu_ns = sat(s.cpu - last_cpu),
                     .in_ns = sat(w - s.wall), .in_cpu_ns = sat(c - s.cpu) };
    put(&e, sizeof e);
    if (bytes) { put(data, bytes); pad16(bytes); }
    events++;
    last_wall = ns(CLOCK_MONOTONIC); last_cpu = ns(CLOCK_THREAD_CPUTIME_ID);
}

u64 gs_rec_hash(const void *p, size_t bytes) {
    const u8 *s = p;
    u64 h[4] = { 0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull ^ bytes };
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32)
        for (int k = 0; k < 4; k++) {
            u64 v; memcpy(&v, s + i + (size_t)k * 8, 8);
            h[k] = (h[k] ^ v) * 0x9fb21c651e98df25ull; h[k] ^= h[k] >> 32;
        }
    for (; i < bytes; i++) h[i & 3] = (h[i & 3] ^ s[i]) * 0x100000001b3ull;
    u64 r = 0;
    for (int k = 0; k < 4; k++) { r = (r ^ h[k]) * 0x9fb21c651e98df25ull; r ^= r >> 29; }
    return r;
}

void gs_rec_path1(const u8 *vu1_mem, u32 qw_addr, u32 (*fn)(const u8 *, u32)) {
    const Stamp s = enter();
    const u32 a = qw_addr & 0x3ffu, qw = fn(vu1_mem, qw_addr);
    if (a + qw > 1024) leave(s, GSR_PATH1, a, qw, vu1_mem, 16384);
    else leave(s, GSR_PATH1, a, qw, vu1_mem + (size_t)a * 16, qw * 16);
}
void gs_rec_data(u32 type, const u8 *qw, u32 qwc, void (*fn)(const u8 *, u32)) {
    const Stamp s = enter();
    fn(qw, qwc);
    leave(s, type, 0, 0, qw, qwc * 16);
}
void gs_rec_call(u32 type, u32 arg, u64 val, u32 (*fn)(u32, u64)) {
    const Stamp s = enter();
    fn(arg, val);
    leave(s, type, arg, val, NULL, 0);
}
u32 gs_rec_read(u8 *dst, u32 qwc, u32 (*fn)(u8 *, u32)) {
    const Stamp s = enter();
    const u32 n = fn(dst, qwc);
    leave(s, GSR_READ, qwc, gs_rec_hash(dst, (size_t)qwc * 16), NULL, 0);
    return n;
}

int gs_rec_arm(void) {
    const char *e = getenv("PS2_GS_RECORD");
    if (!e || !*e) return 0;
    const char *b = strrchr(e, ','), *a = b;
    while (a && a > e && *--a != ',') {}
    unsigned long long f, t;
    if (!b || a == e || *a != ',' || (size_t)(a - e) >= sizeof path || sscanf(a, ",%llu,%llu", &f, &t) != 2 || t <= f)
        fatal("PS2_GS_RECORD=FILE,FROM,TO: can't read '%s'", e);
    memcpy(path, e, (size_t)(a - e));
    from = f; to = t;
    LOG("gs recorder: VBLANKs %llu to %llu go to %s", f, t, path);
    return 1;
}

static void finish(void) {
    if (g_gs_rec != 2) return;
    g_gs_rec = 0;
    const GsRecEvent e = { .type = GSR_END };
    put(&e, sizeof e);
    FILE *f = fopen(path, "wb");
    int ok = f != NULL;
    for (size_t i = 0; ok && i < nchunks; i++) ok = fwrite(chunks[i], 1, i + 1 < nchunks ? CHUNK : used, f) == (i + 1 < nchunks ? CHUNK : used);
    if (f && fclose(f)) ok = 0;
    if (!ok) LOG("gs recorder: can't write %s: %s", path, strerror(errno));
    else LOG("gs recorder: VBLANKs %llu to %llu, %llu events, %zu bytes in %s", (unsigned long long)from, (unsigned long long)g_gs_frame,
             (unsigned long long)events, total, path);
    for (size_t i = 0; i < nchunks; i++) free(chunks[i]);
    free(chunks); chunks = NULL; nchunks = cap = total = 0; used = CHUNK;
}

static u32 counted;
static void count_io(void *p, size_t n) { (void)p; counted += (u32)n; }
static void put_io(void *p, size_t n) { put(p, n); }
int gs_rec_vblank(void) {
    if (g_gs_rec == 2) {
        if (g_gs_frame < to) return 1;
        finish();
        return 0;
    }
    if (g_gs_frame < from) return 1;
    gsvk_sync();                        /* vk: the CPU's copy of local memory and the CLUT, complete */
    GsRecHead h = { .magic = GSR_MAGIC, .version = GSR_VERSION, .from = from, .to = to, .mxcsr = _mm_getcsr(), .renderer = (u32)g_gsvk };
    gs_state(count_io); gif_state(count_io); gs_mem_state(count_io);
    h.state_bytes = counted;
    put(&h, sizeof h);
    gs_state(put_io); gif_state(put_io); gs_mem_state(put_io);
    pad16(counted);
    if (g_gs_prim_hook) LOG("gs recorder: the game changes primitives (g_gs_prim_hook); a replay draws them unchanged");
    atexit(finish);                     /* the run ends before TO: what there is */
    g_gs_rec = 2;
    last_wall = ns(CLOCK_MONOTONIC); last_cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    return 1;
}
