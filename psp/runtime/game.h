/* What a PSP game gives the toolkit (AntStation Toolkit, PSP layer). Each game defines `g_game` in its own
   game/ folder; the hooks below have no-op defaults (weak.c) that the game replaces by defining them. */
#pragma once
#include "cpu.h"
#include <stdio.h>

typedef struct PspGame {
    const char *name;               /* window title and the system dialogs' title */
    const char *share_dir;          /* ~/.local/share/<share_dir>: game/ (its files), elf/, save/ */
    const char *env_prefix;         /* test and power-user switches are <prefix>KEYS, <prefix>WAV, ... ("RBU_") */
    const char *app_id;             /* Vulkan application name ("rbu") */
    const char *module_name;        /* sceKernelQueryModuleInfo's module name */
} PspGame;
extern const PspGame g_game;

/* getenv of the game's prefix + name: genv("KEYS") reads RBU_KEYS for Rock Band Unplugged */
const char *genv(const char *name);

/* ---- hooks: define any of these in the game's own C to replace the default */
void game_mem_init(void);           /* more guest memory: after the PSP's RAM and VRAM are mapped (psp_map_ram) */
void psp_map_ram(int fd, u32 addr, u32 size);
void game_init(void);               /* the image is loaded, the kernel not started yet */
void game_vblank(void);             /* each vblank, before the toolkit's own work (test aids, watchers) */
u32 game_buttons(u32 b);            /* the PSP buttons the game is about to read (no native screen open): may open one */
/* a decoded texture, RGBA8 at f times its PSP size (w x h), before upload: redraw parts of it (button prompts) */
void game_texture(u64 hash, u32 *rgba, int w, int h, int f);
/* rows the game adds at the top of PC Settings: count, text of row i, change by dir (-1/+1); settings.ini lines */
int game_settings_count(void);
void game_settings_row(int i, char *out, int n);
void game_settings_change(int i, int dir);
void game_settings_load(const char *line);   /* each line of settings.ini */
void game_settings_store(FILE *f);           /* after the toolkit's lines */
void game_settings_apply(void);
/* timing: the vblank period in microseconds (16683 = 59.94 Hz); whether a tick may wait for a late frame
   (a game running faster than the PSP: see kernel.c events_poll); how long a pad read waits after the vblank */
u64 game_vblank_period(void);
int game_tick_deferrable(void);
u32 game_pad_read_delay_us(void);
/* the GE on its own thread: lists handed over when this says so (default never). The game may keep per-list state
   for its renderer additions in slot `slot`: snap on the game's thread at hand-over, apply on the GE's before the list runs
   (slots 0..15 for the GE's thread, 16 for a list run on the game's own thread). */
int game_ge_async(void);
void game_ge_snap(int slot);
void game_ge_apply(int slot);

/* ---- hooks for a game's own renderer additions (v0.5.0; MCLR's glow, scene passes, reflections, city lights, speed blur).
   The draw hooks see ge_game.h's GeDraw (the draw being made) and GeUBO (its uniform block, as the shaders read it); the Vulkan
   side of the toolkit is exported to them in vk_game.h. */
typedef struct GeDraw GeDraw;
typedef struct GeUBO GeUBO;
struct DrawState;
/* a GE NOP (command 0x00) with data: a marker the game wrote into its own display list. Nonzero: it was one of the game's (the
   GE's state counts as changed after it) */
int game_ge_marker(u32 data);
/* each texture decoded, with its hash and guest address (MCLR keeps the sea's and the car shadow's addresses) */
void game_texture_at(u64 hash, u32 addr);
/* a draw, before it can merge with the last: may redirect its target (g->fb ... g->sy2) or change its vertices; 0 drops it */
int game_ge_draw_begin(GeDraw *g);
/* a textured draw, after its texture is bound: may swap the texture (g->tex, tex_w, tex_h, uvmul) or vertices; 0 drops the draw
   after its sampler is set (as a draw that was never made: the next may still merge with the one before) */
int game_ge_draw_texture(GeDraw *g);
/* a draw's uniforms and state, just before it goes to Vulkan: may change any of them and the texture; 0 drops it (nothing merges
   with a dropped draw) */
int game_ge_draw(GeDraw *g, GeUBO *u, struct DrawState *d);
/* Vulkan side: each present (before the frame is read back); a frame read back to the game when it asks (MCLR's image watcher,
   RGBA at the render scale); a target whose depth the game samples in its own passes (vk_game.h VkgTarget.dsamp) */
void game_present(void);
int game_frame_wanted(void);
void game_frame(const u8 *rgba, int w, int h);
int game_target_depth(u32 addr);
/* pads: what a pad's triggers press (default the shoulders: b | L | R), which stick directions also press the D-pad in menus
   (bit 1 up/down, bit 2 left/right; default both), the right stick merged over all pads (-32768..32767), and buttons and stick
   from the game's own test aids (MCLR's scripted driving; mx/my may be changed) */
struct SDL_Gamepad;
u32 game_pad_triggers(struct SDL_Gamepad *pad, u32 b, int lt, int rt);
int game_stick_menus(void);
void game_right_stick(int rx, int ry);
u32 game_test_input(u8 *mx, u8 *my);
/* PC Settings is the toolkit's page with the game's rows on top (game_settings_* above). A game with a page of its own (MCLR,
   whose rows and settings.ini predate the toolkit's) defines all four of these instead: settings.c's are weak. */
void settings_load(const char *dir, int scale_override);
void settings_apply_start(void);
int settings_rows(char rows[][128]);
void settings_change(int row, int dir);

/* drawing helpers for game_texture (ge.c): text from the toolkit's font, alpha blending */
void paint_text(u32 *t, int tw, const char *s, int x, int y, int w, int h, u32 col);
void px_blend(u32 *p, u32 c, float a);
static inline float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
/* round face button / rounded bar with a label, in a PSP texture's coordinates times f (MCLR's prompt style) */
void paint_button(u32 *t, int tw, int x0, int y0, int w, int h, const char *s, u32 col, int f);
void paint_bar(u32 *t, int tw, int x0, int y0, int w, int h, const char *s, int f);
extern int g_xbox_prompts;          /* PC Settings "Button prompts": 1 Xbox, 0 the PSP's own */
#define XB_GREEN 0x50e070u
#define XB_RED 0x4848f0u
#define XB_BLUE 0xf09850u
#define XB_YELLOW 0x30d8f8u
