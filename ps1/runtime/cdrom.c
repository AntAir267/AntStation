/* PS1 layer: disc images, ISO 9660 and the CD-ROM controller (psx-spx "CDROM Controller"). Our own code;
   RecompOne's CdController.cs (MIT) was the model for the command list, nothing ported line by line.

   Disc images: raw .bin (2352-byte sectors, Mode 2), a .cue naming one, or a 2048-byte .iso. Several discs per
   game: cd_open(n, path); the drive holds cd_current() (cd_select changes it: a disc swap), and any disc can be
   read directly by number (cd_read_sector, iso_find), which a game's own hooks use (AC3's two-disc merge lives at
   its Namco CD layer, in its config: ps1/DESIGN.md).

   Controller: index/status, command/parameter/response FIFOs, interrupt enable/flags (INT1 data ready, INT2
   second response, INT3 first response, INT5 error), the data FIFO (CPU byte reads at 0x1f801802 or DMA3).
   Commands: Getstat, Setloc, Play (CD-DA accepted, no audio yet), ReadN/ReadS, MotorOn, Stop, Pause, Init, Mute,
   Demute, Setfilter, Setmode, Getparam, GetlocL/GetlocP, SetSession, GetTN/GetTD, SeekL/SeekP, Test (0x20 version),
   GetID, ReadTOC. Timing on the CPU clock: first responses ~50k cycles after the command; a sector every 451,584
   cycles at 1x, half at 2x; seeks a fixed 1/30 s [guess: real seeks depend on the distance]. Real-time XA audio
   sectors (mode bit 6, submode audio + real-time; with mode bit 3 only the Setfilter file/channel) raise no INT1:
   xa.c decodes them, and xa_out puts the samples through the CD volume matrix (ATV0-3 at index 2/3, applied by
   index 3 register 3 bit 5; bit 0 mutes ADPCM; the Mute command mutes all) into the SPU's CD input. CD-DA (Play)
   is accepted but makes no sound (the image reader takes a .cue's first file only).
   A new response waits while the game hasn't acknowledged the last one (the console drops sectors when the game is
   late; holding them is the deviation, logged as "held"). */
#include <ctype.h>
#include "ps1.h"

/* ---------------------------------------------------------------- images */
#define MAX_DISCS 4
typedef struct Disc { FILE *f; u32 sector_size, sectors; u32 data_off; } Disc;
static Disc discs[MAX_DISCS];
static int n_discs, cur_disc;

