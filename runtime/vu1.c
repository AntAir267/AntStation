/* VU0/VU1 micro mode: an interpreter for micro programs (the reference that translated programs
   are checked against later). Written from Sony's VU User's Manual; the timing model follows the
   choices ps2-native-recomp made (read for comparison, no code taken):
   - the upper op is computed first into a buffer, the lower op runs on the old registers, then
     the upper result is written;
   - one delay slot after branches; the E bit ends the program after the next pair;
   - a branch reads an integer register as it was before the integer op in the pair just before
     it, except after ILW/ILWR, flag ops, XTOP/XITOP, BAL/JALR;
   - DIV/SQRT give Q after 7 pairs, RSQRT after 13; EFU ops give P after their latency; WAITQ /
     WAITP finish them at once;
   - MAC, status and clip flags become visible 4 pairs after the op that set them.
   Floats have no infinities or NaNs: inputs and results with exponent 255 become +-FLT_MAX;
   denormals flush to zero (MXCSR, set for the whole program). */
#include <time.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "kernel.h"
#include "vu.h"

static u8 vu0_micro[4096], vu0_data[4096], vu1_micro[16384], vu1_data[16384];
VU g_vu[2];

void vu_init(void) {
    for (int n = 0; n < 2; n++) {
        VU *v = &g_vu[n];
        memset(v, 0, sizeof *v);
        v->n = n;
        v->micro = n ? vu1_micro : vu0_micro; v->data = n ? vu1_data : vu0_data;
        v->micro_size = n ? 16384 : 4096; v->data_size = n ? 16384 : 4096;
        v->vf[0].f[3] = 1.0f;
        v->r = 0x3f800000;
    }
}

u8 *vu_mem_ptr(u32 phys) {
    if (phys < 0x11000000u || phys >= 0x11010000u) return NULL;
    u32 o = phys - 0x11000000u;
    if (!g_vu[0].micro) vu_init();
    if (o < 0x4000) return o < 0x1000 ? vu0_micro + o : NULL;
    if (o < 0x8000) return o < 0x5000 ? vu0_data + (o - 0x4000) : NULL;
    if (o < 0xc000) return vu1_micro + (o - 0x8000);
    return vu1_data + (o - 0xc000);
}

#include "vu_ops.h"

/* ------------------------------------------------------------------------- the loop */
/* translated programs (gen/vu_progs.c from tools/vuc.py; weak empty table without them) */
__attribute__((weak)) const VuProg vu_progs[] = {{0, 0, 0, 0, 0, 0}};
__attribute__((weak)) const int vu_nprogs = 0;
static int over_dirty = 1;
int g_vu_check, g_vu_interp;            /* --vu-check: lockstep against the interpreter; --vu-interp: interpreter only */

/* runs sent to the pair-by-pair code because tools/vuc.py didn't foresee an address. The report names them in the form
   VU1_ENTRIES takes; the counts are for the whole session */
static struct { u64 hash, n; u32 from, to; } misses[64];
void vu_miss(u64 hash, u32 from, u32 to) {
    if (!g_vu1_clock) return;
    int k = 0;
    while (k < 63 && misses[k].n && (misses[k].hash != hash || misses[k].from != from || misses[k].to != to)) k++;
    if (k == 63) { misses[k].n++; return; }                      /* the rest, together */
    misses[k].hash = hash; misses[k].from = from; misses[k].to = to; misses[k].n++;
}
void vu_miss_report(void) {
    for (int k = 0; k < 64; k++) if (misses[k].n) {
        if (k == 63) LOG("vu1 unscheduled: %llu more runs at other addresses", (unsigned long long)misses[k].n);
        else if (misses[k].from == misses[k].to) LOG("vu1 unscheduled: 0x%016llx: 0x%x, start, %llu runs so far", (unsigned long long)misses[k].hash, misses[k].to, (unsigned long long)misses[k].n);
        else LOG("vu1 unscheduled: 0x%016llx: (0x%x, 0x%x), computed jump, %llu runs so far", (unsigned long long)misses[k].hash, misses[k].from, misses[k].to, (unsigned long long)misses[k].n);
    }
}

