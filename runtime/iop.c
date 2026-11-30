#define _GNU_SOURCE
/* IOP modules as host code: the RPC servers the game binds. Layouts follow the PS2 SDK; each is
   marked [verified] once the game's own calls (logged here) confirm it. */
#include <string.h>
#include <time.h>
#include "kernel.h"
#include "iop.h"
#include "game.h"

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }

/* ---------------------------------------------------------------------------- LOADFILE */
static int n_modules;
void rpc_loadfile(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)ee_recv;
    if (fno == 0) {                    /* load module: { int arglen; int ?; char path[252]; char args[] } [verified: 0x111290] */
        int id = ++n_modules + 1;
        char path[253]; memcpy(path, in + 8, 252); path[252] = 0;
        /* a module the game runs for real: read the IRX from the disc and start it on the core */
        for (const char *const *m = g_game.iop_modules; m && *m; m++) if (strcasestr(path, *m)) {
            u32 lsn, size;
            const char *p = strncasecmp(path, "cdrom0:", 7) ? path : path + 7;
            static u8 irx[1 << 20];
            if (cd_find(p, &lsn, &size) == 0 && size <= sizeof irx && cd_read(lsn, (size + 2047) / 2048, irx) == 0) {
                u32 alen = rd32(in); if (alen > 252) alen = 252;
                int rid = iop_core_load(path, irx, size, (const char *)in + 260, alen);
                if (rid >= 0) { LOG("IOP: %s runs on the IOP core (module %d)", path, rid); wr32(out, rid); return; }
            }
            break;
        }
        LOG("IOP: load module %s (as module %d)", path, id);
        wr32(out, id);
        if (g_game.module_loaded) g_game.module_loaded(path, id);
        return;
    }
    /* version: each game checks its own ("2140" TXR0 [verified: 0x111000], "3000" F&F [verified: 0x454a78]) */
    if (fno == 255) { memcpy(out, g_game.loadfile_version ? g_game.loadfile_version : "3000", 4); return; }
    if (fno == 9) { wr32(out, 2); return; }               /* search module by name: found [guess: any positive id] */
    LOG("LOADFILE fn %u not handled (%u bytes in, %u out) [%08x %08x] %.64s", fno, insize, *outsize, rd32(in), rd32(in + 4), (const char *)in + 8);
}

/* ---------------------------------------------------------------------------- IOP heap */
void rpc_iopheap(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)insize; (void)outsize; (void)ee_recv;
    switch (fno) {
    case 1: { u32 a = iop_alloc(rd32(in)); TRACE("IOP heap alloc %u -> %08x", rd32(in), a); wr32(out, a); return; }
    case 2: wr32(out, 0); return;
    default: LOG("IOP heap fn %u not handled [%08x %08x]", fno, rd32(in), rd32(in + 4)); wr32(out, 0);
    }
}

/* ------------------------------------------------------------------------------ FILEIO */
void rpc_fileio(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)outsize; (void)ee_recv;
    LOG("FILEIO fn %u (%u bytes) [%08x %08x %08x] %.64s", fno, insize, rd32(in), rd32(in + 4), rd32(in + 8), (const char *)in + 4);
    wr32(out, (u32)-1);
}

/* -------------------------------------------------------------------------------- CDVD */
void rpc_cdvd_init(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)insize; (void)outsize; (void)ee_recv;
    TRACE("CDVD init fn %u mode %u", fno, rd32(in));
    wr32(out, 1);
}

/* S-commands [guess: numbering from the PS2 SDK's libcdvd] */
void rpc_cdvd_scmd(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)ee_recv;
    switch (fno) {
    case 0x01: {                                    /* ReadClock: {result, stat, sec, min, hour, pad, day, month, year} BCD [guess: layout] */
        /* under PS2_VCLOCK a fixed date (2001-11-01 00:00, the game's year) plus virtual time,
           since games seed randomness from the clock (TXR0's number plate) */
        extern int g_vclock;
        time_t t = g_vclock ? (time_t)1004572800 + (time_t)(k_now_us() / 1000000) : time(NULL);
        struct tm tm; if (g_vclock) gmtime_r(&t, &tm); else localtime_r(&t, &tm);
#define BCD(v) (u8)((((v) / 10) << 4) | ((v) % 10))
        u8 clk[8] = { 0, BCD(tm.tm_sec), BCD(tm.tm_min), BCD(tm.tm_hour), 0, BCD(tm.tm_mday), BCD(tm.tm_mon + 1), BCD(tm.tm_year % 100) };
#undef BCD
        wr32(out, 1); memcpy(out + 4, clk, 8);
        return;
    }
    case 0x03: wr32(out, 0x14); return;             /* GetDiskType: PS2 DVD (the disc is 1.5 GB) */
    case 0x04: wr32(out, 0); return;                /* GetError: none */
    case 0x22: wr32(out, 1); return;                /* Mmode */
    }
    LOG("CDVD S-cmd fn %#x (%u bytes) [%08x %08x] recv %u", fno, insize, rd32(in), rd32(in + 4), *outsize);
    wr32(out, 1);
}

