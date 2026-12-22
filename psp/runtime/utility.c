/* The system dialogs. On a PSP these are drawn by firmware; here they use the native screens in ui.c
   and saves go straight to files. In --test they answer themselves unless <prefix>DLG_INPUT is set. */
#define _GNU_SOURCE
#include "kernel.h"
#include "ui.h"
#include "ant_util.h"
#include <stdlib.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
enum { ST_NONE, ST_INIT, ST_VISIBLE, ST_QUIT, ST_FINISHED };
typedef struct { int st; u32 param; } Dlg;
static Dlg sv, msg, osk;
static u32 dlg_status(Dlg *d) { u32 r = d->st; if (d->st == ST_INIT) d->st = ST_VISIBLE; else if (d->st == ST_FINISHED) d->st = ST_NONE; return r; }
static char g_savedir[512];
/* The game also stats ms0:/PSP/SAVEDATA/<name> itself after a load, so saves live at the PSP's path */
void util_set_save(const char *p) {
    char d[512];
    mkdir(p, 0755);
    snprintf(d, sizeof d, "%s/PSP", p); mkdir(d, 0755);
    snprintf(g_savedir, sizeof g_savedir, "%s/PSP/SAVEDATA", p); mkdir(g_savedir, 0755);
}

static int dlg_auto(void) { static int v = -1; if (v < 0) v = g_test && !genv("DLG_INPUT"); return v; }
static void cpy(char *d, u32 g, int n) { memcpy(d, HP(g), n); d[n] = 0; }

/* ---- savedata */
typedef struct {
    u32 mode; char game[14], name[21], file[14], dir[640], path[700];
    u32 buf, bufsize, size;
    int step;                       /* 0 start, 1 list up, 2 confirming */
    char names[16][21]; int nnames;
    const char *rows[16]; char rowtext[16][128];
} SaveOp;
static SaveOp so;
static void set_paths(void) {
    snprintf(so.dir, sizeof so.dir, "%s/%s%s", g_savedir, so.game, so.name);
    snprintf(so.path, sizeof so.path, "%s/%s", so.dir, so.file);
}
static void save_describe(const char *nm, char *out, size_t n) {
    char p[720], t[128] = ""; struct stat st;
    snprintf(p, sizeof p, "%s/%s%s/INFO.TXT", g_savedir, so.game, nm);
    FILE *f = fopen(p, "r");
    if (f) { if (fgets(t, sizeof t, f)) t[strcspn(t, "\n")] = 0; fclose(f); }
    snprintf(p, sizeof p, "%s/%s%s/%s", g_savedir, so.game, nm, so.file);
    if (stat(p, &st) == 0) {
        char when[32]; struct tm tm; localtime_r(&st.st_mtime, &tm); strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
        snprintf(out, n, "%s  %s", t[0] ? t : nm, when);
    } else snprintf(out, n, "New save (%s)", nm);
}
/* Modes 12 (FILES) and 22 (GETSIZE), rewritten in C from PSPRecomp-Research's vcs_profile.cpp (7992c5a, MIT, NOTICE), layouts
   from pspsdk. */
static void psp_time(u32 a, time_t when) {                 /* ScePspDateTime */
    struct tm tm; localtime_r(&when, &tm);
    const int v[6] = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
    for (int i = 0; i < 6; i++) WR16(a + i * 2, (u16)v[i]);
    WR32(a + 12, 0);
}
static int by_name(const void *a, const void *b) { return strcmp(a, b); }
/* The save's files in up to three lists of 80-byte entries: room for how many (secure, normal, system) at 0, found at 12, lists at 24.
   Our saves don't keep which files are secure, so data goes to the normal list, or to the secure one when there is no other. */