int cd_open(int n, const char *path) {
    if (n < 0 || n >= MAX_DISCS) return 0;
    char buf[1024];
    const char *bin = path;
    const size_t l = strlen(path);
    if (l > 4 && !strcasecmp(path + l - 4, ".cue")) {           /* the first FILE "..." line */
        FILE *c = fopen(path, "r");
        if (!c) return 0;
        char line[1024];
        buf[0] = 0;
        while (fgets(line, sizeof line, c)) {
            char *q = strchr(line, '"'), *e = q ? strchr(q + 1, '"') : 0;
            if (!strncmp(line, "FILE", 4) && q && e) {
                *e = 0;
                const char *slash = strrchr(path, '/');
                snprintf(buf, sizeof buf, "%.*s%s", slash ? (int)(slash - path + 1) : 0, path, q + 1);
                break;
            }
        }
        fclose(c);
        if (!buf[0]) return 0;
        bin = buf;
    }
    FILE *f = fopen(bin, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    Disc *d = &discs[n];
    d->f = f;
    /* a raw image starts with a sector's sync bytes, a 2048-byte one has the volume descriptor at sector 16; the length only decides
       when neither shows (a raw dump may have bytes over at its end) */
    static const u8 sync[12] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    u8 head[12] = { 1 }, pvd[6] = { 0 };
    fseek(f, 0, SEEK_SET);
    const int raw = fread(head, 1, 12, f) == 12 && !memcmp(head, sync, 12);
    fseek(f, 16 * 2048, SEEK_SET);
    const int cooked = fread(pvd, 1, 6, f) == 6 && !memcmp(pvd + 1, "CD001", 5);
    d->sector_size = raw ? 2352 : cooked ? 2048 : sz % 2352 == 0 ? 2352 : 2048;
    d->sectors = (u32)(sz / d->sector_size);
    if (n >= n_discs) n_discs = n + 1;
    ps1_logf("cd: disc %d: %s, %u sectors of %u bytes\n", n + 1, bin, d->sectors, d->sector_size);
    return 1;
}
int cd_count(void) { return n_discs; }
int cd_sectors(int n) { return n >= 0 && n < n_discs && discs[n].f ? (int)discs[n].sectors : 0; }
void cd_select(int n) { if (n >= 0 && n < n_discs) { cur_disc = n; ps1_logf("cd: disc %d in the drive\n", n + 1); } }
int cd_current(void) { return cur_disc; }

static void lba_msf(u32 lba, u8 *m, u8 *s, u8 *f) { lba += 150; *m = (u8)(lba / 4500); *s = (u8)(lba / 75 % 60); *f = (u8)(lba % 75); }
static u8 bcd(u32 v) { return (u8)(((v / 10) << 4) | (v % 10)); }
static u32 unbcd(u8 v) { return (v >> 4) * 10 + (v & 15); }

int cd_read_sector(int n, u32 lba, u8 out[2352]) {
    if (n < 0 || n >= n_discs || !discs[n].f || lba >= discs[n].sectors) return 0;
    Disc *d = &discs[n];
    if (d->sector_size == 2352) {
        fseek(d->f, (long)lba * 2352, SEEK_SET);
        return fread(out, 1, 2352, d->f) == 2352;
    }
    /* a 2048-byte image: build a Mode 2 Form 1 sector around the data */
    memset(out, 0, 2352);
    memset(out + 1, 0xff, 10);
    lba_msf(lba, &out[12], &out[13], &out[14]);
    out[12] = bcd(out[12]); out[13] = bcd(out[13]); out[14] = bcd(out[14]); out[15] = 2;
    out[18] = out[22] = 0x08;
    fseek(d->f, (long)lba * 2048, SEEK_SET);
    return fread(out + 24, 1, 2048, d->f) == 2048;
}

/* ---------------------------------------------------------------- ISO 9660 */
static int read_data(int disc, u32 lba, u8 *out) {
    u8 raw[2352];
    if (!cd_read_sector(disc, lba, raw)) return 0;
    memcpy(out, raw + (raw[15] == 1 ? 16 : 24), 2048);
    return 1;
}

/* one path element in a directory (lba, size): case-blind, the ";1" version optional */
static int dir_find(int disc, u32 lba, u32 size, const char *name, size_t nl, u32 *olba, u32 *osize, int *isdir) {
    u8 sec[2048];
    for (u32 off = 0; off < size; off += 2048) {
        if (!read_data(disc, lba + off / 2048, sec)) return 0;
        for (u32 p = 0; p < 2048 && sec[p];) {
            const u8 *r = sec + p;
            const u32 rl = r[0], fl = r[32];
            const char *fn = (const char *)r + 33;
            u32 l = fl;
            for (u32 i = 0; i < fl; i++) if (fn[i] == ';') { l = i; break; }
            size_t want = nl;
            for (size_t i = 0; i < nl; i++) if (name[i] == ';') { want = i; break; }
            if (l == want && !strncasecmp(fn, name, want)) {
                memcpy(olba, r + 2, 4);
                memcpy(osize, r + 10, 4);
                *isdir = (r[25] & 2) != 0;
                return 1;
            }
            p += rl;
        }
    }
    return 0;
}

int iso_find(int disc, const char *path, u32 *lba, u32 *size) {
    u8 pvd[2048];
    if (!read_data(disc, 16, pvd) || memcmp(pvd + 1, "CD001", 5)) return 0;
    u32 l, s;
    memcpy(&l, pvd + 156 + 2, 4);
    memcpy(&s, pvd + 156 + 10, 4);
    const char *p = path;
    const char *colon = strchr(p, ':');
    if (colon) p = colon + 1;
    while (*p) {
        while (*p == '\\' || *p == '/') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != '\\' && *e != '/') e++;
        int isdir;
        if (!dir_find(disc, l, s, p, (size_t)(e - p), &l, &s, &isdir)) return 0;
        p = e;
    }
    *lba = l;
    *size = s;
    return 1;
}