/* N-commands. fn 1 = read: { lsn, sectors, ee buf, mode (tries, speed, pattern), ee head/tail
   struct, ee status word } [verified: the game's read at 0x114208]. The game's completion
   callback (0x1135e8) copies head/tail bytes from that struct ({head size, tail size, head dst,
   tail dst, 64 B, 64 B}); we write the whole read into the buffer and set both sizes to 0. */
/* A read ends 1 ms after it starts, not at once (see sif_delay_reply): long enough for the
   thread that queued it to go on first, far shorter than a real drive's seek [guess: 1 ms is
   enough; a real DVD takes ~100 ms to seek plus ~5 MB/s] */
#define CD_READ_US 1000
void rpc_cdvd_ncmd(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)ee_recv;
    if (fno == 1) {
        u32 lsn = rd32(in), n = rd32(in + 4), buf = rd32(in + 8), ht = rd32(in + 16);
        u8 pattern = in[14];
        if (pattern != 0) fatal("CD read with sector pattern %u", pattern);
        static u8 data[4096 * 2048];
        if (n > 4096) fatal("CD read of %u sectors", n);
        if (cd_read(lsn, n, data) != 0) LOG("CD read %u+%u failed", lsn, n);
        sif_ee_write(buf, data, n * 2048);
        u32 zero[2] = { 0, 0 };
        if (ht) sif_ee_write(ht, zero, 8);
        TRACE("CD read lsn %u x%u -> %08x", lsn, n, buf);
        sif_delay_reply(CD_READ_US);
        wr32(out, 1);
        return;
    }
    if (fno == 0xe) { wr32(out, 1); return; }       /* [guess: status/ready query] */
    if (fno == 0xd) {                               /* read sectors into IOP memory {lsn, sectors, IOP buffer, mode} [guess: sceCdReadIOPm] */
        u32 lsn = rd32(in), n = rd32(in + 4), buf = rd32(in + 8) & 0x1fffff;
        if (n > 512 || buf + n * 2048 > 0x200000) { LOG("CD IOP read %u+%u -> %08x refused", lsn, n, buf); wr32(out, 0); return; }
        if (cd_read(lsn, n, g_iop_ram + buf) != 0) LOG("CD IOP read %u+%u failed", lsn, n);
        TRACE("CD IOP read lsn %u x%u -> IOP %08x", lsn, n, buf);
        sif_delay_reply(CD_READ_US);
        wr32(out, 1);
        return;
    }
    LOG("CDVD N-cmd fn %#x (%u bytes) [%08x %08x %08x %08x] recv %u", fno, insize, rd32(in), rd32(in + 4), rd32(in + 8), rd32(in + 12), *outsize);
    wr32(out, 1);
}

void rpc_cdvd_diskready(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)fno; (void)in; (void)insize; (void)outsize; (void)ee_recv;
    wr32(out, 2);                      /* SCECdComplete */
}

/* Search file: { sceCdlFILE (lsn, size, name[16], date[8]) ; char path[256]; ee address of the
   caller's sceCdlFILE } = 292 bytes [verified: the game sends 292 with "\\CDDATA.LOC;1" at +32]. */
void rpc_cdvd_search(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)fno; (void)insize; (void)outsize; (void)ee_recv;
    const char *path = (const char *)in + 32;
    u32 dst = rd32(in + 288), lsn, size;
    if (cd_find(path, &lsn, &size) != 0) { LOG("CD search: %s not found", path); wr32(out, 0); return; }
    u8 f[32] = { 0 };
    memcpy(f, &lsn, 4); memcpy(f + 4, &size, 4);
    const char *nm = strrchr(path, '\\'); nm = nm ? nm + 1 : path;
    strncpy((char *)f + 8, nm, 15);
    sif_ee_write(dst, f, 32);
    TRACE("CD search %s -> lsn %u size %u", path, lsn, size);
    wr32(out, 1);
}
