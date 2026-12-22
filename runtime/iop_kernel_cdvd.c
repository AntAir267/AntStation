/* cdvdman, the IOP's disc drive library, for a game's own IOP modules: sector reads from the disc image
   (cd.c's cd_read / cd_find) into IOP memory, asynchronous on the IOP clock, with sceCdSync, sceCdGetError and
   the completion callback (sceCdCallback). Export numbers follow ps2sdk's cdvdman export table.

   Ported to C from ps2-native-recomp (runtime/src/iop/cdvd.cpp: CdState, finish_read, read_cycles, start_read,
   the read job and exports 4-8, 10-15, 28, 37, 75), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; the read copies straight into g_iop_ram (wrapping at 2 MB as the memory
   mirrors) instead of byte by byte; a read the image can't give sets an error; sceCdGetDiskType answers from
   the image's size (DVD above a CD's 360,000 sectors) instead of always DVD; sceCdMmode keeps its mode. Ours:
   #9 sceCdGetToc (the original has none). Not ported yet: the streaming functions (sceCdSt*, 56-61), sceCdSC,
   sceCdRC, sceCdReadClock, sceCdRI, sceCdRM, sceCdGetReadPos, sceCdLayerSearchFile and the dual-layer info.

   Names and how The Fast and the Furious's IOPMAIN.IRX uses them (the F&F port's work/iopmain/irx.asm,
   module-relative addresses) [verified: disassembly, F&F side 2026-11-18]:
     #4  sceCdInit(mode)        0xda18, once, result unused
     #5  sceCdStandby()         0x2690, then sceCdSync(0) three times
     #6  sceCdRead(lsn, sectors, buf, mode) 0x2884; 0 = not started (then sceCdStatus is checked)
     #7  sceCdSeek(lsn)         0x4e70; 0 prints "cd seeking..error?"
     #8  sceCdGetError()        0x2890 / 0x29e0; IOPMAIN's error switch has cases 0..0x32 (0 = fine)
     #9  sceCdGetToc(buf)       0x25d8, after sceCdDiskReady(1) == 2; 0 = retry (up to 5 times). The buffer is
                                not read anywhere else in IOPMAIN, so its contents are a [guess] (zeros)
     #10 sceCdSearchFile(file, name) 0x1844
     #11 sceCdSync(mode)        always mode 0 (wait) in IOPMAIN
     #12 sceCdGetDiskType()     0x23e8 / 0x265c: 0 no disc, 0xff (illegal) and the type the EE expects
     #13 sceCdDiskReady(mode)   (1) must be 2 (complete); (0) == 6 (not ready) waits and retries
     #14 sceCdTrayReq(mode, *count) (2 = check, &count): result & count != 0 = the tray was opened
     #28 sceCdStatus()          0x23dc / 0x2754, before sceCdGetDiskType; 1 (tray open) is a failure
     #37 sceCdCallback(fn)      0xda40 registers IOPMAIN's read-done routine 0x4ee4; 0xda5c passes 0 to clear it
     #75 sceCdMmode(type)       0xda24, with the disc type the EE passes in IOPMAIN command 0
   #15 sceCdStop is not imported by IOPMAIN; ported for other modules.

   Timing: a read is done 400 us + 250 us per sector of IOP time after it starts (the original's figure, about
   8 MB/s, a [guess] near a 4x DVD), as a job on the IOP event queue: no host time, so --test runs repeat
   exactly. When it is due the sectors land in IOP memory at once, sceCdSync(0) waiters wake, and the callback
   runs as from the CDVD interrupt (iop_call_guest from the job, deferred while the IOP is inside
   CpuSuspendIntr like every software event) with a0 = 1 (SCECdFuncRead). */
#include <sys/stat.h>
#include "iopcore.h"

#define A(i) iop_arg(c, i)
#define DEF(idx, fn) iop_register_hle("cdvdman", idx, #fn, fn)

#define SECTOR 2048u
#define CD_MAX_SECTORS 360000u            /* about 737 MB: a bigger image is a DVD [guess: no CD is larger] */
#define ERR_READ 0x30u                    /* SCECdErREAD (ps2sdk libcdvd-common.h) */
#define ERR_EOM 0x32u                     /* SCECdErEOM: past the end of the disc */
#define STAT_PAUSE 0x0Au                  /* SCECdStatPause */
#define STAT_READ 0x06u                   /* SCECdStatRead */
#define STAT_SEEK 0x12u                   /* SCECdStatSeek */
#define DISK_NOT_READY 6u                 /* SCECdNotReady */
#define FUNC_SEEK 4u                      /* SCECdFuncSeek, the callback's argument */
#define SEEK_US 20000u                    /* [guess: a console's seek depends on the distance] */
#define DISK_COMPLETE 2u                  /* SCECdComplete (sceCdDiskReady) */
#define TYPE_PS2CD 0x12u
#define TYPE_PS2DVD 0x14u
#define FUNC_READ 1u                      /* SCECdFuncRead, the callback's argument */

