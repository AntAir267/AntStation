/* The $gp interrupt handlers run with (runtime/kernel.c): the one their registering code had, as on the EE, for INTC and DMAC
   handlers, alarms and Deci2. SetupThread names one $gp, as a boot program does; the handlers register under others.
   No threads run: one is made by hand and the test makes its system calls. Hand-written (audit: not generated).
   Build: make -f tests/ee_sys.mk check */
#include "../runtime/kernel.c"
#include <stdarg.h>
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* what kernel.c needs from the rest of the runtime */
int g_log_level = 2; long g_max_frames, g_bt_frame;
u64 g_gs_frame, g_gs_kicks, g_gs_flips, g_gs_pixels, g_vif_stats[8], g_vu1_ns; int g_vu1_clock;
u8 g_gs_mem[1];
void (*g_vu_cycles_hook)(int n, u64 cycles); void (*g_gs_fill_hook)(u64 pixels);
const Ps2Game g_game = { .name = "test", .boot = "TEST" };
static char log_text[8192];
void log_line(const char *f, ...) {
    const size_t n = strlen(log_text); va_list v; va_start(v, f);
    vsnprintf(log_text + n, sizeof log_text - n, f, v); va_end(v);
    strncat(log_text, "\n", sizeof log_text - strlen(log_text) - 1);
}
_Noreturn void fatal(const char *f, ...) { printf("fatal: %s\n", f); exit(1); }
void video_pump(void) {}
void movie_vsync(void) {}
int movie_active(void) { return 0; }
void pad_vsync(void) {}
void gs_vsync(void) {}
void gsvk_sync(void) {}
u64 gs_pictures(u64 from[2]) { (void)from; return 0; }
u64 gs_priv_read(u32 a) { (void)a; return 0; }
void vu_miss_report(void) {}
void iop_core_run(void) {}
void hang_progress(uint64_t drawn) { (void)drawn; }
void hw_tick(u64 now) { (void)now; }
void hw_timers_poll(u64 now) { (void)now; }
u64 hw_timers_next(void) { return ~0ull; }
void hw_set_crt(u32 a, u32 b, u32 d) { (void)a; (void)b; (void)d; }
u32 hw_gs_imr(void) { return 0; }
void hw_set_gs_imr(u32 v) { (void)v; }
u64 sif_next_due_us(void) { return 0; }
void sif_pump(void) {}
u32 sif_set_dma(u32 l, u32 n) { (void)l; (void)n; return 0; }
s32 sif_dma_stat(u32 id) { (void)id; return -1; }
void sif_set_reg(u32 r, u32 v) { (void)r; (void)v; }
u32 sif_get_reg(u32 r) { (void)r; return 0; }

/* the guest: handlers that note who ran, with which $gp */
#define BOOT 0x01b00010u                /* SetupThread's */
#define GAME 0x00400020u                /* a second image's */
#define THIRD 0x01234560u               /* the thread's while interrupts come: nobody's handler should see it */
#define KSEG 0x80012340u                /* bit 31 set: sign-extended in the register, as lui leaves it */
#define TEXT 0x00100000u
enum { F_FIRST, F_SECOND, F_LAST, F_ALARM, F_SETS_ALARM, F_DECI2, F_AGAIN, F_OWN_GP, F_REPLACED, F_N };
#define FN(f) (TEXT + (f) * 4u)
static struct { int fn; u64 gp; u32 a0, a1, a2; } ran[64];
static int n_ran;
static void note(CPU *c, int fn, u32 ret) {
    if (n_ran < 64) { ran[n_ran].fn = fn; ran[n_ran].gp = c->r[28].d[0]; ran[n_ran].a0 = A0; ran[n_ran].a1 = A1; ran[n_ran].a2 = A2; }
    n_ran++;
    RET(ret);
}
static u32 sys(CPU *c, int num, u32 a0, u32 a1, u32 a2) {
    c->r[3].d[0] = (u64)(s64)num; c->r[4].d[0] = SX32(a0); c->r[5].d[0] = SX32(a1); c->r[6].d[0] = SX32(a2); c->r[8].d[0] = 0;
    guest_syscall(c, 0);
    return (u32)c->r[2].d[0];
}
static void f_first(CPU *c) { note(c, F_FIRST, 1); }
static void f_second(CPU *c) { note(c, F_SECOND, 1); }
static void f_last(CPU *c) { note(c, F_LAST, 0); }                       /* 0 ends the chain */
static void f_alarm(CPU *c) { note(c, F_ALARM, 0); }
static void f_sets_alarm(CPU *c) { note(c, F_SETS_ALARM, 0); sys(c, -0x1e, 10, FN(F_ALARM), 77); RET(1); }
static void f_deci2(CPU *c) { note(c, F_DECI2, 0); }
static void f_again(CPU *c) { note(c, F_AGAIN, 0); if (n_ran == 1) sys(c, -0x1e, 10, FN(F_AGAIN), 5); }     /* sets itself again, once */
/* changes $gp and leaves it so: what it registers from then on has the new one, nobody else sees it */
static void f_own_gp(CPU *c) { note(c, F_OWN_GP, 1); c->r[28].d[0] = SX32(KSEG); sys(c, -0x1e, 10, FN(F_ALARM), 9); RET(1); }
/* gives its own slot to another handler while it runs */
static u32 my_slot;
static void f_replaced(CPU *c) {
    note(c, F_REPLACED, 1); sys(c, 0x11, 10, my_slot, 0);
    c->r[28].d[0] = SX32(KSEG); sys(c, 0x10, 10, FN(F_SECOND), 0); RET(1);
}
const u32 guest_text_start = TEXT, guest_text_end = TEXT + F_N * 4;
const guest_fn_t guest_table[F_N] = { f_first, f_second, f_last, f_alarm, f_sets_alarm, f_deci2, f_again, f_own_gp, f_replaced };