int iso_read_file(int disc, const char *path, u8 **data, u32 *size) {
    u32 lba, sz;
    if (!iso_find(disc, path, &lba, &sz)) return 0;
    u8 *b = malloc(sz + 2048);
    for (u32 o = 0; o < sz; o += 2048)
        if (!read_data(disc, lba + o / 2048, b + o)) { free(b); return 0; }
    *data = b;
    *size = sz;
    return 1;
}

/* ---------------------------------------------------------------- the controller */
#define FIRST_DELAY 50000
#define SECTOR_1X 451584
typedef struct Resp { u8 irq, n, b[16]; s64 at; } Resp;
static Resp queue[8];
static int q_n;                                 /* responses waiting: queue[0] is delivered next */
/* ie: the BIOS leaves the controller's interrupts enabled (1Fh, psx-spx) when it starts a game; Psy-Q's CdInit relies on it (with 0 its first
   CdlNop timed out: "CD timeout: CD_cw:(CdlNop)", 963 fields lost at AC3's start, Stage 6) */
static u8 index_reg, ie = 0x1f, iflag, params[16], n_params, resp[16], resp_n, resp_i;
static u8 mode, stat_byte = 0x02, filter_file, filter_chan, mute;
static u32 setloc_lba, read_lba, cur_lba;
static int setloc_new;                          /* a Setloc no seek or read has used yet */
static int seeking;                             /* a read is on its way to its first sector */
static int reading, play, held;                 /* reading: 1 = ReadN/ReadS sector stream */
static u8 sector[2352], data_buf[2352];
static u32 data_len, data_i, data_ready;
static int want_data;
static u64 n_cmds, n_sectors, n_xa_audio, n_held, n_dma_words;
/* CD audio volume matrix (ATV0 L->L, ATV1 L->R, ATV2 R->R, ATV3 R->L; written pending, applied by index 3 reg 3
   bit 5), ADPCM mute (the same register's bit 0) */
static u8 atv[4] = { 0x80, 0, 0x80, 0 }, atv_next[4] = { 0x80, 0, 0x80, 0 };
static int xa_muted;
void xa_sector(const u8 *sec);
void xa_reset(void);
void xa_out(s16 l, s16 r) {
    if (mute) { l = r = 0; }
    s32 ol = (l * atv[0] + r * atv[3]) >> 7, or_ = (r * atv[2] + l * atv[1]) >> 7;
    ol = ol < -32768 ? -32768 : ol > 32767 ? 32767 : ol;
    or_ = or_ < -32768 ? -32768 : or_ > 32767 ? 32767 : or_;
    spu_cd_push((s16)ol, (s16)or_);
}
static u32 last_cmd;
static s64 next_sector;
static int trace = -1;                          /* <PREFIX>_CD_TRACE: every register access, for debugging */

static void schedule(void) {
    s64 t = 0;
    if (q_n && !iflag) t = queue[0].at > ps1_cpu.cycles ? queue[0].at : ps1_cpu.cycles + 1;
    if (reading && (!t || next_sector < t)) t = next_sector > ps1_cpu.cycles ? next_sector : ps1_cpu.cycles + 1;
    sched_at(EV_CDROM, t);
}