typedef struct CdState {
    int busy;
    u32 callback, error, mmode;
    int waiters[64], n_waiters;
    u32 answer[64];                       /* what each waiter's call answers */
    int seeking;
    u64 read_start;
    u32 read_sectors;
    u32 reads, sectors_read;              /* for the log and tests */
} CdState;
static CdState cd;

static u64 read_cycles(u32 sectors) { return iop_usec_to_cycles(400) + (u64)sectors * iop_usec_to_cycles(250); }

static u32 image_sectors(void) {
    struct stat st;
    const char *p = cd_image_path();
    if (!p || !*p || stat(p, &st) != 0) return 0;
    return (u32)((u64)st.st_size / SECTOR);
}

static void finish(u32 func) {
    cd.busy = cd.seeking = 0;
    cd.read_sectors = 0;
    for (int i = 0; i < cd.n_waiters; i++) {
        IopThread *t = iop_thread(cd.waiters[i]);
        if (t && t->wait == W_HLE) iop_wake(t, cd.answer[i]);
    }
    if (cd.n_waiters) iop_reschedule();
    cd.n_waiters = 0;
    if (cd.callback) iop_call_guest(cd.callback, func, 0, 0, 0);
}
static void seek_job(const IopJob *j) { (void)j; finish(FUNC_SEEK); }
/* the calling thread sleeps until the running command ends, then its call answers `answer` */
static void wait_done(IopCpu *c, u32 answer) {
    c->r[2] = answer;
    if (!cd.busy || !iop_current() || iop_in_interrupt()) return;
    if (cd.n_waiters >= 64) return;                      /* no place to be woken from: answer at once */
    cd.answer[cd.n_waiters] = answer; cd.waiters[cd.n_waiters++] = iop_current()->id;
    iop_block(c, W_HLE, 0);
}

/* the read is due: the sectors into IOP memory, then the waiters and the callback */
static void read_job(const IopJob *j) {
    const u32 lsn = j->a, sectors = j->b, dst = iop_phys(j->c) & (IOP_RAM_SIZE - 1);
    const u32 total = image_sectors();
    static u8 buf[IOP_RAM_SIZE];
    if (total && (u64)lsn + sectors > total) cd.error = ERR_EOM;
    else if (cd_read(lsn, sectors, buf) != 0) cd.error = ERR_READ;
    if (!cd.error) {
        const u32 n = sectors * SECTOR, first = n < IOP_RAM_SIZE - dst ? n : IOP_RAM_SIZE - dst;
        memcpy(g_iop_ram + dst, buf, first);
        if (n > first) memcpy(g_iop_ram, buf + first, n - first);
        cd.sectors_read += sectors;
    } else LOG("[iop] cdvd read lsn %u, %u sectors: error %#x", lsn, sectors, cd.error);
    finish(FUNC_READ);
}

static int start_read(u32 lsn, u32 sectors, u32 buffer) {
    if (cd.busy) return 0;
    if (sectors > IOP_RAM_SIZE / SECTOR) { LOG("[iop] sceCdRead of %u sectors cut to 2 MB", sectors); sectors = IOP_RAM_SIZE / SECTOR; }
    cd.busy = 1;
    cd.error = 0;
    cd.read_start = iop_now();
    cd.read_sectors = sectors;
    cd.reads++;
    iop_schedule(iop_now() + read_cycles(sectors), (IopJob){ IOP_JOB_CD_READ, lsn, sectors, buffer, 0 });
    return 1;
}

/* ------------------------------------------------------------------------------- exports */
static void ret1(IopCpu *c) { c->r[2] = 1; }
static void sceCdRead(IopCpu *c) {
    /* (lsn, sectors, IOP buffer, sceCdRMode *): the mode's data pattern 0 (2048-byte sectors) is all the image
       has; IOPMAIN's mode block at 0x14c74 starts 12 00 00 [verified: irx.bin], pattern 0 */
    if (g_iop_trace) LOG("[iop] cdvd read lsn %u count %u to %08x", A(0), A(1), A(2));
    if (A(3) && iop_read8(A(3) + 2) != 0) LOG("[iop] sceCdRead data pattern %u: read as 2048-byte sectors", iop_read8(A(3) + 2));
    c->r[2] = (u32)start_read(A(0), A(1), A(2));
}
static void sceCdGetError(IopCpu *c) { c->r[2] = cd.error; }
/* #9 (toc buffer): ours. A CD's TOC is 1024 bytes, a DVD's 2064 [guess: ps2sdk's sceCdGetToc comment]; written
   as zeros, which IOPMAIN never reads (see the header). 1 = read. */
