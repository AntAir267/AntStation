/* EE stores into VU1 micro memory (hw.c's wr) must put the translated program there in doubt, like an MPG upload: each
   store size, and only for the program it hits. Build: make -f tests/vu.mk check-direct */
#include "../runtime/hw.c"
#include "vu_ops.h"
static int fails, ran[2];
int g_log_level;
u64 g_vif_stats[8];
u64 k_now_us(void) { return 0; }
void k_irq_raise(int cause) { (void)cause; }
void k_poll(void) {}
u32 k_intc_mask(void) { return 0; }
u32 k_intc_stat(void) { return 0; }
void k_intc_ack(u32 b) { (void)b; }
CPU *k_cur_cpu(void) { return NULL; }
void log_line(const char *f, ...) { (void)f; }
_Noreturn void fatal(const char *f, ...) { printf("fatal: %s\n", f); exit(1); }
void gs_set_crt(u32 a, u32 b, u32 c) { (void)a; (void)b; (void)c; }
void gif_path1(const u8 *mem, u32 qw) { (void)mem; (void)qw; }
void gif_write_path3(const u8 *q, u32 n) { (void)q; (void)n; }
u32 gif_stat(void) { return 0; }
u32 gif_read_local(u8 *d, u32 n) { (void)d; (void)n; return 0; }
int dmac_channel(u32 o) { (void)o; return -1; }
void dmac_start(u8 *r, int c) { (void)r; (void)c; }
void vif_write(int n, const u32 *w, u32 c) { (void)n; (void)w; (void)c; }
int vif_reg_read(u32 p, u32 *o) { (void)p; (void)o; return 0; }
int vif_reg_write(u32 p, u32 v) { (void)p; (void)v; return 0; }

/* two programs that only end (E bit, then a pair that does nothing), at 0 and 0x800; the second starts with one pair more */
static const u32 code[2][8] = {{0x8000033c, 0x400002ff, 0x8000033c, 0x2ff}, {0x8000033c, 0x2ff, 0x8000033c, 0x400002ff, 0x8000033c, 0x2ff}};
static int run0(Run *r, u32 pc) { (void)r; (void)pc; ran[0]++; return 1; }
static int run1(Run *r, u32 pc) { (void)r; (void)pc; ran[1]++; return 1; }
VuProg vu_progs[2];
const int vu_nprogs = 2;
static u64 hash(const void *d, u32 n) { const u8 *p = d; u64 h = 1469598103934665603ull; while (n--) { h ^= *p++; h *= 1099511628211ull; } return h; }
static void expect(int k, int translated, const char *what) {
    const int before = ran[k];
    vu_run(1, k * 0x800u);
    if ((ran[k] != before) == translated) return;
    fails++; printf("FAIL: program %d after %s: %s\n", k, what, translated ? "interpreted" : "the old translation ran");
}

int main(void) {
    static const char *const name[] = {"an 8-bit store", "a 16-bit store", "a 32-bit store", "a 64-bit store", "a 128-bit store"};
    const u32 at = 0x11008000u;
    vu_progs[0] = (VuProg){0, 16, hash(code[0], 16), run0, NULL, 0};
    vu_progs[1] = (VuProg){0x800, 24, hash(code[1], 24), run1, NULL, 0};
    vu_init();
    for (int s = 0; s < 5; s++) {
        for (int k = 0; k < 2; k++) for (u32 i = 0; i < 6; i++) hw_write32(at + (u32)k * 0x800 + i * 4, code[k][i]);
        expect(0, 1, "being stored"); expect(1, 1, "being stored");
        const Q q = {.d = {0x000002ff8000033cull, 0x400002ff8000033cull}};
        const u32 a = at + 0x800;
        switch (s) {                                        /* program 1 changes; it still ends */
        case 0: hw_write8(a + 4, 0xfe); break;
        case 1: hw_write16(a + 4, 0x2fe); break;
        case 2: hw_write32(a + 4, 0x2fe); break;
        case 3: hw_write64(a, 0x000002fe8000033cull); break;
        case 4: { Q c = q; c.d[0] = 0x000002fe8000033cull; hw_write128(a, &c); break; }
        }
        expect(1, 0, name[s]); expect(0, 1, "a store elsewhere");
        hw_write128(a, &q);
        expect(1, 1, "its code being put back");
    }
    printf("vu direct writes: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
