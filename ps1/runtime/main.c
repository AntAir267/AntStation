/* PS1 layer: the run. Our own code.

   ps1run [options] DISC.bin|DISC.cue [DISC2 ...]     boot from the first disc (SYSTEM.CNF's BOOT, or g_game.boot)
   ps1run [options] --exe PROGRAM.EXE                 a PS-X EXE from the host (test programs)
     --frames N      stop after N fields          --interp   run everything in the interpreter
     --stats N       a stats line every N fields  --log FILE boot log and stats to FILE (default stderr)
     -v / -vv        more logging (BIOS calls with -vv)
     --headless      no window                    --dump DIR, --dump-every N   the picture as PNG every N fields
     --dump-vram F   VRAM as a PNG at the end     --cards DIR  the memory card folder (card1.mcd, card2.mcd)
     --wav FILE      the sound as a 44.1 kHz WAV
     --renderer sw|vk|both   the software reference (default), the Vulkan renderer, or both compared at dump fields
     --vk-scale N    the Vulkan renderer's resolution (1-8 times the console's; both: 1)
     --precision N   0 off (the original), 1 sub-pixel vertices, 2 + perspective-correct textures (Vulkan renderer)
     --cd-log        the drive's reads/seeks/filters in the log     --capture-every N DIR   VRAM + RAM files and hashes
     a game's own options (game_option): e.g. AC3's --settings FILE, --play-input FILE
     (or <PREFIX>_RENDERER, <PREFIX>_VK_SCALE, <PREFIX>_PRECISION)
   The program's own text output (BIOS printf/putchar) goes to stdout.

   Boot as the BIOS does it: the root counter and IRQ handlers installed, SYSTEM.CNF read (BOOT, STACK), the boot
   program loaded and Exec'd. A program loaded by Exec/LoadExec, or by the game itself, whose image is the one
   psxc.py translated arms the program table (cpu.h guest_fn), at the load or when its entry point is jumped to;
   until then, and for anything else, the interpreter runs the code. LoadExec restarts from the top here with the
   new program (the C stack of the old one is dropped). The run is on a thread with a 256 MB stack: translated
   code nests C calls as deep as the guest's calls go. */
#include <pthread.h>
#include <time.h>
#include "ps1.h"
#include "../../runtime/hang.h"
#include "game.h"
#include "vk_ps1.h"

jmp_buf ps1_exit_jmp;
u32 ps1_text_lo, ps1_text_hi;
const u32 *ps1_text_code;
static u32 *code_copy;
static int armed;

static const char *exe_path, *log_path, *dump_dir, *dump_vram;
static int dump_every = 60, want_headless;
static const char *disc_paths[4];
static int n_disc_paths, stats_every, exit_code;
static double t_start;
static const char *opt_renderer;
static int opt_scale, opt_precision = -1;
static const char *cap_dir;
static int cap_every;
const char *ps1_boot;
int ps1_rumble = 1;
int ps1_vk_scale;
void ps1_quit(void) { ps1_logf("ps1: quit (field %d)\n", ps1_frames); longjmp(ps1_exit_jmp, 1); }

const char *ps1_genv(const char *name) {
    char k[128];
    snprintf(k, sizeof k, "%s_%s", g_game.env_prefix ? g_game.env_prefix : "PS1", name);
    return getenv(k);
}

static u64 fnv_ram(u32 a, u32 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; i++) { h ^= RD8(a + i); h *= 0x100000001b3ull; }
    return h;
}

void ps1_arm_program(void) {
    if (interp_only || guest_text_end <= guest_text_start) return;
    const u32 n = guest_text_end - guest_text_start;
    if (fnv_ram(guest_text_start, n) != guest_image_hash) {
        if (armed) ps1_logf("ps1: program table off (RAM no longer holds the translated image)\n");
        ps1_unarm_program();
        return;
    }
    if (!code_copy) code_copy = malloc(n);
    memcpy(code_copy, ps1_ram + (guest_text_start & (PS1_RAM_SIZE - 1)), n);
    ps1_text_code = code_copy;
    ps1_text_lo = guest_text_start;
    ps1_text_hi = guest_text_end;
    if (!armed) ps1_logf("ps1: program table on: %08x-%08x (the translated image is in RAM), field %d\n", guest_text_start, guest_text_end, ps1_frames);
    armed = 1;
}
void ps1_unarm_program(void) { ps1_text_lo = ps1_text_hi = 0; armed = 0; }
int ps1_program_armed(void) { return armed; }