/* responses come one after another: each at least `delay` after the command and after the one before it */
static void push_resp(u8 irq, const u8 *b, int n, s64 delay) {
    if (q_n >= 8) return;
    Resp *r = &queue[q_n];
    r->irq = irq; r->n = (u8)n;
    r->at = ps1_cpu.cycles + delay;
    if (q_n && r->at < queue[q_n - 1].at + 1000) r->at = queue[q_n - 1].at + 1000;
    memcpy(r->b, b, (size_t)n);
    q_n++;
}
static void resp1(u8 irq, u8 v, s64 delay) { push_resp(irq, &v, 1, delay); }

static void check_irq(void) { if (iflag & ie & 0x1f) irq_raise(IRQ_CDROM); }

static void deliver(void) {
    Resp *r = &queue[0];
    if (trace > 0) ps1_logf("cdtrace: %lld deliver INT%u (%u bytes)\n", (long long)ps1_cpu.cycles, r->irq, r->n);
    memcpy(resp, r->b, r->n);
    resp_n = r->n;
    resp_i = 0;
    iflag = (iflag & ~7) | r->irq;
    memmove(queue, queue + 1, sizeof queue[0] * (size_t)(--q_n));
    check_irq();
}

int (*ps1_cd_sector_hook)(u32 lba, u8 out[2352]);
int ps1_cd_log;
static void sector_event(s64 due) {
    if (!(ps1_cd_sector_hook ? ps1_cd_sector_hook(read_lba, sector) : cd_read_sector(cur_disc, read_lba, sector))) {
        reading = seeking = 0;
        stat_byte = (stat_byte & ~0x60) | 0x01;
        u8 e[2] = { stat_byte, 0x04 };
        push_resp(5, e, 2, 1);
        return;
    }
    cur_lba = read_lba++;
    seeking = 0;
    stat_byte = (stat_byte & ~0x40) | 0x20;
    next_sector = due + ((mode & 0x80) ? SECTOR_1X / 2 : SECTOR_1X);   /* the drive's own rate (from when it was due) */
    const u8 sm = sector[18];
    const int rt_audio = sector[15] == 2 && (sm & 0x04) && (sm & 0x40);
    if (rt_audio && (mode & 0x40)) {                                  /* real-time XA audio: decoded to the SPU */
        if (!(mode & 0x08) || (sector[16] == filter_file && sector[17] == filter_chan)) { n_xa_audio++; if (!xa_muted) xa_sector(sector); }
        return;
    }
    n_sectors++;
    /* the data the CPU or DMA reads: 2048 bytes of user data, or 2340 (mode bit 5: the sector from its header) */
    if (mode & 0x20) { memcpy(data_buf, sector + 12, 2340); data_len = 2340; }
    else { memcpy(data_buf, sector + 24, 2048); data_len = 2048; }
    data_ready = 1;
    resp1(1, stat_byte, 1);
}

void cdrom_event(void) {
    const s64 now = ps1_cpu.cycles;
    if (q_n && !iflag && queue[0].at <= now) deliver();
    if (reading && now >= next_sector) {
        if (q_n || iflag) {                                           /* the game hasn't taken the last one yet */
            if (!held) { n_held++; held = 1; }
            next_sector = now + 2000;
        } else {
            const s64 due = held ? now : next_sector;
            held = 0;
            sector_event(due);
        }
    }
    schedule();
}

/* the disc's region letter from its boot program's name (SYSTEM.CNF: SCUS/SLUS America, SCES/SLES Europe, else Japan) */
static char region(void) {
    static int for_disc = -1; static char r = 'I';
    if (for_disc == cur_disc) return r;
    for_disc = cur_disc; r = 'I';
    u32 lba, size; u8 d[2049] = { 0 };
    if (iso_find(cur_disc, "SYSTEM.CNF", &lba, &size) && read_data(cur_disc, lba, d)) {
        d[size < 2048 ? size : 2048] = 0;
        for (char *p = (char *)d; *p; p++) {
            if (!strncasecmp(p, "SCUS", 4) || !strncasecmp(p, "SLUS", 4)) { r = 'A'; break; }
            if (!strncasecmp(p, "SCES", 4) || !strncasecmp(p, "SLES", 4)) { r = 'E'; break; }
        }
    }
    return r;
}