static u32 save_files(u32 info) {
    if (!info) return 0x80110328;
    DIR *dir = opendir(so.dir);
    if (!dir) return 0x80110327;
    static char names[64][16]; int n = 0;
    for (struct dirent *e; (e = readdir(dir)) && n < 64;) {
        const size_t len = strlen(e->d_name);
        if (e->d_name[0] == '.' || len > 15 || !strcmp(e->d_name, "INFO.TXT")) continue;       /* INFO.TXT is ours */
        if (strpbrk(e->d_name, "abcdefghijklmnopqrstuvwxyz")) continue;                          /* the PSP passes over these */
        memcpy(names[n++], e->d_name, len + 1);
    }
    closedir(dir);
    qsort(names, (size_t)n, sizeof names[0], by_name);
    u32 count[3] = {0};
    for (int i = 0; i < n; i++) {
        static const char *const sys[] = {"ICON0.PNG", "ICON1.PMF", "PIC1.PNG", "SND0.AT3", "PARAM.SFO"};
        char path[720]; struct stat st;
        snprintf(path, sizeof path, "%s/%s", so.dir, names[i]);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        int list = RD32(info + 28) ? 1 : 0;
        for (int k = 0; k < 5; k++) if (!strcmp(names[i], sys[k])) list = 2;
        const u32 at = RD32(info + 24 + (u32)list * 4);
        if (!at || count[list] >= RD32(info + (u32)list * 4)) continue;
        const u32 e = at + count[list]++ * 80;
        memset(HP(e), 0, 80);
        WR32(e, 0x21ff); WR32(e + 8, (u32)st.st_size);
        for (u32 t = 0; t < 3; t++) psp_time(e + 16 + t * 16, st.st_mtime);
        strcpy((char *)HP(e + 64), names[i]);
    }
    for (u32 i = 0; i < 3; i++) WR32(info + 12 + i * 4, count[i]);
    return 0;
}
/* Would a save fit: always, on the 1 GB card mode 8 shows too */
static u32 save_getsize(u32 info) {
    if (!info) return 0x80110328;
    WR32(info + 16, 0x8000); WR32(info + 20, 32768);
    WR32(info + 24, 1024 * 1024); strcpy((char *)HP(info + 28), "1 GB");
    WR32(info + 36, 0); WR32(info + 48, 0);
    struct stat st;
    return stat(so.dir, &st) == 0 ? 0 : 0x80110327;
}
static void save_do(u32 p) {
    u32 res = 0, mode = so.mode;
    LOG("savedata mode %u game '%s' name '%s' file '%s' size %#x/%#x", mode, so.game, so.name, so.file, so.size, so.bufsize);
    switch (mode) {
    case 6: case 7: unlink(so.path); { char i[720]; snprintf(i, sizeof i, "%s/INFO.TXT", so.dir); unlink(i); } rmdir(so.dir); break;
    case 0: case 2: case 4: {          /* load */
        FILE *f = fopen(so.path, "rb");
        if (!f) { res = 0x80110307; break; }
        size_t n = fread(HP(so.buf), 1, so.bufsize, f);
        fclose(f);
        WR32(p + 124, (u32)n);
        break;
    }
    case 1: case 3: case 5: {          /* save */
        mkdir(so.dir, 0755);
        /* AntTools: written beside, synced, then moved, so neither a crash nor a power cut mid-save loses the old one */
        if (!ant_write_atomic(so.path, HP(so.buf), so.size)) { res = 0x80110385; break; }
        char i[720]; snprintf(i, sizeof i, "%s/INFO.TXT", so.dir);
        char title[129]; cpy(title, p + 256, 128);
        if (!title[0]) cpy(title, p + 128, 128);
        FILE *f = fopen(i, "w"); if (f) { fprintf(f, "%s\n", title); fclose(f); }
        break;
    }
    case 8: {                          /* sizes: free space, this save's size, space needed */
        u32 fr = RD32(p + 1488), md = RD32(p + 1492), ud = RD32(p + 1496);
        if (fr) { WR32(fr, 32768); WR32(fr + 4, 0x8000); WR32(fr + 8, 1024 * 1024); strcpy(HP(fr + 12), "1 GB"); }
        struct stat st;
        int have = stat(so.path, &st) == 0;
        u32 bytes = have ? (u32)st.st_size : 0, cl = (bytes + 32767) / 32768, kb = cl * 32;
        if (md) {
            WR32(md + 36, cl); WR32(md + 40, kb); snprintf(HP(md + 44), 8, "%u KB", kb);
            WR32(md + 52, kb); snprintf(HP(md + 56), 8, "%u KB", kb);
        }
        if (ud) {
            u32 need = so.size / 1024 + 96;   /* the data plus icons and the system file */
            WR32(ud, need / 32 + 1); WR32(ud + 4, need); snprintf(HP(ud + 8), 8, "%u KB", need);
            WR32(ud + 16, need); snprintf(HP(ud + 20), 8, "%u KB", need);
        }
        if (!have && md) res = 0x801103c7;
        break;
    }
    case 12: res = save_files(RD32(p + 1528)); break;
    case 22: res = save_getsize(RD32(p + 1532)); break;
    default:
        LOG("savedata mode %u not implemented", mode);
        res = 0x80110300;
    }
    WR32(p + 28, res);
}
static int exists_name(const char *nm) {
    char d[720]; struct stat st;
    snprintf(d, sizeof d, "%s/%s%s/%s", g_savedir, so.game, nm, so.file);
    return stat(d, &st) == 0;
}
/* Returns 1 when the operation is over. */
static int save_step(u32 p) {
    if (so.step == 0) {
        so.mode = RD32(p + 48);
        cpy(so.game, p + 60, 13); cpy(so.name, p + 76, 20); cpy(so.file, p + 100, 13);
        so.buf = RD32(p + 116); so.bufsize = RD32(p + 120); so.size = RD32(p + 124);
        set_paths();
        if (so.mode == 7 && !dlg_auto() && exists_name(so.name)) {   /* the game names the save: confirm only */
            static const char *const yn[2] = {"Yes", "No"};
            ui_menu("Delete Save Data", "Delete this save? This can't be undone.", yn, 2, 1);
            so.step = 2;
            return 0;
        }
        if (so.mode < 4 || so.mode > 6) { save_do(p); return 1; }
        /* the list screens */
        u32 list = RD32(p + 96);
        so.nnames = 0;
        for (u32 q = list; q && RD8(q) && q < list + 20 * 100 && so.nnames < 16; q += 20) {
            char nm[21]; cpy(nm, q, 20);
            if (so.mode == 5 || exists_name(nm)) snprintf(so.names[so.nnames++], 21, "%s", nm);
        }
        if (!list && (so.mode == 5 || exists_name(so.name))) snprintf(so.names[so.nnames++], 21, "%s", so.name);
        if (dlg_auto() && !genv("SAVE_INPUT")) {
            for (int i = 0; i < so.nnames; i++) if (exists_name(so.names[i]) || so.mode == 5) { snprintf(so.name, sizeof so.name, "%s", so.names[i]); memcpy(HP(p + 76), so.name, 20); break; }
            set_paths();
            save_do(p);
            return 1;
        }
        if (!so.nnames) {
            static const char *const ok[1] = {"OK"};
            ui_menu(so.mode == 4 ? "Load Profile" : "Delete Save Data", "There is no save data.", ok, 1, 0);
            so.step = 9;
            return 0;
        }
        for (int i = 0; i < so.nnames; i++) { save_describe(so.names[i], so.rowtext[i], sizeof so.rowtext[i]); so.rows[i] = so.rowtext[i]; }
        ui_menu(so.mode == 4 ? "Load Profile" : so.mode == 5 ? "Save Profile" : "Delete Save Data", NULL, so.rows, so.nnames, 1);
        so.step = 1;
        return 0;
    }
    if (ui_active()) return 0;
    int r = ui_result();
    if (so.step == 9) { WR32(p + 28, so.mode == 4 ? 0x80110307 : 0x80110347); return 1; }
    if (r == UI_BACK) { WR32(p + 28, 1); return 1; }
    if (so.step == 1) {
        snprintf(so.name, sizeof so.name, "%s", so.names[r]);
        memcpy(HP(p + 76), so.name, 20);
        set_paths();
        if (so.mode == 4) { save_do(p); return 1; }
        if (so.mode == 5 && !exists_name(so.name)) { save_do(p); return 1; }
        static const char *const yn[2] = {"Yes", "No"};
        ui_menu(so.mode == 5 ? "Save Profile" : "Delete Save Data",
                so.mode == 5 ? "Overwrite this save?" : "Delete this save? This can't be undone.", yn, 2, 1);
        so.step = 2;
        return 0;
    }
    if (r == 0) save_do(p); else WR32(p + 28, 1);
    return 1;
}
void hle_sceUtilitySavedataInitStart(CPU *c) { sv.param = A0; sv.st = ST_INIT; so.step = 0; V0 = 0; }
void hle_sceUtilitySavedataGetStatus(CPU *c) { V0 = dlg_status(&sv); }
void hle_sceUtilitySavedataUpdate(CPU *c) { if (sv.st == ST_VISIBLE && save_step(sv.param)) sv.st = ST_QUIT; V0 = 0; }
void hle_sceUtilitySavedataShutdownStart(CPU *c) { sv.st = ST_FINISHED; V0 = 0; }

