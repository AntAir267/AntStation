#pragma once
#include "cpu.h"
#include "hle.h"
#include "game.h"
#include <stdio.h>
#include <stddef.h>

extern u8 *M;                               /* host address of guest address 0 */
#define HP(a) ((void *)(M + (u32)(a)))
#define A0 c->r[4]
#define A1 c->r[5]
#define A2 c->r[6]
#define A3 c->r[7]
#define A4 c->r[8]
#define A5 c->r[9]
#define A6 c->r[10]
#define A7 c->r[11]
#define V0 c->r[2]
#define V1 c->r[3]

extern int g_test, g_trace, g_secs;
void k_dump(void);
#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define TRACE(...) do { if (g_trace) LOG(__VA_ARGS__); } while (0)

enum { ERR_TIMEOUT = 0x800201a8u, ERR_NOSUCH = 0x80020198u, ERR_UNKNOWN_UID = 0x800200cbu,
       ERR_NOMEM = 0x800200d9u, ERR_NOENT = 0x80010002u };

u64 k_now(void);                            /* guest microseconds */
void k_delay_cur(u64 us, int cb);           /* block the current thread; used by devices */
void k_yield(void);                         /* let other ready threads run */
u32 k_alloc(u32 size, int high, const char *name);
void k_free_addr(u32 addr);
u32 k_cur_uid(void);
CPU *k_cur_cpu(void);
void k_call_guest(CPU *c, u32 fn, u32 a0, u32 a1, u32 a2);   /* a call on the current thread */
void k_irq_call(u32 fn, u32 a0, u32 a1, u32 a2);             /* a call in interrupt context */
void k_vblank_wait(CPU *c, int cb, int need_start);
extern u64 g_vblanks;
/* a thread waiting for a device: devices call k_wake(uid, retval) */
void k_wait_device(CPU *c, int cb);
void k_wake(u32 uid, u32 ret);
void k_init(void);
void k_at_exit(void);
void k_poll(void);
_Noreturn void k_run(void);

void io_init(const char *disc, const char *save, const char *data);
void disp_vblank(void);                     /* renderer present + input pump */
void disp_init(void);
void ctrl_sample(void);
