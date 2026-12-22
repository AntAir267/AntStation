/* The IOP core: an R3000 interpreter that runs a game's own IOP modules (IRX files from its disc), with the
   IOP system libraries they import (sysmem, loadcore, intrman, thbase, sifcmd, ...) rebuilt in C, the IOP's
   hardware registers and DMA, and the SPU2 (spu2.c). Internal header of iopcore.c, iop_kernel*.c and spu2.c;
   the toolkit's side of the interface is in game.h (iop_core_load / iop_core_cmd / iop_core_run).

   Ported to C from ps2-native-recomp (runtime/src/iop/iop.hpp, kernel.hpp, hw.hpp), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp). runtime/IOP.md is the record. */
#pragma once
#include "kernel.h"
#include "iop.h"
#include "game.h"

#define IOP_RAM_SIZE 0x200000u          /* g_iop_ram (sif.c) is the IOP's 2 MB */
#define IOP_HLE_OP 0x3Fu                 /* opcode of an HLE call word: 0x3f << 26 | id */
#define IOP_CLOCK 36864000ull            /* IOP cycles per second (kernel time unit) */

typedef struct IopCpu {
    u32 r[32];
    u32 hi, lo;
    u32 pc, npc;
    u32 status, cause, epc;
} IopCpu;

extern IopCpu g_iop_cpu;

static inline u32 iop_phys(u32 a) { return a & 0x1FFFFFFFu; }
static inline u8 *iop_ram_ptr(u32 a) { return g_iop_ram + (iop_phys(a) & (IOP_RAM_SIZE - 1)); }
static inline u32 iop_ram32(u32 a) { u32 v; memcpy(&v, iop_ram_ptr(a), 4); return v; }
static inline void iop_set_ram32(u32 a, u32 v) { memcpy(iop_ram_ptr(a), &v, 4); }
/* a 0-terminated guest string into out (at most n-1 characters) */
void iop_ram_string(u32 a, char *out, u32 n);

/* iop_kernel_hw.c: memory and hardware access as the interpreter sees it */
u8 iop_read8(u32 a);
u16 iop_read16(u32 a);
u32 iop_read32(u32 a);
void iop_write8(u32 a, u8 v);
void iop_write16(u32 a, u16 v);
void iop_write32(u32 a, u32 v);
void iop_hw_reset(void);
void iop_hw_raise(unsigned line);
void iop_hw_set_mask(unsigned line, int enabled);
int iop_hw_next_pending(void);
void iop_hw_ack(unsigned line);
void iop_hw_dma_done(unsigned ch);
void iop_hw_dma_progress(unsigned ch, u32 madr);
u32 iop_hw_read(u32 a, unsigned size);
void iop_hw_write(u32 a, u32 v, unsigned size);

/* iopcore.c: the interpreter */
void iop_execute(IopCpu *c, s64 *budget);
u32 iop_fetch(u32 pc);

/* HLE functions: a module's import stub becomes one HLE call word */
typedef void (*IopHleFn)(IopCpu *c);
u32 iop_register_hle(const char *lib, u32 index, const char *name, IopHleFn fn);
void iop_call_hle(IopCpu *c, u32 id);
void iop_register_hle_library(const char *name, u32 version);
u32 iop_hle_stub(IopHleFn fn);           /* an HLE call word in kernel memory, for return addresses */
static inline u32 iop_arg(const IopCpu *c, int i) { return i < 4 ? c->r[4 + i] : iop_read32(c->r[29] + 16u + (u32)(i - 4) * 4u); }

/* iop_kernel.c: threads, time, memory */
enum { IOP_RUN = 1, IOP_READY = 2, IOP_WAIT = 4, IOP_SUSPEND = 8, IOP_WAITSUSPEND = 12, IOP_DORMANT = 16 };
enum { W_NONE_, W_SLEEP_, W_DELAY, W_SEMA_, W_EVENT, W_MBX, W_FPL, W_VBLANK, W_RPC, W_HLE, W_VPL };

typedef struct IopThread {
    int id, status, priority, init_priority;
    u32 entry, stack, stack_size, gp, attr, option;
    int wakeups, wait, wait_id;
    u64 order;
    IopCpu context;
    u32 rpc_queue, rpc_server;
    u32 event_bits, event_mode, event_result, message_out;
    int suspended;
    int start_module;                    /* module id whose start routine this thread runs (0: none) */
    u32 start_argv;
} IopThread;

enum { IOP_JOB_NONE, IOP_JOB_HARD_TIMER, IOP_JOB_ALARM, IOP_JOB_DELETE_THREAD, IOP_JOB_DELAY_WAKE, IOP_JOB_SPU_TICK,
       IOP_JOB_DMA_DONE, IOP_JOB_SIF_DMA_CALLBACK, IOP_JOB_SIF_REPLY, IOP_JOB_VBLANK, IOP_JOB_CD_READ, IOP_JOB_USB, IOP_JOB_CD_SEEK, IOP_JOB_COUNT };
