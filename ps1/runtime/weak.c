/* PS1 layer: the default g_game and hooks (a game's own definitions replace these). Our own code. */
#include "game.h"

__attribute__((weak)) const Ps1Game g_game = { "PS1 program", "antstation-ps1", "PS1", 0 };
__attribute__((weak)) void game_init(CPU *c) { (void)c; }
__attribute__((weak)) void game_field(CPU *c) { (void)c; }
__attribute__((weak)) void game_exit(void) {}
__attribute__((weak)) int game_option(int argc, char **argv, int i) { (void)argc; (void)argv; (void)i; return 0; }
__attribute__((weak)) void game_pad(int port, u16 *buttons, u8 sticks[4]) { (void)port; (void)buttons; (void)sticks; }
__attribute__((weak)) int game_key(int sdl_key, int down) { (void)sdl_key; (void)down; return 0; }
__attribute__((weak)) int game_picture_wanted(void) { return 0; }
__attribute__((weak)) void game_picture(u8 *rgba, int w, int h) { (void)rgba; (void)w; (void)h; }
/* the Vulkan renderer's game hooks (ps1_vk_game.h): keep every primitive, no passes of the game's own */
#include "ps1_vk_game.h"
__attribute__((weak)) int game_vk_draw(Ps1Draw *d) { (void)d; return PS1_DRAW_KEEP; }
__attribute__((weak)) int game_vk_composite_wanted(void) { return 0; }
__attribute__((weak)) void game_vk_composite(const Ps1VkFrame *f) { (void)f; }
__attribute__((weak)) void game_vk_init(void) {}
__attribute__((weak)) void game_vk_close(void) {}
