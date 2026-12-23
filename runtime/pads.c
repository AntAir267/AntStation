/* PS2 controllers: every connected controller, merged or one per player (pads.h). Follows the PSP
   layer's input (psp/runtime/disp.c) and GAME-GOALS.md; our own code. 2026-11-18.

   Devices are found by listing SDL's gamepads each VBLANK, so a pad plugged in before or after start,
   or swapped, is picked up without depending on whose event loop sees SDL's added/removed events.
   A handheld lists several devices for one controller, some silent: merging means a silent one
   costs nothing, and a resting stick under the dead zone reads as centre.

   PS2_VPADS="vblank:pad:op,..." scripts SDL virtual gamepads for tests: pad 0-3, op "+" plug in,
   "-" unplug, a hex value holds those PS2 buttons (pads.h bits), "x<n>"/"y<n>" the left stick
   (-32768..32767), "l<n>"/"r<n>" the triggers (0..32767). Headless runs with it take only these. */
#include "pads.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXDEV 16
typedef struct Dev {
    SDL_Gamepad *g; SDL_JoystickID id;
    char ident[160];          /* survives unplugging: GUID + serial (or path) */
    int slot;                 /* player slot when split, -1 = none yet */
    int used;                 /* has pressed a button or pushed a stick: a handheld's silent extra devices never take a slot */
} Dev;
static Dev devs[MAXDEV];
static int ndev, inited, headless_mode, vpads_on;
static int players = 1;
static char slot_ident[2][160];   /* split screen: which controller holds each slot */

static void ident_of(SDL_JoystickID id, char *out, size_t n) {
    char g[64]; SDL_GUIDToString(SDL_GetGamepadGUIDForID(id), g, sizeof g);
    SDL_Gamepad *gp = SDL_GetGamepadFromID(id);
    const char *ser = gp ? SDL_GetGamepadSerial(gp) : NULL;
    const char *path = SDL_GetGamepadPathForID(id);
    snprintf(out, n, "%s/%s/%s", g, ser ? ser : "", path ? path : "");
    if (SDL_IsJoystickVirtual(id)) snprintf(out, n, "virtual/%s", g);    /* the GUID carries the test pad's own product id */
}

static void assign_slot(Dev *d) {
    d->slot = -1;
    if (players < 2 || !d->used) return;
    for (int s = 0; s < 2; s++) if (slot_ident[s][0] && !strcmp(slot_ident[s], d->ident)) { d->slot = s; return; }
    for (int s = 0; s < 2; s++) if (!slot_ident[s][0]) { snprintf(slot_ident[s], sizeof slot_ident[s], "%s", d->ident); d->slot = s; return; }
}

void pads_init(int headless) {
    if (inited) return;
    inited = 1; headless_mode = headless;
    vpads_on = getenv("PS2_VPADS") != NULL;
    if (headless && !vpads_on) return;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) fprintf(stderr, "pads: SDL gamepad: %s\n", SDL_GetError());
}

