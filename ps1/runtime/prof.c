/* PS1 layer: the guest-time profile (a build with -DPS1_PROF; ps1/DESIGN.md "Stage 5: flight speed"). Our own code.

   Where guest time goes, for pacing questions: with PS1_PROF defined, every translated loop's IRQ_CHECK (cpu.h)
   adds its cycles to its own site (file and line of the generated C), the interpreter adds its own instruction
   time, the BIOS its call costs and its idle jumps (WaitEvent), all per field. A game's config can mark functions
   with PATCH_ENTRY "ps1_prof_fn(c, ADDR);" to count their calls per field (with a0, for VSync's mode).
   <PREFIX>_PROF=FROM:TO turns it on for fields FROM..TO and writes the report into the log at TO: one row a field
   (cycles by kind, display-start writes, marked calls), then the top loop sites over the window.
   Without PS1_PROF nothing here is called: the normal build pays nothing. */
#include "ps1.h"

#ifdef PS1_PROF
int ps1_prof_on;
u64 ps1_prof_loop_cyc, ps1_prof_bios_cyc, ps1_prof_idle_cyc, ps1_prof_interp_cyc;
u64 ps1_prof_disp_starts;
static int from_f, to_f, parsed;
static ProfSite *sites;

#define FN_MAX 16
static u32 fn_addr[FN_MAX];
static int fn_n;
static u32 fn_calls[FN_MAX], fn_a0_hist[FN_MAX][4];   /* a0 = 0, 1, 2, other */

typedef struct Row { int field; u64 total, loop, interp, bios, idle; u32 disp; u32 calls[FN_MAX]; u32 a0[FN_MAX][4]; } Row;
static Row *rows;
static int n_rows;
static s64 field_c0;
static u64 c_loop0, c_interp0, c_bios0, c_idle0, d0;

void ps1_prof_site(ProfSite *s) { s->next = sites; sites = s; }

void ps1_prof_fn(CPU *c, u32 a) {
    if (!ps1_prof_on) return;
    int i;
    for (i = 0; i < fn_n && fn_addr[i] != a; i++) {}
    if (i == fn_n) { if (fn_n == FN_MAX) return; fn_addr[fn_n++] = a; }
    fn_calls[i]++;
    const u32 m = c->r[4];
    fn_a0_hist[i][m < 3 ? m : 3]++;
}

static void report(void) {
    ps1_logf("prof: fields %d-%d: per field: cycles total / loops / interp / bios / idle, display starts, calls (a0=0,1,2,other)\n", from_f, to_f);
    ps1_logf("prof: functions:");
    for (int i = 0; i < fn_n; i++) ps1_logf(" [%d]=%08x", i, fn_addr[i]);
    ps1_logf("\n");
    for (int r = 0; r < n_rows; r++) {
        const Row *w = &rows[r];
        ps1_logf("prof: f%d %llu / %llu / %llu / %llu / %llu disp %u", w->field, (unsigned long long)w->total,
                 (unsigned long long)w->loop, (unsigned long long)w->interp, (unsigned long long)w->bios,
                 (unsigned long long)w->idle, w->disp);
        for (int i = 0; i < fn_n; i++) ps1_logf(" [%d]%u(%u,%u,%u,%u)", i, w->calls[i], w->a0[i][0], w->a0[i][1], w->a0[i][2], w->a0[i][3]);
        ps1_logf("\n");
    }
    /* top sites by cycles */
    int n = 0;
    for (ProfSite *s = sites; s; s = s->next) n++;
    ProfSite **v = malloc(sizeof *v * (size_t)(n ? n : 1));
    n = 0;
    for (ProfSite *s = sites; s; s = s->next) if (s->cyc) v[n++] = s;
    for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (v[j]->cyc > v[i]->cyc) { ProfSite *t = v[i]; v[i] = v[j]; v[j] = t; }
    u64 sum = 0;
    for (int i = 0; i < n; i++) sum += v[i]->cyc;
    ps1_logf("prof: %d loop sites, %llu cycles; top 60 (cycles, iterations, cycles an iteration, site):\n", n, (unsigned long long)sum);
    for (int i = 0; i < n && i < 60; i++)
        ps1_logf("prof: site %llu %llu %llu %s:%d\n", (unsigned long long)v[i]->cyc, (unsigned long long)v[i]->hits,
                 (unsigned long long)(v[i]->hits ? v[i]->cyc / v[i]->hits : 0), v[i]->file, v[i]->line);
    free(v);
}

/* called once a field from main.c's ps1_field */
void ps1_prof_field(void) {
    if (!parsed) {
        parsed = 1;
        const char *e = ps1_genv("PROF");
        if (!e || sscanf(e, "%d:%d", &from_f, &to_f) != 2 || to_f <= from_f) return;
        rows = calloc((size_t)(to_f - from_f + 1), sizeof *rows);
    }
    if (!rows) return;
    const int f = ps1_frames;
    if (ps1_prof_on && n_rows < to_f - from_f) {
        Row *w = &rows[n_rows++];
        w->field = f - 1;
        w->total = (u64)(ps1_cpu.cycles - field_c0);
        w->loop = ps1_prof_loop_cyc - c_loop0; w->interp = ps1_prof_interp_cyc - c_interp0;
        w->bios = ps1_prof_bios_cyc - c_bios0; w->idle = ps1_prof_idle_cyc - c_idle0;
        w->disp = (u32)(ps1_prof_disp_starts - d0);
        memcpy(w->calls, fn_calls, sizeof fn_calls); memcpy(w->a0, fn_a0_hist, sizeof fn_a0_hist);
    }
    memset(fn_calls, 0, sizeof fn_calls); memset(fn_a0_hist, 0, sizeof fn_a0_hist);
    field_c0 = ps1_cpu.cycles;
    c_loop0 = ps1_prof_loop_cyc; c_interp0 = ps1_prof_interp_cyc; c_bios0 = ps1_prof_bios_cyc; c_idle0 = ps1_prof_idle_cyc;
    d0 = ps1_prof_disp_starts;
    if (f == from_f) {
        ps1_prof_on = 1;
        for (ProfSite *s = sites; s; s = s->next) s->cyc = s->hits = 0;
    }
    if (f == to_f && ps1_prof_on) { ps1_prof_on = 0; report(); }
}
#else
void ps1_prof_fn(CPU *c, u32 a) { (void)c; (void)a; }
void ps1_prof_field(void) {}
#endif
