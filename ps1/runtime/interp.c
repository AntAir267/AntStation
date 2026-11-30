/* PS1 layer: the R3000A interpreter (MIPS I + COP0 + GTE, exact load delays). Our own code.

   It runs whatever has no C function: overlays and code loaded at run time, the boot loader, programs run with
   --interp, and addresses inside translated code that aren't function starts (a setjmp return point, say).
   Entered through guest_fn_slow (interp_entry) or interp_run; it returns to its C caller when a jump lands on the
   return address the call was made with (c->r[31] at entry) with the stack pointer back at or above its entry
   value, so recursion inside interpreted code doesn't end it early. A jump to an address that has a C function
   (the armed program table, the BIOS vectors 0xa0/0xb0/0xc0 and our kernel stubs) calls it and continues at
   c->r[31] when it returns, as the translated code would have. Calls from C back into interpreted code nest.

   Load delays (psx-spx "CPU Load Delay"): a load's register is written after the next instruction; a write to
   the same register by that instruction wins; a second load into it replaces the first; lwl/lwr merge with the
   pending value. These are the rules psxc.py implements (ps1/DESIGN.md "The translator"), so the two agree by
   construction and the instruction check compares them (ps1/tests). A pending load is written before a call into C.
   Time: one cycle per instruction plus 4 per load (psxc.py counts loops the same way); events and interrupts are
   checked at every taken branch or jump.
   Each external entry is logged once per (address, code hash) as an overlay entry (the list Stage 6's overlay
   translation will use). */
#include <time.h>
#include "ps1.h"

int interp_only;
u64 interp_insns;
static u64 n_entries, n_native_calls;
static double interp_secs;
static int depth;

guest_fn_t ps1_native(u32 a);                  /* main.c: the C function for a, or NULL */

/* ---------------------------------------------------------------- overlay entry log */
#define SEEN_N 4096
static u32 seen_a[SEEN_N];
static u32 seen_h[SEEN_N];
static int n_seen;

static u32 code_hash(u32 a) {
    u32 h = 2166136261u;
    for (int i = 0; i < 16; i++) { h ^= RD32(a + 4u * (u32)i); h *= 16777619u; }
    return h;
}

static void note_entry(u32 a) {
    const u32 h = code_hash(a);
    for (int i = 0; i < n_seen; i++) if (seen_a[i] == a && seen_h[i] == h) return;
    if (n_seen < SEEN_N) { seen_a[n_seen] = a; seen_h[n_seen] = h; n_seen++; }
    ps1_logf("interp: entry %08x code %08x (field %d)\n", a, h, ps1_frames);
    ovl_capture(a);
}

static double now_secs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static int mapped(u32 a) {
    const u32 p = a & 0x1fffffffu;
    return p < 0x00800000u || (p >= 0x1f800000u && p < 0x1f800400u && (a >> 29) != 5) || (p >= 0x1fc00000u && p < 0x1fc80000u);
}

static void bad_pc(CPU *c, u32 pc, u32 from) {
    ps1_logf("interp: execution at unmapped %08x (from %08x, ra %08x, sp %08x)\n", pc, from, c->r[31], c->r[29]);
    longjmp(ps1_exit_jmp, 3);
}

void guest_break(CPU *c, u32 pc, u32 code) {
    (void)c;
    ps1_logf("ps1: break %u at %08x\n", code, pc);
}

