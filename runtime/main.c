/* ps2box: loads the game's ELF into guest memory and starts the kernel. The game is described
   by g_game (runtime/game.h), defined in the game's own folder. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <string.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include "kernel.h"
#include "image.h"
#include "iop.h"
#include "pad.h"
#include "game.h"

int g_log_level = 1;
long g_max_frames, g_bt_frame;                 /* --frames N: exit after N VBLANKs (scripted runs) */
const char *g_data_dir;

/* Log lines; a line identical to the previous one is counted, not repeated. */
void log_line(const char *fmt, ...) {
    static char last[512];
    static unsigned repeats;
    char line[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (!strcmp(line, last)) { repeats++; return; }
    if (repeats) fprintf(stderr, "  (previous line %u more times)\n", repeats);
    repeats = 0;
    strcpy(last, line);
    fputs(line, stderr); fputc('\n', stderr);
}

_Noreturn void fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fputs("FATAL: ", stderr); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) fatal("can't open %s", path);
    static u8 elf[16 << 20];               /* F&F's ELF is 5 MB */
    size_t n = fread(elf, 1, sizeof elf, f);
    fclose(f);
    u32 phoff, off, va, fsz, msz; u16 phnum;
    memcpy(&phoff, elf + 0x1c, 4); memcpy(&phnum, elf + 0x2c, 2);
    for (int i = 0; i < phnum; i++) {
        const u8 *p = elf + phoff + i * 32;
        u32 type; memcpy(&type, p, 4);
        memcpy(&off, p + 4, 4); memcpy(&va, p + 8, 4); memcpy(&fsz, p + 16, 4); memcpy(&msz, p + 20, 4);
        if (type != 1 || !msz) continue;
        if (off + fsz > n || va + msz > RAM_SIZE) fatal("bad segment %d", i);
        memcpy(g_ram + va, elf + off, fsz);
        memset(g_ram + va + fsz, 0, msz - fsz);
    }
}

/* The game thread's float mode: round toward zero, denormals flushed, like the EE FPU and VU0
   [verified: tools/insntest.py against PCSX2]. */
void ee_float_mode(void) {
    _mm_setcsr((_mm_getcsr() & ~_MM_ROUND_MASK) | _MM_ROUND_TOWARD_ZERO | _MM_FLUSH_ZERO_ON | _MM_DENORMALS_ZERO_ON);
}

int main(int argc, char **argv) {
    static char def[1024];
    snprintf(def, sizeof def, "%s/.local/share/%s/disc", getenv("HOME"), g_game.share_dir);
    g_data_dir = def;
    int headless = 0, dump_every = 1;
    const char *dump = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--data") && i + 1 < argc) g_data_dir = argv[++i];
        else if (!strcmp(argv[i], "-v")) g_log_level = 2;
        else if (!strcmp(argv[i], "--headless")) headless = 1;
        else if (!strcmp(argv[i], "--skip-movies")) g_skip_movies = 1;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) g_max_frames = atol(argv[++i]);
        else if (!strcmp(argv[i], "--bt-frame") && i + 1 < argc) g_bt_frame = atol(argv[++i]);
        else if (!strcmp(argv[i], "--vu-check")) { extern int g_vu_check; g_vu_check = 1; }    /* translated VU programs vs the interpreter */
        else if (!strcmp(argv[i], "--vu-interp")) { extern int g_vu_interp; g_vu_interp = 1; }  /* VU interpreter only */
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--dump-every") && i + 1 < argc) dump_every = atoi(argv[++i]);
    }
    mem_init();
    char path[1100];
    snprintf(path, sizeof path, "%s/%s", g_data_dir, g_game.boot);
    load_elf(path);
    char iso[1100];
    snprintf(iso, sizeof iso, "%s/../%s", g_data_dir, g_game.iso);
    if (cd_open(iso) != 0) fatal("the game needs its disc image: %s", iso);
    PadState p0 = { 1, 0, 128, 128, 128, 128, { 0 } };
    pad_set_state(0, &p0);
    hw_init();
    video_init(headless, dump, dump_every);
    if (g_game.init) g_game.init();
    ee_float_mode();
    k_init(GUEST_ENTRY);
    k_run();
}
