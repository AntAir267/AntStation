/* Native screens for what the PSP firmware draws: message boxes, save lists and the keyboard,
   built to look like the game's own panels. */
#define _GNU_SOURCE
#include "kernel.h"
#include "ui.h"
#include "vk.h"
#include <stdlib.h>
extern int g_xbox_prompts;
enum { B_SEL = 1, B_START = 8, B_UP = 0x10, B_RIGHT = 0x20, B_DOWN = 0x40, B_LEFT = 0x80, B_TRI = 0x1000, B_CIR = 0x2000, B_CRO = 0x4000, B_SQU = 0x8000 };
static struct {
    int active, kind, result, sel, nrows, back, limit, frames;
    char title[128], body[1024], rows[UI_MAX_ROWS][128], text[256];
    int cx, cy;
    u32 last;
} U;
static const char *const GRID[] = {"ABCDEFGHIJ", "KLMNOPQRST", "UVWXYZ0123", "456789 .-_", "abcdefghij", "klmnopqrst", "uvwxyz!?'&"};
enum { GRID_ROWS = 7, GRID_COLS = 10 };
void ui_menu(const char *title, const char *body, const char *const *rows, int nrows, int allow_back) {
    memset(&U, 0, sizeof U);
    U.active = 1; U.kind = 0; U.result = UI_RUNNING; U.back = allow_back; U.nrows = nrows > 16 ? 16 : nrows;
    snprintf(U.title, sizeof U.title, "%s", title);
    snprintf(U.body, sizeof U.body, "%s", body ? body : "");
    for (int i = 0; i < U.nrows; i++) snprintf(U.rows[i], sizeof U.rows[i], "%s", rows[i]);
    U.last = 0xffffffffu;           /* buttons already held don't count */
}
void ui_osk(const char *title, const char *initial, int limit) {
    memset(&U, 0, sizeof U);
    U.active = 1; U.kind = 1; U.result = UI_RUNNING; U.back = 1;
    U.limit = limit < 1 || limit > 255 ? 255 : limit;
    snprintf(U.title, sizeof U.title, "%s", title);
    snprintf(U.text, sizeof U.text, "%s", initial ? initial : "");
    U.last = 0xffffffffu;
}
void ui_settings(const char *title) {
    memset(&U, 0, sizeof U);
    U.active = 1; U.kind = 2; U.result = UI_RUNNING; U.back = 1;
    snprintf(U.title, sizeof U.title, "%s", title);
    U.nrows = settings_rows(U.rows);
    U.last = 0xffffffffu;
}
int ui_active(void) { return U.active; }
int ui_result(void) { return U.result; }
const char *ui_osk_text(void) { return U.text; }
static void finish(int r) { U.result = r; U.active = 0; }
static void add_char(char ch) { size_t n = strlen(U.text); if ((int)n < U.limit) { U.text[n] = ch; U.text[n + 1] = 0; } }
void ui_text(const char *s) { if (!U.active || U.kind != 1) return; for (; *s; s++) if ((u8)*s >= 32 && (u8)*s < 127) add_char(*s); }
void ui_key(int bs, int enter, int esc) {
    if (!U.active || U.kind != 1) return;
    if (bs && U.text[0]) U.text[strlen(U.text) - 1] = 0;
    if (enter) finish(0);
    if (esc) finish(UI_BACK);
}
void ui_input(u32 b) {
    if (!U.active) return;
    u32 press = b & ~U.last;
    U.last = b;
    U.frames++;
    if (U.kind == 2) {
        if (press & B_UP) U.sel = (U.sel + U.nrows - 1) % U.nrows;
        if (press & B_DOWN) U.sel = (U.sel + 1) % U.nrows;
        /* left or right held repeats, so values with many steps (lag calibration) are quick to set */
        static u32 held; held = (b & (B_LEFT | B_RIGHT)) ? held + 1 : 0;
        int rep = held > 24 && held % 3 == 0;
        if ((press & (B_RIGHT | B_CRO)) || (rep && (b & B_RIGHT))) { settings_change(U.sel, 1); settings_rows(U.rows); }
        if ((press & B_LEFT) || (rep && (b & B_LEFT))) { settings_change(U.sel, -1); settings_rows(U.rows); }
        if (press & (B_CIR | B_SEL)) finish(UI_BACK);
    } else if (U.kind == 0) {
        if ((press & B_UP) && U.nrows) U.sel = (U.sel + U.nrows - 1) % U.nrows;
        if ((press & B_DOWN) && U.nrows) U.sel = (U.sel + 1) % U.nrows;
        if (press & B_CRO) finish(U.sel);
        else if ((press & B_CIR) && U.back) finish(UI_BACK);
    } else {
        if (press & B_UP) U.cy = (U.cy + GRID_ROWS - 1) % GRID_ROWS;
        if (press & B_DOWN) U.cy = (U.cy + 1) % GRID_ROWS;
        if (press & B_LEFT) U.cx = (U.cx + GRID_COLS - 1) % GRID_COLS;
        if (press & B_RIGHT) U.cx = (U.cx + 1) % GRID_COLS;
        if (press & B_CRO) add_char(GRID[U.cy][U.cx]);
        if ((press & B_SQU) && U.text[0]) U.text[strlen(U.text) - 1] = 0;
        if (press & B_START) finish(0);
        else if (press & B_CIR) finish(UI_BACK);
    }
}
#define SILVER 0xffb8b4b0u
#define DARK 0xf0141210u
#define YELLOW 0xff30e8e8u            /* ABGR order: red low */
#define AMBER 0xff60b0e0u
#define WHITE 0xffe8e8e8u
#define GREY 0xffa0a0a0u
/* word wrap: returns lines drawn, or just counts them */
static int wrap(const char *s, float x, float y, float w, float h, u32 col, int draw) {
    char line[256]; int n = 0, lines = 0; const char *p = s;
    line[0] = 0;
    while (*p) {
        const char *e = p;
        while (*e && *e != ' ' && *e != '\n') e++;
        char word[256]; int wl = (int)(e - p); if (wl > 200) wl = 200;
        memcpy(word, p, wl); word[wl] = 0;
        char tryl[512]; snprintf(tryl, sizeof tryl, "%s%s%s", line, n ? " " : "", word);
        if (n && ovl_text_width(h, tryl) > w) {
            if (draw) ovl_text(x, y + lines * h * 1.25f, h, col, line);
            lines++; snprintf(line, sizeof line, "%s", word); n = 1;
        } else { snprintf(line, sizeof line, "%s", tryl); n = 1; }
        p = e;
        if (*p == '\n') {
            if (draw) ovl_text(x, y + lines * h * 1.25f, h, col, line);
            lines++; line[0] = 0; n = 0;
        }
        if (*p) p++;
    }
    if (n) { if (draw) ovl_text(x, y + lines * h * 1.25f, h, col, line); lines++; }
    return lines;
}
void ui_draw(u32 fb, u32 stride, u32 fmt) {
    const float px = 100, pw = 280, th = 12.5f, bh = 11, rh = 14;
    float inner = pw - 28;
    if (U.kind != 1) {
        int lines = wrap(U.body, 0, 0, inner, bh, 0, 0);
        /* long lists scroll: at most 9 rows, keeping the selection visible */
        int shown = U.nrows > 9 ? 9 : U.nrows, first = U.sel - shown / 2;
        if (first > U.nrows - shown) first = U.nrows - shown;
        if (first < 0) first = 0;
        float h = 32 + lines * bh * 1.25f + (lines ? 8 : 0) + shown * rh + 26;
        float py = (272 - h) / 2;
        ovl_rect(0, 0, 480, 272, 0x60000000u);
        ovl_rect(px - 2, py - 2, px + pw + 2, py + h + 2, SILVER);
        ovl_rect(px, py, px + pw, py + h, 0xff141210u);
        ovl_text(px + 14, py + 8, th, YELLOW, U.title);
        float y = py + 28;
        if (lines) { wrap(U.body, px + 14, y, inner, bh, AMBER, 1); y += lines * bh * 1.25f + 8; }
        for (int i = first; i < first + shown; i++) {
            int on = i == U.sel;
            if (on) { ovl_rect(px + 8, y - 1, px + pw - 8, y + rh - 2, 0xff403830u); ovl_text(px + 12, y, bh, WHITE, "\xe2\x96\xb6"); }
            ovl_text(px + 26, y, bh, on ? AMBER : WHITE, U.rows[i]);
            y += rh;
        }
        ovl_rect(px, py + h - 18, px + pw, py + h - 16, SILVER);
        const char *ok = g_xbox_prompts ? "A" : "X", *bk = g_xbox_prompts ? "B" : "O";
        char foot[64];
        if (U.kind == 2) snprintf(foot, sizeof foot, "Change (left/right)     Back (%s)", bk);
        else if (U.back) snprintf(foot, sizeof foot, "OK (%s)     Back (%s)", ok, bk);
        else snprintf(foot, sizeof foot, "OK (%s)", ok);
        ovl_text(px + pw - 14 - ovl_text_width(10, foot), py + h - 14, 10, WHITE, foot);
    } else {
        const float ky = 40, kh = 196, cell = 24;
        float x0 = 240 - GRID_COLS * cell / 2;
        ovl_rect(0, 0, 480, 272, 0x90000000u);
        ovl_rect(px - 2, ky - 2, px + pw + 2, ky + kh + 2, SILVER);
        ovl_rect(px, ky, px + pw, ky + kh, 0xff141210u);
        ovl_text(px + 14, ky + 6, th, YELLOW, U.title);
        ovl_rect(px + 10, ky + 24, px + pw - 10, ky + 42, 0xff403830u);
        char show[260]; snprintf(show, sizeof show, "%s_", U.text);
        ovl_text(px + 14, ky + 27, bh, WHITE, show);
        for (int r = 0; r < GRID_ROWS; r++)
            for (int c = 0; c < GRID_COLS; c++) {
                float x = x0 + c * cell, y = ky + 48 + r * 17;
                int on = r == U.cy && c == U.cx;
                if (on) ovl_rect(x + 1, y - 1, x + cell - 1, y + 15, 0xff30e8e8u);
                char s[2] = {GRID[r][c], 0};
                if (s[0] == ' ') { if (on) ovl_text(x + 6, y + 1, 9, 0xff000000u, "sp"); else ovl_text(x + 6, y + 1, 9, GREY, "sp"); }
                else ovl_text(x + (cell - ovl_text_width(bh, s)) / 2, y + 1, bh, on ? 0xff000000u : WHITE, s);
            }
        ovl_text(px + 10, ky + kh - 14, 9, WHITE, g_xbox_prompts ? "Type (A)   Delete (X)   Done (Menu)   Cancel (B)" : "Type (X)   Delete (Square)   Done (Start)   Cancel (O)");
    }
}