/* ---- message boxes: mode 0 shows an error number, mode 1 text. Options: 0x10 yes/no, 0x100 "no" first. */
static int msg_shown;
void hle_sceUtilityMsgDialogInitStart(CPU *c) {
    msg.param = A0; msg.st = ST_INIT; msg_shown = 0; V0 = 0;
    u32 p = A0;
    LOG("message dialog mode %u error %#x options %#x: %s", RD32(p + 52), RD32(p + 56), RD32(p + 572), (char *)HP(p + 60));
}
void hle_sceUtilityMsgDialogGetStatus(CPU *c) { V0 = dlg_status(&msg); }
void hle_sceUtilityMsgDialogUpdate(CPU *c) {
    V0 = 0;
    if (msg.st != ST_VISIBLE) return;
    u32 p = msg.param, opt = RD32(p + 572);
    int yesno = opt & 0x10, nofirst = opt & 0x100;
    u32 answer = 1;
    /* The PSP's "don't pull the Memory Stick" notice at boot means nothing here */
    int pointless = RD32(p + 52) == 1 && strstr((char *)HP(p + 60), "Memory Stick") && strstr((char *)HP(p + 60), "automatically");
    if (!dlg_auto() && !pointless) {
        if (!msg_shown) {
            static const char *const ok[1] = {"OK"}, *const yn[2] = {"Yes", "No"}, *const ny[2] = {"No", "Yes"};
            char body[600];
            if (RD32(p + 52) == 0) snprintf(body, sizeof body, "An error occurred (%08X).", RD32(p + 56));
            else snprintf(body, sizeof body, "%s", (char *)HP(p + 60));
            ui_menu(g_game.name, body, yesno ? (nofirst ? ny : yn) : ok, yesno ? 2 : 1, 1);
            msg_shown = 1;
            return;
        }
        if (ui_active()) return;
        int r = ui_result();
        if (r == UI_BACK) answer = 3;
        else if (yesno) answer = (r == 0) != !!nofirst ? 1 : 2;
    }
    WR32(p + 576, answer); WR32(p + 48, 0); WR32(p + 28, 0);
    msg.st = ST_QUIT;
}
void hle_sceUtilityMsgDialogShutdownStart(CPU *c) { msg.st = ST_FINISHED; V0 = 0; }