void interp_run(CPU *c, u32 start, u32 ret, u32 ret_sp) {
    double t0 = now_secs();
    depth++;
    n_entries++;
    u32 pc = start, npc = start + 4;
    int ld_r = 0;                                 /* the load waiting for its delay slot */
    u32 ld_v = 0;
    int slot = 0;                                 /* 1/2: this instruction is the delay slot of a taken branch/jump */
    u32 from = start;

    for (;;) {
        const u32 cur = pc;
        if ((cur & 3) || !mapped(cur)) bad_pc(c, cur, from);
        const u32 w = RD32(cur);
        const int this_slot = slot;
        slot = 0;
        pc = npc;
        npc += 4;
        interp_insns++;
        c->cycles++;
        PROF_ADD(ps1_prof_interp_cyc, 1);
        const int cur_r = ld_r;
        u32 cur_v = ld_v;
        int keep = cur_r;                         /* the pending load lands after this instruction unless cancelled */
        ld_r = 0;
        const u32 op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
        const u32 S = c->r[rs], T = c->r[rt], imm = w & 0xffff;
        const u32 si = (u32)(s32)(s16)imm;
#define SET(r_, v_) do { const u32 r__ = (r_); const u32 v__ = (v_); if (r__) { c->r[r__] = v__; if (r__ == (u32)keep) keep = 0; } } while (0)
#define LOAD(r_, v_) do { const u32 r__ = (r_); const u32 v__ = (v_); if (r__ == (u32)keep) keep = 0; ld_r = (int)r__; ld_v = v__; } while (0)
#define TAKE(t_, k_) do { npc = (t_); slot = (k_); from = cur; } while (0)
        if (op >= 0x20 && op <= 0x26) { c->cycles += 4; PROF_ADD(ps1_prof_interp_cyc, 4); }   /* a load's memory time (as psxc.py's IRQ_CHECK counts it) */
        switch (op) {
        case 0x00:
            switch (w & 63) {
            case 0x00: SET(rd, T << sa); break;
            case 0x02: SET(rd, T >> sa); break;
            case 0x03: SET(rd, (u32)((s32)T >> sa)); break;
            case 0x04: SET(rd, T << (S & 31)); break;
            case 0x06: SET(rd, T >> (S & 31)); break;
            case 0x07: SET(rd, (u32)((s32)T >> (S & 31))); break;
            case 0x08: TAKE(S, 2); break;
            case 0x09: SET(rd, cur + 8); TAKE(S, 2); break;
            case 0x0c:
                if (keep) { c->r[keep] = cur_v; keep = 0; }
                c->pc = cur;
                interp_secs += now_secs() - t0; bios_syscall(c, cur); t0 = now_secs();
                break;
            case 0x0d: guest_break(c, cur, (w >> 6) & 0xfffff); break;
            case 0x10: SET(rd, c->hi); break;
            case 0x11: c->hi = S; break;
            case 0x12: SET(rd, c->lo); break;
            case 0x13: c->lo = S; break;
            case 0x18: MULT(c, (u64)((s64)(s32)S * (s32)T)); break;
            case 0x19: MULT(c, (u64)S * T); break;
            case 0x1a: DIV(c, S, T); break;
            case 0x1b: DIVU(c, S, T); break;
            case 0x20: case 0x21: SET(rd, S + T); break;      /* add: no overflow trap (DESIGN.md "Overflow") */
            case 0x22: case 0x23: SET(rd, S - T); break;
            case 0x24: SET(rd, S & T); break;
            case 0x25: SET(rd, S | T); break;
            case 0x26: SET(rd, S ^ T); break;
            case 0x27: SET(rd, ~(S | T)); break;
            case 0x2a: SET(rd, (s32)S < (s32)T); break;
            case 0x2b: SET(rd, S < T); break;
            default: goto unknown;
            }
            break;
        case 0x01: {
            const int ge = (rt & 1) != 0, link = (rt & 0x1e) == 0x10;
            const int t = ge ? (s32)S >= 0 : (s32)S < 0;
            if (link) SET(31, cur + 8);           /* links whether or not it is taken */
            if (t) TAKE(cur + 4 + (si << 2), link ? 2 : 1);
            break;
        }
        case 0x02: TAKE(((cur + 4) & 0xf0000000u) | ((w & 0x3ffffff) << 2), 2); break;
        case 0x03: SET(31, cur + 8); TAKE(((cur + 4) & 0xf0000000u) | ((w & 0x3ffffff) << 2), 2); break;
        case 0x04: if (S == T) TAKE(cur + 4 + (si << 2), 1); break;
        case 0x05: if (S != T) TAKE(cur + 4 + (si << 2), 1); break;
        case 0x06: if ((s32)S <= 0) TAKE(cur + 4 + (si << 2), 1); break;
        case 0x07: if ((s32)S > 0) TAKE(cur + 4 + (si << 2), 1); break;
        case 0x08: case 0x09: SET(rt, S + si); break;
        case 0x0a: SET(rt, (s32)S < (s32)si); break;
        case 0x0b: SET(rt, S < si); break;
        case 0x0c: SET(rt, S & imm); break;
        case 0x0d: SET(rt, S | imm); break;
        case 0x0e: SET(rt, S ^ imm); break;
        case 0x0f: SET(rt, imm << 16); break;
        case 0x10:                                /* COP0 */
            if (rs == 0) LOAD(rt, cop0_read(c, (int)rd));
            else if (rs == 4) cop0_write(c, (int)rd, T);
            else if (rs == 0x10 && (w & 63) == 0x10) cop0_rfe(c);
            else goto unknown;
            break;
        case 0x12:                                /* COP2 = GTE */
            if (w & (1u << 25)) gte_command(c, w & 0x1ffffff);
            else if (rs == 0) LOAD(rt, gte_read_data(c, (int)rd));
            else if (rs == 2) LOAD(rt, gte_read_ctrl(c, (int)rd));
            else if (rs == 4) gte_write_data(c, (int)rd, T);
            else if (rs == 6) gte_write_ctrl(c, (int)rd, T);
            else goto unknown;
            break;
        case 0x20: LOAD(rt, (u32)RD8S(S + si)); break;
        case 0x21: LOAD(rt, (u32)RD16S(S + si)); break;
        case 0x22: LOAD(rt, LWL(S + si, rt == (u32)cur_r && cur_r ? cur_v : T)); break;
        case 0x23: LOAD(rt, RD32(S + si)); break;
        case 0x24: LOAD(rt, RD8(S + si)); break;
        case 0x25: LOAD(rt, RD16(S + si)); break;
        case 0x26: LOAD(rt, LWR(S + si, rt == (u32)cur_r && cur_r ? cur_v : T)); break;
        case 0x28: WR8(S + si, T); break;
        case 0x29: WR16(S + si, T); break;
        case 0x2a: SWL(S + si, T); break;
        case 0x2b: WR32(S + si, T); break;
        case 0x2e: SWR(S + si, T); break;
        case 0x32: gte_write_data(c, (int)rt, RD32(S + si)); break;     /* lwc2 */
        case 0x3a: WR32(S + si, gte_read_data(c, (int)rt)); break;      /* swc2 */
        default:
        unknown:
            ps1_logf("interp: unknown instruction %08x at %08x\n", w, cur);
            break;
        }
#undef SET
#undef LOAD
#undef TAKE
        if (keep) c->r[keep] = cur_v;
        c->r[0] = 0;
        if (!this_slot) continue;

        /* arrived at a branch (1) or jump (2) target */
        for (;;) {
            if (pc == ret && c->r[29] >= ret_sp) goto out;
            if (this_slot != 2) break;
            guest_fn_t f = ps1_native(pc);
            if (!f) break;
            if (ld_r) { c->r[ld_r] = ld_v; ld_r = 0; }
            n_native_calls++;
            interp_secs += now_secs() - t0;
            f(c);
            t0 = now_secs();
            from = pc;
            pc = c->r[31];
        }
        if (c->cycles >= c->next_event) {
            if (ld_r) { c->r[ld_r] = ld_v; ld_r = 0; }
            interp_secs += now_secs() - t0; ps1_event(c); t0 = now_secs();
        }
        npc = pc + 4;
    }
out:
    if (ld_r) c->r[ld_r] = ld_v;
    depth--;
    interp_secs += now_secs() - t0;
}

/* guest_fn_slow's fallback: guest_fn(a)(c) with a kept here for the call that follows at once */
static u32 entry_addr;
static void interp_entry(CPU *c) {
    const u32 a = entry_addr;
    note_entry(a);
    interp_run(c, a, c->r[31], c->r[29]);
}
guest_fn_t interp_fallback(u32 a) { entry_addr = a; return interp_entry; }

void interp_stats(FILE *f) {
    fprintf(f, "interp: %llu instructions in %.3f s (%llu entries, %d distinct entry points, %llu calls into C)\n",
            (unsigned long long)interp_insns, interp_secs, (unsigned long long)n_entries, n_seen, (unsigned long long)n_native_calls);
}
