/* runtime/hang.c: `make -f tests/hang.mk check` runs each case beside the others and reads its lines.
   hang_test play|frozen|resume|stop : VBLANKs at 60 Hz with new drawing, none after 1 s, a 2 s gap, or ANTSTATION_HANG_TEST */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../runtime/hang.h"
int main(int argc, char **argv) {
    const char *m = argc > 1 ? argv[1] : "play";
    uint64_t drawn = 0;
    hang_start();
    for (int i = 0; i < 60 * 5; i++) {
        const int draws = !strcmp(m, "frozen") ? i < 60 : !strcmp(m, "resume") ? i < 60 || i > 180 : 1;
        if (draws) drawn += 7;
        hang_progress(drawn);
        struct timespec ts = { 0, 16666667 };
        nanosleep(&ts, NULL);
    }
    return 0;
}