static u64 fnv(const u8 *p, u32 n) { u64 h = 1469598103934665603ull; for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }

/* which programs are in micro memory: 0 not known, 1 there, 2 not. An upload only puts in doubt the ones it overlaps, so
   two programs side by side both stay, and a routine swapped in behind one costs no hashing of it */
static u8 *there;
void vu_micro_written(int n, u32 addr, u32 size) {
    if (n != 1) return;
    over_dirty = 1;
    for (int k = 0; there && k < vu_nprogs; k++) {
        const VuProg *p = &vu_progs[k];
        if (addr + size > g_vu[1].micro_size || (addr < p->start + p->size && addr + size > p->start)) there[k] = 0;
    }
}

static struct { u32 at, size, v; } over_now[16]; static int nover_now;
void vu_over_find(const VuProg *p) {
    nover_now = 0;
    for (int i = 0; i < p->nover; i++) {
        const VuOver *o = &p->over[i];
        if (memcmp(g_vu[1].micro + o->at, o->code, o->size)) continue;
        int k = 0;
        while (k < nover_now && over_now[k].at != o->at) k++;
        if (k == 16 || (k < nover_now && over_now[k].size >= o->size)) continue;      /* one that starts like another: the longer */
        over_now[k].at = o->at; over_now[k].size = o->size; over_now[k].v = (u32)i + 1;
        if (k == nover_now) nover_now++;
    }
}
u32 vu_over(u32 addr) {
    for (int k = 0; k < nover_now; k++) if (addr - over_now[k].at < over_now[k].size) return over_now[k].v;
    return 0;
}

/* the translated program in micro memory that has pc, or -1 */
static int find_prog(int n, u32 pc) {
    VU *v = &g_vu[n];
    if (n != 1 || !vu_nprogs) return -1;
    if (!there && !(there = calloc((size_t)vu_nprogs, 1))) return -1;
    static int cur = -1;
    int k = cur;
    if (k < 0 || there[k] != 1 || pc - vu_progs[k].start >= vu_progs[k].size) {
        for (k = 0; k < vu_nprogs; k++) {
            const VuProg *p = &vu_progs[k];
            if (pc < p->start || pc - p->start >= p->size || p->start + p->size > v->micro_size) continue;
            if (!there[k]) there[k] = fnv(v->micro + p->start, p->size) == p->hash ? 1 : 2;
            if (there[k] == 1) break;
        }
        if (k == vu_nprogs) return -1;
        cur = k; over_dirty = 1;
    }
    if (over_dirty) { vu_over_find(&vu_progs[k]); over_dirty = 0; }
    return k;
}

static u32 entry_pc[2];                 /* where the current program started (for the runaway log) */

/* Test switch PS2_GS_PROBE=X,Y:bad (gs.c) arms this: once the GS sees a bad triangle, the next runs
   of the same VU1 program and entry go through the interpreter with a per-pair trace (pc, cycle,
   clip flags, vi1-vi10, and the operand of each CLIP); the first traced run that also draws a bad
   triangle is written to $PS2_RAMDUMP_DIR/vu1_trace.txt, with its start state in vu1_start.bin
   (micro memory, data memory, then the VU struct). */
FILE *g_vu1_trace_fp; int g_vu1_bad;
static u64 tr_hash; static u32 tr_entry; static int tr_state, tr_tries;
void vu1_trace_arm(u64 hash, u32 entry) { if (!tr_state) { tr_hash = hash; tr_entry = entry; tr_state = 1; LOG("vu1 trace: armed for %llu@%04x", (unsigned long long)hash, entry); } }
static void vu1_trace_pair(Run *r, u32 pc, u32 lo, u32 hi) {
    VU *v = r->v;
    fprintf(g_vu1_trace_fp, "%04x t%u clip %06x vi1 %x vi2 %x vi3 %x vi4 %x vi5 %x vi6 %x vi7 %x vi8 %x vi9 %x vi10 %x",
            pc, r->t, r->cur_clip, v->vi[1], v->vi[2], v->vi[3], v->vi[4], v->vi[5], v->vi[6], v->vi[7], v->vi[8], v->vi[9], v->vi[10]);
    if (!(hi & 0x80000000u) && (hi & 0x3c) == 0x3c && ((hi >> 6) & 31) * 4 + (hi & 3) == 0x1f) {
        unsigned fs = (hi >> 11) & 31, ft = (hi >> 16) & 31;
        fprintf(g_vu1_trace_fp, " | CLIP vf%u %g %g %g %g w%u %g", fs, v->vf[fs].f[0], v->vf[fs].f[1], v->vf[fs].f[2], v->vf[fs].f[3], ft, v->vf[ft].f[3]);
    }
    (void)lo;
    fputc('\n', g_vu1_trace_fp);
}

