/* PS1 layer: overlays translated ahead of time, and capturing them. Our own code. ps1/DESIGN.md "Stage 6".

   A game's build translates each overlay image with psxc.py --raw BASE --name NAME --entries FILE (functions
   f_NAME_<address>, ovl.c with the image's words and a (function, first word, words) table) and lists them in
   ps1_overlays[] (a generated file; the default here is empty). guest_fn_slow and the interpreter ask ovl_fn(a)
   after the program table: a function of any listed image whose entry is a runs when RAM holds exactly the words it
   was translated from (lo .. lo + words); otherwise the next image is tried, then the interpreter. Calls between
   an overlay's functions go through guest_fn too (psxc.py's overlay mode), so each one is checked: a different
   overlay loaded over part of an image never runs stale code. The cost is a binary search and a compare of the
   function's words per call into an overlay.

   Capturing (<PREFIX>_OVL_DUMP=DIR with <PREFIX>_OVL_REGIONS=LO-HI[,LO-HI...], hex): when the interpreter is entered
   at an address inside a region, the region's RAM is written to DIR/<lo>_<n>.bin (a new dump only when the code
   around the address differs from the region's last dump) and the address goes to DIR/<lo>_<n>.entries: what the
   build translates. Dumps are the player's own game code: they stay on the machine that ran the game. */
#include "ps1.h"

__attribute__((weak)) const Ps1Ovl *const ps1_overlays[] = { 0 };
static u64 n_calls, n_hits, n_stale;

static guest_fn_t ovl_in(const Ps1Ovl *o, u32 a) {
    int lo = 0, hi = o->n - 1;
    while (lo <= hi) {
        const int m = (lo + hi) / 2;
        const Ps1OvlFn *f = &o->fns[m];
        if (f->entry == a) {
            const u32 *ram = (const u32 *)(const void *)ps1_ram_ptr(f->lo);
            if (!memcmp(ram, o->code + (f->lo - o->base) / 4, (size_t)f->words * 4)) return f->fn;
            n_stale++;
            return 0;
        }
        if (f->entry < a) lo = m + 1; else hi = m - 1;
    }
    return 0;
}

guest_fn_t ovl_fn(u32 a) {
    if (!ps1_overlays[0] || (a & 3) || !ps1_is_ram(a)) return 0;
    a = (a & 0x1fffffffu) | 0x80000000u;
    n_calls++;
    for (int i = 0; ps1_overlays[i]; i++) {
        const Ps1Ovl *o = ps1_overlays[i];
        if (a < o->base || a >= o->end) continue;
        guest_fn_t f = ovl_in(o, a);
        if (f) { n_hits++; return f; }
    }
    return 0;
}

/* ---------------------------------------------------------------- capture */
#define MAX_REG 8
static struct Region { u32 lo, hi; int n; u8 *last; } reg[MAX_REG];
static int n_reg = -1;
static const char *dump_dir;

static void regions(void) {
    n_reg = 0;
    dump_dir = ps1_genv("OVL_DUMP");
    const char *r = ps1_genv("OVL_REGIONS");
    if (!dump_dir || !r) return;
    char buf[512];
    snprintf(buf, sizeof buf, "%s", r);
    for (char *t = strtok(buf, ","); t && n_reg < MAX_REG; t = strtok(0, ",")) {
        unsigned lo, hi;
        if (sscanf(t, "%x-%x", &lo, &hi) == 2 && hi > lo) reg[n_reg++] = (struct Region){ lo | 0x80000000u, hi | 0x80000000u, 0, 0 };
    }
    ps1_logf("ovl: capturing overlay entries in %d regions to %s\n", n_reg, dump_dir);
}

void ovl_capture(u32 a) {
    if (n_reg < 0) regions();
    if (!n_reg) return;
    a = (a & 0x1fffffffu) | 0x80000000u;
    for (int i = 0; i < n_reg; i++) {
        struct Region *g = &reg[i];
        if (a < g->lo || a >= g->hi) continue;
        const u32 n = g->hi - g->lo, off = a - g->lo, k = n - off < 256 ? n - off : 256;
        char p[1024];
        if (!g->last || memcmp(g->last + off, ps1_ram_ptr(a), k)) {
            if (!g->last) g->last = malloc(n);
            memcpy(g->last, ps1_ram_ptr(g->lo), n);
            g->n++;
            snprintf(p, sizeof p, "%s/%08x_%d.bin", dump_dir, g->lo, g->n);
            FILE *f = fopen(p, "wb");
            if (f) { fwrite(g->last, 1, n, f); fclose(f); }
            ps1_logf("ovl: dump %s at field %d (entry %08x)\n", p, ps1_frames, a);
        }
        snprintf(p, sizeof p, "%s/%08x_%d.entries", dump_dir, g->lo, g->n);
        FILE *f = fopen(p, "a");
        if (f) { fprintf(f, "%08x\n", a); fclose(f); }
        return;
    }
}

void ovl_stats(FILE *f) {
    int n = 0, fns = 0;
    for (int i = 0; ps1_overlays[i]; i++) { n++; fns += ps1_overlays[i]->n; }
    if (n) fprintf(f, "ovl: %d translated overlay images (%d functions); %llu calls, %llu ran translated, %llu found changed in RAM\n",
                   n, fns, (unsigned long long)n_calls, (unsigned long long)n_hits, (unsigned long long)n_stale);
}
