/* psp/runtime/utility.c's saved data modes 12 (FILES) and 22 (GETSIZE) on a save folder it writes. make -f tests/psp_io.mk check */
#include "../psp/runtime/utility.c"
#include <sys/mman.h>
#include <sys/syscall.h>
u8 *M; int g_trace, g_test = 1;
const PspGame g_game = { .name = "test" };
const char *genv(const char *name) { (void)name; return NULL; }
void ui_menu(const char *title, const char *body, const char *const *rows, int nrows, int allow_back) { (void)title; (void)body; (void)rows; (void)nrows; (void)allow_back; }
int ui_active(void) { return 0; }
int ui_result(void) { return 0; }
static int bad, n;
#define CHECK(c) do { n++; if (!(c)) { bad++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static void file(const char *name, int size) {
    char p[800]; snprintf(p, sizeof p, "%s/%s", so.dir, name);
    FILE *f = fopen(p, "wb"); for (int i = 0; i < size; i++) fputc(1, f);
    fclose(f);
}
int main(int argc, char **argv) {
    M = mmap(NULL, 0x0a000000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (M == MAP_FAILED || syscall(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, M)) return 2;
    (void)argc;
    util_set_save(argv[1]);
    const u32 p = 0x08900000u, info = 0x08901000u, list = 0x08902000u, sys = 0x08903000u;
    strcpy((char *)HP(p + 60), "TEST00001"); strcpy((char *)HP(p + 76), "NONE"); strcpy((char *)HP(p + 100), "DATA.BIN");
    WR32(p + 1528, info); WR32(p + 1532, info);
    WR32(p + 48, 12); CHECK(save_step(p) == 1 && RD32(p + 28) == 0x80110327u);
    WR32(p + 48, 22); CHECK(save_step(p) == 1 && RD32(p + 28) == 0x80110327u && RD32(info + 16) == 0x8000);
    strcpy((char *)HP(p + 76), "SAVE"); so.step = 0;
    cpy(so.name, p + 76, 20); set_paths(); mkdir(so.dir, 0755);
    file("DATA.BIN", 300); file("B.BIN", 5); file("ICON0.PNG", 7); file("INFO.TXT", 9); file("lower.bin", 1);
    memset(HP(info), 0, 64);
    WR32(info + 4, 1); WR32(info + 8, 4); WR32(info + 28, list); WR32(info + 32, sys);
    WR32(p + 48, 12); save_step(p);
    CHECK(RD32(p + 28) == 0 && RD32(info + 12) == 0 && RD32(info + 16) == 1 && RD32(info + 20) == 1);      /* room for one normal file */
    CHECK(!strcmp((char *)HP(list + 64), "B.BIN") && RD32(list + 8) == 5 && !strcmp((char *)HP(sys + 64), "ICON0.PNG"));
    WR32(info + 4, 4); save_step(p);
    CHECK(RD32(info + 16) == 2 && !strcmp((char *)HP(list + 80 + 64), "DATA.BIN") && RD32(list + 80 + 8) == 300 && RD16(list + 16) > 2000);
    WR32(info + 0, 4); WR32(info + 24, list); WR32(info + 28, 0); save_step(p);
    CHECK(RD32(info + 12) == 2 && RD32(info + 16) == 0);                                                    /* only a secure list */
    WR32(p + 48, 22); save_step(p);
    CHECK(RD32(p + 28) == 0 && RD32(info + 24) == 1024 * 1024 && !strcmp((char *)HP(info + 28), "1 GB") && RD32(info + 36) == 0);
    printf("psp_save_test: %d checks, %d failed\n", n, bad);
    return bad != 0;
}
