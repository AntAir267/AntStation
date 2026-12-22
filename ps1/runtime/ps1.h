/* PS1 layer: what the runtime's parts share (not the generated code's interface: that is cpu.h). Our own code.
   ps1/DESIGN.md is the plan, ps1/README.md the layout. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#include "cpu.h"
#include "ps1_io.h"

/* ---------------------------------------------------------------- clocks (NTSC; psx-spx "Timings") */
#define PS1_CPU_HZ 33868800.0
#define PS1_LINE_CYCLES 2152.86      /* 3413 video cycles at 53.693175 MHz, in CPU cycles */
#define PS1_LINES 263                /* NTSC lines per field */
#define PS1_PAL_LINE_CYCLES 2168.24  /* PAL: 3406 video cycles at 53.203425 MHz, 314 lines: 49.75 fields a second */
#define PS1_PAL_LINES 314

extern CPU ps1_cpu;
extern u8 ps1_scratch[1024 + 4];

/* ---------------------------------------------------------------- the event scheduler (cycles are CPU.cycles) */
s64 sched_when(int ev);
void ps1_check_irq(CPU *c);              /* takes an interrupt now if one is due and enabled */

/* ---------------------------------------------------------------- interrupts (I_STAT / I_MASK) */
extern u32 irq_stat, irq_mask;

/* ---------------------------------------------------------------- the parts */
u32 timers_read(u32 a);
void timers_write(u32 a, u32 v);
void timers_vblank(void);
void timers_event(void);
void timers_reset(void);

u32 dma_read(u32 a);
void dma_write(u32 a, u32 v);
void dma_event(void);
void dma_stats(FILE *f);

u32 gpu_read(u32 a);
void gpu_write(u32 a, u32 v);
void gpu_gp0(u32 w);
void gpu_gp1(u32 w);
u32 gpu_dma_read(void);
void gpu_vblank(void);
double gpu_cycles_per_dot(void);         /* timer 0's dot clock source */
int gpu_pal(void);                       /* GP1(08h) bit 3: the field clock runs at PAL's rate */
u64 gpu_progress(void);
void gpu_stats(FILE *f);
extern u16 gpu_vram[1024 * 512];

int cd_open(int n, const char *path);   /* disc image n (0 = first) */
int cd_count(void);
void cd_select(int n);                   /* the disc the drive holds */
int cd_current(void);
int cd_read_sector(int disc, u32 lba, u8 out[2352]);   /* raw 2352-byte sector; 0 = past the end */
int iso_find(int disc, const char *path, u32 *lba, u32 *size);   /* "\\FILE.EXT;1" or "cdrom:\\..." */
int iso_read_file(int disc, const char *path, u8 **data, u32 *size);
u32 cd_lba(void);                        /* the sector the drive read last */
u32 cdrom_read(u32 a);
void cdrom_write(u32 a, u32 v);
void cdrom_event(void);
u32 cdrom_dma_read(void);                /* one word of the sector buffer (DMA3) */
void cdrom_stats(FILE *f);


u32 sio_read(u32 a, int size);
void sio_event(void);
void sio_write(u32 a, u32 v, int size);
void sio_stats(FILE *f);

u32 mdec_read(u32 a);
void mdec_write(u32 a, u32 v);
void mdec_dma_write(u32 w);              /* DMA0: a word in */
u32 mdec_dma_read(void);                 /* DMA1: a word out */
u32 mdec_out_words(void);                /* words waiting to go out */
void mdec_stats(FILE *f);
void xa_stats(FILE *f);
void dma_kick(int ch);                   /* a channel waiting for its device (MDEC out) tries again */

/* video.c: the picture, the window, input */
void video_init(int headless, const char *dump_dir, int dump_every);
void video_field(void);
void video_dump_vram(const char *path);
void video_write_png(const char *path, const u8 *rgba, int w, int h);
void video_stats(FILE *f);
int video_headless(void);

/* card.c: memory card images and the BIOS's file level on them */
void card_set_dir(const char *dir);
int card_present(int port);
const u8 *card_sector(int port, u32 sector);
int card_write_sector(int port, u32 sector, const u8 *data);
int card_dev_port(const char *path, const char **name);
int card_find(int port, const char *name);
u32 card_file_size(int port, int first);
int card_create(int port, const char *name, int blocks);
int card_rw(int port, int first, u32 pos, u8 *buf, u32 n, int write);
int card_erase(int port, const char *name);
int card_format(int port);
int card_dir_next(int port, int *it, const char *pat, char name[21], u32 *size);

/* ---------------------------------------------------------------- BIOS HLE (bios.c) */
void bios_init(void);
void bios_a0(CPU *c), bios_b0(CPU *c), bios_c0(CPU *c);
guest_fn_t bios_stub_fn(u32 a);          /* our kernel-RAM stubs (handlers, table entries) */
void bios_take_irq(CPU *c);              /* the exception handler for an interrupt */
void bios_syscall(CPU *c, u32 pc);
int bios_exec_file(CPU *c, const char *path, int disc, u32 sp, u32 sp_size);   /* load a PS-X EXE, start it */
void bios_exec_header(CPU *c, u32 header, u32 sp, u32 sp_size);            /* Exec on a header in guest RAM */
const char *bios_next_exe(u32 *sp, u32 *sp_size);                           /* after LoadExec */
void bios_stats(FILE *f);
extern int bios_in_exception;

/* ---------------------------------------------------------------- guest code */
void guest_call(CPU *c, u32 a);          /* calls guest address a (C function, BIOS or interpreter); returns when it does */
void ps1_arm_program(void);              /* the translated program's table, once its image is in RAM */
int ps1_program_armed(void);
void ps1_unarm_program(void);
extern u32 ps1_exe_entry;                /* the translated program's entry (GUEST_ENTRY) */

guest_fn_t ps1_native(u32 a);            /* the C function for a (program table, BIOS), or NULL */
guest_fn_t interp_fallback(u32 a);       /* the interpreter, entered at a */
guest_fn_t ovl_fn(u32 a);                /* ovl.c: a translated overlay's function at a while RAM holds it, or NULL */
void ovl_capture(u32 a);                 /* ovl.c: <PREFIX>_OVL_DUMP: an interpreter entry inside an overlay region */
void ovl_stats(FILE *f);
void ps1_field(void);                    /* once a field (main.c: stats, the game's hook) */

/* prof.c: the guest-time profile (a -DPS1_PROF build; nothing without it) */
void ps1_prof_field(void);
#ifdef PS1_PROF
extern u64 ps1_prof_bios_cyc, ps1_prof_idle_cyc, ps1_prof_interp_cyc, ps1_prof_disp_starts;
#define PROF_ADD(v, n) ((v) += (u64)(n))
#else
#define PROF_ADD(v, n) ((void)0)
#endif

/* interp.c */
void interp_run(CPU *c, u32 pc, u32 ret, u32 ret_sp);  /* runs from pc until a jump reaches ret with sp >= ret_sp */
void interp_stats(FILE *f);
extern int interp_only;                  /* --interp: run every program in the interpreter */
extern u64 interp_insns;

/* ---------------------------------------------------------------- the run */
extern jmp_buf ps1_exit_jmp;             /* the top level; longjmp(.., 1) ends the run, 2 starts ps1_next_exe */
extern int ps1_frames, ps1_max_frames;
extern int ps1_verbose;
extern int ps1_headless;                 /* no window (--headless, or none could be opened) */
extern FILE *ps1_log;                    /* stats and boot log (stderr unless --log) */
void ps1_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *ps1_genv(const char *name);  /* <PREFIX>_<name> from the environment (game.h's env_prefix) */
