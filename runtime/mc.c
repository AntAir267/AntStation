/* MCSERV (RPC 0x80000400): the memory card in slot 1 kept as a host folder,
   ~/.local/share/<share_dir>/memcard/port0 (port 1 reports no card). Owned by the TXR0 chat.

   Sony libmc numbering and layouts [verified: TXR0's libmc decompiled, 0x116060-0x117190]:
   - 48-byte descriptor (fn 1, 3, 4, 5, 6, 10, 16, 17, 20, 21): +0 fd, +4 port, +8 slot, +0xc size
     (GetInfo: want format), +0x10 offset / want free, +0x14 origin, head size / want type,
     +0x18 EE buffer, +0x1c EE side block, +0x20 write head bytes (up to 16).
   - 0x414-byte name request (fn 2, 12, 13, 14, 15, 18): +0 port, +4 slot, +8 flags, +0xc max
     entries, +0x10 EE table / side buffer, +0x14 name (0x400).
   - The result word goes to the call's receive buffer. GetInfo writes {type, free, ..., format at
     +0x90} to the side block; Read's side block is {head size, tail size, head dst, tail dst,
     64 B, 64 B} for unaligned ends, which we zero after writing the whole read directly.
   Results: 0 ok, -1 new card (first GetInfo), -4 no such file, -10 no card [guess for -10]. */
#define _GNU_SOURCE
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <fnmatch.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel.h"
#include "iop.h"
#include "game.h"
#include "ant_util.h"

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }

static char root[1024], cwd[1024] = "/";
static FILE *fds[32];
static int seen_info;
static int dir_pos;                       /* GetDir continuation */

static void card_root(void) {
    if (root[0]) return;
    /* <the player's folder>/memcard/port0 through AntTools ant_dir (~/.local/share/<share_dir> on Linux, as the disc
       folder in main.c; TXR0's OK 2026-12-21); "." when there's none */
    char share[900];
    if (!ant_dir(ANT_DIR_DATA, g_game.share_dir, NULL, share, sizeof share)) snprintf(share, sizeof share, ".");
    snprintf(root, sizeof root, "%s/memcard/port0", share);
    ant_mkdirs(root);
}

/* card path (absolute or relative to the current dir) -> host path; NULL if it tries to leave */
static const char *host_path(const char *name) {
    static char out[2048];
    char p[1100];
    if (name[0] == '/') snprintf(p, sizeof p, "%s", name);
    else snprintf(p, sizeof p, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/", name);
    if (strstr(p, "..")) return NULL;
    snprintf(out, sizeof out, "%s%s", root, p);
    return out;
}

static int new_fd(FILE *f) {
    for (int i = 0; i < 32; i++) if (!fds[i]) { fds[i] = f; return i; }
    fclose(f);
    return -7;
}

static void date(u8 *d, time_t t) {               /* sceMcStDateTime: resv, sec, min, hour, day, month, year16 */
    struct tm tm; localtime_r(&t, &tm);
    d[0] = 0; d[1] = tm.tm_sec; d[2] = tm.tm_min; d[3] = tm.tm_hour; d[4] = tm.tm_mday; d[5] = tm.tm_mon + 1;
    u16 y = tm.tm_year + 1900; memcpy(d + 6, &y, 2);
}

static u32 used_kb(const char *dir) {
    u32 kb = 0;
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (e->d_name[0] == '.') continue;
        char p[2048]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        kb += S_ISDIR(st.st_mode) ? 1 + used_kb(p) : (u32)((st.st_size + 1023) / 1024);
    }
    closedir(dp);
    return kb;
}

static s32 mc_getdir(const u8 *in) {
    u32 flags = rd32(in + 8), maxent = rd32(in + 0xc), table = rd32(in + 0x10);
    const char *pat = (const char *)in + 0x14;
    char dirpart[1100], mask[256];
    const char *slash = strrchr(pat, '/');
    if (slash) { snprintf(dirpart, sizeof dirpart, "%.*s", (int)(slash - pat) + 1, pat); snprintf(mask, sizeof mask, "%s", slash + 1); }
    else { snprintf(dirpart, sizeof dirpart, "%s", ""); snprintf(mask, sizeof mask, "%s", pat); }
    const char *hp = host_path(dirpart[0] ? dirpart : ".");
    if (!hp) return -4;
    char dir[2048]; snprintf(dir, sizeof dir, "%s", hp);
    if (!dirpart[0]) { size_t n = strlen(dir); if (n >= 2 && !strcmp(dir + n - 2, "/.")) dir[n - 2] = 0; }
    DIR *dp = opendir(dir);
    if (!dp) return -4;
    if (!flags) dir_pos = 0;
    /* "." and ".." come first on a real card for subdirectories [guess] */
    int idx = 0, count = 0;
    struct dirent *e;
    while (count < (int)maxent && (e = readdir(dp))) {
        if (e->d_name[0] == '.' && strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) continue;
        if (fnmatch(mask[0] ? mask : "*", e->d_name, 0) != 0) continue;
        if ((!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) && !strcmp(cwd, "/") && !dirpart[0]) continue;
        if (idx++ < dir_pos) continue;
        char p[4096]; snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st; if (stat(p, &st) != 0) continue;
        u8 ent[64] = { 0 };
        date(ent, st.st_ctime); date(ent + 8, st.st_mtime);
        wr32(ent + 16, S_ISDIR(st.st_mode) ? 0 : (u32)st.st_size);
        u16 attr = S_ISDIR(st.st_mode) ? 0x8427 : 0x8497;
        memcpy(ent + 20, &attr, 2);
        strncpy((char *)ent + 32, e->d_name, 31);
        sif_ee_write(table + count * 64, ent, 64);
        count++;
    }
    closedir(dp);
    dir_pos += count;
    return count;
}

