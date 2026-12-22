#define _GNU_SOURCE
/* Test aid: a guest write watch. Written in the RBU port (game/rbu.c, 2026-11-18) and moved here unchanged
   apart from its name and prefix, so any PSP game has it. Costs one test per vblank when unset. */
#include "kernel.h"
#include "game.h"
#include <stdlib.h>
/* <PREFIX>_WATCHW=addr,vblank (e.g. RBU_WATCHW): a write watch for finding the code behind a value (test aid). From that vblank the guest page
   holding addr is read-only; each write to addr logs the writing host code (addr2line turns it into the translated guest
   function and its guest-address comment line), and every write to the page goes through by stepping one instruction. */
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
static u32 ww_addr; static u64 ww_from; static int ww_on, ww_hits;
static struct sigaction ww_prev_segv;
static void ww_segv(int sig, siginfo_t *si, void *ucv) {
    u8 *a = si->si_addr, *page = (u8 *)HP(ww_addr & ~0xfffu), *mpage = (u8 *)HP((ww_addr & ~0xfffu) | 0x40000000u);
    if (ww_on && ((a >= page && a < page + 4096) || (a >= mpage && a < mpage + 4096))) {
        ucontext_t *uc = ucv;
        mprotect(page, 4096, PROT_READ | PROT_WRITE); mprotect(mpage, 4096, PROT_READ | PROT_WRITE);
        u32 g = (u32)(a - M) & ~0x40000000u;
        if (g <= ww_addr && g + 16 > ww_addr && ww_hits < 40) {   /* stores up to 16 bytes wide that cover addr */
            extern char __executable_start;
            ww_hits++;
            LOG("write watch: %#x written at vblank %llu by host +%#lx", g, (unsigned long long)g_vblanks, (long)((char *)uc->uc_mcontext.gregs[REG_RIP] - &__executable_start));
        }
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;          /* trap after this one instruction, then protect again */
        return;
    }
    if (ww_prev_segv.sa_flags & SA_SIGINFO) ww_prev_segv.sa_sigaction(sig, si, ucv);
    else { signal(sig, SIG_DFL); raise(sig); }
}
static void ww_trap(int sig, siginfo_t *si, void *ucv) {
    (void)sig; (void)si; ucontext_t *uc = ucv;
    uc->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (ww_on) { mprotect(HP(ww_addr & ~0xfffu), 4096, PROT_READ); mprotect(HP((ww_addr & ~0xfffu) | 0x40000000u), 4096, PROT_READ); }
}
void watch_tick(void) {
    static int init;
    if (!init) {
        init = 1; const char *e = genv("WATCHW");
        if (e) { char *n; ww_addr = (u32)strtoul(e, &n, 0); ww_from = *n == ',' ? strtoull(n + 1, NULL, 10) : 0; }
    }
    if (!ww_addr || ww_on || g_vblanks < ww_from) return;
    struct sigaction sa = {0}; sa.sa_sigaction = ww_segv; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &ww_prev_segv);
    struct sigaction st = {0}; st.sa_sigaction = ww_trap; st.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&st.sa_mask);
    sigaction(SIGTRAP, &st, NULL);
    ww_on = 1; mprotect(HP(ww_addr & ~0xfffu), 4096, PROT_READ); mprotect(HP((ww_addr & ~0xfffu) | 0x40000000u), 4096, PROT_READ);   /* and its uncached mirror */
    LOG("write watch on %#x from vblank %llu", ww_addr, (unsigned long long)g_vblanks);
}