static CPU *me;
static void set_gp(u32 gp) { me->r[28].d[0] = SX32(gp); }
static u32 call(u32 gp, int num, u32 a0, u32 a1, u32 a2) { set_gp(gp); const u32 r = sys(me, num, a0, a1, a2); set_gp(THIRD); return r; }
/* time passes and interrupts come while the thread has a third $gp */
static void interrupts(u32 us) {
    n_ran = 0; set_gp(THIRD);
    v_us += us; k_poll();
    CHECK(me->r[28].d[0] == THIRD, "the interrupted thread's $gp is now %llx", (unsigned long long)me->r[28].d[0]);
}
#define RAN(i, f, g) do { \
    CHECK(n_ran > (i) && ran[i].fn == (f), "call %d: handler %d of %d calls, want %d", i, n_ran > (i) ? ran[i].fn : -1, n_ran, f); \
    CHECK(n_ran > (i) && ran[i].gp == SX32(g), "call %d: $gp %llx, want %llx", i, n_ran > (i) ? (unsigned long long)ran[i].gp : 0ull, (unsigned long long)SX32(g)); } while (0)

int main(void) {
    mem_init();
    g_vclock = 8; next_vsync_us = ~0ull;             /* time moves when the test says; no VBLANK until asked for */
    cur = thread_new(1); cur->status = TS_READY; me = &cur->c;
    call(THIRD, 0x3c, BOOT, 0x01f00000, 0x10000);  /* SetupThread */
    CHECK(cur->gp == BOOT, "SetupThread's $gp");

    /* INTC, through a real VBLANK: the game's handler, then the boot program's; the one that answers 0 ends the chain */
    const u32 h1 = call(GAME, 0x10, 2, FN(F_FIRST), 0), h2 = call(BOOT, 0x10, 2, FN(F_SECOND), 0);
    call(KSEG, 0x10, 2, FN(F_LAST), 0); call(GAME, 0x10, 2, FN(F_FIRST), 0);
    call(GAME, 0x14, 2, 0, 0);
    next_vsync_us = v_us; interrupts(1); next_vsync_us = ~0ull;
    CHECK(n_ran == 3, "INTC: %d handlers ran, want 3", n_ran);
    RAN(0, F_FIRST, GAME); RAN(1, F_SECOND, BOOT); RAN(2, F_LAST, KSEG);
    CHECK(ran[0].a0 == 2, "cause %u", ran[0].a0);
    /* a slot used again has its new owner's */
    call(BOOT, 0x11, 2, h1, 0); call(BOOT, 0x11, 2, h2, 0);
    CHECK(call(BOOT, 0x10, 2, FN(F_FIRST), 0) == h1, "the freed slot is used again");
    k_irq_raise(2); interrupts(1);
    CHECK(n_ran == 2, "INTC: %d handlers ran, want 2", n_ran); RAN(0, F_FIRST, BOOT); RAN(1, F_LAST, KSEG);

    /* DMAC */
    call(GAME, 0x12, 5, FN(F_FIRST), 0); call(BOOT, 0x12, 5, FN(F_SECOND), 0); call(GAME, 0x16, 5, 0, 0);
    k_dmac_raise(5); interrupts(1);
    CHECK(n_ran == 2, "DMAC: %d handlers ran, want 2", n_ran); RAN(0, F_FIRST, GAME); RAN(1, F_SECOND, BOOT);

    /* registered with $gp 0: runs with 0, and the log says so; not for the others */
    CHECK(!strstr(log_text, "with $gp 0"), "the log names a $gp of 0 too early");
    call(0, 0x12, 6, FN(F_FIRST), 0); call(GAME, 0x16, 6, 0, 0);
    CHECK(strstr(log_text, "AddDmacHandler(6, 00100000): registered with $gp 0"), "a $gp of 0 isn't logged");
    k_dmac_raise(6); interrupts(1); CHECK(n_ran == 1, "%d ran", n_ran); RAN(0, F_FIRST, 0);

    /* alarms: SetAlarm and iSetAlarm, their arguments, and one set inside a handler */
    call(GAME, 0x18, 10, FN(F_ALARM), 55); call(BOOT, -0x1e, 20, FN(F_ALARM), 66);
    interrupts(700); CHECK(n_ran == 1, "first alarm: %d ran", n_ran); RAN(0, F_ALARM, GAME);
    CHECK(ran[0].a1 == 10 && ran[0].a2 == 55, "alarm's time %u, argument %u", ran[0].a1, ran[0].a2);
    interrupts(700); CHECK(n_ran == 1, "second alarm: %d ran", n_ran); RAN(0, F_ALARM, BOOT);
    call(GAME, 0x10, 9, FN(F_SETS_ALARM), 0); call(GAME, 0x14, 9, 0, 0);
    k_irq_raise(9); interrupts(1); CHECK(n_ran == 1, "%d ran", n_ran); RAN(0, F_SETS_ALARM, GAME);
    interrupts(700); CHECK(n_ran == 1, "alarm set in a handler: %d ran", n_ran); RAN(0, F_ALARM, GAME);
    CHECK(ran[0].a2 == 77, "its argument %u", ran[0].a2);

    /* an alarm that sets itself again keeps its $gp */
    call(GAME, 0x18, 10, FN(F_AGAIN), 5);
    interrupts(700); CHECK(n_ran == 1, "%d ran", n_ran); RAN(0, F_AGAIN, GAME);
    v_us += 700; n_ran = 1; k_poll(); CHECK(n_ran == 2, "set again: %d ran", n_ran - 1); RAN(1, F_AGAIN, GAME);
    interrupts(5000); CHECK(n_ran == 0, "an alarm too many: %d", n_ran);

    /* a handler that changes $gp: not the next handler's affair nor the thread's, but the alarm's it sets afterwards */
    call(GAME, 0x10, 11, FN(F_OWN_GP), 0); call(BOOT, 0x10, 11, FN(F_LAST), 0); call(GAME, 0x14, 11, 0, 0);
    k_irq_raise(11); interrupts(1); CHECK(n_ran == 2, "%d ran", n_ran); RAN(0, F_OWN_GP, GAME); RAN(1, F_LAST, BOOT);
    interrupts(700); CHECK(n_ran == 1, "%d ran", n_ran); RAN(0, F_ALARM, KSEG);

    /* a handler that gives its slot away while it runs: the next one in the chain has its own, and next time so has the new one */
    my_slot = call(GAME, 0x10, 10, FN(F_REPLACED), 0); call(BOOT, 0x10, 10, FN(F_LAST), 0); call(GAME, 0x14, 10, 0, 0);
    k_irq_raise(10); interrupts(1); CHECK(n_ran == 2, "%d ran", n_ran); RAN(0, F_REPLACED, GAME); RAN(1, F_LAST, BOOT);
    k_irq_raise(10); interrupts(1); CHECK(n_ran == 2, "%d ran", n_ran); RAN(0, F_SECOND, KSEG); RAN(1, F_LAST, BOOT);

    /* no thread is running (the idle loop's stand-in): the same */
    { Thread *const t = cur; Thread idle = { 0 }; cur = &idle; n_ran = 0; k_dmac_raise(5); deliver(); cur = t; }
    CHECK(n_ran == 2, "idle: %d ran", n_ran); RAN(0, F_FIRST, GAME); RAN(1, F_SECOND, BOOT);

    /* Deci2: the opener's, when the events come with the interrupts and when another program polls */
    WRF32(0x1000, 0x210); WRF32(0x1004, 0); WRF32(0x1008, FN(F_DECI2)); WRF32(0x100c, 0);
    const u32 s = call(GAME, 0x7c, 1, 0x1000, 0);
    WRF32(0x1010, s);
    n_ran = 0; call(BOOT, 0x7c, 3, 0x1010, 0);        /* send: the events come as the call ends */
    CHECK(n_ran == 2, "Deci2 send: %d calls, want 2", n_ran); RAN(0, F_DECI2, GAME); RAN(1, F_DECI2, GAME);
    guest_di(me); call(BOOT, 0x7c, 3, 0x1010, 0); n_ran = 0;      /* interrupts off: only the poll brings the events */
    call(BOOT, 0x7c, 4, 0x1010, 0);
    CHECK(n_ran == 2, "Deci2 poll: %d calls, want 2", n_ran); RAN(0, F_DECI2, GAME); RAN(1, F_DECI2, GAME);
    guest_ei(me);

    printf("irq_gp_test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
