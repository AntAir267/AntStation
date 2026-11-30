/* PS1 instruction check, the oracle: the toolkit's IOP R3000 interpreter (runtime/iopcore.c, iop_execute, one
   instruction per call) with the R3000's load delay and the COP0/COP2 moves added around it. Our own code.

   iop_execute writes a load's result at once (IOP.md: "no load delay, documented choice"). The PS1 needs the
   delay, so each step here does what the R3000 does (psx-spx "CPU Load Delay"; the double-load and lwl/lwr rules
   as DuckStation and Mednafen model them, from their documentation, not their code):
   - a load (lb lbu lh lhu lw lwl lwr, mfc0, mfc2, cfc2) puts its result in a pending slot instead of the register;
   - the pending value is written after the *next* instruction, unless that instruction wrote the same register
     itself (its write wins) or was another load to it (the first value is dropped);
   - lwl/lwr merge with the pending value when the pending load targets their register.
   COP0 and COP2 (which the IOP core doesn't have, or has for the IOP's needs) are plain register files here, the
   same as the stage-1 runtime (ps1/runtime/gte_stub.c, the test's cop0_*): this checks the CPU side and the delays,
   not the GTE's maths. ps1/DESIGN.md "Instruction check" has this oracle's limits. */
#include "iop_stubs.h"
#include "insn_check.h"

/* what the IOP core's kernel wants that these tests never reach */
static int faulted;

void oracle_load_image(const uint32_t *words, int n, uint32_t base) {
    for (int i = 0; i < n; i++) iop_set_ram32(base + 4u * (u32)i, words[i]);
}

static int delayed_dest(u32 w) {
    const u32 op = w >> 26, sub = (w >> 21) & 31;
    if (op >= 0x20 && op <= 0x26) return (int)((w >> 16) & 31);
    if (op == 0x10 && sub == 0) return (int)((w >> 16) & 31);
    if (op == 0x12 && (sub == 0 || sub == 2)) return (int)((w >> 16) & 31);
    return 0;
}

static int now_dest(u32 w) {
    const u32 op = w >> 26, f = w & 63;
    if (op == 0) {
        if (f == 8 || f == 0x0c || f == 0x0d || f == 0x11 || f == 0x13 || (f >= 0x18 && f <= 0x1b)) return 0;
        return (int)((w >> 11) & 31);
    }
    if (op == 1) return (((w >> 16) & 0x1e) == 0x10) ? 31 : 0;
    if (op == 3) return 31;
    if (op >= 8 && op <= 0x0f) return (int)((w >> 16) & 31);
    return 0;
}

int oracle_run(TestState *s, uint32_t entry, uint32_t sentinel) {
    IopCpu c;
    memset(&c, 0, sizeof c);
    memcpy(c.r, s->r, sizeof c.r);
    c.r[0] = 0;
    c.hi = s->hi;
    c.lo = s->lo;
    c.pc = entry;
    c.npc = entry + 4;
    memcpy(iop_ram_ptr(BUF_ADDR), s->buf, BUF_SIZE);
    int pend = 0;
    u32 pend_val = 0;
    for (int steps = 0; steps < 100000; steps++) {
        if (c.pc == sentinel) {
            if (pend) c.r[pend] = pend_val;
            memcpy(s->r, c.r, sizeof c.r);
            s->hi = c.hi;
            s->lo = c.lo;
            memcpy(s->buf, iop_ram_ptr(BUF_ADDR), BUF_SIZE);
            return 0;
        }
        const u32 pc = c.pc, w = iop_ram32(pc), op = w >> 26, sub = (w >> 21) & 31;
        const u32 rt = (w >> 16) & 31, rd = (w >> 11) & 31;
        const int dreg = delayed_dest(w), nreg = now_dest(w);
        u32 val = 0;
        int ours = 1;
        if (op == 0x10) {                                       /* COP0 */
            if (sub == 0) val = rd == 15 ? 2u : s->cop0[rd];
            else if (sub == 4) s->cop0[rd] = c.r[rt];
            else if (sub == 0x10 && (w & 63) == 0x10) s->cop0[12] = (s->cop0[12] & ~0xfu) | ((s->cop0[12] >> 2) & 0xfu);
            else return -1;
        } else if (op == 0x12) {                                /* COP2: the GTE's registers */
            if (sub == 0) val = s->gd[rd];
            else if (sub == 2) val = s->gc[rd];
            else if (sub == 4) s->gd[rd] = c.r[rt];
            else if (sub == 6) s->gc[rd] = c.r[rt];
            else if (!(sub & 0x10)) return -1;                  /* a command: the stub only counts it */
        } else if (op == 0x32) {                                /* lwc2 */
            s->gd[rt] = iop_read32(c.r[(w >> 21) & 31] + (u32)(s32)(s16)(w & 0xffff));
        } else if (op == 0x3a) {                                /* swc2 */
            iop_write32(c.r[(w >> 21) & 31] + (u32)(s32)(s16)(w & 0xffff), s->gd[rt]);
        } else {
            ours = 0;
        }
        if (ours) {
            c.pc = c.npc;
            c.npc += 4;
        } else {
            u32 save = 0;
            if (dreg) {
                save = c.r[dreg];
                if ((op == 0x22 || op == 0x26) && pend == dreg) c.r[dreg] = pend_val;   /* lwl/lwr merge */
            }
            s64 budget = 1;
            g_iop_switch = 0;
            iop_execute(&c, &budget);
            if (g_iop_switch || faulted) return -1;
            if (dreg) { val = c.r[dreg]; c.r[dreg] = save; }
        }
        if (pend && pend != nreg && pend != dreg) c.r[pend] = pend_val;
        pend = dreg;
        pend_val = val;
        c.r[0] = 0;
    }
    return -1;
}