static void interp(VU *v, Run *r, u32 pc) {
    u32 mmask = v->micro_size - 1;
    pc &= mmask;
    entry_pc[v->n] = pc;
    vu_interp_from(r, pc, (pc + 8) & mmask, 0);
}

/* a translated program that leaves its own code continues here */
void vu_interp_from(Run *r, u32 pc, u32 npc, int ending) {
    VU *v = r->v;
    u32 mmask = v->micro_size - 1;
    for (;;) {
        u32 lo, hi;
        memcpy(&lo, v->micro + pc, 4); memcpy(&hi, v->micro + pc + 4, 4);
        /* a runaway: the last 48 pairs show the loop it is stuck in (first runaway only) */
        static int told;
        if (r->steps >= 4000000 - 48 && !told) LOG("VU%d runaway pc %04x: %08x %08x", v->n, pc, hi, lo);
        if (g_vu1_trace_fp && v->n == 1) vu1_trace_pair(r, pc, lo, hi);
        if (vu_pair(r, lo, hi, &pc, &npc, &ending, mmask, NULL, NULL, NULL)) break;
        if (++r->steps > 4000000) {
            LOG("VU%d: program ran 4M pairs without ending", v->n);
            if (!told) {
                told = 1;
                LOG("VU%d runaway: entered at %04x; vi %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x %x", v->n, entry_pc[v->n],
                    v->vi[0], v->vi[1], v->vi[2], v->vi[3], v->vi[4], v->vi[5], v->vi[6], v->vi[7], v->vi[8], v->vi[9],
                    v->vi[10], v->vi[11], v->vi[12], v->vi[13], v->vi[14], v->vi[15]);
                const char *dir = getenv("PS2_RAMDUMP_DIR"); if (!dir) dir = "work";
                char path[1024]; snprintf(path, sizeof path, "%s/vu%d_runaway.bin", dir, v->n);
                FILE *fp = fopen(path, "wb");       /* micro memory, then data memory */
                if (fp) { fwrite(v->micro, 1, v->micro_size, fp); fwrite(v->data, 1, v->data_size, fp); fclose(fp); }
            }
            break;
        }
    }
}

static void state_diff(const VU *a, const VU *b, const u8 *da, const u8 *db, u32 dsize, char *why, size_t n) {
    for (int i = 0; i < 32; i++) for (int j = 0; j < 4; j++) if (memcmp(&a->vf[i].f[j], &b->vf[i].f[j], 4)) {
        snprintf(why, n, "vf%d.%c %08x (translated) vs %08x", i, "xyzw"[j], *(const u32 *)&a->vf[i].f[j], *(const u32 *)&b->vf[i].f[j]); return; }
    if (memcmp(&a->acc, &b->acc, sizeof a->acc)) { snprintf(why, n, "acc"); return; }
    for (int i = 0; i < 16; i++) if (a->vi[i] != b->vi[i]) { snprintf(why, n, "vi%d %04x (translated) vs %04x", i, a->vi[i], b->vi[i]); return; }
    if (memcmp(&a->q, &b->q, 4)) { snprintf(why, n, "q %08x vs %08x", *(const u32 *)&a->q, *(const u32 *)&b->q); return; }
    if (memcmp(&a->p, &b->p, 4) || memcmp(&a->i, &b->i, 4) || a->r != b->r) { snprintf(why, n, "p/i/r"); return; }
    if (a->status != b->status || a->mac != b->mac || a->clip != b->clip) { snprintf(why, n, "flags st %x/%x mac %x/%x clip %x/%x", a->status, b->status, a->mac, b->mac, a->clip, b->clip); return; }
    if (a->tpc != b->tpc) { snprintf(why, n, "tpc %x vs %x", a->tpc, b->tpc); return; }
    for (u32 i = 0; i < dsize; i += 4) if (memcmp(da + i, db + i, 4)) { snprintf(why, n, "data %#x %08x (translated) vs %08x", i, *(const u32 *)(da + i), *(const u32 *)(db + i)); return; }
    snprintf(why, n, "?");
}