static void command(u8 cmd) {
    n_cmds++;
    last_cmd = cmd;
    const u8 st = stat_byte;
    switch (cmd) {
    case 0x01: resp1(3, st, FIRST_DELAY); stat_byte &= ~0x10; break;          /* Getstat (clears shell open) */
    case 0x02:                                                                 /* Setloc */
        for (int i = 0; i < 3; i++) if ((params[i] & 15) > 9 || params[i] > (i == 0 ? 0x99 : i == 1 ? 0x59 : 0x74)) {
            u8 e[2] = { (u8)(st | 1), 0x10 };                                  /* not a time: an error, the target stays (as DuckStation) */
            push_resp(5, e, 2, FIRST_DELAY);
            goto done;
        }
        setloc_lba = (unbcd(params[0]) * 60 + unbcd(params[1])) * 75 + unbcd(params[2]) - 150;
        setloc_new = 1;
        resp1(3, st, FIRST_DELAY);
        break;
    case 0x03: if (ps1_cd_log) ps1_logf("cdreq: field %d Play lba %u\n", ps1_frames, setloc_lba); play = 1; stat_byte |= 0x80; resp1(3, stat_byte, FIRST_DELAY); break;
    case 0x06: case 0x1b:                                                      /* ReadN / ReadS */
        if (ps1_cd_log) ps1_logf("cdreq: field %d %s lba %u mode %02x\n", ps1_frames, cmd == 6 ? "ReadN" : "ReadS", setloc_lba, mode);
        /* already streaming, and no new place asked for (or the very next sector): the stream goes on as it is */
        if (reading && (!setloc_new || setloc_lba == read_lba)) { setloc_new = 0; resp1(3, stat_byte, FIRST_DELAY); break; }
        if (setloc_new) read_lba = setloc_lba;                                 /* else from where the drive is */
        setloc_new = 0;
        reading = seeking = 1;
        xa_reset();
        stat_byte = (stat_byte | 0x02 | 0x40) & ~0xa0;                         /* seeking until the first sector is in, then reading */
        resp1(3, stat_byte, FIRST_DELAY);
        next_sector = ps1_cpu.cycles + FIRST_DELAY + (s64)(PS1_CPU_HZ / 30);
        break;
    case 0x07: stat_byte |= 0x02; resp1(3, st, FIRST_DELAY); resp1(2, stat_byte, 400000); break;
    case 0x08:                                                                 /* Stop */
        reading = play = seeking = 0;
        resp1(3, st, FIRST_DELAY);
        stat_byte &= ~0xe2;
        resp1(2, stat_byte, 2000000);
        break;
    case 0x09: {                                                               /* Pause */
        const int was = reading || play;
        resp1(3, st, FIRST_DELAY);
        reading = play = seeking = 0;
        stat_byte &= ~0xe0;
        resp1(2, stat_byte, was ? ((mode & 0x80) ? 1000000 : 2000000) : 7000);
        break;
    }
    case 0x0a:                                                                 /* Init */
        reading = play = seeking = 0;
        mode = 0;
        stat_byte = 0x02;
        resp1(3, stat_byte, FIRST_DELAY);
        resp1(2, stat_byte, 80000);
        break;
    case 0x0b: mute = 1; resp1(3, st, FIRST_DELAY); break;
    case 0x0c: mute = 0; resp1(3, st, FIRST_DELAY); break;
    case 0x0d:
        if (ps1_cd_log) ps1_logf("cdreq: field %d Setfilter file %u chan %u\n", ps1_frames, params[0], params[1]);
        filter_file = params[0]; filter_chan = params[1]; resp1(3, st, FIRST_DELAY); break;
    case 0x0e: mode = params[0]; resp1(3, st, FIRST_DELAY); break;
    case 0x0f: { u8 r[5] = { st, mode, 0, filter_file, filter_chan }; push_resp(3, r, 5, FIRST_DELAY); break; }
    case 0x10:                                                                 /* GetlocL: header + subheader, an error while seeking */
        if (seeking) { u8 e[2] = { (u8)(st | 1), 0x80 }; push_resp(5, e, 2, FIRST_DELAY); }
        else push_resp(3, sector + 12, 8, FIRST_DELAY);
        break;
    case 0x11: {                                                               /* GetlocP */
        /* track, index, the time within the track, then the time on the disc [verified: ps1-tests cdrom/getloc's console log]:
           in the 2 s before track 1 the index is 0 and the track time counts down to 0; the lead-out is track AAh with its own
           count from 0 (a game that answers for the sectors itself, ps1_cd_sector_hook, has no lead-out known here) */
        const u32 abs = cur_lba + 150, end = n_discs && !ps1_cd_sector_hook ? discs[cur_disc].sectors + 150 : UINT32_MAX;
        const u32 rel = abs < 150 ? 149 - abs : abs >= end ? abs - end : abs - 150;
        u8 r[8] = { abs >= end ? 0xaa : 1, abs >= 150, bcd(rel / 4500), bcd(rel / 75 % 60), bcd(rel % 75),
                    bcd(abs / 4500), bcd(abs / 75 % 60), bcd(abs % 75) };
        push_resp(3, r, 8, FIRST_DELAY);
        break;
    }
    case 0x12: resp1(3, st, FIRST_DELAY); resp1(2, stat_byte, 400000); break;
    case 0x13: { u8 r[3] = { st, 1, 1 }; push_resp(3, r, 3, FIRST_DELAY); break; }   /* GetTN: one track */
    case 0x14: {                                                               /* GetTD */
        u8 r[3] = { st, 0, 2 };
        if (params[0] == 0) {
            u8 m, s, f;
            lba_msf(n_discs ? discs[cur_disc].sectors : 0, &m, &s, &f);
            r[1] = bcd(m); r[2] = bcd(s);
        }
        push_resp(3, r, 3, FIRST_DELAY);
        break;
    }
    case 0x15: case 0x16:                                                      /* SeekL / SeekP */
        if (ps1_cd_log) ps1_logf("cdreq: field %d Seek%c lba %u\n", ps1_frames, cmd == 0x15 ? 'L' : 'P', setloc_lba);
        reading = seeking = setloc_new = 0;
        read_lba = cur_lba = setloc_lba;
        stat_byte = (stat_byte | 0x02) & ~0xe0;
        resp1(3, stat_byte, FIRST_DELAY);
        resp1(2, stat_byte, (s64)(PS1_CPU_HZ / 30));
        break;
    case 0x19:                                                                 /* Test */
        if (params[0] == 0x20) { u8 r[4] = { 0x94, 0x09, 0x19, 0xc0 }; push_resp(3, r, 4, FIRST_DELAY); }
        else resp1(3, st, FIRST_DELAY);
        break;
    case 0x1a:                                                                 /* GetID: licensed Mode 2, the disc's region */
        resp1(3, st, FIRST_DELAY);
        if (n_discs) { u8 r[8] = { 0x02, 0x00, 0x20, 0x00, 'S', 'C', 'E', (u8)region() }; push_resp(2, r, 8, 20000); }
        else { u8 r[8] = { 0x08, 0x40, 0, 0, 0, 0, 0, 0 }; push_resp(5, r, 8, 20000); }
        break;
    case 0x1e: resp1(3, st, FIRST_DELAY); resp1(2, stat_byte, 1000000); break;    /* ReadTOC */
    default: {
        u8 e[2] = { (u8)(st | 1), 0x40 };
        push_resp(5, e, 2, FIRST_DELAY);
        if (ps1_verbose) ps1_logf("cd: unknown command %02x\n", cmd);
        break;
    }
    }
done:
    n_params = 0;
    schedule();
}

