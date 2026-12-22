/* The hang watch: says so on stderr when the game draws nothing new for a while, whether its VBLANKs go on (a frozen
   picture) or not (a stuck game). It only reports. The lines are AntBox's, so Games/tools/run-check knows them:
     [HANG] no flip for N s (flips so far: M)      then "still no flip after" every N s
     [HANG] flips resumed after N s                a long load, say
   A "flip" here is a VBLANK in which something was drawn or shown. Before the first one the limit is 60 s.
   ANTSTATION_HANG=N: the limit in seconds of real time (20; 0 turns it off).
   ANTSTATION_HANG_TEST=N: the game's thread really stops N seconds in, to prove a smoke test fails on a hang. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "hang.h"

static uint64_t flips, last_flip_ms, t0_ms;      /* flips and last_flip_ms: the game's thread writes, the watch reads */
static unsigned limit_s = 20, stop_s;
static int started;

static uint64_t now_ms(void) {                   /* (stands still while the PC sleeps) */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static void nap(unsigned ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&ts, NULL); }

static void *watch(void *arg) {
    (void)arg;
    uint64_t hung_since = 0, next = 0;
    for (;;) {
        nap(200);
        const uint64_t last = __atomic_load_n(&last_flip_ms, __ATOMIC_ACQUIRE), n = __atomic_load_n(&flips, __ATOMIC_RELAXED);
        const uint64_t now = now_ms();
        if (hung_since && last != hung_since) {
            fprintf(stderr, "[HANG] flips resumed after %llu s\n", (unsigned long long)((last - hung_since) / 1000));
            hung_since = 0;
        }
        const uint64_t limit = (n || limit_s > 60 ? limit_s : 60) * 1000ull;
        if (now < last + limit) continue;
        if (!hung_since) {
            fprintf(stderr, "[HANG] no flip for %llu s (flips so far: %llu)\n", (unsigned long long)((now - last) / 1000), (unsigned long long)n);
            hung_since = last; next = now + limit;
        } else if (now >= next) {
            fprintf(stderr, "[HANG] still no flip after %llu s\n", (unsigned long long)((now - last) / 1000));
            next = now + limit;
        }
    }
    return NULL;
}

void hang_start(void) {
    if (started) return;
    started = 1;
    const char *e = getenv("ANTSTATION_HANG"), *t = getenv("ANTSTATION_HANG_TEST");
    if (e && *e) limit_s = (unsigned)strtoul(e, NULL, 10);
    if (t && *t) stop_s = (unsigned)strtoul(t, NULL, 10);
    t0_ms = last_flip_ms = now_ms();
    pthread_t th;
    if (limit_s && !pthread_create(&th, NULL, watch, NULL)) pthread_detach(th);
}

void hang_progress(uint64_t drawn) {
    static uint64_t was;
    if (stop_s && now_ms() - t0_ms >= stop_s * 1000ull) {
        fprintf(stderr, "hang test: the game's thread stops here\n");
        for (;;) nap(1000);
    }
    if (drawn == was) return;
    was = drawn;
    __atomic_store_n(&flips, flips + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&last_flip_ms, now_ms(), __ATOMIC_RELEASE);
}
