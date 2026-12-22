/* Display and controller. */
#define _GNU_SOURCE
#include <math.h>
#include "../../runtime/hang.h"
#include "kernel.h"
#include "vk.h"
#include "ui.h"
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <unistd.h>
u64 ge_ndraws(void); u64 ge_nlists(void); u64 ge_work(void); void ge_sync(void); int ge_present(u32 addr, u32 stride, u32 fmt, const char *shot);
int g_perf; u64 k_idle_us(void);
extern u64 g_ge_frame;
int g_headless, g_scale = 3, g_pad_triggers = 1, g_scale_arg; char g_save_dir[512]; u32 g_shot_every; char g_shot_dir[512];
static u32 fb_addr, fb_stride, fb_fmt, fb_pending, flips;
static u32 buttons; static u8 lx = 128, ly = 128;
/* Every connected pad counts, merged: a handheld shows a virtual pad as well as the one in use. */
#define MAX_PADS 8
static SDL_Gamepad *pads[MAX_PADS];
static u32 test_buttons(void);
static u32 monkey(u8 *mx, u8 *my);
static u32 swallow;              /* buttons pressed in a native screen stay hidden until released */

void settings_load(const char *dir, int scale_override);
void settings_apply_start(void);
void disp_init(void) {
    settings_load(g_save_dir, g_scale_arg);
    vk_init(g_headless, g_scale);
    settings_apply_start();
    if (!g_headless) {
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) LOG("SDL gamepad: %s", SDL_GetError());
    }
}
enum { B_SEL = 1, B_START = 8, B_UP = 0x10, B_RIGHT = 0x20, B_DOWN = 0x40, B_LEFT = 0x80, B_L = 0x100, B_R = 0x200,
       B_TRI = 0x1000, B_CIR = 0x2000, B_CRO = 0x4000, B_SQU = 0x8000 };
/* <prefix>VPADS="vblank:pad:op,...": scripted controllers for testing the every-controller rule without a window.
   pad = 0-3; op "+" plugs a virtual gamepad in, "-" unplugs it, a hex value holds those PSP buttons (KEYS' values,
   e.g. 4000 = cross) on it until its next entry, "x<n>"/"y<n>" sets its left stick (-32768..32767). The pads go
   through SDL exactly as real ones do (added and removed events, merging), so a route scripted with VPADS reaches
   the same frames as the same presses through KEYS. */
