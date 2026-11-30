/* PS1 layer: what a game supplies (g_game) and the hooks the runtime calls. Defaults in weak.c: a game defines the
   same name to replace one. Our own code. */
#pragma once
#include "cpu.h"

typedef struct Ps1Game {
    const char *name;          /* for logs */
    const char *share_dir;     /* ~/.local/share/<share_dir>: the player's files (discs, cards, settings) */
    const char *env_prefix;    /* test switches: <prefix>_<NAME> (ps1_genv) */
    const char *boot;          /* the program to start, e.g. "cdrom:\\SLPS_020.20;1"; NULL = SYSTEM.CNF's BOOT */
} Ps1Game;
extern const Ps1Game g_game;

void game_init(CPU *c);        /* after the BIOS is set up, before the boot program loads */
void game_field(CPU *c);       /* every field (vblank), after the runtime's own work */
void game_exit(void);          /* the run ends (stats, dumps) */

/* GTE hooks for widescreen (gte.c, Stage 5): RTPS/RTPT's screen X uses H/SZ * IR1 * ps1_gte_xscale (16.16; 0x10000,
   the default, = the original); ps1_gte_project_hook, when set, may change each projection's MAC0 sums (16.16 screen
   units, OFX/OFY included) before they are clamped into SXY. A game sets them when its own state says so (AC3: in
   flight only, its frustum caller patched in its config). */
extern s32 ps1_gte_xscale;
extern void (*ps1_gte_project_hook)(CPU *c, s64 *sx, s64 *sy);
extern int ps1_gte_no_depthcue;      /* 1: RTPS/RTPT leave IR0 0 (no depth cue); a game's enhancement, 0 = the original */

/* Stage 6 hooks (what AC3's game folder needed; defaults in weak.c do nothing) */
int game_option(int argc, char **argv, int i);   /* a game's own option at argv[i]: how many arguments it took (0: not one) */
void game_pad(int port, u16 *buttons, u8 sticks[4]);   /* each field, the merged controllers (buttons held = 1, PS1 bit
                                                          order; sticks lx ly rx ry) before they reach SIO0: a game's
                                                          menu may take them, a test may replace them */
int game_key(int sdl_key, int down);             /* a key from the window (SDL keycode); 1 = the game took it */
int game_picture_wanted(void);                   /* 1 while the game draws over the picture (its menu is open) */
void game_picture(u8 *rgba, int w, int h);       /* draws over the picture before it is shown (RGBA, w x h) */
extern float ps1_display_aspect;                 /* the shape the picture is shown at: 4/3, a game's widescreen wider */
float ps1_window_aspect(void);                   /* the window's shape (16/9 with no window) */
extern const char *ps1_boot;                     /* game_init may set the program to boot (over g_game.boot, SYSTEM.CNF) */
extern int (*ps1_cd_sector_hook)(u32 lba, u8 out[2352]);   /* the drive's sectors from the game (a virtual drive) */
extern int ps1_cd_log;                           /* log the drive's reads, seeks and filters (cdreq: lines) */
extern int ps1_rumble;                           /* 0: the game's motors aren't sent to the controllers */
void ps1_quit(void);                             /* ends the run (as closing the window) */
int cd_read_sector(int disc, u32 lba, u8 out[2352]);   /* raw sector of disc image n (cdrom.c) */
int iso_find(int disc, const char *path, u32 *lba, u32 *size);
int cd_sectors(int disc);                        /* sectors in disc image n (0: none) */
extern int ps1_frames;

/* the renderer (gpu.h): a game's settings menu may switch it before the run starts (game_init) */
extern int gpu_renderer;             /* 1 software (the default), 2 Vulkan, 3 both (a check) */
extern int ps1_precision;            /* 0 off, 1 sub-pixel, 2 sub-pixel + perspective-correct textures */
extern int ps1_vk_scale;             /* the Vulkan renderer's scale a game's settings chose (0: the option's or 1) */