static u8 status(void) {
    u8 s = index_reg & 3;
    if (!n_params) s |= 0x08;                       /* parameter FIFO empty */
    if (n_params < 16) s |= 0x10;                   /* not full */
    if (resp_i < resp_n) s |= 0x20;
    if (want_data && data_i < data_len) s |= 0x40;
    return s;
}

static u32 cdrom_read_(u32 a);
u32 cdrom_read(u32 a) {
    const u32 v = cdrom_read_(a);
    if (trace < 0) trace = ps1_genv("CD_TRACE") != 0;
    if (trace) ps1_logf("cdtrace: %lld r %u.%u -> %02x (iflag %02x ie %02x q %d I_STAT %03x I_MASK %03x)\n", (long long)ps1_cpu.cycles, index_reg, a & 3, v, iflag, ie, q_n, irq_stat, irq_mask);
    return v;
}
static u32 cdrom_read_(u32 a) {
    switch (a & 3) {
    case 0: return status();
    case 1: return resp_i < resp_n ? resp[resp_i++] : 0;
    case 2: return (want_data && data_i < data_len) ? data_buf[data_i++] : 0;
    default: return (index_reg & 1) ? (iflag | 0xe0u) : (ie | 0xe0u);
    }
}

void cdrom_write(u32 a, u32 v) {
    if (trace < 0) trace = ps1_genv("CD_TRACE") != 0;
    if (trace) ps1_logf("cdtrace: %lld w %u.%u <- %02x (iflag %02x ie %02x q %d)\n", (long long)ps1_cpu.cycles, index_reg, a & 3, v, iflag, ie, q_n);
    const int r = a & 3;
    if (r == 0) { index_reg = (u8)(v & 3); return; }
    switch (index_reg * 4 + r) {
    case 1: command((u8)v); break;
    case 2: if (n_params < 16) params[n_params++] = (u8)v; break;
    case 3:                                         /* request: bit 7 = want data */
        if (v & 0x80) { if (data_ready) { want_data = 1; data_i = 0; data_ready = 0; } }
        else want_data = 0;
        break;
    case 6: ie = (u8)(v & 0x1f); check_irq(); break;
    case 7:                                         /* acknowledge */
        iflag &= (u8)~(v & 0x1f);
        if (v & 0x40) n_params = 0;
        if (!(iflag & 7)) schedule();
        break;
    case 10: atv_next[0] = (u8)v; break;
    case 11: atv_next[1] = (u8)v; break;
    case 13: atv_next[2] = (u8)v; break;
    case 14: atv_next[3] = (u8)v; break;
    case 15:
        xa_muted = v & 1;
        if (v & 0x20) memcpy(atv, atv_next, 4);
        break;
    default: break;
    }
}

u32 cdrom_dma_read(void) {
    u32 v = 0;
    for (int k = 0; k < 4; k++) v |= (u32)((want_data && data_i < data_len) ? data_buf[data_i++] : 0) << (8 * k);
    n_dma_words++;
    return v;
}

u32 cd_lba(void) { return cur_lba; }

void cdrom_stats(FILE *f) {
    fprintf(f, "cd: %llu commands (last %02x), %llu data sectors (%llu held for a late acknowledge), %llu XA audio sectors, "
               "%llu DMA words, now at LBA %u on disc %d\n",
            (unsigned long long)n_cmds, last_cmd, (unsigned long long)n_sectors, (unsigned long long)n_held,
            (unsigned long long)n_xa_audio, (unsigned long long)n_dma_words, cur_lba, cur_disc + 1);
}