void rpc_mc(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)insize; (void)ee_recv;
    card_root();
    s32 r = 0;
    switch (fno) {
    case 0xfe:                 /* versions: result, mcserv >= 0x20a, mcman >= 0x20e [verified: 0x116060] */
        wr32(out, 0); wr32(out + 4, 0x20a); wr32(out + 8, 0x20e);
        return;
    case 0x01: {               /* GetInfo */
        u32 port = rd32(in + 4), side = rd32(in + 0x1c);
        if (port != 0) { r = -10; break; }
        u32 info[0x25] = { 0 };
        info[0] = 2;                                    /* PS2 card */
        u32 used = used_kb(root);
        info[1] = used < 8000 ? 8000 - used : 0;        /* free 1 KB clusters on an 8 MB card [guess: 8000 usable] */
        info[0x24] = 1;                                 /* formatted */
        if (side) sif_ee_write(side, info, sizeof info);
        r = (seen_info & 1) ? 0 : -1;                   /* first time: a new (formatted) card */
        seen_info |= 1;
        break;
    }
    case 0x02: {               /* Open; mode 0x40 = make a directory */
        u32 port = rd32(in), mode = rd32(in + 8);
        const char *p = port ? NULL : host_path((const char *)in + 0x14);
        if (!p) { r = port ? -10 : -4; break; }
        if (mode & 0x40) { r = mkdir(p, 0755) == 0 ? 0 : errno == EEXIST ? -4 : -4; break; }
        const char *fm = (mode & 0x200) ? ((mode & 3) == 1 ? "r" : "w+") : ((mode & 3) == 1 ? "rb" : "r+b");
        if ((mode & 0x200) && (mode & 3) != 1) { FILE *t = fopen(p, "rb"); if (t) { fclose(t); if (!(mode & 0x400)) fm = "r+b"; } }
        FILE *f = fopen(p, fm);
        r = f ? new_fd(f) : -4;
        break;
    }
    case 0x03: { u32 fd = rd32(in); if (fd < 32 && fds[fd]) { fclose(fds[fd]); fds[fd] = NULL; } r = 0; break; }
    case 0x04: {               /* Seek */
        u32 fd = rd32(in); s32 off = (s32)rd32(in + 0x10); u32 org = rd32(in + 0x14);
        if (fd >= 32 || !fds[fd]) { r = -5; break; }
        fseek(fds[fd], off, org == 1 ? SEEK_CUR : org == 2 ? SEEK_END : SEEK_SET);
        r = (s32)ftell(fds[fd]);
        break;
    }
    case 0x05: {               /* Read */
        u32 fd = rd32(in), size = rd32(in + 0xc), buf = rd32(in + 0x18), side = rd32(in + 0x1c);
        if (fd >= 32 || !fds[fd]) { r = -5; break; }
        u8 *tmp = malloc(size ? size : 1);
        r = (s32)fread(tmp, 1, size, fds[fd]);
        if (r > 0) sif_ee_write(buf, tmp, r);
        free(tmp);
        u32 z[2] = { 0, 0 };
        if (side) sif_ee_write(side, z, 8);
        break;
    }
    case 0x06: {               /* Write: head bytes in the request, the rest from EE memory */
        u32 fd = rd32(in), size = rd32(in + 0xc), head = rd32(in + 0x14), buf = rd32(in + 0x18);
        if (fd >= 32 || !fds[fd]) { r = -5; break; }
        size_t n = head ? fwrite(in + 0x20, 1, head, fds[fd]) : 0;
        if (size) { u8 *p = guest_ptr(buf); if (p) n += fwrite(p, 1, size, fds[fd]); }
        fflush(fds[fd]);
        r = (s32)n;
        break;
    }
    case 0x0a: r = 0; break;   /* Flush */
    case 0x0c: {               /* ChDir; writes the old current dir to the side buffer [guess] */
        const char *name = (const char *)in + 0x14;
        u32 side = rd32(in + 0x10);
        if (side) sif_ee_write(side, cwd, strlen(cwd) + 1);
        if (!name[0]) { r = 0; break; }
        const char *p = host_path(name);
        struct stat st;
        if (!p || stat(p, &st) != 0 || !S_ISDIR(st.st_mode)) { r = -4; break; }
        char nw[1100];
        if (name[0] == '/') snprintf(nw, sizeof nw, "%s", name);
        else snprintf(nw, sizeof nw, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/", name);
        snprintf(cwd, sizeof cwd, "%s", nw);
        r = 0;
        break;
    }
    case 0x0d: r = rd32(in) ? -10 : mc_getdir(in); break;
    case 0x0e: r = 0; break;   /* SetFileInfo / rename: dates and attributes aren't kept */
    case 0x0f: {               /* Delete */
        const char *p = host_path((const char *)in + 0x14);
        r = p && (unlink(p) == 0 || rmdir(p) == 0) ? 0 : -4;
        break;
    }
    case 0x10: case 0x11: r = 0; break;          /* Format, Unformat: the folder is the card */
    case 0x12: r = 0x40; break;                  /* GetEntSpace [guess] */
    default:
        LOG("MC fn %#x (%u out) [%08x %08x %08x %08x %08x %08x] %.48s", fno, *outsize,
            rd32(in), rd32(in + 4), rd32(in + 8), rd32(in + 12), rd32(in + 16), rd32(in + 20), (const char *)in + 0x14);
        r = 0;
    }
    TRACE("MC fn %#x -> %d", fno, r);
    wr32(out, (u32)r);
}
