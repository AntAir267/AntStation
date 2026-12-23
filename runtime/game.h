/* What a game gives the toolkit. Each game defines `g_game` in its own folder (game/game.c);
   everything here is optional except the names. */
#pragma once
#include "iop.h"

typedef struct Ps2Game {
    const char *name;               /* for the log and the window title */
    const char *boot;               /* the ELF on the disc, e.g. "SLUS_214.49" */
    const char *share_dir;          /* ~/.local/share/<share_dir>: disc/ (the ELF), memcard/ */
    const char *iso;                /* the disc image in share_dir, for CDVD sector reads */
    const char *loadfile_version;   /* LOADFILE function 0xff answer ("2140", "3000"); the game checks it */
    /* the game's own IOP RPC servers (sid -> function), or NULL */
    rpc_fn (*rpc_server)(u32 sid, const char **name);
    /* a SIF command whose cid isn't a system one (bit 31 clear): a module's own channel */
    void (*sif_user_cmd)(u32 cid, const u8 *pkt);
    /* after LOADFILE "loads" a module (path as the game gave it) */
    void (*module_loaded)(const char *path, int id);
    void (*init)(void);             /* after the ELF is loaded, before the kernel starts */
    /* IOP modules run for real on the IOP core (iopcore.c), NULL-terminated
       file names such as "GNKSOUND.IRX"; everything else is answered in C */
    const char *const *iop_modules;
    /* a file name the EE's newer file library sent (sceFs, FILEIO 2.2 on): the name to open instead, NULL for "not there" */
    const char *(*file_name)(const char *name);
    /* 1: a bind to an RPC server nobody has registered is answered "none yet", as on the console, and the EE asks again (a module on
       the IOP core may register late: Thrill Drive 3). 0: it gets a server that answers zeros. Leave 0 when the game binds servers of
       modules that only stand in, or it asks for ever (TXR0: GNKIMODE's 00099986) */
    int late_servers;
    void (*vblank)(void);           /* every VBLANK, before the picture is shown (per-frame patches in RAM) */
} Ps2Game;

extern const Ps2Game g_game;

/* Parts that live in other toolkit files, with no-op defaults (runtime/weak.c) until they exist */
void video_init(int headless, const char *dump_dir, int dump_every);
void video_pump(void);
void movie_vsync(void);
void gs_vsync(void);
extern int g_skip_movies;

/* IOP -> EE: set one of the EE library's SIF software registers (sif.c) */
void sif_set_ee_sreg(u32 index, u32 value);
/* IOP -> EE: a raw 32-byte SIF command packet (sif.c) */
void sif_ee_packet(const u32 pkt[8]);
/* IOP -> EE: a packet of 16-128 bytes, byte 0 = size (the IOP core's RPC ends, binds, calls) */
void sif_ee_send(const void *pkt, u32 size);
/* the IOP core (iopcore.c; weak no-op defaults in weak.c until it exists): a module run for
   real registers its RPC servers / command ids, and sif.c then hands their traffic to it */
void sif_route_rpc(u32 sid);
void sif_route_cmd(u32 cid);
int iop_core_load(const char *path, const u8 *irx, u32 size, const char *args, u32 argsize);   /* id >= 0, or -1: C path */
void iop_core_cmd(const u8 *pkt, u32 size);   /* an EE->IOP command packet for a routed cid / sid */
int iop_core_on(void);                        /* a module runs, or ran, on the core */
void iop_core_run(void);                      /* let the IOP catch up; cheap when idle */
void iop_core_reboot(void);                 /* the EE reset the IOP: modules, threads, libraries and blocks are gone */
