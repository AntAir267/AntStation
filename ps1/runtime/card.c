/* PS1 layer: memory cards as files (psx-spx "Memory Card Data Format"). Our own code.

   Two slots, each a raw 128 KB image (1024 sectors of 128 bytes, the .mcd/.mcr format other tools use): card1.mcd
   and card2.mcd in the cards folder (--cards DIR; otherwise ~/.local/share/<g_game.share_dir>/cards, and none at
   all in a headless run without --cards, so tests never touch a player's saves). Slot 1's card is made (formatted)
   when it doesn't exist; slot 2 is inserted only when its file exists. Every sector written goes to the file at
   once. The FLAG byte the card protocol reports is 0x08 ("not written since inserted") until the first write.

   The file level the BIOS gives on "bu00:" (slot 1) and "bu10:" (slot 2) works on the card's directory: frame 0
   "MC", frames 1-15 one entry per 8 KB block (state 0x51 first / 0x52 middle / 0x53 last block of a file, 0xA0
   free, 0xA1-0xA3 deleted; size, next-block link, name), each frame ending in its XOR checksum. bios.c calls
   these for open/read/write/firstfile/nextfile/erase/format; sio.c for the sector protocol. */
#include <sys/stat.h>
#include <errno.h>
#include "ps1.h"
#include "game.h"
#include "ant_util.h"

#define CARD_SIZE (128 * 1024)
static u8 img[2][CARD_SIZE];
static int present[2], inited, flag[2] = { 0x08, 0x08 };
static char path[2][1024], dir_set[1024];
static int dir_given;

void card_set_dir(const char *d) { snprintf(dir_set, sizeof dir_set, "%s", d); dir_given = 1; }

static void checksum(u8 *f) { u8 x = 0; for (int i = 0; i < 127; i++) x ^= f[i]; f[127] = x; }

static void format_image(u8 *m) {
    memset(m, 0, CARD_SIZE);
    m[0] = 'M'; m[1] = 'C'; checksum(m);
    for (int b = 1; b < 16; b++) {
        u8 *f = m + b * 128;
        f[0] = 0xa0; f[8] = f[9] = 0xff;
        checksum(f);
    }
    for (int s = 16; s < 36; s++) {
        u8 *f = m + s * 128;
        memset(f, 0xff, 4); f[8] = f[9] = 0xff;
        checksum(f);
    }
    memcpy(m + 63 * 128, m, 128);
}

static void mkdirs(const char *d) {
    char t[1024];
    snprintf(t, sizeof t, "%s", d);
    for (char *p = t + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(t, 0755); *p = '/'; }
    mkdir(t, 0755);
}

void card_init_default(void) {
    if (inited) return;
    inited = 1;
    char d[1024];
    if (dir_given) snprintf(d, sizeof d, "%s", dir_set);
    else {
        char share[900];
        if (ps1_headless) { ps1_logf("card: no cards (headless run without --cards)\n"); return; }
        /* AntTools ant_dir: ~/.local/share/<share_dir> on Linux, or <PREFIX>_USER_DIR, portable mode, %APPDATA% */
        if (!ant_dir(ANT_DIR_DATA, g_game.share_dir ? g_game.share_dir : "antstation-ps1", g_game.env_prefix, share, sizeof share)) {
            ps1_logf("card: no cards (no folder for them)\n"); return;
        }
        snprintf(d, sizeof d, "%s/cards", share);
    }
    for (int s = 0; s < 2; s++) {
        snprintf(path[s], sizeof path[s], "%s/card%d.mcd", d, s + 1);
        FILE *f = fopen(path[s], "rb");
        if (f) {
            present[s] = fread(img[s], 1, CARD_SIZE, f) == CARD_SIZE;
            fclose(f);
            ps1_logf("card: slot %d: %s%s\n", s + 1, path[s], present[s] ? "" : " (short file: not inserted)");
        } else if (s == 0) {
            mkdirs(d);
            format_image(img[0]);
            f = fopen(path[0], "wb");
            if (f) { fwrite(img[0], 1, CARD_SIZE, f); fclose(f); present[0] = 1; ps1_logf("card: slot 1: %s (new, formatted)\n", path[0]); }
            else ps1_logf("card: can't make %s: %s\n", path[0], strerror(errno));
        }
    }
}

int card_present(int port) { card_init_default(); return port >= 0 && port < 2 && present[port]; }
u8 card_get_flag(int port) { return (u8)flag[port & 1]; }
const u8 *card_sector(int port, u32 s) { return img[port & 1] + (s & 0x3ff) * 128; }

int card_write_sector(int port, u32 s, const u8 *d) {
    if (!card_present(port)) return 0;
    port &= 1; s &= 0x3ff;
    FILE *f = fopen(path[port], "r+b");
    int ok = f && !fseek(f, (long)s * 128, SEEK_SET) && fwrite(d, 1, 128, f) == 128;
    if (f && fclose(f)) ok = 0;
    if (!ok) { ps1_logf("card: can't write %s: %s\n", path[port], strerror(errno)); return 0; }
    memcpy(img[port] + s * 128, d, 128);             /* only what the file holds: a failed write is told to the game (sio.c) */
    flag[port] = 0;
    return 1;
}

