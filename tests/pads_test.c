/* Checks for runtime/pads.c with SDL virtual gamepads (no window, no real pads):
   GAME-GOALS.md's every-controller cases. Build: make -f tests/pads.mk check */
#include "../runtime/pads.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t vb;
static void step(void) { pads_tick(vb++); }
static uint16_t rd(int port, uint8_t st[4], uint8_t pr[12], int *conn) { uint16_t b; *conn = pads_read(port, &b, st, pr); return b; }

/* round gate to square: {x, y} -> {x, y}, worked out by hand (the longer axis takes the push's length) */
static void square_checks(void) {
    static const int c[][4] = {
        { 32767, 0, 32767, 0 }, { 0, -32768, 0, -32768 }, { 12000, 0, 12000, 0 },          /* one axis: unchanged */
        { 23170, 23170, 32767, 32767 }, { -23170, 23170, -32767, 32767 },                  /* a full diagonal: the corner */
        { 32767, 32767, 32767, 32767 }, { -32768, -32768, -32768, -32768 },                /* already there: stays */
        { 12000, 16000, 15000, 20000 }, { 0, 0, 0, 0 },                                    /* 3:4:5, half a push */
    };
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        int x = c[i][0], y = c[i][1];
        pads_square(&x, &y);
        CHECK(abs(x - c[i][2]) <= 1 && abs(y - c[i][3]) <= 1, "square gate %d,%d: %d,%d, want %d,%d", c[i][0], c[i][1], x, y, c[i][2], c[i][3]);
    }
}

/* PADS_PEDALS=1: triggers as Square / Cross pressure, L2 / R2 on Back + bumper, Back alone still Select */
static int pedal_checks(void) {
    setenv("PADS_PEDALS", "1", 1);
    setenv("PS2_VPADS",
           "0:0:+,2:0:r16384,4:0:4000,4:0:r16384,6:0:0,6:0:r16384,"      /* half throttle; Cross as well; Cross let go */
           "8:0:801,8:0:r16384,10:0:800,10:0:r16384,12:0:0,"             /* Back + RB; Back up first; all up */
           "14:0:1,16:0:0,30:0:1,54:0:0,"                                /* a tap on Back; a long hold */
           "56:0:l32767,58:0:l0,60:0:800,62:0:0", 1);                    /* full brake; RB alone */
    pads_init(1);
    static uint16_t b[70]; static uint8_t p[70][12];
    for (int i = 0; i < 70; i++) { uint8_t st[4]; int c; step(); b[i] = rd(0, st, p[i], &c); }
    CHECK(b[3] == 1 << 14 && abs(p[3][6] - 128) <= 2, "half right trigger: Cross at half pressure (%#x, %d)", b[3], p[3][6]);
    CHECK(b[5] == 1 << 14 && p[5][6] == 255, "Cross pressed as a button wins over a half trigger (%#x, %d)", b[5], p[5][6]);
    CHECK(b[7] == 1 << 14 && abs(p[7][6] - 128) <= 2, "the button let go: back to the trigger (%#x, %d)", b[7], p[7][6]);
    CHECK(b[9] == (1 << 14 | 1 << 9) && p[9][11] == 255 && abs(p[9][6] - 128) <= 2, "Back + RB is R2 while driving (%#x, %d, %d)", b[9], p[9][11], p[9][6]);
    CHECK(b[11] == (1 << 14 | 1 << 9), "Back let go first: RB stays R2 (%#x)", b[11]);
    CHECK(b[13] == 0, "all let go: no late Select (%#x)", b[13]);
    CHECK(b[15] == 0 && b[17] == 1, "a tap on Back is Select once it is let go (%#x, %#x)", b[15], b[17]);
    CHECK(b[26] == 0, "the tap ends (%#x)", b[26]);
    CHECK(b[40] == 0 && b[52] == 1 && b[55] == 0, "Back held past the chord window is Select until let go (%#x, %#x, %#x)", b[40], b[52], b[55]);
    CHECK(b[57] == 1 << 15 && p[57][7] == 255, "left trigger: Square, full pressure (%#x, %d)", b[57], p[57][7]);
    CHECK(b[61] == 1 << 11, "RB alone is R1 (%#x)", b[61]);
    printf("pads test (pedals): %d checks, %d failed\n", checks, fails);
    SDL_Quit();
    return fails != 0;
}

