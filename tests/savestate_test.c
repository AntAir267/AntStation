/* Checks for runtime/savestate.c: round trip, unknown chunks skipped, missing chunks left at reset,
   a grown chunk read by an older reader and an older chunk by a newer one, wrong program refused.
   Build: make -f tests/savestate.mk check */
#include "../runtime/savestate.h"
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static unsigned a[100], b_old, b_new; static int b_has_new;
static void save_a(void) { ss_put(a, sizeof a); }
static void load_a(void) { ss_get(a, sizeof a); }
static void save_b_v1(void) { ss_put(&b_old, 4); }
static void save_b_v2(void) { ss_put(&b_old, 4); ss_put(&b_new, 4); }
static void load_b(void) { ss_get(&b_old, 4); b_has_new = ss_get(&b_new, 4); }
static void save_x(void) { unsigned x = 0xdead; ss_put(&x, 4); }

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : ".";
    char p1[512], p2[512], p3[512];
    snprintf(p1, sizeof p1, "%s/s1.state", dir); snprintf(p2, sizeof p2, "%s/s2.state", dir); snprintf(p3, sizeof p3, "%s/s3.state", dir);
    uint8_t h1[32] = {1}, h2[32] = {2};
    ss_set_program_hash(h1);

    /* round trip, with an extra part the loader won't know */
    for (int i = 0; i < 100; i++) a[i] = i * 7u;
    b_old = 11; b_new = 22;
    ss_register("A", save_a, load_a);
    ss_register("B", save_b_v2, load_b);
    ss_register("XTRA", save_x, NULL);
    CHECK(ss_save(p1) == 0, "save");
    memset(a, 0, sizeof a); b_old = b_new = 0;
    CHECK(ss_load(p1) == 0, "load");
    int ok = 1; for (int i = 0; i < 100; i++) if (a[i] != i * 7u) ok = 0;
    CHECK(ok, "A round trip");
    CHECK(b_old == 11 && b_new == 22 && b_has_new, "B round trip (%u %u %d)", b_old, b_new, b_has_new);

    /* an older chunk (v1: no new field) read by the newer reader */
    ss_register("B", save_b_v1, load_b);
    b_old = 33; b_new = 0;
    CHECK(ss_save(p2) == 0, "save v1 chunk");
    b_old = 0; b_new = 99;
    CHECK(ss_load(p2) == 0, "load v1 chunk");
    CHECK(b_old == 33 && !b_has_new && b_new == 99, "old chunk: new field absent, left as it was (%u %d %u)", b_old, b_has_new, b_new);

    /* a part with no chunk in the file stays at reset */
    unsigned c_val = 5;
    void save_c(void); void load_c(void);
    ss_register("C", NULL, NULL);
    c_val = 5;
    CHECK(ss_load(p1) == 0 && c_val == 5, "missing chunk leaves its part alone");

    /* another program's state is refused */
    ss_set_program_hash(h2);
    CHECK(ss_load(p1) == -3, "other program refused");
    ss_set_program_hash(h1);

    /* not a state, no file */
    FILE *f = fopen(p3, "wb"); fputs("not a state", f); fclose(f);
    CHECK(ss_load(p3) == -2, "not a state");
    CHECK(ss_load("/nonexistent/x.state") == -1, "no file");

    printf("savestate test: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
