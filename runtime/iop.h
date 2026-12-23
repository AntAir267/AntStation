#pragma once
#include "ee.h"

/* An RPC server function: fno = the call's function number, in = what the EE sent (in IOP
   memory), out = what goes back to the EE's receive buffer (ee_recv), *outsize preset to the
   size the EE asked for. Servers may also write EE memory directly (sif_ee_write). */
typedef void (*rpc_fn)(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv);

extern u8 g_iop_ram[];
u32 iop_alloc(u32 size);
u32 iop_alloc_try(u32 size);              /* 0 when there isn't room */
void iop_free_last(u32 addr, u32 size);
void rpc_iop_reset(void);                 /* iop.c: the EE reset the IOP (loaded modules, FILEIO's protocol) */
void iop_alloc_reset(void);               /* after an IOP reset: all of it is free again */
void sif_ee_write(u32 ee_addr, const void *src, u32 size);
void sif_pump(void);
void sif_delay_reply(u64 us);     /* from an RPC server: hold this call's end packet us microseconds */
u64 sif_next_due_us(void);        /* when the held reply at the queue head is due (0: none held) */

void rpc_fileio(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_iopheap(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_loadfile(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_cdvd_init(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_cdvd_scmd(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_cdvd_ncmd(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_cdvd_diskready(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_cdvd_search(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_pad(u32, const u8 *, u32, u8 *, u32 *, u32);
void rpc_mc(u32, const u8 *, u32, u8 *, u32 *, u32);

/* cd.c: the disc image */
int cd_open(const char *iso_path);
const char *cd_image_path(void);
int cd_read(u32 lsn, u32 count, void *dst);
int cd_find(const char *path, u32 *lsn, u32 *size);