int main(int argc, char **argv) {
    (void)argv;
    if (argc > 1) return pedal_checks();
    square_checks();
    /* the script: silent pad 2 and a resting-stick pad 3 from the start; pad 0 presses cross; pad 1 plugged in
       late presses start; pad 0 unplugged then back; triggers; split screen with slots by identity */
    setenv("PS2_VPADS",
           "0:2:+,0:3:+,1:3:x3000,0:0:+,2:0:4000,"     /* vblank 2: pad 0 holds cross (bit 14) */
           "5:0:0,6:1:+,7:1:8,"                         /* vblank 6: pad 1 plugged in late, 7: start (bit 3) */
           "9:0:-,10:1:10,12:0:+,13:0:80,"             /* 9: pad 0 unplugged; 10: pad 1 up; 12-13: pad 0 back, left */
           "15:0:0,15:1:0,16:0:x-32768,17:1:r32767,"    /* 16: pad 0 stick full left; 17: pad 1 right trigger */
           "18:0:x0,18:1:r0,"
           "20:1:-,22:1:+,23:1:4000,25:1:0", 1);           /* split: 20 pad 1 unplugged, 22 back, 23 presses cross */
    pads_init(1);
    uint8_t st[4], pr[12]; int c; uint16_t b;

    for (int i = 0; i < 3; i++) step();                 /* through vblank 2 */
    b = rd(0, st, pr, &c);
    CHECK(c, "port 0 has controllers");
    CHECK(b == (1 << 14), "cross on pad 0 reaches port 0: %#x", b);
    CHECK(st[0] == 128 && st[1] == 128 && st[2] == 128 && st[3] == 128, "resting stick (3000) reads centre: %d %d %d %d", st[0], st[1], st[2], st[3]);
    CHECK(pr[6] == 255 && pr[0] == 0, "cross pressure full, right none: %d %d", pr[6], pr[0]);
    rd(1, st, pr, &c);
    CHECK(!c, "one player: port 1 reads unplugged");

    while (vb <= 7) step();
    b = rd(0, st, pr, &c);
    CHECK(b == (1 << 3), "late pad 1's start reaches port 0: %#x", b);

    while (vb <= 10) step();
    b = rd(0, st, pr, &c);
    CHECK(b == (1 << 4), "with pad 0 unplugged, pad 1's up still works: %#x", b);

    while (vb <= 13) step();
    b = rd(0, st, pr, &c);
    CHECK(b == ((1 << 4) | (1 << 7)), "pad 0 back: buttons on both merge: %#x", b);

    while (vb <= 17) step();
    b = rd(0, st, pr, &c);
    CHECK(st[2] == 0, "furthest stick wins (pad 0 full left over a resting pad): lx %d", st[2]);
    CHECK(b & (1 << 9), "right trigger is R2: %#x", b);
    CHECK(pr[11] >= 250, "R2 pressure follows the trigger: %d", pr[11]);

    while (vb <= 18) step();
    /* split screen: slots in listing order, by identity */
    pads_set_players(2);
    int n0 = 0, n1 = 0;
    rd(0, st, pr, &n0); rd(1, st, pr, &n1);
    CHECK(n0 && n1, "two players: both ports have a controller (%d %d)", n0, n1);
    /* used pads in listing order: pad 1 (plugged at 6) then pad 0 (back at 12); silent pads 2 and 3 get none */
    while (vb <= 20) step();
    rd(0, st, pr, &n0); rd(1, st, pr, &n1);
    CHECK(!n0 && n1, "pad 1 unplugged: its slot (player 1) waits, pad 0 keeps player 2 (%d %d)", n0, n1);
    while (vb <= 23) step();
    b = rd(0, st, pr, &n0); uint16_t b1 = rd(1, st, pr, &n1);
    CHECK(n0 && b == (1 << 14) && b1 == 0, "pad 1 back on player 1, its cross only there (%#x %#x)", b, b1);

    pads_set_players(1);
    rd(1, st, pr, &c);
    CHECK(!c, "back to one player: port 1 unplugged again");

    printf("pads test: %d checks, %d failed\n", checks, fails);
    SDL_Quit();
    return fails != 0;
}
