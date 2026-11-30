/* PS1 layer: the SPU (psx-spx "Sound Processing Unit"). Our own code around runtime/spu2.c's voice core.

   The PS1 SPU is one SPU2 core (24 voices, ADPCM, ADSR, volume sweeps, noise, the reverb): this file compiles
   runtime/spu2.c in (its static functions are this file's), unchanged, and puts the PS1's register map and
   mixing on top of core 0 (ps1/DESIGN.md "Pieces"; nothing in spu2.c is changed, so the PS2 side is untouched):
   - 0x1f801c00 + 16 x voice: volume L/R, pitch, start address, ADSR, ADSR volume, repeat address (addresses in
     8-byte units on the PS1, in 16-bit words in the core: x 4); KON/KOFF/PMON/NON/EON/ENDX, main and reverb
     volumes, the reverb base, IRQ address, transfer address + FIFO, SPUCNT (the same bit layout as SPU2's ATTR:
     enable, mute, noise clock, reverb, IRQ, DMA mode, CD audio on/reverb), SPUSTAT, CD and external volumes, the
     32 reverb registers (spu2.c's reverb takes the same 22 addresses and 10 volumes in the same order), the
     voices' current volumes at 0x200;
   - one batch of 32 samples every 32 x 768 CPU cycles (44.1 kHz) on the PS1 scheduler (EV_SPU): voices, then CD
     audio (XA from cdrom.c through spu_cd_push, at the CD volume; into the reverb when SPUCNT bit 2), the reverb on
     the EON voices (+ CD), the reverb output at its volume, the main volume, mute; the capture buffers in sound
     RAM (CD left/right at 0x000/0x400, voices 1 and 3 at 0x800/0xC00, one sample a tick) and IRQ9 on IRQA reads
     there and in the voices' blocks;
   - out: an SDL3 audio stream at 44.1 kHz (with a window), and a WAV file (--wav FILE or <PREFIX>_SPU_WAV).
   Not done: pitch modulation (PMON is counted and ignored), external audio, capture-buffer bit 11 timing beyond
   the half it is in, the voice core's sound RAM is 1 MB words of which the PS1 uses the first 256 K (a voice
   running past 512 KB reads silence instead of wrapping). */
#define SPU2_NO_SDL
#include "../../runtime/spu2.c"
#include <stdarg.h>
#include <SDL3/SDL.h>
#include "ps1_io.h"

/* ---------------------------------------------------------------- what spu2.c needs from the IOP core */
u8 g_iop_ram[4];
void log_line(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    ps1_logf("%s\n", b);
}
void iop_hw_raise(unsigned line) { if (line == SPU_LINE) irq_raise(IRQ_SPU); }
void iop_hw_dma_progress(unsigned ch, u32 madr) { (void)ch; (void)madr; }
void iop_schedule(u64 at, IopJob job) { (void)at; (void)job; }
u64 iop_now(void) { return 0; }
void iop_register_job(u32 kind, IopJobFn fn) { (void)kind; (void)fn; }

/* ---------------------------------------------------------------- PS1 state */
#define P1_RAM_HW 0x40000u                /* 512 KB in halfwords */
#define P1_CYC (BATCH * 768)
static u16 p1_regs[0x200];
static u32 p1_xfer, p1_cap;
static u64 p1_rev_step, p1_frames, p1_pmon_writes, p1_cd_frames, p1_cd_dropped;
static s32 p1_last_echo[2];
static u32 p1_peak;
static double p1_sumsq;
static int p1_inited;

/* CD audio ring (44.1 kHz stereo) */
#define CDQ 16384
static s16 cdq[CDQ][2];
static u32 cdq_r, cdq_n, cdq_max;

void spu_cd_push(s16 l, s16 r) {
    if (cdq_n == CDQ) { cdq_r = (cdq_r + 1) % CDQ; cdq_n--; p1_cd_dropped++; }
    cdq[(cdq_r + cdq_n) % CDQ][0] = l;
    cdq[(cdq_r + cdq_n) % CDQ][1] = r;
    cdq_n++;
    if (cdq_n > cdq_max) cdq_max = cdq_n;
}