/* ---------------------------------------------------------------- the file level */
static u8 *entry(int port, int b) { return img[port] + b * 128; }
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void put_entry(int port, int b) { u8 f[128]; memcpy(f, entry(port, b), 128); checksum(f); card_write_sector(port, (u32)b, f); }

/* "bu00:NAME" -> slot 0, "bu10:NAME" -> slot 1 (name after the colon); -1 = not a card path */
int card_dev_port(const char *p, const char **name) {
    if (strncasecmp(p, "bu", 2) || !p[2] || !p[3] || p[4] != ':') return -1;
    *name = p + 5;
    return p[2] == '1' ? 1 : 0;
}

int card_find(int port, const char *name) {
    if (!card_present(port)) return -1;
    for (int b = 1; b < 16; b++) {
        const u8 *e = entry(port, b);
        if (e[0] == 0x51 && !strncmp((const char *)e + 10, name, 20)) return b;
    }
    return -1;
}
u32 card_file_size(int port, int first) { return rd32(entry(port, first) + 4); }

static int next_block(int port, int b) {
    const u8 *e = entry(port, b);
    const int n = e[8] | e[9] << 8;
    return n == 0xffff ? -1 : n + 1;
}

int card_create(int port, const char *name, int blocks) {
    if (!card_present(port) || blocks < 1 || blocks > 15 || card_find(port, name) >= 0) return -1;
    int list[15], n = 0;
    for (int b = 1; b < 16 && n < blocks; b++) if ((entry(port, b)[0] & 0xf0) == 0xa0) list[n++] = b;
    if (n < blocks) return -1;
    for (int i = 0; i < n; i++) {
        u8 *e = entry(port, list[i]);
        memset(e, 0, 128);
        e[0] = i == 0 ? 0x51 : i == n - 1 ? 0x53 : 0x52;
        if (i == 0) { const u32 sz = (u32)blocks * 8192; e[4] = (u8)sz; e[5] = (u8)(sz >> 8); e[6] = (u8)(sz >> 16); snprintf((char *)e + 10, 21, "%s", name); }
        const int nx = i + 1 < n ? list[i + 1] - 1 : 0xffff;
        e[8] = (u8)nx; e[9] = (u8)(nx >> 8);
        put_entry(port, list[i]);
    }
    return list[0];
}

/* n bytes at pos of the file starting at block first, in or out of buf; returns the bytes moved */
int card_rw(int port, int first, u32 pos, u8 *buf, u32 n, int write) {
    u32 done = 0;
    while (done < n) {
        const u32 p = pos + done;
        int b = first;
        for (u32 k = 0; k < p / 8192 && b > 0; k++) b = next_block(port, b);
        if (b <= 0) break;
        const u32 off = p % 8192, sec = (u32)b * 64 + off / 128, so = off % 128;
        const u32 k = n - done < 128 - so ? n - done : 128 - so;
        if (write) {
            u8 s[128];
            memcpy(s, card_sector(port, sec), 128);
            memcpy(s + so, buf + done, k);
            card_write_sector(port, sec, s);
        } else memcpy(buf + done, card_sector(port, sec) + so, k);
        done += k;
    }
    return (int)done;
}

int card_erase(int port, const char *name) {
    int b = card_find(port, name);
    if (b < 0) return 0;
    for (int guard = 0; b > 0 && guard < 15; guard++) {
        u8 *e = entry(port, b);
        const int nx = next_block(port, b);
        if (e[0] >= 0x51 && e[0] <= 0x53) e[0] = (u8)(e[0] + 0x50);
        put_entry(port, b);
        b = nx;
    }
    return 1;
}

int card_format(int port) {
    if (!card_present(port)) return 0;
    u8 m[CARD_SIZE];
    format_image(m);
    for (u32 s = 0; s < 64; s++) card_write_sector(port, s, m + s * 128);
    return 1;
}

static int match(const char *pat, const char *s) {
    for (; *pat; pat++, s++) {
        if (*pat == '*') return 1;
        if (!*s) return 0;
        if (*pat != '?' && *pat != *s) return 0;
    }
    return !*s;
}

/* the next file at or after block *it whose name matches pat; returns its first block (and moves *it on) or -1 */
int card_dir_next(int port, int *it, const char *pat, char name[21], u32 *size) {
    if (!card_present(port)) return -1;
    for (int b = *it < 1 ? 1 : *it; b < 16; b++) {
        const u8 *e = entry(port, b);
        if (e[0] != 0x51) continue;
        char nm[21];
        memcpy(nm, e + 10, 20); nm[20] = 0;
        if (!match(pat, nm)) continue;
        memcpy(name, nm, 21);
        *size = rd32(e + 4);
        *it = b + 1;
        return b;
    }
    *it = 16;
    return -1;
}
