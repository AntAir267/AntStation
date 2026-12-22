#define _GNU_SOURCE
/* IOP modules as host code: the RPC servers the game binds. Layouts follow the PS2 SDK; each is
   marked [verified] once the game's own calls (logged here) confirm it. */
#include <string.h>
#include <time.h>
#include "kernel.h"
#include "iop.h"
#include "game.h"
#include "iofs.h"
#include "mem.h"

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }

/* ---------------------------------------------------------------------------- LOADFILE */
static int n_modules;
/* Request 1, sceSifLoadElf(Part): {entry, gp, path[252], section[252]} -> {entry, gp 0, -, error}: an EE program's segments ("all") or
   one named section from the disc into EE memory. Its code still has to be translated to run. (ps2-native-recomp f829d25, NOTICE) */
enum { KE_ILLEGAL_OBJECT = -201, KE_FILEERR = -203 };
static int load_ee_elf(const u8 *in, u32 *entry) {
    char path[253], sect[253];
    memcpy(path, in + 8, 252); path[252] = 0; memcpy(sect, in + 260, 252); sect[252] = 0;
    u32 lsn, size;
    const char *p = strncasecmp(path, "cdrom0:", 7) ? path : path + 7;
    if (cd_find(p, &lsn, &size) != 0 || size < 0x34 || size > RAM_SIZE) return KE_FILEERR;
    u8 *f = malloc(((size_t)size + 2047) / 2048 * 2048);
    if (!f) return KE_FILEERR;
    int r = KE_ILLEGAL_OBJECT;
    if (cd_read(lsn, (size + 2047) / 2048, f) != 0) { free(f); return KE_FILEERR; }
#define F16(o) ((u64)(o) + 2 <= size ? (u32)(f[o] | f[(o) + 1] << 8) : 0u)
#define F32(o) ((u64)(o) + 4 <= size ? rd32(f + (o)) : 0u)
    if (!memcmp(f, "\177ELF", 4) && F16(0x12) == 8) {
        const int all = !strcmp(sect, "all");
        const u64 table = F32(all ? 0x1c : 0x20); const u32 each = F16(all ? 0x2a : 0x2e), n = F16(all ? 0x2c : 0x30);
        const u64 names = all ? 0 : F32(table + (u64)F16(0x32) * each + 16);
        int parts = 0, bad = 0;
        for (int pass = 0; pass < 2 && !bad; pass++)                    /* look first, then copy: a bad file changes nothing. Memory past a
                                                                           segment's bytes stays as it was: the program clears its own (as Play!) */
            for (u32 i = 0; i < n && !bad; i++) {
                const u64 h = table + (u64)i * each;
                u32 to, from, bytes;
                if (all) { if (F32(h) != 1) continue; from = F32(h + 4); to = F32(h + 8); bytes = F32(h + 16); }
                else {
                    const u64 nm = names + F32(h); const size_t len = strlen(sect);
                    if (nm + len + 1 > size || memcmp(f + nm, sect, len + 1)) continue;
                    if (F32(h + 4) == 8) { parts++; continue; }              /* SHT_NOBITS: nothing in the file to copy */
                    to = F32(h + 12); from = F32(h + 16); bytes = F32(h + 20);
                }
                if (!bytes) continue;
                to &= 0x1fffffffu;
                if (to < 0x80000u || (u64)to + bytes > RAM_SIZE || (u64)from + bytes > size) { bad = 1; break; }
                if (pass) memcpy(g_ram + to, f + from, bytes); else parts++;
            }
        if (!bad && parts) { *entry = F32(0x18); r = 0; }
    }
#undef F16
#undef F32
    free(f);
    LOG("LOADFILE: EE program %s (%s): %s, entry %08x", path, sect, r ? "not loaded" : "loaded", r ? 0 : *entry);
    return r;
}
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
    if (fno == 1) {
        u32 entry = 0;
        const int r = insize >= 512 ? load_ee_elf(in, &entry) : KE_ILLEGAL_OBJECT;
        wr32(out, r ? 0 : entry); wr32(out + 4, 0);
        if (*outsize >= 16) wr32(out + 12, (u32)r);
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
/* The EE's fileio library over runtime/iofs.c (the fd table the IOP's ioman HLE shares). Function numbers and
   argument blocks as ps2sdk's fileio-common.h [guess: Sony's FILEIO uses the same; each is marked [verified]
   here once a game's logged call confirms it]. The result is the first word of the receive buffer. Anything
   else answers -1 as the stub did (TXR0 calls fn 255, a version query [verified: its log]).
     0 open {mode, name[256]}          1 close {fd}            2 read {fd, ee ptr, size, ee read_data}
     3 write {fd, ee ptr, size, mis, aligned[16]}             4 lseek {fd, offset, whence}
     5 ioctl {fd, request, data[1024]} 6 remove {name}         7 mkdir {name}      8 rmdir {name}
     9 dopen {name}                    10 dclose {fd}          11 dread {fd, ee io_dirent_t *}
     12 getstat {ee io_stat_t *, name} 13 chstat {mask, io_stat_t, name}           14 format {name}
   read writes the data straight into EE memory and zeros the read_data block's two head/tail sizes, so the
   EE's completion copies nothing (the head/tail bytes exist only for DMA alignment); write reads the EE's
   bytes the same way. */
/* a device name: two or more letters or digits, then ':' */
static int device_name(const u8 *p) {
    int n = 0;
    while (n < 16 && ((p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'z') || (p[n] >= 'A' && p[n] <= 'Z'))) n++;
    return n >= 2 && n < 16 && p[n] == ':';
}
static void name_at(const u8 *in, u32 off, char out[256]) { memcpy(out, in + off, 255); out[255] = 0; }
void rpc_fileio(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)outsize; (void)ee_recv;
    char path[256];
    int r;
    switch (fno) {
    case 0:
        /* Sony's older EE library sends flags, mode, name: the name at +8 (ps2-native-recomp 4b8765f, NOTICE) */
        name_at(in, !device_name(in + 4) && device_name(in + 8) ? 8 : 4, path); r = iofs_open(path, (int)rd32(in), 0644); LOG("FILEIO open %s mode %#x -> %d", path, rd32(in), r); break;
    case 1: r = iofs_close((int)rd32(in)); TRACE("FILEIO close %d -> %d", (int)rd32(in), r); break;
    case 2: {
        const u32 fd = rd32(in), ptr = rd32(in + 4), size = rd32(in + 8), rdata = rd32(in + 12);
        static u8 buf[32u << 20];
        r = iofs_read((int)fd, buf, size < sizeof buf ? size : (u32)sizeof buf);
        if (r > 0) sif_ee_write(ptr, buf, (u32)r);
        if (rdata) { const u32 z[2] = { 0, 0 }; sif_ee_write(rdata, z, 8); }
        TRACE("FILEIO read fd %u %u bytes -> %08x: %d", fd, size, ptr, r);
        break;
    }
    case 3: {
        const u32 fd = rd32(in), ptr = rd32(in + 4), size = rd32(in + 8);
        const u8 *src = size ? guest_ptr(ptr) : NULL, *last = size ? guest_ptr(ptr + size - 1) : NULL;
        r = !size ? 0 : (src && last) ? iofs_write((int)fd, src, size) : IOFS_EINVAL;
        TRACE("FILEIO write fd %u %u bytes from %08x: %d", fd, size, ptr, r);
        break;
    }
    case 4: r = (int)iofs_lseek((int)rd32(in), (s32)rd32(in + 4), (int)rd32(in + 8)); TRACE("FILEIO lseek -> %d", r); break;
    case 5: {
        u8 data[1024]; memcpy(data, in + 8, sizeof data);
        r = iofs_ioctl((int)rd32(in), rd32(in + 4), data);
        LOG("FILEIO ioctl fd %d req %#x -> %d", (int)rd32(in), rd32(in + 4), r);
        break;
    }
    case 6: name_at(in, 0, path); r = iofs_remove(path); LOG("FILEIO remove %s -> %d", path, r); break;
    case 7: name_at(in, 0, path); r = iofs_mkdir(path, 0777); LOG("FILEIO mkdir %s -> %d", path, r); break;
    case 8: name_at(in, 0, path); r = iofs_rmdir(path); LOG("FILEIO rmdir %s -> %d", path, r); break;
    case 9: name_at(in, 0, path); r = iofs_dopen(path); LOG("FILEIO dopen %s -> %d", path, r); break;
    case 10: r = iofs_close((int)rd32(in)); break;
    case 11: {
        IofsDirent d;
        r = iofs_dread((int)rd32(in), &d);
        if (r > 0) {
            u8 de[300] = { 0 };
            iofs_stat_legacy(&d.st, de);
            memcpy(de + 40, d.name, 255);
            sif_ee_write(rd32(in + 4), de, sizeof de);
            r = (int)strlen(d.name);
        }
        TRACE("FILEIO dread -> %d", r);
        break;
    }
    case 12: {
        IofsStat st;
        name_at(in, 4, path);
        r = iofs_getstat(path, &st);
        if (r >= 0) { u8 o[40]; iofs_stat_legacy(&st, o); sif_ee_write(rd32(in), o, 40); }
        LOG("FILEIO getstat %s -> %d", path, r);
        break;
    }
    case 13: {
        IofsStat st = { 0 };
        name_at(in, 44, path);
        memcpy(&st.mode, in + 4, 4); memcpy(&st.attr, in + 8, 4);
        memcpy(st.ctime, in + 16, 8); memcpy(st.atime, in + 24, 8); memcpy(st.mtime, in + 32, 8);
        r = iofs_chstat(path, &st, rd32(in));
        LOG("FILEIO chstat %s -> %d", path, r);
        break;
    }
    case 14: name_at(in, 0, path); r = iofs_format(path, "", NULL, 0); LOG("FILEIO format %s -> %d", path, r); break;
    default:
        LOG("FILEIO fn %u (%u bytes) [%08x %08x %08x] %.64s", fno, insize, rd32(in), rd32(in + 4), rd32(in + 8), (const char *)in + 4);
        r = -1;
    }
    wr32(out, (u32)r);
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