typedef struct IopJob { u32 kind, a, b, c, d; } IopJob;
typedef void (*IopJobFn)(const IopJob *j);
void iop_register_job(u32 kind, IopJobFn fn);
void iop_schedule(u64 at, IopJob job);

extern int g_iop_switch, g_iop_nesting, g_iop_nested_done;
static inline int iop_switch_pending(void) { return g_iop_switch || (g_iop_nesting && g_iop_nested_done); }
void iop_fault(const char *reason);
void iop_syscall(IopCpu *c, u32 pc);
u64 iop_now(void);
u64 iop_usec_to_cycles(u64 usec);
IopThread *iop_current(void);
IopThread *iop_thread(int id);
int iop_create_thread(u32 entry, u32 stack_size, int priority, u32 gp, u32 attr, u32 option);
void iop_start_thread(int id, u32 a0, u32 a1);
int iop_delete_thread(int id);
void iop_ready(IopThread *t);
void iop_block(IopCpu *c, int kind, int id);
void iop_wake(IopThread *t, u32 result);
void iop_reschedule(void);
int iop_in_interrupt(void);
u32 iop_call_guest(u32 address, u32 a0, u32 a1, u32 a2, u32 a3);
void iop_thread_exit(IopCpu *c);         /* the running thread returns from its entry or calls ExitThread */
u64 iop_switch_count(void);
int iop_thread_ids(int *out, int max);

u32 iop_mem_alloc(u32 size, int mode, u32 at);   /* through sif.c's iop_alloc (one shared allocator) */
void iop_mem_free(u32 address);
u32 iop_mem_free_total(void);
u32 iop_kernel_alloc(u32 size);

int iop_register_library(const char *name, u32 table);     /* 0: one of the same or a newer version is there already */
void iop_release_library(const char *name, u32 table);
void iop_register_interrupt(unsigned line, u32 handler, u32 arg, u32 mode);
void iop_release_interrupt(unsigned line);
void iop_interrupt_state(int suspended);
int iop_interrupts_suspended(void);

void iop_trace_hle(const char *lib, const char *fn, const IopCpu *c);
extern int g_iop_trace;                  /* PS2_IOP_TRACE: 1 modules and RPC, 2 also every HLE call */
void iop_tty(const char *text);          /* module printf output, line by line, to the log */
void iop_format(const IopCpu *c, u32 fmt, int first_arg, char *out, u32 n);

/* the libraries: iop_kernel_libs.c (sysmem .. timrman, ioman), iop_kernel_sif.c (sifman, sifcmd) */
void iop_install_libraries(void);
void iop_install_sif(void);
/* iop_kernel_cdvd.c: cdvdman over cd.c's disc image */
void iop_install_cdvd(void);
/* a layer's own IOP libraries (python2's usbd): installed again after every core reset, after the built-in ones */
void iop_add_installer(void (*install)(void));
int iop_cdvd_busy(void);
u32 iop_cdvd_mmode(void);
u32 iop_cdvd_sectors_read(void);
void iop_libs_vblank(int start);
void iop_sif_ee_command(const u8 *pkt, u32 size);   /* an EE->IOP packet for a routed cid / sid */
void iop_sif_reset(void);

/* the module list (for reports) */
typedef struct IopModule { int id; char name[64]; u32 base, size, entry, gp; int started, result; } IopModule;
void iop_module_started(int id, u32 result, u32 argv);   /* a start thread exited */
int iop_module_count(void);
const IopModule *iop_module_at(int i);

/* imports no HLE function and no loaded module provides: what the harness reports */
typedef struct IopMissing { char module[32], lib[16]; u32 index; u32 calls; } IopMissing;
int iop_missing_count(void);
const IopMissing *iop_missing_at(int i);
/* RPC servers and command handlers the modules registered */
int iop_rpc_server_count(void);
u32 iop_rpc_server_sid(int i);

/* run the core: until the IOP clock reaches `target` IOP cycles */
void iop_core_run_until(u64 target);
void iop_core_reset(void);
void iop_mem_reset(void);
int iop_core_idle(void);
void iop_core_dump_threads(void);

/* IOP -> EE: a SIF command packet of any size up to 128 bytes. Default (weak, iopcore.c): packets up to
   32 bytes through sif_ee_packet; longer ones need sif.c's own sized version (see IOP.md "Interface"). */
void sif_ee_send(const void *pkt, u32 size);

/* spu2.c */
void spu2_reset(void);
u32 spu2_read(u32 a, unsigned size);
void spu2_write(u32 a, u32 v, unsigned size);
void spu2_dma(int core, u32 madr, u32 words, int to_spu, int channel);
void spu2_dma_stop(int core);
u16 *spu2_ram(void);
void spu2_close(void);