/* ---- keyboard. params: base, datacount@48, data@52; data: desc@28, intext@32, outtextlength@36, outtext@40,
   result@44, outtextlimit@48 (UTF-16) [guess: pspsdk layout, logged on use] */
static int osk_shown; static u32 osk_data;
static void u16_to_ascii(u32 g, char *out, int n) {
    int i = 0;
    if (g) for (; i < n - 1; i++) { u16 ch = RD16(g + i * 2); if (!ch) break; out[i] = ch < 127 ? (char)ch : '?'; }
    out[i] = 0;
}
void hle_sceUtilityOskInitStart(CPU *c) {
    osk.param = A0; osk.st = ST_INIT; osk_shown = 0; V0 = 0;
    osk_data = RD32(A0 + 52);
    LOG("keyboard: count %u desc %#x in %#x outlen %u out %#x limit %u", RD32(A0 + 48), RD32(osk_data + 28), RD32(osk_data + 32), RD32(osk_data + 36), RD32(osk_data + 40), RD32(osk_data + 48));
}
void hle_sceUtilityOskGetStatus(CPU *c) { V0 = dlg_status(&osk); }
void hle_sceUtilityOskUpdate(CPU *c) {
    V0 = 0;
    if (osk.st != ST_VISIBLE) return;
    u32 d = osk_data;
    u32 outp = RD32(d + 40), outn = RD32(d + 36), limit = RD32(d + 48);
    if (!limit || limit > outn) limit = outn;
    char desc[128], in[256];
    u16_to_ascii(RD32(d + 28), desc, sizeof desc); u16_to_ascii(RD32(d + 32), in, sizeof in);
    int cancelled = 0; const char *txt = in;
    if (!dlg_auto() || genv("OSK_INPUT")) {
        cancelled = 1;
        if (!osk_shown) { ui_osk(desc[0] ? desc : "Enter text", in, limit ? (int)limit - 1 : 64); osk_shown = 1; return; }
        if (ui_active()) return;
        if (ui_result() != UI_BACK) { cancelled = 0; txt = ui_osk_text(); }
    }
    u32 i = 0;
    for (; txt[i] && i + 1 < outn; i++) WR16(outp + i * 2, (u8)txt[i]);
    WR16(outp + i * 2, 0);
    WR32(d + 44, cancelled ? 1 : 2);      /* 1 cancelled [guess], 2 changed */
    WR32(osk.param + 28, cancelled ? 1 : 0);
    osk.st = ST_QUIT;
}
void hle_sceUtilityOskShutdownStart(CPU *c) { osk.st = ST_FINISHED; V0 = 0; }
