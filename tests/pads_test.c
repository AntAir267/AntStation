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

int main(void) {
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