guest_fn_t ps1_native(u32 a) {
    guest_fn_t f = bios_stub_fn(a);
    if (f) return f;
    const u32 k0 = (a & 0x1fffffffu) | 0x80000000u;
    if (!armed && k0 == guest_entry && guest_entry) ps1_arm_program();
    if (armed && k0 - ps1_text_lo < ps1_text_hi - ps1_text_lo && !(k0 & 3)) {
        f = guest_table[(k0 - guest_text_start) >> 2];
        if (f && ps1_text_code[(k0 - ps1_text_lo) >> 2] == RD32(k0)) return f;
    }
    return interp_only ? 0 : ovl_fn(a);             /* an overlay translated ahead of time, if RAM holds it (ovl.c) */
}

guest_fn_t guest_fn_slow(u32 a) {
    guest_fn_t f = ps1_native(a);
    return f ? f : interp_fallback(a);
}

void guest_unimpl(CPU *c, u32 pc, u32 w) { (void)c; ps1_logf("ps1: untranslated instruction %08x at %08x\n", w, pc); }
void guest_fell_off(CPU *c, u32 pc) {
    /* code past the end of a translated function: run on in the interpreter (it returns where the function would) */
    interp_run(c, pc, c->r[31], c->r[29]);
}
#ifdef PS1_OVERFLOW_LOG
void ps1_overflow(CPU *c, u32 pc) { (void)c; ps1_logf("ps1: overflow at %08x\n", pc); }
#endif

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }

static void stats(FILE *f) {
    fprintf(f, "ps1: field %d, %.2f s guest time (%lld cycles), %.2f s host; program table %s\n", ps1_frames,
            (double)ps1_cpu.cycles / PS1_CPU_HZ, (long long)ps1_cpu.cycles, now() - t_start, armed ? "on" : "off");
    gpu_stats(f);
    cdrom_stats(f);
    dma_stats(f);
    sio_stats(f);
    video_stats(f);
    spu_stats(f);
    mdec_stats(f);
    xa_stats(f);
    interp_stats(f);
    ovl_stats(f);
    bios_stats(f);
    fprintf(f, "irq: I_MASK %03x I_STAT %03x SR %08x\n", irq_mask, irq_stat, ps1_cpu.cop0[12]);
    fflush(f);
}

/* --capture-every N DIR: VRAM (1024 x 512 halfwords) and RAM (2 MB) as raw files DIR/field_N.vram / .ram, and their
   FNV-1a 64 hashes in the log ("capture:" lines), for comparing runs field by field */
static u64 fnv64(const u8 *p, size_t n) {
    u64 h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}
static void capture(void) {
    if (gpu_renderer == GPU_VK) gpu_vk_read_all(gpu_vram);
    char p[1024];
    snprintf(p, sizeof p, "%s/field_%06d.vram", cap_dir, ps1_frames);
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(gpu_vram, 2, 1024 * 512, f); fclose(f); }
    snprintf(p, sizeof p, "%s/field_%06d.ram", cap_dir, ps1_frames);
    if ((f = fopen(p, "wb"))) { fwrite(ps1_ram, 1, PS1_RAM_SIZE, f); fclose(f); }
    ps1_logf("capture: field %d cd lba %u vram %016llx ram %016llx\n", ps1_frames, cd_lba(), (unsigned long long)fnv64((const u8 *)gpu_vram, sizeof gpu_vram),
             (unsigned long long)fnv64(ps1_ram, PS1_RAM_SIZE));
}

void ps1_field(void) {
    if (cap_dir && cap_every && ps1_frames % cap_every == 0) capture();
    video_field();
    hang_progress(gpu_progress());
    game_field(&ps1_cpu);
    ps1_prof_field();
    if (stats_every && ps1_frames % stats_every == 0) stats(ps1_log ? ps1_log : stderr);
}

/* a PS-X EXE from the host: header into kernel RAM, text into RAM, then Exec */
static int load_host_exe(CPU *c, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { ps1_logf("ps1: can't open %s\n", path); return 0; }
    u8 hdr[0x800];
    if (fread(hdr, 1, 0x800, f) != 0x800 || memcmp(hdr, "PS-X EXE", 8)) { fclose(f); ps1_logf("ps1: %s: not a PS-X EXE\n", path); return 0; }
    u32 h[13];
    memcpy(h, hdr + 0x10, sizeof h);
    for (u32 i = 0; i < h[3]; i++) { const int ch = fgetc(f); if (ch == EOF) break; WR8(h[2] + i, (u32)ch); }
    fclose(f);
    const u32 kh = 0x8000b800u;
    for (int i = 0; i < 13; i++) WR32(kh + 4u * (u32)i, h[i]);
    ps1_logf("ps1: %s: %u bytes at %08x, entry %08x\n", path, h[3], h[2], h[0]);
    ps1_arm_program();
    u32 sp = h[8] + h[9];                       /* s_addr + s_size; 0: the BIOS default */
    if (!h[8]) sp = 0x801ffff0u;
    bios_exec_header(c, kh, sp, 0);
    return 1;
}