/* ---------------------------------------------------------------- out: WAV, SDL */
static FILE *p1_wav;
static u64 p1_wav_frames;
static const char *p1_wav_path;
static void p1_wav_header(void) {
    const u32 bytes = (u32)(p1_wav_frames * 4);
    const u32 w[] = { 0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16, 0x00020001u, 44100, 44100 * 4, 0x00100004u, 0x61746164u, bytes };
    fseek(p1_wav, 0, SEEK_SET);
    fwrite(w, 4, sizeof w / 4, p1_wav);
    fseek(p1_wav, 0, SEEK_END);
    fflush(p1_wav);
}
void spu_set_wav(const char *path) { p1_wav_path = path; }
void spu_close(void) {
    if (!p1_wav) return;
    p1_wav_header();
    fclose(p1_wav);
    p1_wav = NULL;
    ps1_logf("spu: wrote %llu samples (%.2f s) to %s\n", (unsigned long long)p1_wav_frames, p1_wav_frames / 44100.0, p1_wav_path);
}
static SDL_AudioStream *p1_stream;
static void p1_out(const s16 *s, u32 frames) {
    if (p1_wav) {
        fwrite(s, 4, frames, p1_wav);
        p1_wav_frames += frames;
        if (p1_wav_frames % 44100 < frames) p1_wav_header();
    }
    if (p1_stream && SDL_GetAudioStreamQueued(p1_stream) < 44100 * 4 / 5) SDL_PutAudioStreamData(p1_stream, s, (int)frames * 4);
}

void spu_init(void) {
    if (p1_inited) return;
    p1_inited = 1;
    spu2_reset();
    memset(p1_regs, 0, sizeof p1_regs);
    Core *k = &cores[0];
    k->irqa = 0;
    k->mvol[0] = k->mvol[1] = 0;
    k->regs[0x33C >> 1] = 3;                     /* the reverb area ends at the end of the PS1's 512 KB */
    if (!p1_wav_path) p1_wav_path = ps1_genv("SPU_WAV");
    if (p1_wav_path && *p1_wav_path) {
        p1_wav = fopen(p1_wav_path, "wb");
        if (p1_wav) { p1_wav_header(); ps1_logf("spu: writing the sound to %s\n", p1_wav_path); }
        else ps1_logf("spu: can't write %s\n", p1_wav_path);
    }
    if (!ps1_headless && !ps1_genv("NOAUDIO")) {
        SDL_AudioSpec spec = { SDL_AUDIO_S16LE, 2, 44100 };
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) p1_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (p1_stream) { SDL_ResumeAudioStreamDevice(p1_stream); ps1_logf("spu: sound out through SDL at 44.1 kHz\n"); }
        else ps1_logf("spu: no audio device: %s\n", SDL_GetError());
    }
    sched_at(EV_SPU, ps1_now() + P1_CYC);
}

/* ---------------------------------------------------------------- a tick: 32 samples */
void spu_event(void) {
    Core *k = &cores[0];
    static s32 dry[BATCH][2], wet[BATCH][2], echo[BATCH][2];
    s16 raw1[BATCH], raw3[BATCH], noise[BATCH], out[BATCH * 2];
    memset(dry, 0, sizeof dry); memset(wet, 0, sizeof wet); memset(echo, 0, sizeof echo);
    memset(raw1, 0, sizeof raw1); memset(raw3, 0, sizeof raw3);
    const u32 eon = p1_regs[0x198 / 2] | (u32)(p1_regs[0x19a / 2] & 0xff) << 16;
    const u32 non = p1_regs[0x194 / 2] | (u32)(p1_regs[0x196 / 2] & 0xff) << 16;
    const Routing rt = { { 0xffffffu, 0xffffffu }, { eon, eon }, { 0, 0 }, (k->attr & 0x80u) != 0 };
    run_noise(k, noise);
    for (int i = 0; i < 24; ++i) {
        Voice *v = &k->voices[i];
        if (!v->key_on && v->phase == P_OFF) continue;
        render_voice(v, (unsigned)i, &rt, dry, wet, i == 1 ? raw1 : i == 3 ? raw3 : NULL, (non >> i) & 1u ? noise : NULL);
    }
    const s16 cdvl = (s16)p1_regs[0x1b0 / 2], cdvr = (s16)p1_regs[0x1b2 / 2];
    for (unsigned n = 0; n < BATCH; ++n) {
        s16 l = 0, r = 0;
        if (cdq_n) { l = cdq[cdq_r][0]; r = cdq[cdq_r][1]; cdq_r = (cdq_r + 1) % CDQ; cdq_n--; p1_cd_frames++; }
        const s32 cl = l * cdvl >> 15, cr = r * cdvr >> 15;
        if (k->attr & 1u) { dry[n][0] += cl; dry[n][1] += cr; if (k->attr & 4u) { wet[n][0] += cl; wet[n][1] += cr; } }
        /* capture buffers: CD left/right, voice 1, voice 3 (one sample a tick in each 1 KB half) */
        const u32 at = p1_cap;
        ram[0x000 + at] = (u16)l; ram[0x200 + at] = (u16)r; ram[0x400 + at] = (u16)raw1[n]; ram[0x600 + at] = (u16)raw3[n];
        check_irq(0x000 + at, 1); check_irq(0x200 + at, 1); check_irq(0x400 + at, 1); check_irq(0x600 + at, 1);
        p1_cap = (p1_cap + 1) & 0x1ff;
    }
    if (rt.reverb) {
        run_reverb(k, p1_rev_step, wet, echo, p1_last_echo);
        for (unsigned n = 0; n < BATCH; ++n) {
            dry[n][0] += echo[n][0] * master(k->evol[0]) >> 15;
            dry[n][1] += echo[n][1] * master(k->evol[1]) >> 15;
        }
    }
    p1_rev_step += BATCH / 2;
    const int on = (k->attr & 0x8000u) && (k->attr & 0x4000u);
    for (unsigned n = 0; n < BATCH; ++n) {
        for (int ch = 0; ch < 2; ch++) {
            const s32 v = on ? clamp16(dry[n][ch]) * master(k->mvol[ch]) >> 15 : 0;
            out[n * 2 + ch] = clamp16(v);
            const u32 a = (u32)(v < 0 ? -v : v);
            if (a > p1_peak) p1_peak = a;
            p1_sumsq += (double)out[n * 2 + ch] * out[n * 2 + ch];
        }
    }
    p1_frames += BATCH;
    p1_out(out, BATCH);
    sched_at(EV_SPU, sched_due + P1_CYC);           /* from when this tick was due: exactly 44.1 kHz (hw.c) */
}

