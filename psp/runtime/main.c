/* Start-up: guest memory, the module image, options. */
#define _GNU_SOURCE
#include "kernel.h"
#include "image.h"
#include "ant_util.h"
#include "../../runtime/hang.h"
#include <sys/mman.h>
#include <asm/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <execinfo.h>

u8 *M;
void util_set_save(const char *p);
extern char g_save_dir[512];
extern int g_scale_arg, g_headless, g_scale, g_perf; extern u32 g_shot_every; extern char g_shot_dir[512];
int g_test, g_trace, g_secs;

void psp_map_ram(int fd, u32 addr, u32 size) {
    if (mmap(M + addr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        perror("mmap"); exit(1);
    }
}

static void mem_init(void) {
    /* 4 GiB reservation so any 32-bit guest address faults cleanly */
    M = mmap(NULL, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (M == MAP_FAILED) { perror("mmap"); exit(1); }
    int ram = memfd_create("psp-ram", 0), vram = memfd_create("psp-vram", 0), sp = memfd_create("psp-scratch", 0);
    ftruncate(ram, 0x02000000); ftruncate(vram, 0x00200000); ftruncate(sp, 0x4000);
    for (u32 mirror = 0; mirror <= 0x40000000u; mirror += 0x40000000u) {
        psp_map_ram(ram, 0x08000000 + mirror, 0x02000000);
        psp_map_ram(sp, 0x00010000 + mirror, 0x4000);
        for (u32 v = 0; v < 4; v++)          /* the VRAM mirrors */
            psp_map_ram(vram, 0x04000000 + mirror + v * 0x200000, 0x00200000);
    }
    game_mem_init();                         /* a game's own memory past the PSP's (MCLR: display lists and vertex blocks) */
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, M)) { perror("arch_prctl"); exit(1); }
}

static void on_segv(int sig, siginfo_t *si, void *uc) {
    fprintf(stderr, "signal %d at host %p (guest address %#lx)\n", sig, si->si_addr, (u8 *)si->si_addr - M);
    void *bt[48];
    int n = backtrace(bt, 48);
    backtrace_symbols_fd(bt, n, 2);
    _exit(139);
}

/* --prof FILE: samples the running code 1000 times a CPU second; written at exit. For work/prof.py. */
#include <sys/time.h>
#include <ucontext.h>
static u64 *prof_buf; static volatile u32 prof_n; static const char *prof_path;
static void on_prof(int sig, siginfo_t *si, void *uc) {
    if (prof_n < (1u << 22)) prof_buf[prof_n++] = (u64)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
}
static void prof_write(void) {
    struct itimerval off = {{0, 0}, {0, 0}};
    setitimer(ITIMER_PROF, &off, NULL);
    FILE *f = fopen(prof_path, "wb");
    if (!f) return;
    /* the executable's load address first, so samples can be turned into symbols */
    extern char __executable_start;
    u64 base = (u64)&__executable_start;
    fwrite(&base, 8, 1, f); fwrite(prof_buf, 8, prof_n, f); fclose(f);
}
static void on_alarm(int sig) {
    void *bt[64];
    int n = backtrace(bt, 64);
    backtrace_symbols_fd(bt, n, 2);
    k_dump();
    _exit(99);
}