/* SYSTEM.CNF: BOOT = cdrom:\NAME;1, STACK = 801FFFF0 (the rest, TCB/EVENT counts, isn't needed) */
static int boot_disc(CPU *c) {
    char boot[256] = "cdrom:\\PSX.EXE;1";
    u32 stack = 0x801ffff0u;
    u8 *cnf;
    u32 n;
    if (ps1_boot) snprintf(boot, sizeof boot, "%s", ps1_boot);
    else if (g_game.boot) snprintf(boot, sizeof boot, "%s", g_game.boot);
    else if (iso_read_file(0, "SYSTEM.CNF;1", &cnf, &n)) {
        char *t = calloc(1, n + 1);
        memcpy(t, cnf, n);
        for (char *line = strtok(t, "\r\n"); line; line = strtok(0, "\r\n")) {
            char key[32], val[200];
            if (sscanf(line, " %31[A-Za-z] = %199s", key, val) != 2) continue;
            if (!strcasecmp(key, "BOOT")) snprintf(boot, sizeof boot, "%s", val);
            if (!strcasecmp(key, "STACK")) stack = (u32)strtoul(val, 0, 16);
        }
        ps1_logf("ps1: SYSTEM.CNF: BOOT = %s, STACK = %08x\n", boot, stack);
        free(t);
        free(cnf);
    } else ps1_logf("ps1: no SYSTEM.CNF; trying %s\n", boot);
    return bios_exec_file(c, boot, 0, stack, 0);
}

/* the renderer: options first, then the environment, else what the game's game_init chose (software by default);
   the Vulkan one falls back to software if it can't start */
static void renderer_init(void) {
    const char *r = opt_renderer ? opt_renderer : ps1_genv("RENDERER");
    const char *sc = ps1_genv("VK_SCALE"), *pr = ps1_genv("PRECISION");
    int scale = opt_scale ? opt_scale : sc ? atoi(sc) : ps1_vk_scale > 0 ? ps1_vk_scale : 1;
    if (opt_precision >= 0) ps1_precision = opt_precision;
    else if (pr) ps1_precision = atoi(pr);
    if (r && !strcmp(r, "sw")) gpu_renderer = GPU_SW;
    else if (r && (!strcmp(r, "vk") || !strcmp(r, "vulkan"))) gpu_renderer = GPU_VK;
    else if (r && !strcmp(r, "both")) gpu_renderer = GPU_BOTH;
    if (gpu_renderer == GPU_BOTH) { scale = 1; ps1_precision = 0; }
    if (gpu_renderer & GPU_VK) {
        if (!gpu_vk_init(scale)) gpu_renderer = GPU_SW;
    } else ps1_precision = 0;
}

