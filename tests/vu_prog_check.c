/* Checks translated VU programs (gen/vu_progs.c from tools/vuc.py) against the interpreter:
   each program, from each of its entries, on random VU states; registers, flags, data memory,
   the XGKICK sequence and the cycle count must match exactly.
     vu_prog_check DUMPDIR [TRIALS]      (DUMPDIR from `vuc.py ELF --dump DUMPDIR`)
   Build: clang -I runtime tests/vu_prog_check.c runtime/vu1.c <game>/gen/vu_progs.c -lm
   vu_prog_check --state FILE: replay a lockstep difference (final states; -DVU_TRACE adds a per-pair
   trace and the first pair that differs), see state_mode. -DVU_TRACE also counts the runs through swapped-in routines.
   VPC_SESSION=1: also runs the programs through vu_run, one upload after another (session()). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include "vu_ops.h"

extern const VuProg vu_progs[];
extern const int vu_nprogs;

int g_log_level = 1;
void log_line(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr); }
_Noreturn void fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); exit(1); }
void k_irq_raise(int cause) { (void)cause; }
u64 g_vif_stats[8];                     /* the runtime's VIF1/VU1 counters (vif.c), not linked here */

static u64 kick_hash; static int kicks;
void gif_path1(const u8 *mem, u32 qw) { (void)mem; kick_hash = kick_hash * 1099511628211ull ^ qw; kicks++; }

static u64 rng = 88172645463325252ull;
static u64 rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static float rf(void) { return (float)((int)(rnd() % 20001) - 10000) / 100.0f; }

typedef struct Snap { VU v; u8 data[16384]; u64 kh; int kicks; } Snap;
static void snap(Snap *s) { s->v = g_vu[1]; memcpy(s->data, g_vu[1].data, 16384); s->kh = kick_hash; s->kicks = kicks; }
static int differ(const Snap *a, const Snap *b, char *why) {
    const VU *x = &a->v, *y = &b->v;
    if (memcmp(x->vf, y->vf, sizeof x->vf)) { for (int i = 0; i < 32; i++) if (memcmp(&x->vf[i], &y->vf[i], 16)) { sprintf(why, "vf%d", i); return 1; } }
    if (memcmp(&x->acc, &y->acc, 16)) { strcpy(why, "acc"); return 1; }
    if (memcmp(x->vi, y->vi, sizeof x->vi)) { for (int i = 0; i < 16; i++) if (x->vi[i] != y->vi[i]) { sprintf(why, "vi%d %04x vs %04x", i, x->vi[i], y->vi[i]); return 1; } }
    if (memcmp(&x->q, &y->q, 4) || memcmp(&x->p, &y->p, 4) || memcmp(&x->i, &y->i, 4) || x->r != y->r) { strcpy(why, "q/p/i/r"); return 1; }
    if (x->status != y->status || x->mac != y->mac || x->clip != y->clip) { strcpy(why, "flags"); return 1; }
    if (x->tpc != y->tpc) { sprintf(why, "tpc %04x vs %04x", x->tpc, y->tpc); return 1; }
    if (memcmp(a->data, b->data, 16384)) { strcpy(why, "data memory"); return 1; }
    if (a->kh != b->kh || a->kicks != b->kicks) { sprintf(why, "xgkick %d vs %d", a->kicks, b->kicks); return 1; }
    return 0;
}

static FILE *trace_fp;
#ifdef VU_TRACE
static u32 over_from = ~0u; static int in_over;     /* a run went through a swapped-in routine */
void vu_trace_line(const Run *r, u32 pc, u32 lo, u32 hi) {
    if (pc >= over_from) in_over = 1;
    if (!trace_fp) return;
    const VU *v = r->v;
    fprintf(trace_fp, "%04x %08x %08x t%u clip %06x mac %04x st %04x q %08x vi", pc, hi, lo, r->t, r->cur_clip, r->cur_mac & 0xffff, r->cur_stat & 0xfff, *(const u32 *)&v->q);
    for (int i = 1; i < 16; i++) fprintf(trace_fp, " %x", v->vi[i]);
    for (int i = 1; i < 32; i++) { const u32 *w = (const u32 *)&v->vf[i]; fprintf(trace_fp, " %08x%08x%08x%08x", w[0], w[1], w[2], w[3]); }
    fputc('\n', trace_fp);
}
#endif