/* ---------------------------------------------------------------- registers */
static u16 p1_reg_read(u32 off) {
    Core *k = &cores[0];
    if (off < 0x180) {
        const Voice *v = &k->voices[off >> 4];
        switch (off & 0xe) {
        case 0x6: return (u16)(v->ssa / 4);
        case 0xc: return (u16)v->env.level;
        case 0xe: return (u16)(v->lsax / 4);
        default: return p1_regs[off / 2];
        }
    }
    if (off >= 0x200 && off < 0x260) { const Voice *v = &k->voices[(off - 0x200) >> 2]; return (u16)v->vol[(off >> 1) & 1].level; }
    switch (off) {
    case 0x19c: case 0x19e: {
        u32 endx = 0;
        for (int i = 0; i < 24; ++i) if (k->voices[i].end) endx |= 1u << i;
        return (u16)(off == 0x19c ? endx : endx >> 16);
    }
    case 0x1ae: {                                                 /* SPUSTAT */
        u16 s = (u16)(k->attr & 0x3f);
        if (k->irq) s |= 0x40;
        if (k->attr & 0x20) s |= 0x80;
        if (p1_cap >= 0x100) s |= 0x800;
        return s;
    }
    case 0x1b8: return k->mvol[0];
    case 0x1ba: return k->mvol[1];
    default: return p1_regs[off / 2];
    }
}