static int same_state(const VU *a, const VU *b, const u8 *da, const u8 *db, u32 dsize) {
    return !memcmp(a->vf, b->vf, sizeof a->vf) && !memcmp(&a->acc, &b->acc, sizeof a->acc) && !memcmp(a->vi, b->vi, sizeof a->vi)
        && !memcmp(&a->q, &b->q, 4) && !memcmp(&a->p, &b->p, 4) && !memcmp(&a->i, &b->i, 4) && a->r == b->r
        && a->status == b->status && a->mac == b->mac && a->clip == b->clip && a->tpc == b->tpc && !memcmp(da, db, dsize);
}

u32 g_vu1_entry; u64 g_vu1_prog;                  /* the VU1 program run last: entry pc and FNV hash (PS2_GS_PROBE shows them) */
/* PS2_VCLOCK (kernel.c) sets this to charge virtual time for each VU1 run's cycles (Run.t,
   stalls included); NULL otherwise */
void (*g_vu_cycles_hook)(int n, u64 cycles);

#define CHARGE() do { if (g_vu_cycles_hook) g_vu_cycles_hook(n, r.t); } while (0)
static void vu_run1(int n, u32 pc);
u64 g_vu1_ns; int g_vu1_clock;          /* PS2_GS_STATS (kernel.c): host time in VU1 programs, less their XGKICKs' GIF and GS work */
static u64 ns_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
void vu_kick_timed(const u8 *data, u32 qw) { u64 t = ns_now(); gif_path1(data, qw); g_vu1_ns -= ns_now() - t; }
void vu_run(int n, u32 pc) {
    if (n != 1 || !g_vu1_clock) { vu_run1(n, pc); return; }
    u64 t = ns_now();
    vu_run1(n, pc);
    g_vu1_ns += ns_now() - t;
}
static void vu_run1(int n, u32 pc) {
    if (!g_vu[0].micro) vu_init();
    VU *v = &g_vu[n];
    Run r;
    int k = g_vu_interp ? -1 : find_prog(n, pc & (v->micro_size - 1));
    if (n == 1) { g_vu1_entry = pc & (v->micro_size - 1); g_vu1_prog = k >= 0 ? vu_progs[k].hash : 0; }
    extern u64 g_vif_stats[8];
    if (n == 1) g_vif_stats[k < 0 ? 6 : 5]++;
    if (n == 1 && tr_state == 1 && g_vu1_prog == tr_hash && g_vu1_entry == tr_entry) {
        static u8 m0[16384], d0[16384]; VU v0 = *v;
        memcpy(m0, v->micro, v->micro_size); memcpy(d0, v->data, v->data_size);
        char *buf = NULL; size_t len = 0;
        g_vu1_trace_fp = open_memstream(&buf, &len); g_vu1_bad = 0;
        vu_run_begin(&r, v); interp(v, &r, pc); vu_run_end(&r, v); CHARGE();
        fclose(g_vu1_trace_fp); g_vu1_trace_fp = NULL;
        if (g_vu1_bad || ++tr_tries >= 400) {
            const char *dir = getenv("PS2_RAMDUMP_DIR"); if (!dir) dir = "work";
            char path[1024]; snprintf(path, sizeof path, "%s/vu1_trace.txt", dir);
            FILE *fp = fopen(path, "w"); if (fp) { fwrite(buf, 1, len, fp); fclose(fp); }
            snprintf(path, sizeof path, "%s/vu1_start.bin", dir);
            fp = fopen(path, "wb"); if (fp) { fwrite(m0, 1, v->micro_size, fp); fwrite(d0, 1, v->data_size, fp); fwrite(&v0, 1, sizeof v0, fp); fclose(fp); }
            LOG("vu1 trace: written (%s a bad triangle, try %d, %zu bytes)", g_vu1_bad ? "with" : "WITHOUT", tr_tries, len);
            tr_state = 2;
        }
        free(buf);
        return;
    }
    if (k < 0) { vu_run_begin(&r, v); interp(v, &r, pc); vu_run_end(&r, v); CHARGE(); return; }
    if (!g_vu_check) {
        /* PS2_GS_PROBE=X,Y:bad also keeps each translated VU1 run's start state and writes the first
           one that draws a bad triangle to PS2_RAMDUMP_DIR/vu1_differ.bin (for vu_prog_check --state) */
        static int snap_on = -1, snapped; static u8 sd[16384]; static VU sv;
        if (snap_on < 0) { const char *e = getenv("PS2_GS_PROBE"); snap_on = e && strstr(e, ":bad") != NULL; }
        int keep = n == 1 && snap_on && !snapped;
        if (keep) { sv = *v; memcpy(sd, v->data, v->data_size); g_vu1_bad = 0; }
        vu_run_begin(&r, v); if (!vu_progs[k].run(&r, pc & (v->micro_size - 1))) interp(v, &r, r.pc); vu_run_end(&r, v);
        if (keep && g_vu1_bad) {
            snapped = 1;
            const char *dir = getenv("PS2_RAMDUMP_DIR"); if (!dir) dir = "work";
            char path[1024]; snprintf(path, sizeof path, "%s/vu1_differ.bin", dir);
            FILE *fp = fopen(path, "wb");
            if (fp) { u32 e = pc & (v->micro_size - 1); fwrite(v->micro, 1, v->micro_size, fp); fwrite(sd, 1, v->data_size, fp); fwrite(&sv, 1, sizeof sv, fp); fwrite(&e, 4, 1, fp); fclose(fp); }
            LOG("vu1: start state of a translated run that drew a bad triangle written to %s", path);
        }
        CHARGE(); return;
    }
    /* lockstep: interpreter on a copy, then the translated program, then compare */
    static u8 data0[16384], data1[16384];
    VU v0 = *v; memcpy(data0, v->data, v->data_size);
    vu_run_begin(&r, v); interp(v, &r, pc); vu_run_end(&r, v);          /* the copy run: not charged */
    VU vi = *v; memcpy(data1, v->data, v->data_size); const u32 ti = r.t;
    *v = v0; memcpy(v->data, data0, v->data_size);
    vu_run_begin(&r, v); if (!vu_progs[k].run(&r, pc & (v->micro_size - 1))) interp(v, &r, r.pc); vu_run_end(&r, v);
    static long checks, bad;
    checks++;
    if (r.t != ti && bad < 20) { bad++; LOG("VU%d lockstep: program %d entry %04x differs from the interpreter (check %ld): %u cycles (translated) vs %u", n, k, pc, checks, r.t, ti); }
    if (!same_state(v, &vi, v->data, data1, v->data_size)) {
        if (bad++ < 20) { char why[160]; state_diff(v, &vi, v->data, data1, v->data_size, why, sizeof why); LOG("VU%d lockstep: program %d entry %04x differs from the interpreter (check %ld): %s", n, k, pc, checks, why); }
        if (bad == 1) {     /* the first difference's start state, for tests/vu_prog_check --state */
            const char *dir = getenv("PS2_RAMDUMP_DIR"); if (!dir) dir = "work";
            char path[1024]; snprintf(path, sizeof path, "%s/vu%d_differ.bin", dir, n);
            FILE *fp = fopen(path, "wb");       /* micro memory, data memory, the VU struct, the entry pc */
            if (fp) { u32 e = pc & (v->micro_size - 1); fwrite(v->micro, 1, v->micro_size, fp); fwrite(data0, 1, v->data_size, fp); fwrite(&v0, 1, sizeof v0, fp); fwrite(&e, 4, 1, fp); fclose(fp); LOG("VU%d lockstep: start state written to %s", n, path); }
        }
    } else if ((checks & (checks - 1)) == 0) LOG("VU%d lockstep: %ld runs match", n, checks);
    CHARGE();       /* after the comparison: the charge can run interrupt handlers that touch VU1 */
}
#undef CHARGE