static int vpads_on = -1;
static SDL_JoystickID vpad_id[4];
static void vpads_tick(void) {
    static const char *s; static u64 next_f = ~0ull; static int next_p; static char next_op[16];
    if (vpads_on < 0) {
        s = genv("VPADS"); vpads_on = s != NULL;
        if (!vpads_on) return;
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) LOG("SDL gamepad: %s", SDL_GetError());
        unsigned long long f; int p, n; if (sscanf(s, "%llu:%d:%15[^,]%n", &f, &p, next_op, &n) == 3) { next_f = f; next_p = p; s += n; }
    }
    static const int map[][2] = { {B_START, SDL_GAMEPAD_BUTTON_START}, {B_SEL, SDL_GAMEPAD_BUTTON_BACK}, {B_UP, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {B_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN}, {B_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {B_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {B_CRO, SDL_GAMEPAD_BUTTON_SOUTH}, {B_CIR, SDL_GAMEPAD_BUTTON_EAST}, {B_SQU, SDL_GAMEPAD_BUTTON_WEST}, {B_TRI, SDL_GAMEPAD_BUTTON_NORTH},
        {B_L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {B_R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER} };
    while (g_vblanks >= next_f) {
        int p = next_p & 3; const char *op = next_op;
        SDL_Joystick *j = vpad_id[p] ? SDL_GetJoystickFromID(vpad_id[p]) : NULL;
        if (op[0] == '+' && !vpad_id[p]) {
            SDL_VirtualJoystickDesc d; SDL_INIT_INTERFACE(&d);
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD; d.naxes = SDL_GAMEPAD_AXIS_COUNT; d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            static char names[4][16]; snprintf(names[p], sizeof names[p], "Test pad %d", p); d.name = names[p];
            vpad_id[p] = SDL_AttachVirtualJoystick(&d);
            if (vpad_id[p]) SDL_OpenJoystick(vpad_id[p]);     /* the virtual device needs an owner to take button states */
            LOG("vpad %d plugged in at vblank %llu", p, (unsigned long long)g_vblanks);
        } else if (op[0] == '-' && vpad_id[p]) {
            if (j) SDL_CloseJoystick(j);
            SDL_DetachVirtualJoystick(vpad_id[p]); vpad_id[p] = 0;
            LOG("vpad %d unplugged at vblank %llu", p, (unsigned long long)g_vblanks);
        } else if ((op[0] == 'x' || op[0] == 'y') && j) {
            SDL_SetJoystickVirtualAxis(j, op[0] == 'x' ? SDL_GAMEPAD_AXIS_LEFTX : SDL_GAMEPAD_AXIS_LEFTY, (Sint16)atoi(op + 1));
        } else if (j) {
            u32 b = (u32)strtoul(op, NULL, 16);
            for (unsigned i = 0; i < sizeof map / sizeof *map; i++) SDL_SetJoystickVirtualButton(j, map[i][1], (b & (u32)map[i][0]) != 0);
        }
        next_f = ~0ull;
        if (s && *s == ',') { s++; unsigned long long f; int pp, n; if (sscanf(s, "%llu:%d:%15[^,]%n", &f, &pp, next_op, &n) == 3) { next_f = f; next_p = pp; s += n; } }
    }
}
static void pump(void) {
    vpads_tick();
    if (g_headless && !vpads_on) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_EVENT_QUIT) { k_at_exit(); fflush(NULL); _exit(0); }
        if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && (e.key.scancode == SDL_SCANCODE_F11 || (e.key.scancode == SDL_SCANCODE_RETURN && (e.key.mod & SDL_KMOD_ALT)))) { ge_sync(); vk_toggle_fullscreen(); }
        if (ui_active()) {
            if (e.type == SDL_EVENT_TEXT_INPUT) ui_text(e.text.text);
            if (e.type == SDL_EVENT_KEY_DOWN) ui_key(e.key.scancode == SDL_SCANCODE_BACKSPACE, e.key.scancode == SDL_SCANCODE_RETURN, e.key.scancode == SDL_SCANCODE_ESCAPE);
        }
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
            /* a scripted headless test takes only its own pads: a real one on the desk mustn't change the run */
            if (g_headless && vpads_on && !SDL_IsJoystickVirtual(e.gdevice.which)) continue;
            for (int i = 0; i < MAX_PADS; i++) if (!pads[i]) {
                pads[i] = SDL_OpenGamepad(e.gdevice.which);
                LOG("controller: %s", pads[i] ? SDL_GetGamepadName(pads[i]) : SDL_GetError());
                break;
            }
        }
        if (e.type == SDL_EVENT_GAMEPAD_REMOVED)
            for (int i = 0; i < MAX_PADS; i++) if (pads[i] && SDL_GetGamepadID(pads[i]) == e.gdevice.which) { SDL_CloseGamepad(pads[i]); pads[i] = NULL; }
    }
    u32 b = 0; int ax = 0, ay = 0, cam_rx = 0, cam_ry = 0;
    const bool *k = SDL_GetKeyboardState(NULL);
    if (k[SDL_SCANCODE_RETURN]) b |= B_START;
    if (k[SDL_SCANCODE_BACKSPACE]) b |= B_SEL;
    if (k[SDL_SCANCODE_UP]) b |= B_UP;
    if (k[SDL_SCANCODE_DOWN]) b |= B_DOWN;
    if (k[SDL_SCANCODE_LEFT]) b |= B_LEFT;
    if (k[SDL_SCANCODE_RIGHT]) b |= B_RIGHT;
    if (k[SDL_SCANCODE_X]) b |= B_CRO;
    if (k[SDL_SCANCODE_Z]) b |= B_CIR;
    if (k[SDL_SCANCODE_S]) b |= B_SQU;
    if (k[SDL_SCANCODE_A]) b |= B_TRI;
    if (k[SDL_SCANCODE_Q]) b |= B_L;
    if (k[SDL_SCANCODE_W]) b |= B_R;
    for (int p = 0; p < MAX_PADS; p++) {
        SDL_Gamepad *pad = pads[p];
        if (!pad) continue;
        static const struct { int sdl; u32 psp; } map[] = {
            {SDL_GAMEPAD_BUTTON_START, B_START}, {SDL_GAMEPAD_BUTTON_BACK, B_SEL}, {SDL_GAMEPAD_BUTTON_DPAD_UP, B_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, B_DOWN},
            {SDL_GAMEPAD_BUTTON_DPAD_LEFT, B_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, B_RIGHT}, {SDL_GAMEPAD_BUTTON_SOUTH, B_CRO}, {SDL_GAMEPAD_BUTTON_EAST, B_CIR},
            {SDL_GAMEPAD_BUTTON_WEST, B_SQU}, {SDL_GAMEPAD_BUTTON_NORTH, B_TRI}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, B_L}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, B_R}};
        for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (SDL_GetGamepadButton(pad, map[i].sdl)) b |= map[i].psp;
        int rt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000, lt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000;
        /* triggers press the PSP's shoulders too, unless the game maps them (MCLR: gas and brake, its Xbox layout) */
        b = game_pad_triggers(pad, b, lt, rt);
        { int rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), ry = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
          if (abs(rx) > abs(cam_rx)) cam_rx = rx;
          if (abs(ry) > abs(cam_ry)) cam_ry = ry; }
        int x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (x < 0 ? -x > (ax < 0 ? -ax : ax) : x > (ax < 0 ? -ax : ax)) ax = x;
        if (y < 0 ? -y > (ay < 0 ? -ay : ay) : y > (ay < 0 ? -ay : ay)) ay = y;
    }
    /* a resting stick reads near centre: the menus must not see it as held */
    if (ax > -6000 && ax < 6000) ax = 0;
    if (ay > -6000 && ay < 6000) ay = 0;
    /* the left stick also moves through menus when it's pushed hard (the directions the game allows: MCLR up/down outside races) */
    { int sm = game_stick_menus();
      if (sm & 1) { if (ay < -22000) b |= B_UP; else if (ay > 22000) b |= B_DOWN; }
      if (sm & 2) { if (ax < -22000) b |= B_LEFT; else if (ax > 22000) b |= B_RIGHT; } }
    game_right_stick(cam_rx, cam_ry);
    buttons = b;
    lx = (u8)((ax + 32768) >> 8); ly = (u8)((ay + 32768) >> 8);
}
u64 vblank_period(void) { return game_vblank_period(); }
void disp_vblank(void) {
    { extern void watch_tick(void); watch_tick(); }
    game_vblank();
    hang_progress(ge_ndraws() + flips);      /* the hang watch (runtime/hang.c) */
    /* <prefix>WATCH_ADDR=a,b,...: log each change of these guest words, for tests */
    { static u32 wa[8], wv[8]; static int nw = -1, logs;
      if (nw < 0) { nw = 0; const char *e = genv("WATCH_ADDR"); while (e && *e && nw < 8) { wa[nw] = (u32)strtoul(e, (char **)&e, 0); wv[nw] = 0; nw++; if (*e == ',') e++; } }
      for (int i = 0; i < nw && logs < 400; i++) { u32 v = RD32(wa[i]); if (v != wv[i]) { LOG("watch %#x = %d at vblank %llu", wa[i], (int)v, (unsigned long long)g_vblanks); wv[i] = v; logs++; } } }
    if (g_secs && k_now() >= (u64)g_secs * 1000000) { k_dump(); LOG("--secs reached"); k_at_exit(); fflush(NULL); _exit(0); }
    { static u64 last; u64 t = k_now(); if (t - last >= 2000) { last = t; pump(); } }
    if (g_test && g_vblanks % 60 == 0) LOG("[%llus] vblank %llu lists %llu draws %llu flips %u fb %#x", (unsigned long long)(k_now() / 1000000), (unsigned long long)g_vblanks, (unsigned long long)ge_nlists(), (unsigned long long)ge_ndraws(), flips, fb_addr);
    { extern int g_ge_dump; static const char *e; static int init; if (!init) { e = genv("GE_DUMP"); init = 1; } g_ge_dump = e && g_vblanks >= (u64)atoll(e) && g_vblanks < (u64)atoll(e) + 2; }
    /* The game keeps one display address and draws its finished frame there, so a new frame shows as
       new draws rather than a flip. Present only then: a repeated picture costs the GPU for nothing. */
    static u64 shown_draws;
    { u8 ma, mb; u32 now_b = buttons | test_buttons() | monkey(&ma, &mb); static u32 was;
      if (ui_active()) ui_input(now_b);
      extern int mpeg_playing(void); extern void mpeg_skip(void);
      if (mpeg_playing() && (now_b & ~was & (B_CRO | B_START | B_CIR))) { mpeg_skip(); swallow = 0xffffffffu; }
      was = now_b; }
    if (!fb_addr || (!ui_active() && !fb_pending && ge_work() == shown_draws)) return;
    fb_pending = 0; shown_draws = ge_work();
    /* test aid: <prefix>SHOT_T=seconds, a shot every half second of game clock from then on, whatever the frame rate */
    static u64 st_next; if (!st_next) { const char *e = genv("SHOT_T"); st_next = e ? (u64)atoll(e) * 1000000 : ~0ull; }
    int st_due = k_now() >= st_next; if (st_due) st_next += 500000;
    static char path[640]; int shot = (g_shot_every && g_vblanks % g_shot_every == 0) || st_due;
    if (shot) snprintf(path, sizeof path, "%s/%c%06llu.png", g_shot_dir, st_due ? 't' : 'f', (unsigned long long)(st_due ? k_now() / 500000 : g_vblanks));
    if (ge_present(fb_addr, fb_stride, fb_fmt, shot ? path : NULL)) goto shown;     /* the GE's own thread shows it (game_ge_async) */
    if (shot) vk_shot(path);
    if (ui_active()) {
        u32 a = vk_overlay_begin(fb_addr, fb_stride, fb_fmt);
        if (a != (fb_addr & 0x3fffffff)) ui_draw(a, fb_stride, fb_fmt);
        vk_present(a, fb_stride, fb_fmt);
    } else vk_present(fb_addr, fb_stride, fb_fmt);
    g_ge_frame++;
shown:
    if (g_perf && g_test) {
        extern double t_now(void), t_list, t_pres, t_sync, t_fence; static double l0; static u64 n; n++;
        double t = t_now();
        if (t - l0 >= 5000) { LOG("real: %.1f fps, list %.1f fence %.1f gamewait %.1f, %llu draws", n * 1000 / (t - l0), t_list / n, t_fence / n, t_sync / n, (unsigned long long)ge_ndraws()); l0 = t; n = 0; t_list = t_pres = t_sync = t_fence = 0; }
    }
    if (g_perf && !g_test) {
        static u64 last_t, last_draw, frames, last_v; frames++;
        u64 now = k_now();
        if (now - last_t >= 5000000) {
             extern u64 ge_nmerged(void); static u64 last_m; extern u64 g_underruns, g_played; LOG("perf: audio %llu underruns of %llu, merged %.0f%%, %.1f flips/s, %.0f vblank/s, cpu busy %.1f%%, %.0f draws per present", (unsigned long long)g_underruns, (unsigned long long)g_played, 100.0 * (ge_nmerged() - last_m) / (double)(ge_ndraws() - last_draw + 1), frames * 1e6 / (now - last_t), (g_vblanks - last_v) * 1e6 / (now - last_t), 100.0 - 100.0 * k_idle_us() / (double)(now - last_t), (double)(ge_ndraws() - last_draw) / frames);
            { extern double t_list, t_pres, t_sync, t_fence; double f = frames ? frames : 1; LOG("times per present ms: list %.1f present %.1f fence %.1f gamewait %.1f", t_list / f, t_pres / f, t_fence / f, t_sync / f); t_list = t_pres = t_sync = t_fence = 0; }
            last_t = now; frames = 0; last_draw = ge_ndraws(); last_v = g_vblanks; last_m = ge_nmerged();
        }
    }
}
void hle_sceDisplaySetMode(CPU *c) { V0 = 0; }
void hle_sceDisplaySetFrameBuf(CPU *c) { TRACE("SetFrameBuf %#x %d %d %d ra=%#x", A0, A1, A2, A3, c->r[31]); fb_addr = A0; fb_stride = A1; fb_fmt = A2; fb_pending = 1; flips++; V0 = 0; }
void hle_sceDisplayGetFrameBuf(CPU *c) { if (A0) WR32(A0, fb_addr); if (A1) WR32(A1, fb_stride); if (A2) WR32(A2, fb_fmt); V0 = 0; }
void hle_sceDisplayWaitVblank(CPU *c) { k_vblank_wait(c, 0, 0); }
void hle_sceDisplayWaitVblankStart(CPU *c) { k_vblank_wait(c, 0, 1); }
void hle_sceDisplayIsVblank(CPU *c) { V0 = 0; }
void hle_sceDisplayGetCurrentHcount(CPU *c) { V0 = (u32)(k_now() * 286 / 16683 % 286); }
void hle_sceCtrlSetSamplingMode(CPU *c) { V0 = 0; }
void hle_sceCtrlSetSamplingCycle(CPU *c) { V0 = 0; }
/* scripted input for tests: env <prefix>KEYS="frame:buttonshex,frame:buttonshex" presses until the next */
static u32 test_buttons(void) {
    static const char *s; static int init; static u64 next_f; static u32 cur, next_b;
    if (!init) { s = genv("KEYS"); init = 1; next_f = ~0ull; if (s) { unsigned long long f; unsigned b; int n; if (sscanf(s, "%llu:%x%n", &f, &b, &n) == 2) { next_f = f; next_b = b; s += n; } } }
    while (g_vblanks >= next_f) {
        cur = next_b; next_f = ~0ull;
        if (s && *s == ',') { s++; unsigned long long f; unsigned b; int n; if (sscanf(s, "%llu:%x%n", &f, &b, &n) == 2) { next_f = f; next_b = b; s += n; } }
    }
    return cur;
}
/* <prefix>MONKEY=seed: random play for soak tests. Random presses. */
static u32 monkey(u8 *mx, u8 *my) {
    static int on = -1; static u64 rng, next; static u32 b; static u8 ax = 128, ay = 128;
    if (on < 0) { const char *e = genv("MONKEY"); on = e != NULL; rng = e ? (u64)atoll(e) * 2654435761u + 1 : 1; }
    if (!on) return 0;
    if (g_vblanks >= next) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        u32 r = (u32)(rng >> 16), k = r % 100;
        next = g_vblanks + 5 + (r >> 8) % 90;
        b = 0;
        if (k < 45) b = B_CRO;
        else if (k < 55) b = B_DOWN;
        else if (k < 62) b = B_UP;
        else if (k < 68) b = B_LEFT;
        else if (k < 74) b = B_RIGHT;
        else if (k < 80) b = B_CIR;
        else if (k < 85) b = B_START;
        else if (k < 90) b = B_SQU;
        else if (k < 93) b = B_TRI;
        else if (k < 96) b = B_L;
        else b = B_R | B_CRO;
        ax = (u8)(rng >> 40); ay = 128;
        if ((r >> 20) % 3 == 0) ax = 128;
    }
    *mx = ax; *my = ay;
    return b;
}
static u32 ctrl_buttons(u8 *mx, u8 *my) {
    *mx = lx; *my = ly;
    u32 b = buttons | test_buttons() | monkey(mx, my);
    b |= game_test_input(mx, my);           /* MCLR: scripted driving */
    if (ui_active()) { swallow = 0xffffffffu; b = 0; }
    else { swallow &= b; b &= ~swallow; b = game_buttons(b); }
    return b;
}
static void ctrl_fill(u32 out, int n) {
    u8 mx, my;
    u32 b = ctrl_buttons(&mx, &my);
    for (int i = 0; i < n; i++) { WR32(out + i * 16, (u32)k_now()); WR32(out + i * 16 + 4, b); WR8(out + i * 16 + 8, mx); WR8(out + i * 16 + 9, my); }
}
void hle_sceCtrlPeekBufferPositive(CPU *c) { ctrl_fill(A0, A1); V0 = A1; }
/* Reading the pad blocks until the vblank sample. A PSP then spends milliseconds building its frame;
   this port takes microseconds. Midnight Club L.A. Remix (the port this runtime comes from) never finished
   loading without the delay: its loader polled a flip flag between frames.
   So the reader wakes a little after the vblank: game_pad_read_delay_us(), 2 ms unless the game says (MCLR: 100 us in fast races). */