static void p1_reg_write(u32 off, u16 v) {
    Core *k = &cores[0];
    p1_regs[off / 2] = v;
    if (off < 0x180) {
        const u32 vo = off & ~0xfu;
        switch (off & 0xe) {
        case 0x0: write_voice(k, vo + 0x0, v); break;
        case 0x2: write_voice(k, vo + 0x2, v); break;
        case 0x4: write_voice(k, vo + 0x4, v); break;
        case 0x6: k->voices[off >> 4].ssa = (u32)v * 4; break;
        case 0x8: write_voice(k, vo + 0x6, v); break;
        case 0xa: write_voice(k, vo + 0x8, v); break;
        case 0xc: write_voice(k, vo + 0xa, v); break;
        case 0xe: k->voices[off >> 4].lsax = (u32)v * 4; k->voices[off >> 4].lsax_written = 1; break;
        }
        return;
    }
    if (off >= 0x1c0 && off < 0x200) {                            /* reverb: 22 addresses, 10 volumes */
        static const signed char addr_slot[32] = { 0, 1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, -1, -1 };
        static const signed char vol_slot[32] = { -1, -1, 0, 1, 2, 3, 4, 5, 6, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 8, 9 };
        const int i = (int)(off - 0x1c0) / 2;
        if (addr_slot[i] >= 0) {
            const u32 a = (u32)v * 4, r = 0x2e4u + (u32)addr_slot[i] * 4;
            k->regs[r >> 1] = (u16)(a >> 16); k->regs[(r + 2) >> 1] = (u16)a;
        } else k->regs[(0x3e4 >> 1) + vol_slot[i]] = v;
        return;
    }
    switch (off) {
    case 0x180: k->mvol[0] = v; break;
    case 0x182: k->mvol[1] = v; break;
    case 0x184: k->evol[0] = v; break;
    case 0x186: k->evol[1] = v; break;
    case 0x188: key(k, v, 1); break;
    case 0x18a: key(k, (u32)(v & 0xff) << 16, 1); break;
    case 0x18c: key(k, v, 0); break;
    case 0x18e: key(k, (u32)(v & 0xff) << 16, 0); break;
    case 0x190: case 0x192: if (v) p1_pmon_writes++; break;
    case 0x19c: case 0x19e: break;                               /* ENDX: read only */
    case 0x1a2: { const u32 a = (u32)v * 4; k->regs[0x2e0 >> 1] = (u16)(a >> 16); k->regs[0x2e2 >> 1] = (u16)a; break; }
    case 0x1a4: k->irqa = (u32)v * 4; break;
    case 0x1a6: p1_xfer = (u32)v * 4; break;
    case 0x1a8:
        check_irq(p1_xfer, 1);
        ram[p1_xfer & (P1_RAM_HW - 1)] = v;
        p1_xfer = (p1_xfer + 1) & (P1_RAM_HW - 1);
        stats.upload_bytes += 2;
        break;
    case 0x1aa:
        k->attr = v;
        if (!(v & 0x40)) k->irq = 0;
        break;
    default: break;
    }
}

uint32_t spu_read(uint32_t a, int size) {
    const u32 off = (a - 0x1f801c00u) & 0x3fe;
    if (size == 4) return p1_reg_read(off) | (u32)p1_reg_read((off + 2) & 0x3fe) << 16;
    const u32 v = p1_reg_read(off);
    return size == 1 ? (a & 1 ? v >> 8 : v & 0xff) : v;
}
void spu_write(uint32_t a, uint32_t v, int size) {
    const u32 off = (a - 0x1f801c00u) & 0x3fe;
    if (size == 4) { p1_reg_write(off, (u16)v); p1_reg_write((off + 2) & 0x3fe, (u16)(v >> 16)); return; }
    p1_reg_write(off, (u16)v);
}

/* DMA4: words at the transfer address */
void spu_dma_write(uint32_t w) {
    check_irq(p1_xfer, 2);
    ram[p1_xfer & (P1_RAM_HW - 1)] = (u16)w;
    ram[(p1_xfer + 1) & (P1_RAM_HW - 1)] = (u16)(w >> 16);
    p1_xfer = (p1_xfer + 2) & (P1_RAM_HW - 1);
    stats.upload_bytes += 4;
}
uint32_t spu_dma_read(void) {
    const u32 w = ram[p1_xfer & (P1_RAM_HW - 1)] | (u32)ram[(p1_xfer + 1) & (P1_RAM_HW - 1)] << 16;
    p1_xfer = (p1_xfer + 2) & (P1_RAM_HW - 1);
    return w;
}

/* the output's peak and RMS since the last call (tests) */
void spu_levels(u32 *peak, double *rms) {
    static u64 f0; static double s0;
    *peak = p1_peak;
    *rms = p1_frames > f0 ? sqrt((p1_sumsq - s0) / (double)((p1_frames - f0) * 2)) : 0;
    f0 = p1_frames; s0 = p1_sumsq; p1_peak = 0;
}

void spu_stats(FILE *f) {
    const double rms = p1_frames ? sqrt(p1_sumsq / (double)(p1_frames * 2)) : 0;
    fprintf(f, "spu: %llu samples (%.1f s), key on %llu, off %llu, %llu bytes uploaded; out peak %u, RMS %.1f; CD audio %llu frames"
               " (%llu dropped, ring of %d at most %u full); SPUCNT %04x, main vol %04x %04x, CD vol %04x %04x%s\n",
            (unsigned long long)p1_frames, p1_frames / 44100.0, (unsigned long long)stats.key_ons, (unsigned long long)stats.key_offs,
            (unsigned long long)stats.upload_bytes, p1_peak, rms, (unsigned long long)p1_cd_frames, (unsigned long long)p1_cd_dropped, CDQ, cdq_max,
            cores[0].attr, cores[0].mvol[0], cores[0].mvol[1], p1_regs[0x1b0 / 2], p1_regs[0x1b2 / 2], p1_pmon_writes ? ", pitch modulation asked for (not done)" : "");
}