int main(int argc, char **argv) {
    /* the player's folder through AntTools ant_dir: ~/.local/share/<share_dir> on Linux, or <PREFIX>USER_DIR, portable
       mode, Windows' %APPDATA%; "." when there's none. --data below still wins. */
    static char disc[512], save[512], elf[512];
    static char data[400];
    char pfx[64];
    snprintf(pfx, sizeof pfx, "%s", g_game.env_prefix ? g_game.env_prefix : "");
    if (*pfx && pfx[strlen(pfx) - 1] == '_') pfx[strlen(pfx) - 1] = 0;      /* "RBU_" -> RBU_USER_DIR */
    if (!ant_dir(ANT_DIR_DATA, g_game.share_dir, pfx, data, sizeof data)) snprintf(data, sizeof data, ".");
    snprintf(disc, sizeof disc, "%s/game", data);
    snprintf(save, sizeof save, "%s/save", data);
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], "--data")) {   /* disc/, game/, elf/ and save/ live here */
        snprintf(data, sizeof data, "%s", argv[i + 1]);
        snprintf(disc, sizeof disc, "%s/game", data);
        snprintf(save, sizeof save, "%s/save", data);
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--test")) g_test = 1;
        else if (!strcmp(argv[i], "--trace")) g_trace = 1;
        else if (!strcmp(argv[i], "--headless")) g_headless = 1;
        else if (!strcmp(argv[i], "--perf")) g_perf = 1;
        else if (!strcmp(argv[i], "--logfile") && i + 1 < argc) { if (!freopen(argv[++i], "w", stderr)) perror("logfile"); setvbuf(stderr, NULL, _IOLBF, 0); }
        else if (!strcmp(argv[i], "--prof") && i + 1 < argc) prof_path = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) g_scale_arg = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot-every") && i + 2 < argc) { g_shot_every = atoi(argv[++i]); snprintf(g_shot_dir, sizeof g_shot_dir, "%s", argv[++i]); }
        else if (!strcmp(argv[i], "--hang") && i + 1 < argc) { signal(SIGALRM, on_alarm); alarm(atoi(argv[++i])); }
        else if (!strcmp(argv[i], "--secs") && i + 1 < argc) g_secs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) snprintf(save, sizeof save, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) snprintf(disc, sizeof disc, "%s", argv[++i]);
    }
    static char altstack[65536];
    stack_t ss = {altstack, 0, sizeof altstack};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL);

    if (prof_path) {
        prof_buf = malloc(8u << 22);
        struct sigaction pa = {0};
        pa.sa_sigaction = on_prof; pa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        sigaction(SIGPROF, &pa, NULL);
        struct itimerval t = {{0, 1000}, {0, 1000}};
        setitimer(ITIMER_PROF, &t, NULL);
    }
    mem_init();
    /* gen/image.bin is the relocated module; it stays out of the executable */
    snprintf(elf, sizeof elf, "%s/elf/image.bin", data);
    FILE *f = fopen(elf, "rb");
    if (!f) f = fopen("gen/image.bin", "rb");
    if (!f) { LOG("no image.bin"); return 1; }
    if (fread(HP(GUEST_BASE), 1, GUEST_FILE_SIZE, f) != GUEST_FILE_SIZE) { LOG("short image"); return 1; }
    fclose(f);
    game_init();
    snprintf(g_save_dir, sizeof g_save_dir, "%s", save);
    /* compiled Vulkan pipelines are kept between runs in <user>/cache/pipelines.bin (the MCLR port 546689b) */
    { extern char g_vk_cache_dir[1024]; snprintf(g_vk_cache_dir, sizeof g_vk_cache_dir, "%s/cache", save); }
    io_init(disc, save, data);
    util_set_save(save);
    k_init();
    disp_init();
    hang_start();
    k_run();
}

void k_at_exit(void) { extern void vk_pcache_save(void), ge_sync(void); ge_sync(); vk_pcache_save(); if (prof_path) prof_write(); }
guest_fn_t guest_fn_slow(u32 a) {
    u32 p = a & 0x3fffffffu;
    for (const struct guest_stub *s = guest_stubs; s->addr; s++) if (s->addr == p) return s->fn;
    if (p != a) return guest_fn(p);
    LOG("jump to unknown guest address %#x", a);
    void *bt[48];
    int n = backtrace(bt, 48);
    backtrace_symbols_fd(bt, n, 2);
    exit(1);
}
void guest_syscall(CPU *c, u32 pc) { LOG("guest syscall at %#x", pc); }
void guest_break(CPU *c, u32 pc, u32 code) { LOG("guest break %#x at %#x", code, pc); abort(); }
void guest_unimpl(u32 pc, u32 w) { LOG("unimplemented instruction %08x at %#x", w, pc); abort(); }
void guest_felloff(u32 pc) { LOG("code ran off a function end at %#x", pc); abort(); }
static u32 seen_unimpl[256]; static int nseen;
void hle_unimpl(CPU *c, const char *lib, const char *name) {
    /* once per name: returns 0 */
    u32 h = 5381; for (const char *p = name; *p; p++) h = h * 33 + (u8)*p;
    int found = 0;
    for (int i = 0; i < nseen; i++) if (seen_unimpl[i] == h) found = 1;
    if (!found) { if (nseen < 256) seen_unimpl[nseen++] = h; LOG("UNIMPL %s %s (%#x, %#x, %#x, %#x) ra=%#x", lib, name, A0, A1, A2, A3, c->r[31]); }
    V0 = 0;
}