static void sceCdGetToc(IopCpu *c) {
    const u32 n = image_sectors() > CD_MAX_SECTORS ? 2064u : 1024u;
    if (A(0)) for (u32 i = 0; i < n; i++) iop_write8(A(0) + i, 0);
    c->r[2] = 1;
}
/* (sceCdlFILE *, name): {u32 lsn, u32 size, char name[16], u8 date[8]}; 1 = found */
static void sceCdSearchFile(IopCpu *c) {
    char name[256];
    iop_ram_string(A(1), name, sizeof name);
    u32 lsn, size;
    if (cd_find(name, &lsn, &size) != 0) { if (g_iop_trace) LOG("[iop] sceCdSearchFile %s: not found", name); c->r[2] = 0; return; }
    const u32 p = A(0);
    iop_write32(p, lsn);
    iop_write32(p + 4, size);
    const char *base = name;
    for (const char *s = name; *s; s++) if (*s == '\\' || *s == '/') base = s + 1;
    for (u32 i = 0, end = 0; i < 16; i++) { if (!base[i]) end = 1; iop_write8(p + 8 + i, end ? 0 : (u8)base[i]); }
    if (g_iop_trace) LOG("[iop] sceCdSearchFile %s -> lsn %u, %u bytes", name, lsn, size);
    c->r[2] = 1;
}
/* (mode): 1 and 17 ask without waiting (1 = a read runs); every other mode waits for the read to end, 0 */
static void sceCdSync(IopCpu *c) {
    if (A(0) == 1 || A(0) == 17) { c->r[2] = cd.busy ? 1u : 0u; return; }
    wait_done(c, 0);
}
/* (lsn): runs like a read, without data: busy until the head is there, then the callback */
static void sceCdSeek(IopCpu *c) {
    if (cd.busy) { c->r[2] = 0; return; }
    cd.busy = cd.seeking = 1;
    cd.error = 0;
    iop_schedule(iop_now() + iop_usec_to_cycles(SEEK_US), (IopJob){ IOP_JOB_CD_SEEK, A(0), 0, 0, 0 });
    c->r[2] = 1;
}
static void sceCdGetDiskType(IopCpu *c) { c->r[2] = image_sectors() > CD_MAX_SECTORS ? TYPE_PS2DVD : TYPE_PS2CD; }
/* (mode): 1 asks (not ready while a command runs), else waits for it to end */
static void sceCdDiskReady(IopCpu *c) { if (A(0) == 1) c->r[2] = cd.busy ? DISK_NOT_READY : DISK_COMPLETE; else wait_done(c, DISK_COMPLETE); }
static void sceCdTrayReq(IopCpu *c) { if (A(1)) iop_write32(A(1), 0); c->r[2] = 1; }
static void sceCdStatus(IopCpu *c) { c->r[2] = cd.seeking ? STAT_SEEK : cd.busy ? STAT_READ : STAT_PAUSE; }
/* (fn): the old one back; 0 unregisters */
static void sceCdCallback(IopCpu *c) { c->r[2] = cd.callback; cd.callback = A(0); }
static void sceCdMmode(IopCpu *c) { cd.mmode = A(0); c->r[2] = 1; }

void iop_install_cdvd(void) {
    memset(&cd, 0, sizeof cd);
    iop_register_job(IOP_JOB_CD_READ, read_job);
    iop_register_job(IOP_JOB_CD_SEEK, seek_job);
    iop_register_hle_library("cdvdman", 0x0101);
    iop_register_hle("cdvdman", 4, "sceCdInit", ret1);
    iop_register_hle("cdvdman", 5, "sceCdStandby", ret1);
    DEF(6, sceCdRead);
    DEF(7, sceCdSeek);
    DEF(8, sceCdGetError); DEF(9, sceCdGetToc); DEF(10, sceCdSearchFile); DEF(11, sceCdSync);
    DEF(12, sceCdGetDiskType); DEF(13, sceCdDiskReady); DEF(14, sceCdTrayReq);
    iop_register_hle("cdvdman", 15, "sceCdStop", ret1);
    DEF(28, sceCdStatus); DEF(37, sceCdCallback); DEF(75, sceCdMmode);
}

int iop_cdvd_busy(void) { return cd.busy; }
u32 iop_cdvd_mmode(void) { return cd.mmode; }
u32 iop_cdvd_sectors_read(void) { return cd.sectors_read; }