void hle_sceCtrlReadBufferPositive(CPU *c) { u32 a = A0, n = A1; k_vblank_wait(c, 0, 1); k_delay_cur(game_pad_read_delay_us(), 0); ctrl_fill(a, n); c->r[2] = n; }
/* SceCtrlLatch {make, break, press, release} since the last latch read; waits for the vblank as the buffer read does */
static u32 latch_last;
static void latch_fill(u32 a, u32 b) { WR32(a, b & ~latch_last); WR32(a + 4, latch_last & ~b); WR32(a + 8, b); WR32(a + 12, ~b); }
void hle_sceCtrlReadLatch(CPU *c) {
    u32 a = A0; k_vblank_wait(c, 0, 1);
    u8 mx, my; u32 b = ctrl_buttons(&mx, &my);
    latch_fill(a, b);
    latch_last = b; c->r[2] = 1;
}
/* The same latch without taking it: no wait, and the next read still reports changes since the last read
   (psprecomp 1592d1c has it; our own code) */
void hle_sceCtrlPeekLatch(CPU *c) {
    u8 mx, my; u32 b = ctrl_buttons(&mx, &my);
    latch_fill(A0, b); c->r[2] = 1;
}
void hle_sceDisplayWaitVblankStartCB(CPU *c) { k_vblank_wait(c, 1, 1); }
void hle_sceDisplayWaitVblankCB(CPU *c) { k_vblank_wait(c, 1, 0); }
