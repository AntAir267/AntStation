#pragma once
#include "cpu.h"
/* The screens a PSP's firmware would draw. One at a time. Rows are chosen with the pad. */
enum { UI_RUNNING = -1, UI_BACK = -2 };
void ui_menu(const char *title, const char *body, const char *const *rows, int nrows, int allow_back);
void ui_settings(const char *title);
void ui_osk(const char *title, const char *initial, int limit);
int ui_active(void);
int ui_result(void);                 /* UI_RUNNING until answered, then the row or UI_BACK */
const char *ui_osk_text(void);
void ui_input(u32 buttons);          /* once per vblank */
void ui_text(const char *utf8);      /* typed characters, for the keyboard screen */
void ui_key(int backspace, int enter, int escape);
void ui_draw(u32 fb, u32 stride, u32 fmt);
/* ge.c */
void ovl_rect(float x0, float y0, float x1, float y1, u32 rgba);
void ovl_text(float x, float y, float h, u32 rgba, const char *utf8);
float ovl_text_width(float h, const char *utf8);
/* settings.c */
#define UI_MAX_ROWS 128             /* settings_rows may fill up to this many (was 32 before v0.6.1) */
int settings_rows(char rows[][128]);
void settings_change(int row, int dir);