/* --state FILE (from the runtime's lockstep, PS2_RAMDUMP_DIR/vu1_differ.bin): run that start state
   through the interpreter and the translated program with a per-pair trace each; print the first
   pair where they part */
static int state_mode(const char *file) {
    FILE *f = fopen(file, "rb"); if (!f) { perror(file); return 2; }
    vu_init();
    VU *v = &g_vu[1]; VU saved; u32 e;
    u8 *micro = v->micro, *data = v->data;
    if (fread(micro, 1, v->micro_size, f) != v->micro_size || fread(data, 1, v->data_size, f) != v->data_size
        || fread(&saved, 1, sizeof saved, f) != sizeof saved || fread(&e, 4, 1, f) != 1) { fprintf(stderr, "short file\n"); return 2; }
    fclose(f);
    saved.micro = micro; saved.data = data;
    static u8 data0[16384]; memcpy(data0, data, v->data_size);
    int k = -1;
    for (int i = 0; i < vu_nprogs; i++) if (e >= vu_progs[i].start && e < vu_progs[i].start + vu_progs[i].size) {
        u64 h = 1469598103934665603ull; for (u32 j = 0; j < vu_progs[i].size; j++) { h ^= micro[vu_progs[i].start + j]; h *= 1099511628211ull; }
        if (h == vu_progs[i].hash) { k = i; break; } }
    if (k < 0) { fprintf(stderr, "no translated program at %04x\n", e); return 2; }
    vu_over_find(&vu_progs[k]);
    static char *ta, *tb; size_t la = 0, lb = 0; Run r;
    static Snap sa, sb; char why[96] = "";
    *v = saved; trace_fp = open_memstream(&ta, &la); kick_hash = 0; kicks = 0;
    vu_run_begin(&r, v); vu_interp_from(&r, e, (e + 8) & (v->micro_size - 1), 0); vu_run_end(&r, v);
    fclose(trace_fp); snap(&sa);
    *v = saved; memcpy(data, data0, v->data_size); trace_fp = open_memstream(&tb, &lb); kick_hash = 0; kicks = 0;
    vu_run_begin(&r, v); if (!vu_progs[k].run(&r, e)) vu_interp_from(&r, r.pc, (r.pc + 8) & (v->micro_size - 1), 0); vu_run_end(&r, v);
    fclose(trace_fp); trace_fp = NULL; snap(&sb);
    int dif = differ(&sa, &sb, why);
    printf("program %d entry %04x: final state %s %s\n", k, e, dif ? "DIFFERS:" : "matches", why);
    printf("program %d entry %04x: interpreter %zu bytes of trace, translated %zu\n", k, e, la, lb);
    char *a = ta, *b = tb; int line = 0;
    char *prev_a = NULL;
    while (*a && *b) {
        char *ea = strchr(a, '\n'), *eb = strchr(b, '\n');
        if (!ea || !eb) break;
        line++;
        if (ea - a != eb - b || memcmp(a, b, (size_t)(ea - a))) {
            printf("first difference at pair %d\n", line);
            if (prev_a) printf("  before: %.*s\n", (int)(a - 1 - prev_a), prev_a);
            printf("  interp: %.*s\n  transl: %.*s\n", (int)(ea - a), a, (int)(eb - b), b);
            return 1;
        }
        prev_a = a; a = ea + 1; b = eb + 1;
    }
    printf("traces match for %d pairs (%s)\n", line, *a || *b ? "lengths differ" : "same length");
    return 0;
}

/* Through vu_run, as a game does it: programs uploaded one after another, those that don't overlap staying side by side,
   and routines swapped in behind a program between its runs. Every run must find its translated program and give what the
   interpreter gives. */