/* ---- PS2_VPADS */
static SDL_JoystickID vpad_id[4];
static SDL_Joystick *vpad_joy[4];
static void vpads_tick(uint64_t vb) {
    static const char *s; static int init; static uint64_t next_f = ~0ull; static int next_p; static char op[24];
    if (!init) {
        init = 1; s = getenv("PS2_VPADS");
        unsigned long long f; int p, n; if (s && sscanf(s, "%llu:%d:%23[^,]%n", &f, &p, op, &n) == 3) { next_f = f; next_p = p; s += n; }
    }
    static const int map[16] = { SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK,
        SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
        SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1, -1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_WEST };
    while (vb >= next_f) {
        int p = next_p & 3; SDL_Joystick *j = vpad_joy[p];
        if (op[0] == '+' && !vpad_id[p]) {
            static char names[4][16]; snprintf(names[p], sizeof names[p], "Test pad %d", p);
            SDL_VirtualJoystickDesc d; SDL_INIT_INTERFACE(&d);
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD; d.naxes = SDL_GAMEPAD_AXIS_COUNT; d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT; d.name = names[p];
            d.vendor_id = 0x4153; d.product_id = (Uint16)(0x100 + p);     /* a distinct device per pad, so each has its own identity */
            vpad_id[p] = SDL_AttachVirtualJoystick(&d);
            vpad_joy[p] = vpad_id[p] ? SDL_OpenJoystick(vpad_id[p]) : NULL;
            /* a virtual trigger axis rests at 0, which SDL reads as half pressed: start them released */
            if (vpad_joy[p]) { SDL_SetJoystickVirtualAxis(vpad_joy[p], SDL_GAMEPAD_AXIS_LEFT_TRIGGER, -32768); SDL_SetJoystickVirtualAxis(vpad_joy[p], SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, -32768); }
            fprintf(stderr, "pads: vpad %d plugged in at vblank %llu\n", p, (unsigned long long)vb);
        } else if (op[0] == '-' && vpad_id[p]) {
            if (j) SDL_CloseJoystick(j);
            SDL_DetachVirtualJoystick(vpad_id[p]); vpad_id[p] = 0; vpad_joy[p] = NULL;
            fprintf(stderr, "pads: vpad %d unplugged at vblank %llu\n", p, (unsigned long long)vb);
        } else if (j && (op[0] == 'x' || op[0] == 'y')) {
            SDL_SetJoystickVirtualAxis(j, op[0] == 'x' ? SDL_GAMEPAD_AXIS_LEFTX : SDL_GAMEPAD_AXIS_LEFTY, (Sint16)atoi(op + 1));
        } else if (j && (op[0] == 'l' || op[0] == 'r')) {
            SDL_SetJoystickVirtualAxis(j, op[0] == 'l' ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, (Sint16)(atoi(op + 1) * 2 - 32767));   /* 0..32767 as the gamepad reads it */
        } else if (j) {
            unsigned b = (unsigned)strtoul(op, NULL, 16);
            for (int i = 0; i < 16; i++) if (map[i] >= 0) SDL_SetJoystickVirtualButton(j, map[i], (b >> i) & 1);
            SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, (b & 0x100) ? 32767 : -32768);
            SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, (b & 0x200) ? 32767 : -32768);
        }
        next_f = ~0ull;
        if (s && *s == ',') { s++; unsigned long long f; int pp, n; if (sscanf(s, "%llu:%d:%23[^,]%n", &f, &pp, op, &n) == 3) { next_f = f; next_p = pp; s += n; } }
    }
}

void pads_tick(uint64_t vblank) {
    if (!inited || (headless_mode && !vpads_on)) return;
    if (vpads_on) vpads_tick(vblank);
    SDL_UpdateGamepads();
    int n = 0; SDL_JoystickID *ids = SDL_GetGamepads(&n);
    /* gone */
    for (int i = 0; i < ndev; i++) {
        int found = 0;
        for (int k = 0; k < n; k++) if (ids[k] == devs[i].id) found = 1;
        if (!found) {
            fprintf(stderr, "pads: controller unplugged (%s)\n", devs[i].ident);
            SDL_CloseGamepad(devs[i].g);
            devs[i] = devs[--ndev]; i--;
        }
    }
    /* new, in the order the computer lists them */
    for (int k = 0; k < n && ndev < MAXDEV; k++) {
        int have = 0;
        for (int i = 0; i < ndev; i++) if (devs[i].id == ids[k]) have = 1;
        if (have) continue;
        if (headless_mode && vpads_on && !SDL_IsJoystickVirtual(ids[k])) continue;   /* a test takes only its own pads */
        Dev *d = &devs[ndev];
        memset(d, 0, sizeof *d);
        d->g = SDL_OpenGamepad(ids[k]);
        if (!d->g) continue;
        d->id = ids[k];
        ident_of(ids[k], d->ident, sizeof d->ident);
        for (int s2 = 0; s2 < 2; s2++) if (slot_ident[s2][0] && !strcmp(slot_ident[s2], d->ident)) d->used = 1;   /* a player's own pad back */
        assign_slot(d);
        ndev++;
        fprintf(stderr, "pads: controller plugged in: %s (%s)%s\n", SDL_GetGamepadName(d->g), d->ident,
                players > 1 ? (d->slot >= 0 ? (d->slot ? " -> player 2" : " -> player 1") : " -> no free slot") : "");
    }
    SDL_free(ids);
    for (int i = 0; i < ndev; i++) {
        Dev *d = &devs[i];
        if (!d->used) {
            for (int k = 0; k < SDL_GAMEPAD_BUTTON_COUNT && !d->used; k++) if (SDL_GetGamepadButton(d->g, (SDL_GamepadButton)k)) d->used = 1;
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT && !d->used; a++) { int v = SDL_GetGamepadAxis(d->g, (SDL_GamepadAxis)a); if (v > 16000 || v < -16000) d->used = 1; }
            if (d->used && players > 1) { assign_slot(d); if (d->slot >= 0) fprintf(stderr, "pads: %s -> player %d\n", d->ident, d->slot + 1); }
        }
    }
}

