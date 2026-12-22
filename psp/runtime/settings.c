/* Port settings, saved beside the game's saves (settings.ini). The toolkit's rows are the ones every PSP port has; a game adds its
   own rows at the top through the game_settings_* hooks (game.h), and opens the page with ui_settings from its own options menu or
   a button (game_buttons). Rows and file as the RBU port's, its lag rows moved to its game folder. A game with a page of its own
   (MCLR) replaces the four weak functions below (game.h). */
#define _GNU_SOURCE
#include "kernel.h"
#include "ui.h"
#include "vk.h"
#include <stdlib.h>
#include <unistd.h>
extern int g_headless, g_scale, g_xbox_prompts, g_ui_sharp, g_world_sharp;
void ge_textures_changed(void);
static int s_scale = 3, s_aniso = 2, s_full, s_xbox = 1, s_sharp = 1, s_wsharp = 1;
static char s_path[600];
static const int ANISO[5] = {1, 2, 4, 8, 16};
static void apply(void) {
    { extern void ge_sync(void); ge_sync(); }       /* the GE's own thread may be drawing (game_ge_async) */
    if (g_scale != s_scale) { g_scale = s_scale; ge_textures_changed(); }
    game_settings_apply();
    vk_set_scale(s_scale);
    vk_set_aniso(ANISO[s_aniso]);
    vk_set_fullscreen(s_full);
    if (g_xbox_prompts != s_xbox) { g_xbox_prompts = s_xbox; ge_textures_changed(); }
    if (g_world_sharp != s_wsharp) { g_world_sharp = s_wsharp; ge_textures_changed(); }
    if (g_ui_sharp != s_sharp) { g_ui_sharp = s_sharp; ge_textures_changed(); }
}
__attribute__((weak)) void settings_load(const char *dir, int scale_override) {
    snprintf(s_path, sizeof s_path, "%s/settings.ini", dir);
    FILE *f = fopen(s_path, "r");
    if (f) {
        char l[128]; int v;
        while (fgets(l, sizeof l, f)) {
            if (sscanf(l, "scale=%d", &v) == 1 && v >= 1 && v <= 6) s_scale = v;
            if (sscanf(l, "aniso=%d", &v) == 1 && v >= 0 && v <= 4) s_aniso = v;
            if (sscanf(l, "fullscreen=%d", &v) == 1) s_full = !!v;
            if (sscanf(l, "prompts=%d", &v) == 1) s_xbox = !!v;
            if (sscanf(l, "sharpmenus=%d", &v) == 1) s_sharp = !!v;
            if (sscanf(l, "sharpworld=%d", &v) == 1) s_wsharp = !!v;
            game_settings_load(l);
        }
        fclose(f);
    }
    if (scale_override) s_scale = scale_override;
    g_scale = s_scale;
}
__attribute__((weak)) void settings_apply_start(void) { apply(); }
static void store(void) {
    FILE *f = fopen(s_path, "w");
    if (!f) return;
    fprintf(f, "scale=%d\naniso=%d\nfullscreen=%d\nprompts=%d\nsharpmenus=%d\nsharpworld=%d\n", s_scale, s_aniso, s_full, s_xbox, s_sharp, s_wsharp);
    game_settings_store(f);
    fclose(f);
}
enum { R_SCALE, R_ANISO, R_FULL, R_PROMPTS, R_SHARP, R_WORLD, R_N };
__attribute__((weak)) int settings_rows(char rows[][128]) {
    int g = game_settings_count();
    for (int i = 0; i < g; i++) game_settings_row(i, rows[i], 128);
    rows += g;
    snprintf(rows[R_SCALE], 128, "Resolution: %dx PSP (%dx%d)%s", s_scale, 480 * s_scale, 272 * s_scale, s_scale == 1 ? ", the original" : "");
    if (s_aniso) snprintf(rows[R_ANISO], 128, "Anisotropic filtering: %dx", ANISO[s_aniso]);
    else snprintf(rows[R_ANISO], 128, "Anisotropic filtering: off, the original");
    snprintf(rows[R_FULL], 128, "Fullscreen: %s", s_full ? "on" : "off");
    snprintf(rows[R_PROMPTS], 128, "Button prompts: %s", s_xbox ? "Xbox" : "PSP, the original");
    snprintf(rows[R_SHARP], 128, "Menu text and icons: %s", s_sharp ? "sharp" : "PSP pixels, the original");
    snprintf(rows[R_WORLD], 128, "World textures: %s", s_wsharp ? "sharpened" : "plain, the original");
    return g + R_N;
}
__attribute__((weak)) void settings_change(int row, int dir) {
    int g = game_settings_count();
    if (row < g) game_settings_change(row, dir);
    else switch (row - g) {
    case R_SCALE: s_scale += dir; if (s_scale < 1) s_scale = 6; if (s_scale > 6) s_scale = 1; break;
    case R_ANISO: s_aniso = (s_aniso + dir + 5) % 5; break;
    case R_FULL: s_full = !s_full; break;
    case R_PROMPTS: s_xbox = !s_xbox; break;
    case R_SHARP: s_sharp = !s_sharp; break;
    case R_WORLD: s_wsharp = !s_wsharp; break;
    }
    apply();
    store();
}