static void *run(void *arg) {
    (void)arg;
    CPU *c = &ps1_cpu;
    const int r = setjmp(ps1_exit_jmp);
    if (r == 0) {
        memset(c, 0, sizeof *c);
        c->cop0[12] = 0x40000401u;              /* COP2 usable, IM2 and interrupts on (the BIOS leaves them so) */
        c->next_event = INT64_MAX;
        timers_reset();
        video_init(want_headless, dump_dir, dump_every);
        hang_start();
        ps1_headless = video_headless();
        spu_init();
        bios_init();
        sched_at(EV_VBLANK, (s64)(PS1_LINE_CYCLES * PS1_LINES));
        game_init(c);
        renderer_init();
        const int ok = exe_path ? load_host_exe(c, exe_path) : boot_disc(c);
        ps1_logf("ps1: the boot program %s (field %d)\n", ok ? "returned" : "didn't load", ps1_frames);
        exit_code = ok ? 0 : 2;
    } else if (r == 2) {                         /* LoadExec */
        u32 sp, sps;
        const char *p = bios_next_exe(&sp, &sps);
        static char name[256];
        snprintf(name, sizeof name, "%s", p);
        memset(c->r, 0, sizeof c->r);
        c->cop0[12] = 0x40000401u;
        if (!bios_exec_file(c, name, cd_current(), sp ? sp : 0x801ffff0u, sps)) exit_code = 2;
        ps1_logf("ps1: %s returned (field %d)\n", name, ps1_frames);
    } else if (r == 3) {
        exit_code = 3;
    }
    stats(ps1_log ? ps1_log : stderr);
    if (gpu_renderer == GPU_BOTH) {                              /* the final VRAMs compared; the Vulkan one beside */
        u16 *v = malloc(1024 * 512 * 2);
        gpu_vk_read_all(v);
        int n = 0;
        for (int i = 0; i < 1024 * 512; i++) n += v[i] != gpu_vram[i];
        ps1_logf("vkcmp: end: VRAM %d of 524288 halfwords differ between the software and Vulkan renderers\n", n);
        if (dump_vram) {
            u16 *sw = malloc(1024 * 512 * 2);
            memcpy(sw, gpu_vram, 1024 * 512 * 2);
            memcpy(gpu_vram, v, 1024 * 512 * 2);
            char p[1024];
            snprintf(p, sizeof p, "%s.vk.png", dump_vram);
            video_dump_vram(p);
            memcpy(gpu_vram, sw, 1024 * 512 * 2);
            free(sw);
        }
        free(v);
    }
    if (dump_vram) {
        if (gpu_renderer == GPU_VK) gpu_vk_read_all(gpu_vram);   /* the picture lives on the GPU */
        video_dump_vram(dump_vram);
    }
    gpu_vk_close();
    spu_close();
    game_exit();
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--exe") && i + 1 < argc) exe_path = argv[++i];
        else if (!strcmp(a, "--frames") && i + 1 < argc) ps1_max_frames = atoi(argv[++i]);
        else if (!strcmp(a, "--stats") && i + 1 < argc) stats_every = atoi(argv[++i]);
        else if (!strcmp(a, "--log") && i + 1 < argc) log_path = argv[++i];
        else if (!strcmp(a, "--interp")) interp_only = 1;
        else if (!strcmp(a, "--headless")) want_headless = 1;
        else if (!strcmp(a, "--dump") && i + 1 < argc) dump_dir = argv[++i];
        else if (!strcmp(a, "--dump-every") && i + 1 < argc) dump_every = atoi(argv[++i]);
        else if (!strcmp(a, "--dump-vram") && i + 1 < argc) dump_vram = argv[++i];
        else if (!strcmp(a, "--cards") && i + 1 < argc) card_set_dir(argv[++i]);
        else if (!strcmp(a, "--wav") && i + 1 < argc) spu_set_wav(argv[++i]);
        else if (!strcmp(a, "--renderer") && i + 1 < argc) opt_renderer = argv[++i];
        else if (!strcmp(a, "--vk-scale") && i + 1 < argc) opt_scale = atoi(argv[++i]);
        else if (!strcmp(a, "--precision") && i + 1 < argc) opt_precision = atoi(argv[++i]);
        else if (!strcmp(a, "--cd-log")) ps1_cd_log = 1;
        else if (!strcmp(a, "--capture-every") && i + 2 < argc) { cap_every = atoi(argv[++i]); cap_dir = argv[++i]; }
        else if (!strcmp(a, "-v")) ps1_verbose = 1;
        else if (!strcmp(a, "-vv")) ps1_verbose = 2;
        else if (a[0] == '-') {
            const int n = game_option(argc, argv, i);        /* the game's own options (its settings file, a recording) */
            if (n <= 0) { fprintf(stderr, "unknown option %s\n", a); return 1; }
            i += n - 1;
        }
        else if (n_disc_paths < 4) disc_paths[n_disc_paths++] = a;
    }
    if (log_path && !(ps1_log = fopen(log_path, "w"))) { perror(log_path); return 1; }
    for (int i = 0; i < n_disc_paths; i++)
        if (!cd_open(i, disc_paths[i])) { fprintf(stderr, "can't open disc %s\n", disc_paths[i]); return 1; }
    if (!exe_path && !n_disc_paths) { fprintf(stderr, "usage: %s [options] DISC.bin [DISC2.bin] | --exe PROGRAM.EXE\n", argv[0]); return 1; }
    t_start = now();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, (size_t)256 << 20);
    pthread_t th;
    pthread_create(&th, &at, run, 0);
    pthread_join(th, 0);
    return exit_code;
}
