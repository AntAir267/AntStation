/* EE timers (runtime/hw.c): counts, flags, compare and overflow interrupts, the next one's time; PATH3 in GIF_STAT.
   Build: make -f tests/ee_sys.mk check */
#include "../runtime/hw.c"
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static u64 now; static int raised[16];
int g_log_level;
u64 k_now_us(void) { return now; }
void k_irq_raise(int cause) { raised[cause]++; }
void k_poll(void) {}
u32 k_intc_mask(void) { return 0; }
u32 k_intc_stat(void) { return 0; }
void k_intc_ack(u32 b) { (void)b; }
CPU *k_cur_cpu(void) { return NULL; }
void log_line(const char *f, ...) { (void)f; }
_Noreturn void fatal(const char *f, ...) { printf("fatal: %s\n", f); exit(1); }
void gs_set_crt(u32 a, u32 b, u32 c) { (void)a; (void)b; (void)c; }
void gif_write_path3(const u8 *q, u32 n) { (void)q; (void)n; }
u32 gif_stat(void) { return 0; }
u32 gif_read_local(u8 *d, u32 n) { (void)d; (void)n; return 0; }
int dmac_channel(u32 o) { (void)o; return -1; }
void dmac_start(u8 *r, int c) { (void)r; (void)c; }
static u8 vu_mem[0x10000]; static u32 micro_at, micro_n;
u8 *vu_mem_ptr(u32 p) { return p - 0x11000000u < sizeof vu_mem ? vu_mem + (p - 0x11000000u) : NULL; }
void vu_micro_written(int n, u32 at, u32 size) { if (n == 1) { micro_at = at; micro_n += size; } }
void vif_write(int n, const u32 *w, u32 c) { (void)n; (void)w; (void)c; }
int vif_reg_read(u32 p, u32 *o) { (void)p; (void)o; return 0; }
int vif_reg_write(u32 p, u32 v) { (void)p; (void)v; return 0; }
#define T(n) (0x10000000u + (n) * 0x800u)
static void start(int t, u32 comp, u32 mode) { hw_write32(T(t), 0); hw_write32(T(t) + 0x20, comp); hw_write32(T(t) + 0x10, mode | 0xc00); memset(raised, 0, sizeof raised); }
int main(void) {
    now = 1000;
    hw_init();
    CHECK(hw_read32(T(2) + 0x10) == 0x82, "timer 2 runs from the start");
    /* 576 kHz, compare at 576 = 1 ms, back to 0 there, interrupt on compare */
    start(0, 576, 0x82 | 0x40 | 0x100);
    CHECK(hw_timers_next() == now + 1000, "due at %llu", (unsigned long long)hw_timers_next());
    now += 999; hw_timers_poll(now); CHECK(!raised[9], "early");
    now += 1; hw_timers_poll(now); CHECK(raised[9] == 1, "compare raised %d", raised[9]);
    CHECK(hw_read32(T(0)) == 0, "zero return %u", hw_read32(T(0)));
    CHECK((hw_read32(T(0) + 0x10) & 0xc00) == 0x400, "EQUF");
    hw_write32(T(0) + 0x10, 0x5c2); CHECK(!(hw_read32(T(0) + 0x10) & 0xc00), "EQUF cleared by writing 1");
    for (int i = 0; i < 5000; i++) { now += 1; hw_timers_poll(now); }
    CHECK(raised[9] == 6, "one a millisecond: %d", raised[9]);
    /* many short steps lose no part of a tick */
    start(1, 0, 0x81);
    for (int i = 0; i < 700; i++) { now += 7; (void)hw_read32(T(1)); }
    CHECK(hw_read32(T(1)) == (4900u * 9216000ull / 1000000 & 0xffff), "count %u", hw_read32(T(1)));
    CHECK(!raised[10], "no interrupt unless enabled");
    /* overflow, with the compare interrupt off; COMP 0 matches at 10000h */
    start(1, 100, 0x82 | 0x200);
    now += 113777; hw_timers_poll(now); CHECK(!raised[10], "overflow early");
    CHECK(hw_timers_next() == now + 1, "overflow due in %lld", (long long)(hw_timers_next() - now));
    now += 1; hw_timers_poll(now); CHECK(raised[10] == 1, "overflow raised");
    CHECK((hw_read32(T(1) + 0x10) & 0xc00) == 0xc00, "both flags");
    /* zero return: the count never reaches the end, so no overflow interrupt is due */
    start(0, 0, 0); start(1, 576, 0x82 | 0x40 | 0x200);
    CHECK(hw_timers_next() == ~0ull, "nothing due");
    /* stopped */
    start(1, 5, 0x102); now += 1000000; hw_timers_poll(now); CHECK(!raised[10] && hw_read32(T(1)) == 0, "stopped timer moved");
    /* nobody looks for four days on the fastest clock */
    start(3, 0, 0x80);
    const u64 days = 4ull * 86400 * 1000000 + 123457;
    now += days;
    CHECK(hw_read32(T(3)) == (u32)((unsigned __int128)days * 147456000 / 1000000 & 0xffff), "after four days: %u", hw_read32(T(3)));
    /* PATH3 in GIF_STAT: seen running at least once after each transfer, however late the first look */
#define P3 (hw_read32(0x10003020u) >> 10 & 3)
    CHECK(P3 == 0, "PATH3 busy before any transfer");
    hw_path3_sent(16); now += 5000;
    CHECK(P3 == 3, "a late first look misses PATH3"); CHECK(P3 == 0, "PATH3 still busy after its time");
    hw_path3_sent(295 * 50);                                /* 100 us on the bus */
    now += 99; CHECK(P3 == 3, "busy at 99 us"); now += 2; CHECK(P3 == 0, "over at 101 us");
    hw_path3_sent(295 * 50); { int n = 0; while (P3 && n < 1000) n++; CHECK(n == 64, "a clock that stands still: %d reads", n); }
    hw_path3_sent(0); CHECK(P3 == 0, "nothing sent, but busy");
    /* the EE writing VU1's program memory is told to vu1.c, its data memory isn't */
    hw_write32(0x1100c010u, 7); CHECK(!micro_n, "a VU1 data write counted as code");
    hw_write32(0x11008124u, 7); CHECK(micro_n == 4 && micro_at == 0x124, "code write: %u at %x", micro_n, micro_at);
    printf("EE timers: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