void pads_set_players(int n) {
    n = n < 1 ? 1 : n > 2 ? 2 : n;
    if (n == players) return;
    players = n;
    memset(slot_ident, 0, sizeof slot_ident);
    for (int i = 0; i < ndev; i++) assign_slot(&devs[i]);
    fprintf(stderr, "pads: %d player%s\n", n, n > 1 ? "s" : "");
}

static int axis(SDL_Gamepad *g, SDL_GamepadAxis a) { return SDL_GetGamepadAxis(g, a); }
/* A pad's stick moves in a round gate: pushed fully on a diagonal it reads about 0.71 on each axis, where a console pad reads close to
   the corner. So the push is stretched from the circle to the square: the same direction, the longer axis taking the length of the
   whole push. A push along one axis is unchanged (ps2-native-recomp bd0efb5, NOTICE). PADS_ROUND=1 leaves it out. */
void pads_square(int *x, int *y) {
    const double ax = abs(*x), ay = abs(*y), m = ax > ay ? ax : ay;
    if (m == 0) return;
    double len = sqrt(ax * ax + ay * ay);
    if (len > 32768.0) len = 32768.0;
    if (len <= m) return;
    const double vx = *x * len / m, vy = *y * len / m;
    *x = vx > 32767 ? 32767 : (int)lround(vx);
    *y = vy > 32767 ? 32767 : (int)lround(vy);
}
static uint8_t to_u8(int raw, int v) {
    /* dead zone, on the stick's own reading: a resting stick must read as centre (a held one still reaches 0 and 255) */
    if (raw > -7000 && raw < 7000) return 128;
    int r = (v + 32768) >> 8;
    return (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
}

/* PADS_PEDALS=1, the racing layout: the triggers press Square (left) and Cross (right) as hard as they
   are pulled, the pressure-sensitive brake and throttle of many PS2 racers. L2 and R2 move to Back +
   LB / RB; a tap on Back alone is still Select, and so is Back held longer than the chord window.
   After PipeKnight's Tokyo Xtreme Racer Zero project, MIT (NOTICE): the layout and the chord's rules. */
uint8_t (*pads_pedal_curve)(int brake, int pull);
static uint8_t pedal(int brake, int raw) {
    int pull = raw >> 7;
    return pads_pedal_curve ? pads_pedal_curve(brake, pull) : (uint8_t)pull;
}
#define CHORD 18                        /* VBLANKs to start the chord in: 0.3 s */
static uint16_t back_chord(int port, uint16_t b) {
    static struct { int held, used, tap; uint16_t shifted; } st[2];
    const uint16_t bump = b & (1u << 10 | 1u << 11);
    int i = port ? 1 : 0, back = b & 1;
    b &= (uint16_t)~1u;
    st[i].shifted &= bump;              /* a shifted bumper stays shifted until it is let go, Back up or not */
    if (back) {
        if (st[i].held <= CHORD) st[i].held++;
        if (st[i].used || st[i].held <= CHORD) st[i].shifted |= bump;
        if (st[i].shifted) st[i].used = 1;
        if (!st[i].used && st[i].held > CHORD) b |= 1;
    } else {
        if (st[i].held && !st[i].used && st[i].held <= CHORD) st[i].tap = 6;
        st[i].held = st[i].used = 0;
    }
    if (st[i].tap) { st[i].tap--; b |= 1; }
    if (st[i].shifted & 1u << 10) b |= 1u << 8;
    if (st[i].shifted & 1u << 11) b |= 1u << 9;
    return b & (uint16_t)~st[i].shifted;
}

int pads_read(int port, uint16_t *buttons, uint8_t sticks[4], uint8_t pressure[12]) {
    static const struct { int sdl; int bit; } map[] = {
        {SDL_GAMEPAD_BUTTON_BACK, 0}, {SDL_GAMEPAD_BUTTON_LEFT_STICK, 1}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, 2},
        {SDL_GAMEPAD_BUTTON_START, 3}, {SDL_GAMEPAD_BUTTON_DPAD_UP, 4}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 5},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 6}, {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 7}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 10},
        {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 11}, {SDL_GAMEPAD_BUTTON_NORTH, 12}, {SDL_GAMEPAD_BUTTON_EAST, 13},
        {SDL_GAMEPAD_BUTTON_SOUTH, 14}, {SDL_GAMEPAD_BUTTON_WEST, 15} };
    uint16_t b = 0; int st[4] = {0, 0, 0, 0}, lt = 0, rt = 0, any = 0;
    for (int i = 0; i < ndev; i++) {
        Dev *d = &devs[i];
        if (players > 1 ? d->slot != port : port != 0) continue;
        any = 1;
        for (unsigned k = 0; k < sizeof map / sizeof *map; k++) if (SDL_GetGamepadButton(d->g, map[k].sdl)) b |= (uint16_t)(1u << map[k].bit);
        static const SDL_GamepadAxis ax[4] = { SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY };
        for (int k = 0; k < 4; k++) { int v = axis(d->g, ax[k]); if (abs(v) > abs(st[k])) st[k] = v; }
        int l = axis(d->g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER), r = axis(d->g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        if (l > lt) lt = l;
        if (r > rt) rt = r;
    }
    static int pedals = -1;
    if (pedals < 0) { const char *e = getenv("PADS_PEDALS"); pedals = e && e[0] == '1'; }
    const uint16_t face = b;           /* Cross and Square pressed as buttons: full pressure */
    if (pedals) {
        b = back_chord(port, b);
        if (lt > 1000) b |= 1u << 15;
        if (rt > 1000) b |= 1u << 14;
    } else {
        if (lt > 8000) b |= 1u << 8;      /* triggers are L2 / R2 */
        if (rt > 8000) b |= 1u << 9;
    }
    *buttons = b;
    static int round_gate = -1;
    if (round_gate < 0) round_gate = getenv("PADS_ROUND") != NULL;
    int sq[4] = { st[0], st[1], st[2], st[3] };
    if (!round_gate) { pads_square(&sq[0], &sq[1]); pads_square(&sq[2], &sq[3]); }
    for (int k = 0; k < 4; k++) sticks[k] = to_u8(st[k], sq[k]);
    /* pressure: the DualShock 2 reads how hard each button is pressed; a pad here has none but the
       triggers, so a pressed button reads full and L2/R2 follow the trigger */
    static const int pbit[12] = { 5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9 };
    for (int k = 0; k < 12; k++) pressure[k] = (b >> pbit[k]) & 1 ? 255 : 0;
    if (pedals) {
        if (lt > 1000 && !(face >> 15 & 1)) pressure[7] = pedal(1, lt);
        if (rt > 1000 && !(face >> 14 & 1)) pressure[6] = pedal(0, rt);
    } else {
        if (lt > 8000) pressure[10] = (uint8_t)(lt >> 7);
        if (rt > 8000) pressure[11] = (uint8_t)(rt >> 7);
    }
    return any;
}

void pads_rumble(int port, uint16_t small, uint16_t large, uint32_t duration_ms) {
    for (int i = 0; i < ndev; i++) {
        Dev *d = &devs[i];
        if (players > 1 ? d->slot != port : port != 0) continue;
        SDL_RumbleGamepad(d->g, small, large, duration_ms);   /* SDL: low frequency = large motor */
    }
}
