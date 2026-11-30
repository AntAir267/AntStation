/* Defaults for the hooks a game may supply (game.h): each does what the toolkit does with no game code. A game replaces one by
   defining a function of the same name in its game/ folder. */
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

const char *genv(const char *name) {
    char k[128];
    snprintf(k, sizeof k, "%s%s", g_game.env_prefix ? g_game.env_prefix : "", name);
    return getenv(k);
}

__attribute__((weak)) void game_mem_init(void) {}
__attribute__((weak)) void game_init(void) {}
__attribute__((weak)) void game_vblank(void) {}
__attribute__((weak)) u32 game_buttons(u32 b) { return b; }
__attribute__((weak)) void game_texture(u64 hash, u32 *rgba, int w, int h, int f) { (void)hash; (void)rgba; (void)w; (void)h; (void)f; }
__attribute__((weak)) int game_settings_count(void) { return 0; }
__attribute__((weak)) void game_settings_row(int i, char *out, int n) { (void)i; if (n) out[0] = 0; }
__attribute__((weak)) void game_settings_change(int i, int dir) { (void)i; (void)dir; }
__attribute__((weak)) void game_settings_load(const char *line) { (void)line; }
__attribute__((weak)) void game_settings_store(FILE *f) { (void)f; }
__attribute__((weak)) void game_settings_apply(void) {}
__attribute__((weak)) u64 game_vblank_period(void) { return 16683; }          /* 59.94 Hz */
__attribute__((weak)) int game_tick_deferrable(void) { return 0; }
__attribute__((weak)) u32 game_pad_read_delay_us(void) { return 2000; }
__attribute__((weak)) int game_ge_async(void) { return 0; }
__attribute__((weak)) void game_ge_snap(int slot) { (void)slot; }
__attribute__((weak)) void game_ge_apply(int slot) { (void)slot; }
__attribute__((weak)) int game_ge_marker(u32 data) { (void)data; return 0; }
__attribute__((weak)) void game_texture_at(u64 hash, u32 addr) { (void)hash; (void)addr; }
__attribute__((weak)) int game_ge_draw_begin(GeDraw *g) { (void)g; return 1; }
__attribute__((weak)) int game_ge_draw_texture(GeDraw *g) { (void)g; return 1; }
__attribute__((weak)) int game_ge_draw(GeDraw *g, GeUBO *u, struct DrawState *d) { (void)g; (void)u; (void)d; return 1; }
__attribute__((weak)) void game_present(void) {}
__attribute__((weak)) int game_frame_wanted(void) { return 0; }
__attribute__((weak)) void game_frame(const u8 *rgba, int w, int h) { (void)rgba; (void)w; (void)h; }
__attribute__((weak)) int game_target_depth(u32 addr) { (void)addr; return 0; }
__attribute__((weak)) u32 game_pad_triggers(struct SDL_Gamepad *pad, u32 b, int lt, int rt) { (void)pad; return b | (rt ? 0x200 : 0) | (lt ? 0x100 : 0); }
__attribute__((weak)) int game_stick_menus(void) { return 3; }
__attribute__((weak)) void game_right_stick(int rx, int ry) { (void)rx; (void)ry; }
__attribute__((weak)) u32 game_test_input(u8 *mx, u8 *my) { (void)mx; (void)my; return 0; }