static struct { int k; unsigned entry; size_t size; u8 micro[16384]; } images[64]; static int nimages;
static int session_run(int k, unsigned e, unsigned r5) {
    extern u64 g_vif_stats[8]; extern int g_vu_interp;
    static Snap a, b, base; char why[96] = "";
    VU *v = &g_vu[1];
    for (int i = 1; i < 32; i++) for (int j = 0; j < 4; j++) v->vf[i].f[j] = rf();
    for (int i = 1; i < 16; i++) v->vi[i] = (u16)(rnd() & 15);
    v->vi[5] = (u16)r5; v->status = v->mac = v->clip = 0; v->q = v->p = 1; kick_hash = 0; kicks = 0; snap(&base);
    g_vu_interp = 1; vu_run(1, e); g_vu_interp = 0; snap(&a);
    *v = base.v; memcpy(v->data, base.data, 16384); kick_hash = 0; kicks = 0;
    const u64 before = g_vif_stats[5];
    vu_run(1, e); snap(&b);
    if (g_vif_stats[5] == before) { printf("FAIL session: program %d entry %04x ran in the interpreter\n", k, e); return 1; }
    if (differ(&a, &b, why)) { printf("FAIL session: program %d entry %04x: %s\n", k, e, why); return 1; }
    return 0;
}
static int session(void) {
    int runs = 0, bad = 0; VU *v = &g_vu[1];
    for (int i = 0; i < nimages; i++) for (int j = 0; j < nimages; j++) {
        const VuProg *p = &vu_progs[images[i].k], *q = &vu_progs[images[j].k];
        const int same = images[i].k == images[j].k, apart = p->start + p->size <= q->start || q->start + q->size <= p->start;
        if (i == j || !(apart || (same && p->nover))) continue;
        memcpy(v->micro + p->start, images[i].micro + p->start, images[i].size); vu_micro_written(1, p->start, (u32)images[i].size);
        bad += session_run(images[i].k, images[i].entry, 0); runs++;
        if (same) {                     /* the other image's routines only */
            const u32 end = p->start + p->size;
            memcpy(v->micro + end, images[j].micro + end, images[j].size - p->size); vu_micro_written(1, end, (u32)(images[j].size - p->size));
        } else { memcpy(v->micro + q->start, images[j].micro + q->start, images[j].size); vu_micro_written(1, q->start, (u32)images[j].size); }
        bad += session_run(images[j].k, images[j].entry, 0); runs++;
        if (!same && images[i].size == p->size && images[j].size == q->size) { bad += session_run(images[i].k, images[i].entry, 0); runs++; }
    }
    printf("session: %d runs, %d bad\n", runs, bad);
    return bad;
}

