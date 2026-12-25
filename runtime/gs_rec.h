#pragma once
/* GS recorder (gs_rec.c), a test tool: PS2_GS_RECORD=FILE,FROM,TO saves the complete GS state at VBLANK FROM and
   then everything that reaches the GS until VBLANK TO, with the time each call took and the time between calls.
   tests/gs_replay.c plays such a file into the real GS code without the game. Off, it costs one test of
   g_gs_rec per packet. The files hold a game's own pictures: they stay in ignored work folders, never in a commit.

   Recorded, in the order the GS gets it: PATH1 kicks, PATH2 and PATH3 data, VIF1's MSKPATH3 and "VIF1 idle" (which lets
   held PATH3 data go), privileged register writes, SetGsCrt, GS -> EE reads, VBLANKs. Not recorded: reads of
   privileged registers (they change nothing), GsPutIMR (it only gates the EE's interrupt), g_gs_prim_hook.

   File (little-endian, everything 16-byte aligned): GsRecHead, the state (gs_state, gif_state, gs_mem_state in
   that order), then events: GsRecEvent and its payload, the last one GSR_END. */
#include "ee.h"

enum { GSR_END, GSR_PATH1, GSR_PATH2, GSR_PATH3, GSR_MASK3, GSR_VIF1_IDLE, GSR_PRIV, GSR_CRT, GSR_READ, GSR_VBLANK, GSR_TYPES };
#define GSR_MAGIC "GSREC\0\0"
#define GSR_VERSION 1u
typedef struct GsRecHead {
    char magic[8];
    u32 version, state_bytes;           /* state_bytes without the padding to 16 */
    u64 from, to;                       /* VBLANKs asked for */
    u32 mxcsr, renderer;                /* the game thread's MXCSR; g_gsvk */
    u8 pad[24];
} GsRecHead;
typedef struct GsRecEvent {
    u32 type, arg;                      /* arg: PATH1 qword address; MASK3 on; PRIV address; CRT interlace; READ qwords; VBLANK: a movie plays */
    u64 val;                            /* PRIV value; CRT ffmd; READ: gs_rec_hash of what the game got; PATH1: qwords taken */
    u32 bytes;                          /* payload after the event, padded to 16. PATH1: the packet, or all 16 KB when it wraps */
    u32 gap_ns, gap_cpu_ns;             /* wall and CPU time since the last event ended: the game outside the GS */
    u32 in_ns, in_cpu_ns;               /* inside this call, live */
    u32 pad[3];
} GsRecEvent;
_Static_assert(sizeof(GsRecHead) == 64 && sizeof(GsRecEvent) == 48, "file layout");

extern int g_gs_rec;                    /* gs.c: 2 while recording */
#define GS_REC_ON __builtin_expect(g_gs_rec == 2, 0)

/* State, out (io copies from p) or in (io copies to p) */
typedef void (*GsIo)(void *p, size_t n);
void gs_state(GsIo io);
void gif_state(GsIo io);
void gs_mem_state(GsIo io);

/* The recorder's side: runs the call, then stores it. Weak: a build without gs_rec.c can't record. */
#define GSR_WEAK __attribute__((weak))
GSR_WEAK int gs_rec_arm(void);          /* reads PS2_GS_RECORD; 1: there is something to record */
GSR_WEAK int gs_rec_vblank(void);       /* after each VBLANK; 0: nothing (more) to record */
GSR_WEAK void gs_rec_path1(const u8 *vu1_mem, u32 qw_addr, u32 (*fn)(const u8 *, u32));
GSR_WEAK void gs_rec_data(u32 type, const u8 *qw, u32 qwc, void (*fn)(const u8 *, u32));
GSR_WEAK void gs_rec_call(u32 type, u32 arg, u64 val, u32 (*fn)(u32, u64));
GSR_WEAK u32 gs_rec_read(u8 *dst, u32 qwc, u32 (*fn)(u8 *, u32));
GSR_WEAK u64 gs_rec_hash(const void *p, size_t bytes);