int main(int argc, char **argv) {
    _mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO | _MM_FLUSH_ZERO_ON | _MM_DENORMALS_ZERO_ON);
    { const char *c = getenv("VPC_MXCSR"); if (c) _mm_setcsr((unsigned)strtoul(c, NULL, 0)); }   /* test another float mode */
    if (argc > 2 && !strcmp(argv[1], "--state")) return state_mode(argv[2]);
    if (argc < 2) { fprintf(stderr, "usage: %s DUMPDIR [TRIALS]\n", argv[0]); return 2; }
    int trials = argc > 2 ? atoi(argv[2]) : 20;
    char path[512]; snprintf(path, sizeof path, "%s/progs.txt", argv[1]);
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 2; }
    vu_init();
    VU *v = &g_vu[1];
    static Snap a, b, base;
    char line[1024]; int fails = 0, runs = 0, runaways = 0;
    while (fgets(line, sizeof line, f)) {
        int k; char name[64]; unsigned start; int off;
        if (sscanf(line, "%d %63s %x%n", &k, name, &start, &off) < 3) continue;
        char bin[600]; snprintf(bin, sizeof bin, "%s/%s.bin", argv[1], name);
        FILE *b2 = fopen(bin, "rb"); if (!b2) { perror(bin); return 2; }
        memset(v->micro, 0, v->micro_size);
        size_t n = fread(v->micro + start, 1, v->micro_size - start, b2); fclose(b2);
        if (nimages < 64 && getenv("VPC_SESSION")) {
            images[nimages].k = k; images[nimages].entry = start; images[nimages].size = n;
            memcpy(images[nimages++].micro, v->micro, 16384);
        }
        int ok = 0, bad = 0;
        /* "@ values": the image has swapped-in routines, reached through addresses in registers and memory */
        unsigned leads[32]; int nleads = 0, used2;
        char *at = strchr(line, '@');
        if (at) { *at++ = 0; while (nleads < 32 && sscanf(at, " %x%n", &leads[nleads], &used2) == 1) { nleads++; at += used2; } }
        vu_over_find(&vu_progs[k]);
        const int away = runaways; int through = 0;
#ifdef VU_TRACE
        over_from = nleads ? vu_progs[k].start + vu_progs[k].size : ~0u;
#endif
        for (char *p = line + off; ; ) {
            unsigned e; int used;
            if (sscanf(p, " %x%n", &e, &used) < 1) break;
            p += used;
            for (int t = 0; t < (nleads ? (trials + 3) / 4 : trials); t++) {
                for (int i = 1; i < 32; i++) for (int j = 0; j < 4; j++) v->vf[i].f[j] = rf();
                for (int j = 0; j < 4; j++) v->acc.f[j] = rf();
                for (int i = 1; i < 16; i++) v->vi[i] = (u16)(rnd() & (t & 1 ? 15 : 0x3ff));      /* odd trials: small counts, so loops end */
                v->q = rf(); v->p = rf(); v->i = rf(); v->status = v->mac = v->clip = 0;
                v->top = (u32)(rnd() & 0x3ff); v->itop = (u32)(rnd() & 0x3ff);
                for (int i = 0; i < 4096; i++) {
                    float x = rf(); u32 n = (u32)rnd() & 15;
                    memcpy(v->data + i * 4, &x, 4);
                    if ((t & 1) && (rnd() & 3)) memcpy(v->data + i * 4, &n, 4);
                }
                if (nleads) {
                    for (int i = 1; i < 16; i++) if (!(rnd() & 7)) v->vi[i] = (u16)leads[rnd() % (unsigned)nleads];
                    for (int i = 0; i < 4096; i++) if (!(rnd() & 3)) { u32 n2 = leads[rnd() % (unsigned)nleads]; memcpy(v->data + i * 4, &n2, 4); }
                }
                kick_hash = 0; kicks = 0;
                snap(&base);
                Run r;
#ifdef VU_TRACE
                in_over = 0;
#endif
                vu_run_begin(&r, v); vu_interp_from(&r, e, (e + 8) & 0x3fff, 0); vu_run_end(&r, v);
                const u32 cycles = r.t; const int runaway = r.steps > 4000000;
#ifdef VU_TRACE
                through += in_over && !runaway;
#endif
                snap(&a);
                *v = base.v; memcpy(v->data, base.data, 16384); kick_hash = 0; kicks = 0;
                vu_run_begin(&r, v);
                int handled = vu_progs[k].run(&r, e);
                vu_run_end(&r, v);
                snap(&b);
                char why[96] = "";
                runs++;
                int differs = handled && !runaway && differ(&a, &b, why);
                if (handled && runaway) {        /* a loop random registers never end: each side gives up after 4M pairs, a
                                                    scheduled program at the loop's next turn, so only that both ran away counts */
                    runaways++;
                    if (r.t < 4000000) { differs = 1; snprintf(why, sizeof why, "the interpreter runs away, this ends at cycle %u", r.t); }
                } else if (handled && !differs && r.t != cycles) { differs = 1; snprintf(why, sizeof why, "cycles %u vs %u", cycles, r.t); }
                if (!handled || differs) {
                    bad++;
                    if (fails++ < 20) {
                        if (!handled) printf("FAIL %s entry %04x: not handled\n", name, e);
                        else printf("FAIL %s entry %04x trial %d: %s\n", name, e, t, why);
                    }
                    const char *sd = getenv("VPC_SAVE_FAILS");   /* the trial's start state, for --state */
                    if (sd) {
                        char fp[4096];
                        const int fits = snprintf(fp, sizeof fp, "%s/fail_%s_%04x_%d.bin", sd, name, e, t) < (int)sizeof fp;
                        FILE *ff = fits ? fopen(fp, "wb") : NULL; u32 ee = e;
                        int saved = 0;
                        if (ff) {
                            saved = fwrite(v->micro, 1, v->micro_size, ff) == v->micro_size && fwrite(base.data, 1, 16384, ff) == 16384 &&
                                    fwrite(&base.v, 1, sizeof base.v, ff) == sizeof base.v && fwrite(&ee, 4, 1, ff) == 1;
                            if (fclose(ff)) saved = 0;
                        }
                        if (!saved) printf("can't write %s\n", fp);
                    }
                }
                else ok++;
            }
        }
        printf("%s: %d runs match, %d differ, %d of them never ended", name, ok, bad, runaways - away);
#ifdef VU_TRACE
        if (nleads) printf("; %d that ended went through a swapped-in routine", through);
#endif
        (void)through; putchar('\n');
    }
    if (nimages) fails += session();
    if (!runs) printf("nothing was run: no programs, entries or trials\n");
    printf("%s: %d runs, %d differ (%d never ended and weren't compared)\n", fails || !runs ? "FAIL" : "PASS", runs, fails, runaways);
    return fails || !runs;
}
