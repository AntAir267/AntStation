/* SPU2: two cores of 24 voices each (ADPCM decode, pitch with linear interpolation, ADSR envelope, volume
   sweeps, noise), sound memory with its register and DMA ports (PIO through TSA/data, block DMA on IOP
   channels 4 and 7, auto-DMA stream input), IRQA, the output rings in sound memory, and the reverb. One batch
   of 32 samples every 32 * 768 IOP cycles (48 kHz), on the IOP core's clock. Output: an SDL3 audio stream
   (unless headless) and PS2_SPU2_WAV=path (a 48 kHz 16-bit stereo WAV, for headless checks).

   Ported to C from ps2-native-recomp (runtime/src/iop/spu2.cpp: Envelope, decode_block, key_on,
   update_envelope, volume, routing, run_noise, render_voice, feed_input, render_input, run_reverb,
   write_rings, tick, read/write_voice, key, read/write_core, master_reg, read/write_global, dma, dma_stop,
   align_input, the WAV writer), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; the problem-report counters (summary(), buckets) are replaced by a few totals
   (spu2_stats); no PS2_TRACE_* switches, no save states; the auto-DMA queue is a fixed ring; the block-end
   flags live in the voice. */
#include "iopcore.h"
#include "spu2.h"
#include "ant_util.h"
#ifndef SPU2_NO_SDL
#include <SDL3/SDL.h>
#endif

#define RAM_WORDS (1u << 20)
#define RAM_MASK (RAM_WORDS - 1)
#define CYCLES_PER_SAMPLE 768u
#define BATCH 32u
#define INPUT_FRAMES 512u
#define SPU_LINE 9u
#define RING_WORDS 0x200u
static const u32 input_base[2] = { 0x2000u, 0x2400u };

enum { P_OFF, P_ATTACK, P_DECAY, P_SUSTAIN, P_RELEASE };

typedef struct Envelope { int counter; s32 level; } Envelope;

static s32 clampi(s32 v, s32 lo, s32 hi) { return v < lo ? lo : v > hi ? hi : v; }
static s16 clamp16(s32 v) { return (s16)clampi(v, -32768, 32767); }

static void env_step(Envelope *e, int rate, int decrease, int exponential) {
    const int shift = rate >> 2;
    int cycles = 1 << (shift - 11 > 0 ? shift - 11 : 0);
    if (exponential && !decrease && e->level > 0x6000) cycles *= 4;
    if (++e->counter < cycles) return;
    e->counter = 0;
    int delta = (decrease ? -8 + (rate & 3) : 7 - (rate & 3)) * (1 << (11 - shift > 0 ? 11 - shift : 0));
    /* an exponential decrease scales with a shift, which rounds down (a division would stop a release short) */
    if (exponential && decrease) delta = (delta * e->level) >> 15;
    e->level = clampi(e->level + delta, 0, 0x7FFF);
}

typedef struct Voice {
    u16 voll, volr, pitch, adsr1, adsr2;
    Envelope vol[2];
    u32 ssa, lsax, next, block[2];
    int lsax_written, key_on, end;
    int phase;
    Envelope env;
    s16 hist[3], buffer[56];                    /* hist: the three samples before buffer[0] */
    s32 s1, s2;
    u32 position;
    int block_end[2];
} Voice;

typedef struct Transfer { u32 madr, bytes; int channel; } Transfer;

typedef struct Core {
    Voice voices[24];
    u16 attr, admas;
    u32 irqa, tsa;
    u16 mvol[2], bvol[2], avol[2], evol[2];
    int irq;
    s16 input[INPUT_FRAMES][2];
    u32 input_read, input_count;
    Transfer transfers[64];
    int t_head, t_count;
    u16 regs[0x200];
    u32 statx_settling;
} Core;

static u16 *ram;
static Core cores[2];
static u16 spdif_out, spdif_mode, spdif_media;
static u64 next_tick;
static int tick_pending;
static Spu2Stats stats;
void (*g_spu2_sink)(const s16 *samples, u32 frames);
const Spu2Stats *spu2_stats(void) { return &stats; }

/* --------------------------------------------------------------------------------- output */
/* PS2_SPU2_WAV=path: the mixed output as a 48 kHz stereo WAV (AntTools ant_wav: the header is kept current every
   second, so a killed run still leaves a file that plays) */
static AntWav *wav;
static void wav_write(const s16 *s, u32 frames) { if (wav) ant_wav_s16(wav, s, (int)frames); }
void spu2_close(void) {
    if (!wav) return;
    const double secs = ant_wav_secs(wav);
    ant_wav_close(wav);
    wav = NULL;
    LOG("[spu2] wrote %.0f samples (%.2f s) of sound", secs * 48000.0, secs);
}

#ifndef SPU2_NO_SDL
int video_headless(void);
static SDL_AudioStream *stream;
static int stream_tried;
static void sdl_out(const s16 *s, u32 frames) {
    if (!stream_tried) {
        stream_tried = 1;
        if (video_headless() || getenv("PS2_SPU2_NOAUDIO")) return;
        SDL_AudioSpec spec = { SDL_AUDIO_S16LE, 2, 48000 };
        if (SDL_InitSubSystem(SDL_INIT_AUDIO)) stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (stream) { SDL_ResumeAudioStreamDevice(stream); LOG("[spu2] sound out through SDL at 48 kHz"); }
        else LOG("[spu2] no audio device: %s", SDL_GetError());
    }
    if (!stream) return;
    /* the IOP follows the EE clock; keep at most about 0.2 s queued and drop the rest */
    if (SDL_GetAudioStreamQueued(stream) > 48000 * 4 / 5) return;
    SDL_PutAudioStreamData(stream, s, (int)frames * 4);
}
#endif

/* ------------------------------------------------------------------------------- the chip */
/* the interpolation table in the chip (psx-spx "4-Point Gaussian Interpolation"; the SPU2 has the PS1's), as RecompOne's Spu.cs
   lists it (MIT, see NOTICE) */
static const s16 gauss[512] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 3, 3,
    3, 4, 4, 5, 5, 6, 7, 7, 8, 9, 9, 10, 11, 12, 13, 14,
    15, 16, 17, 18, 19, 21, 22, 24, 25, 27, 28, 30, 32, 33, 35, 37,
    39, 41, 44, 46, 48, 51, 53, 56, 58, 61, 64, 67, 70, 73, 77, 80,
    84, 87, 91, 95, 99, 103, 107, 111, 116, 120, 125, 130, 135, 140, 145, 150,
    156, 161, 167, 173, 179, 186, 192, 199, 205, 212, 219, 227, 234, 242, 250, 257,
    266, 274, 283, 291, 300, 309, 319, 328, 338, 348, 358, 369, 379, 390, 401, 412,
    424, 436, 448, 460, 473, 485, 498, 512, 525, 539, 553, 567, 582, 597, 612, 627,
    643, 659, 675, 692, 708, 726, 743, 761, 779, 797, 816, 835, 854, 874, 894, 914,
    935, 956, 977, 999, 1020, 1043, 1066, 1089, 1112, 1136, 1160, 1184, 1209, 1234, 1260, 1286,
    1312, 1339, 1366, 1394, 1422, 1450, 1479, 1508, 1537, 1567, 1598, 1628, 1660, 1691, 1723, 1756,
    1789, 1822, 1856, 1890, 1924, 1959, 1995, 2031, 2067, 2104, 2141, 2179, 2217, 2256, 2295, 2334,
    2374, 2415, 2456, 2497, 2539, 2582, 2624, 2668, 2712, 2756, 2801, 2846, 2892, 2938, 2985, 3032,
    3079, 3128, 3176, 3225, 3275, 3325, 3376, 3427, 3479, 3531, 3584, 3637, 3691, 3745, 3799, 3855,
    3910, 3967, 4023, 4081, 4138, 4197, 4255, 4315, 4374, 4435, 4495, 4557, 4619, 4681, 4744, 4807,
    4871, 4935, 5000, 5065, 5131, 5197, 5264, 5332, 5399, 5468, 5536, 5606, 5676, 5746, 5817, 5888,
    5959, 6032, 6104, 6177, 6251, 6325, 6400, 6475, 6550, 6626, 6702, 6779, 6856, 6934, 7012, 7091,
    7170, 7249, 7329, 7409, 7490, 7571, 7653, 7735, 7817, 7900, 7983, 8066, 8150, 8234, 8319, 8404,
    8489, 8575, 8661, 8748, 8834, 8922, 9009, 9097, 9185, 9273, 9362, 9451, 9541, 9630, 9720, 9811,
    9901, 9992, 10083, 10174, 10266, 10358, 10450, 10542, 10635, 10727, 10820, 10913, 11007, 11100, 11194, 11288,
    11382, 11476, 11571, 11665, 11760, 11855, 11950, 12045, 12140, 12236, 12331, 12427, 12522, 12618, 12714, 12809,
    12905, 13001, 13097, 13193, 13289, 13385, 13481, 13577, 13673, 13769, 13865, 13961, 14056, 14152, 14248, 14343,
    14439, 14534, 14630, 14725, 14820, 14915, 15010, 15104, 15199, 15293, 15387, 15481, 15575, 15669, 15762, 15855,
    15948, 16041, 16133, 16226, 16317, 16409, 16500, 16592, 16682, 16773, 16863, 16953, 17042, 17131, 17220, 17308,
    17396, 17484, 17571, 17658, 17744, 17830, 17916, 18001, 18086, 18170, 18254, 18337, 18420, 18502, 18584, 18665,
    18746, 18826, 18905, 18985, 19063, 19141, 19219, 19295, 19372, 19447, 19522, 19597, 19671, 19744, 19816, 19888,
    19959, 20030, 20100, 20169, 20238, 20306, 20373, 20439, 20505, 20570, 20634, 20698, 20760, 20822, 20884, 20944,
    21004, 21063, 21121, 21178, 21235, 21290, 21345, 21399, 21452, 21505, 21556, 21607, 21657, 21706, 21754, 21801,
    21848, 21893, 21938, 21982, 22025, 22066, 22107, 22148, 22187, 22225, 22262, 22299, 22334, 22369, 22402, 22435,
    22467, 22498, 22527, 22556, 22584, 22611, 22637, 22662, 22686, 22709, 22731, 22752, 22772, 22791, 22809, 22826,
    22842, 22857, 22872, 22885, 22897, 22908, 22918, 22927, 22935, 22942, 22948, 22953, 22957, 22960, 22962, 22963,
};
/* the voice's sample at position: the current sample and the three before it, weighted by the fraction's top 8 bits */
static s32 interpolate(const Voice *v, u32 position) {
    const u32 i = position >> 12, f = (position >> 4) & 0xFFu;
    const s32 s0 = v->buffer[i], s1 = i > 0 ? v->buffer[i - 1] : v->hist[2], s2 = i > 1 ? v->buffer[i - 2] : v->hist[1 + i],
              s3 = i > 2 ? v->buffer[i - 3] : v->hist[i];
    return (gauss[0xFF - f] * s3 >> 15) + (gauss[0x1FF - f] * s2 >> 15) + (gauss[0x100 + f] * s1 >> 15) + (gauss[f] * s0 >> 15);
}

static void check_irq(u32 address, u32 words) {
    for (int i = 0; i < 2; i++) {
        Core *k = &cores[i];
        if (!(k->attr & 0x40u) || k->irq) continue;
        if (((k->irqa - address) & RAM_MASK) >= words) continue;
        k->irq = 1;
        iop_hw_raise(SPU_LINE);
    }
}

static void decode_block(Voice *v, s16 *out) {
    static const int filter_k[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };
    const u32 at = v->next & RAM_MASK;
    const u16 header = ram[at];
    const int shift = header & 0xF, filter = ((header >> 4) & 0xF) < 4 ? (header >> 4) & 0xF : 4;
    const unsigned flags = header >> 8;
    for (int i = 0; i < 28; ++i) {
        const u16 word = ram[(at + 1 + (u32)i / 4) & RAM_MASK];
        s32 sample = (s16)(((word >> ((i & 3) * 4)) & 0xF) << 12) >> shift;
        sample += (v->s1 * filter_k[filter][0] + v->s2 * filter_k[filter][1] + 32) >> 6;
        sample = clampi(sample, -32768, 32767);
        v->s2 = v->s1;
        v->s1 = sample;
        out[i] = (s16)sample;
    }
    const int which = out == v->buffer ? 0 : 1;
    v->block[which] = at;
    v->block_end[which] = (flags & 1u) != 0;
    if ((flags & 4u) && !v->lsax_written) v->lsax = at;
    v->next = (flags & 1u) ? v->lsax : ((at + 8) & RAM_MASK);
}

static void key_on(Voice *v) {
    v->key_on = 0;
    v->lsax_written = 0;
    v->end = 0;
    v->next = v->ssa;
    v->s1 = v->s2 = 0;
    v->position = 0;
    memset(v->hist, 0, sizeof v->hist);
    v->phase = P_ATTACK;
    v->env = (Envelope){ 0, 0 };
    decode_block(v, v->buffer);
    decode_block(v, v->buffer + 28);
    check_irq(v->block[0], 8);
}

static void update_envelope(Voice *v) {
    Envelope *e = &v->env;
    switch (v->phase) {
    case P_ATTACK:
        env_step(e, (v->adsr1 >> 8) & 0x7F, 0, (v->adsr1 & 0x8000u) != 0);
        if (e->level >= 0x7FFF) v->phase = P_DECAY;
        break;
    case P_DECAY:
        env_step(e, ((v->adsr1 >> 4) & 0xF) << 2, 1, 1);
        if (e->level <= ((v->adsr1 & 0xF) + 1) * 0x800) v->phase = P_SUSTAIN;
        break;
    case P_SUSTAIN:
        env_step(e, (v->adsr2 >> 6) & 0x7F, (v->adsr2 & 0x4000u) != 0, (v->adsr2 & 0x8000u) != 0);
        break;
    case P_RELEASE:
        env_step(e, (v->adsr2 & 0x1F) << 2, 1, (v->adsr2 & 0x20u) != 0);
        if (e->level <= 0) v->phase = P_OFF;
        break;
    default: break;
    }
}

static s32 volume(u16 reg, Envelope *e) {
    if (!(reg & 0x8000u)) return (s16)(reg << 1);
    env_step(e, reg & 0x7F, (reg & 0x2000u) != 0, (reg & 0x4000u) != 0);
    return e->level;
}

/* where a core sends its sound: VMIXL/R dry, VMIXEL/ER into the reverb, MMIX bits for the voices and the
   stream input; the reverb only while ATTR bit 7 is set */
typedef struct Routing { u32 dry[2], wet[2]; int input_wet[2]; int reverb; } Routing;
static Routing routing(const Core *k) {
#define PAIR(off) ((u32)k->regs[(off) >> 1] | (u32)(k->regs[((off) + 2) >> 1] & 0xFFu) << 16)
    const u16 mmix = k->regs[0x198 >> 1];
    Routing r = { { 0, 0 }, { 0, 0 }, { 0, 0 }, 0 };
    r.reverb = (k->attr & 0x80u) != 0;
    r.dry[0] = PAIR(0x188);
    r.dry[1] = PAIR(0x190);
    if (r.reverb) {
        r.wet[0] = (mmix & 0x200u) ? PAIR(0x18C) : 0;
        r.wet[1] = (mmix & 0x100u) ? PAIR(0x194) : 0;
        r.input_wet[0] = (mmix & 0x20u) != 0;
        r.input_wet[1] = (mmix & 0x10u) != 0;
    }
#undef PAIR
    return r;
}

/* the noise generator (psx-spx "SPU Noise Generator"); its state in two unused register words */
#define NOISE_LEVEL 0x3D0
#define NOISE_TIMER 0x3D2
static void run_noise(Core *k, s16 *out) {
    const unsigned clock = (k->attr >> 8) & 0x3Fu, step = 4 + (clock & 3u), reload = 0x20000u >> (clock >> 2);
    u16 level = k->regs[NOISE_LEVEL >> 1];
    s32 timer = (s32)((u32)k->regs[NOISE_TIMER >> 1] | (u32)k->regs[(NOISE_TIMER + 2) >> 1] << 16);
    if (timer > (s32)reload) timer = (s32)reload;
    for (unsigned n = 0; n < BATCH; ++n) {
        timer -= (s32)step;
        if (timer < 0) {
            const unsigned parity = ((level >> 15) ^ (level >> 12) ^ (level >> 11) ^ (level >> 10) ^ 1u) & 1u;
            level = (u16)(level << 1 | parity);
            timer += (s32)reload;
            if (timer < 0) timer += (s32)reload;
        }
        out[n] = (s16)level;
    }
    k->regs[NOISE_LEVEL >> 1] = level;
    k->regs[NOISE_TIMER >> 1] = (u16)timer;
    k->regs[(NOISE_TIMER + 2) >> 1] = (u16)((u32)timer >> 16);
}

static void render_voice(Voice *v, unsigned voice, const Routing *route, s32 (*dry)[2], s32 (*wet)[2], s16 *raw, const s16 *noise) {
    if (v->key_on) key_on(v);
    const u32 bit = 1u << voice;
    const u32 step = v->pitch < 0x3FFFu ? v->pitch : 0x3FFFu;
    const int sweep_l = (v->voll & 0x8000u) != 0, sweep_r = (v->volr & 0x8000u) != 0;
    const s32 fixed_l = (s16)(v->voll << 1), fixed_r = (s16)(v->volr << 1);
    u32 position = v->position;
    for (unsigned n = 0; n < BATCH; ++n) {
        /* a stopped voice is silent but reads on at its pitch: NAX, ENDX and IRQA go on (ps2-native-recomp 886ee56, NOTICE) */
        const int stopped = v->phase == P_OFF;
        if (stopped && !step) break;
        const s32 sample = stopped ? 0 : noise ? noise[n] : interpolate(v, position);
        position += step;
        while ((position >> 12) >= 28) {
            position -= 28u << 12;
            memcpy(v->hist, v->buffer + 25, sizeof v->hist);
            memmove(v->buffer, v->buffer + 28, 28 * sizeof(s16));
            if (v->block_end[0]) {
                v->end = 1;
                if (!stopped && !((ram[v->block[0] & RAM_MASK] >> 8) & 2u)) { v->phase = P_RELEASE; v->env.level = 0; }
            }
            v->block[0] = v->block[1];
            v->block_end[0] = v->block_end[1];
            v->position = position;
            check_irq(v->block[0], 8);
            decode_block(v, v->buffer + 28);
        }
        if (stopped) continue;
        update_envelope(v);
        const s32 out = sample * v->env.level >> 15;
        if (raw) raw[n] = clamp16(out);
        const s32 l = out * (sweep_l ? volume(v->voll, &v->vol[0]) : fixed_l) >> 15;
        const s32 r = out * (sweep_r ? volume(v->volr, &v->vol[1]) : fixed_r) >> 15;
        if (route->dry[0] & bit) dry[n][0] += l;
        if (route->dry[1] & bit) dry[n][1] += r;
        if (route->wet[0] & bit) wet[n][0] += l;
        if (route->wet[1] & bit) wet[n][1] += r;
    }
    v->position = position;
}

static void feed_input(int core) {
    Core *k = &cores[core];
    while (k->t_count && k->input_count + 256 <= INPUT_FRAMES) {
        Transfer *t = &k->transfers[k->t_head];
        const u32 chunk = t->bytes < 1024 ? t->bytes : 1024;
        const u32 frames = chunk / 4 ? chunk / 4 : 1;
        u8 src[1024];
        for (u32 i = 0; i < chunk; ++i) src[i] = *iop_ram_ptr(t->madr + i);
        for (u32 i = 0; i < frames; ++i) {
            s16 l, r;
            if (core == 0 && spdif_out == 0x100u) { memcpy(&l, src + i * 4, 2); memcpy(&r, src + i * 4 + 2, 2); }   /* S/PDIF bypass:
                                                       interleaved stereo, not two halves (Play! 8ecdab9, NOTICE) */
            else { memcpy(&l, src + i * 2, 2); memcpy(&r, src + chunk / 2 + i * 2, 2); }
            const u32 slot = (k->input_read + k->input_count + i) % INPUT_FRAMES;
            k->input[slot][0] = l;
            k->input[slot][1] = r;
            ram[input_base[core] + slot] = (u16)l;
            ram[input_base[core] + 0x200 + slot] = (u16)r;
        }
        k->input_count += frames;
        stats.adma_bytes += chunk;
        t->madr += chunk;
        t->bytes -= chunk;
        /* the channel's address register moves on with each piece taken (libsd's BlockTransStatus reads it) */
        if (t->channel >= 0 && k->t_count == 1) iop_hw_dma_progress((unsigned)t->channel, t->madr);
        if (!t->bytes) {
            const int channel = t->channel;
            k->t_head = (k->t_head + 1) % 64;
            k->t_count--;
            if (channel >= 0) iop_schedule(iop_now() + 32, (IopJob){ IOP_JOB_DMA_DONE, (u32)channel, 0, 0, 0 });
        }
    }
}

static void render_input(int core, const Routing *route, s32 *dry, s32 *wet, s16 *raw_l, s16 *raw_r) {
    Core *k = &cores[core];
    if (!k->input_count) return;
    const u32 slot = k->input_read;
    check_irq(input_base[core] + slot, 1);
    *raw_l = k->input[slot][0];
    *raw_r = k->input[slot][1];
    const s32 l = k->input[slot][0] * (s16)k->bvol[0] >> 15, r = k->input[slot][1] * (s16)k->bvol[1] >> 15;
    dry[0] += l;
    dry[1] += r;
    if (route->input_wet[0]) wet[0] += l;
    if (route->input_wet[1]) wet[1] += r;
    k->input_read = (k->input_read + 1) % INPUT_FRAMES;
    --k->input_count;
}

static s32 master(u16 reg) { return reg & 0x8000u ? 0x7FFF : (s16)(reg << 1); }

/* The reverb (psx-spx "SPU Reverb"): a ring from ESA to EEA, same-side and cross reflections, four combs, two
   all-pass filters; one step per two output samples; register places as the original read them from libsd's
   presets (22 addresses from 0x2e4, 10 volumes kept at 0x3e4 of the register array). */
enum { R_APF1_SIZE, R_APF2_SIZE, R_SAME_L_DST, R_SAME_R_DST, R_COMB1_L, R_COMB1_R, R_COMB2_L, R_COMB2_R, R_SAME_L_SRC, R_SAME_R_SRC,
       R_DIFF_L_DST, R_DIFF_R_DST, R_COMB3_L, R_COMB3_R, R_COMB4_L, R_COMB4_R, R_DIFF_L_SRC, R_DIFF_R_SRC, R_APF1_L_DST, R_APF1_R_DST,
       R_APF2_L_DST, R_APF2_R_DST };
enum { V_IIR, V_COMB1, V_COMB2, V_COMB3, V_COMB4, V_WALL, V_APF1, V_APF2, V_IN_L, V_IN_R };
static s32 mul15(s32 sample, u16 vol) { return sample * (s16)vol >> 15; }

typedef struct RevCtx { u32 start; u64 size, at; } RevCtx;
static u16 *cell(const RevCtx *x, u32 offset, int adjust) { return &ram[x->start + (x->at + offset + x->size + (u64)(s64)adjust) % x->size]; }
static void reflect(const RevCtx *x, const u16 *vol, s32 input, u32 source, u32 target) {
    const s32 before = (s16)*cell(x, target, -1);
    const s32 sum = input + mul15((s16)*cell(x, source, 0), vol[V_WALL]) - before;
    *cell(x, target, 0) = (u16)clamp16(mul15(sum, vol[V_IIR]) + before);
}
static s32 side(const RevCtx *x, const u16 *vol, const u32 *address, unsigned c1, unsigned c2, unsigned c3, unsigned c4, unsigned apf1, unsigned apf2) {
    s32 o = mul15((s16)*cell(x, address[c1], 0), vol[V_COMB1]) + mul15((s16)*cell(x, address[c2], 0), vol[V_COMB2]) +
            mul15((s16)*cell(x, address[c3], 0), vol[V_COMB3]) + mul15((s16)*cell(x, address[c4], 0), vol[V_COMB4]);
    o = clamp16(o);
    const u32 back1 = address[R_APF1_SIZE], back2 = address[R_APF2_SIZE];
    const s32 d1 = (s16)*cell(x, address[apf1] + (u32)x->size - back1 % (u32)x->size, 0);
    o = clamp16(o - mul15(d1, vol[V_APF1]));
    *cell(x, address[apf1], 0) = (u16)o;
    o = clamp16(mul15(o, vol[V_APF1]) + d1);
    const s32 d2 = (s16)*cell(x, address[apf2] + (u32)x->size - back2 % (u32)x->size, 0);
    o = clamp16(o - mul15(d2, vol[V_APF2]));
    *cell(x, address[apf2], 0) = (u16)o;
    return clamp16(mul15(o, vol[V_APF2]) + d2);
}
static void run_reverb(Core *k, u64 step_base, s32 (*in)[2], s32 (*out)[2], s32 *last) {
#define REG32(off) ((u32)k->regs[(off) >> 1] << 16 | k->regs[((off) + 2) >> 1])
    const u32 start = REG32(0x2E0) & RAM_MASK, end = (((u32)k->regs[0x33C >> 1] << 16) | 0xFFFFu) & RAM_MASK;
    const u64 size = end >= start ? end - start + 1u : 0u;
    if (size < 64) { for (unsigned n = 0; n < BATCH; ++n) out[n][0] = out[n][1] = 0; return; }
    u32 address[22];
    for (unsigned i = 0; i < 22; ++i) address[i] = REG32(0x2E4 + i * 4);
#undef REG32
    const u16 *vol = &k->regs[0x3E4 >> 1];
    for (unsigned t = 0; t < BATCH / 2; ++t) {
        const RevCtx x = { start, size, (step_base + t) % size };
        /* the reverb's input saturates too, for the same reason */
        const s32 in_l = mul15((clamp16(in[t * 2][0]) + clamp16(in[t * 2 + 1][0])) / 2, vol[V_IN_L]),
                  in_r = mul15((clamp16(in[t * 2][1]) + clamp16(in[t * 2 + 1][1])) / 2, vol[V_IN_R]);
        reflect(&x, vol, in_l, address[R_SAME_L_SRC], address[R_SAME_L_DST]);
        reflect(&x, vol, in_r, address[R_SAME_R_SRC], address[R_SAME_R_DST]);
        reflect(&x, vol, in_l, address[R_DIFF_R_SRC], address[R_DIFF_L_DST]);
        reflect(&x, vol, in_r, address[R_DIFF_L_SRC], address[R_DIFF_R_DST]);
        const s32 left = side(&x, vol, address, R_COMB1_L, R_COMB2_L, R_COMB3_L, R_COMB4_L, R_APF1_L_DST, R_APF2_L_DST);
        const s32 right = side(&x, vol, address, R_COMB1_R, R_COMB2_R, R_COMB3_R, R_COMB4_R, R_APF1_R_DST, R_APF2_R_DST);
        out[t * 2][0] = (last[0] + left) / 2;
        out[t * 2][1] = (last[1] + right) / 2;
        out[t * 2 + 1][0] = left;
        out[t * 2 + 1][1] = right;
        last[0] = left;
        last[1] = right;
    }
}

/* each core streams into fixed rings in sound memory (input, voices 1 and 3, dry and wet sums); games use
   IRQA on them as a clock */
static void write_rings(int core, s16 (*rings)[BATCH]) {
    const u32 pos = (u32)(next_tick / (BATCH * CYCLES_PER_SAMPLE) % (RING_WORDS / BATCH) * BATCH);
    for (u32 r = 0; r < 8; ++r) {
        const u32 at = (r < 4 ? 0u : 0x1000u) + (u32)core * 0x800u + (r & 3u) * RING_WORDS + pos;
        for (unsigned n = 0; n < BATCH; ++n) ram[at + n] = (u16)rings[r][n];
        check_irq(at, BATCH);
    }
}

static void tick(void) {
    s16 out[BATCH * 2];
    static s32 sum[2][BATCH][2], wet[2][BATCH][2], echo[2][BATCH][2];
    static s16 rings[2][8][BATCH];
    static s32 last_echo[2][2];
    memset(sum, 0, sizeof sum); memset(wet, 0, sizeof wet); memset(echo, 0, sizeof echo); memset(rings, 0, sizeof rings);
    for (int c = 0; c < 2; ++c) {
        const Routing route = routing(&cores[c]);
        s16 noise[BATCH];
        run_noise(&cores[c], noise);
        const u32 non = cores[c].regs[0x184 >> 1] | (u32)(cores[c].regs[0x186 >> 1] & 0xFFu) << 16;
        for (int i = 0; i < 24; ++i) {
            Voice *v = &cores[c].voices[i];
            if (!v->key_on && v->phase == P_OFF && !v->pitch) continue;
            render_voice(v, (unsigned)i, &route, sum[c], wet[c], i == 1 ? rings[c][2] : i == 3 ? rings[c][3] : NULL, (non >> i) & 1u ? noise : NULL);
        }
        for (unsigned n = 0; n < BATCH; ++n) { rings[c][4][n] = clamp16(sum[c][n][0]); rings[c][5][n] = clamp16(sum[c][n][1]); }
        s16 unused[2];
        for (unsigned n = 0; n < BATCH; ++n)
            render_input(c, &route, sum[c][n], wet[c][n], c ? &unused[0] : &rings[0][0][n], c ? &unused[1] : &rings[0][1][n]);
        if (route.reverb) {
            run_reverb(&cores[c], next_tick / (2 * CYCLES_PER_SAMPLE), wet[c], echo[c], last_echo[c]);
            for (unsigned n = 0; n < BATCH; ++n) {
                rings[c][6][n] = clamp16(wet[c][n][0]);
                rings[c][7][n] = clamp16(wet[c][n][1]);
                sum[c][n][0] += echo[c][n][0] * master(cores[c].evol[0]) >> 15;
                sum[c][n][1] += echo[c][n][1] * master(cores[c].evol[1]) >> 15;
            }
        }
    }
    for (unsigned n = 0; n < BATCH; ++n) {
        s32 mix[2] = { 0, 0 };
        for (int c = 0; c < 2; ++c) {
            /* a core's mix saturates to 16 bits before its master volume; without it a loud mix overflowed the product and wrapped
               from full positive to full negative, a crackle (ps2-native-recomp b2c77cb, NOTICE) */
            const s32 l = clamp16(sum[c][n][0]) * master(cores[c].mvol[0]) >> 15, r = clamp16(sum[c][n][1]) * master(cores[c].mvol[1]) >> 15;
            if (!c) { rings[1][0][n] = clamp16(l); rings[1][1][n] = clamp16(r); }
            mix[0] += l;
            mix[1] += r;
        }
        out[n * 2] = clamp16(mix[0]);
        out[n * 2 + 1] = clamp16(mix[1]);
        for (int ch = 0; ch < 2; ch++) {
            const s32 a = out[n * 2 + ch] < 0 ? -out[n * 2 + ch] : out[n * 2 + ch];
            if ((u32)a > stats.peak) stats.peak = (u32)a;
            stats.sum_squares += (double)out[n * 2 + ch] * out[n * 2 + ch];
        }
    }
    stats.frames += BATCH;
    write_rings(0, rings[0]);
    write_rings(1, rings[1]);
    wav_write(out, BATCH);
#ifndef SPU2_NO_SDL
    sdl_out(out, BATCH);
#endif
    if (g_spu2_sink) g_spu2_sink(out, BATCH);
    feed_input(0);
    feed_input(1);
    next_tick += BATCH * CYCLES_PER_SAMPLE;
    iop_schedule(next_tick, (IopJob){ IOP_JOB_SPU_TICK, 0, 0, 0, 0 });
}
static void tick_job(const IopJob *j) { (void)j; tick(); }

/* the chip ticks from the first register access on */
static void keep_ticking(void) {
    if (tick_pending) return;
    tick_pending = 1;
    next_tick = iop_now() + BATCH * CYCLES_PER_SAMPLE;
    iop_schedule(next_tick, (IopJob){ IOP_JOB_SPU_TICK, 0, 0, 0, 0 });
}

static u32 set_hi(u32 address, u32 v) { return ((v & 0xFu) << 16) | (address & 0xFFFFu); }
static u32 set_lo(u32 address, u32 v) { return (address & 0xF0000u) | (v & 0xFFFFu); }

static u32 read_voice(Core *k, u32 off) {
    if (off < 0x180u) {
        const Voice *v = &k->voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0: return v->voll;
        case 0x2: return v->volr;
        case 0x4: return v->pitch;
        case 0x6: return v->adsr1;
        case 0x8: return v->adsr2;
        case 0xA: return (u32)v->env.level;
        case 0xC: return (u32)v->vol[0].level;
        default: return (u32)v->vol[1].level;
        }
    }
    const Voice *v = &k->voices[(off - 0x1C0u) / 12];
    const u32 nax = (v->block[0] + 1 + (v->position >> 14)) & RAM_MASK;
    switch ((off - 0x1C0u) % 12) {
    case 0: return v->ssa >> 16;
    case 2: return v->ssa & 0xFFFFu;
    case 4: return v->lsax >> 16;
    case 6: return v->lsax & 0xFFFFu;
    case 8: return nax >> 16;
    default: return nax & 0xFFFFu;
    }
}

static void write_voice(Core *k, u32 off, u32 value) {
    if (off < 0x180u) {
        Voice *v = &k->voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0: v->voll = (u16)value; if (!(value & 0x8000u)) v->vol[0].level = (s16)(value << 1); break;
        case 0x2: v->volr = (u16)value; if (!(value & 0x8000u)) v->vol[1].level = (s16)(value << 1); break;
        case 0x4: v->pitch = (u16)value; break;
        case 0x6: v->adsr1 = (u16)value; break;
        case 0x8: v->adsr2 = (u16)value; break;
        case 0xA: v->env.level = (s16)value; break;
        default: break;
        }
        return;
    }
    Voice *v = &k->voices[(off - 0x1C0u) / 12];
    switch ((off - 0x1C0u) % 12) {
    case 0: v->ssa = set_hi(v->ssa, value); break;
    case 2: v->ssa = set_lo(v->ssa, value); break;
    case 4: v->lsax = set_hi(v->lsax, value); v->lsax_written = 1; break;
    case 6: v->lsax = set_lo(v->lsax, value); v->lsax_written = 1; break;
    case 8: v->next = set_hi(v->next, value); break;
    default: v->next = set_lo(v->next, value); break;
    }
}

/* a key on takes effect at once (ENDX/ENVX/NAX start over), as the original does by default */
static void key(Core *k, u32 mask, int on) {
    for (int i = 0; i < 24; ++i) {
        if (!(mask & (1u << i))) continue;
        Voice *v = &k->voices[i];
        if (on) {
            v->key_on = 1; key_on(v); stats.key_ons++;
            static int trace = -1;
            if (trace < 0) trace = getenv("PS2_SPU2_TRACE") != NULL;
            if (trace) {
                const Routing r = routing(k);
                LOG("[spu2] key on core %d voice %d ssa %05x pitch %04x adsr %04x %04x vol %04x %04x | attr %04x mvol %04x %04x dry %06x %06x",
                    (int)(k - cores), i, v->ssa, v->pitch, v->adsr1, v->adsr2, v->voll, v->volr, k->attr, k->mvol[0], k->mvol[1], r.dry[0], r.dry[1]);
            }
        }
        else {
            if (v->key_on) v->key_on = 0;
            else if (v->phase != P_OFF) v->phase = P_RELEASE;
            stats.key_offs++;
        }
    }
}

static u32 read_core(int core, u32 off) {
    Core *k = &cores[core];
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) return read_voice(k, off);
    switch (off) {
    case 0x19A: return k->attr;
    case 0x19C: return k->irqa >> 16;
    case 0x19E: return k->irqa & 0xFFFFu;
    case 0x1A8: return k->tsa >> 16;
    case 0x1AA: return k->tsa & 0xFFFFu;
    case 0x1B0: return k->admas;
    case 0x340: case 0x342: {
        u32 endx = 0;
        for (int i = 0; i < 24; ++i) if (k->voices[i].end) endx |= 1u << i;
        return off == 0x340 ? endx & 0xFFFFu : endx >> 16;
    }
    case 0x344:
        /* right after the core is enabled the ready bit stays clear for a few reads */
        if (k->statx_settling) { --k->statx_settling; return 0; }
        return 0x80u;
    default: return k->regs[off >> 1];
    }
}

static void write_core(int core, u32 off, u32 value) {
    Core *k = &cores[core];
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) { write_voice(k, off, value); return; }
    k->regs[off >> 1] = (u16)value;
    switch (off) {
    case 0x19A:
        if ((value & 0x8000u) && !(k->attr & 0x8000u)) k->statx_settling = 16;
        k->attr = (u16)value;
        if (!(value & 0x40u)) k->irq = 0;
        break;
    case 0x19C: k->irqa = set_hi(k->irqa, value); break;
    case 0x19E: k->irqa = set_lo(k->irqa, value); break;
    case 0x1A0: key(k, value, 1); break;
    case 0x1A2: key(k, value << 16, 1); break;
    case 0x1A4: key(k, value, 0); break;
    case 0x1A6: key(k, value << 16, 0); break;
    case 0x1A8: k->tsa = set_hi(k->tsa, value); break;
    case 0x1AA: k->tsa = set_lo(k->tsa, value); break;
    case 0x1AC:
        check_irq(k->tsa, 1);
        ram[k->tsa] = (u16)value;
        k->tsa = (k->tsa + 1) & RAM_MASK;
        stats.upload_bytes += 2;
        break;
    case 0x1B0:
        k->admas = (u16)value;
        if (!value) k->input_count = k->input_read = 0;
        break;
    case 0x340: for (int i = 0; i < 16; ++i) k->voices[i].end = 0; break;
    case 0x342: for (int i = 16; i < 24; ++i) k->voices[i].end = 0; break;
    default: break;
    }
}

static u16 *master_reg(int core, u32 off) {
    Core *k = &cores[core];
    switch (off) {
    case 0x0: return &k->mvol[0];
    case 0x2: return &k->mvol[1];
    case 0x4: return &k->evol[0];
    case 0x6: return &k->evol[1];
    case 0x8: return &k->avol[0];
    case 0xA: return &k->avol[1];
    case 0xC: return &k->bvol[0];
    case 0xE: return &k->bvol[1];
    case 0x10: case 0x12: case 0x14: case 0x16: case 0x18: case 0x1A: case 0x1C: case 0x1E: case 0x20: case 0x22: case 0x24: case 0x26:
        return &k->regs[(0x3E0 >> 1) + (off - 0x10) / 2];
    default: return NULL;
    }
}

static u32 read_global(u32 off) {
    switch (off) {
    case 0x7C0: return spdif_out;
    case 0x7C2: return (cores[0].irq ? 4u : 0u) | (cores[1].irq ? 8u : 0u);
    case 0x7C6: return spdif_mode;
    case 0x7C8: return spdif_media;
    default: return 0;
    }
}
static void write_global(u32 off, u32 value) {
    switch (off) {
    case 0x7C0: spdif_out = (u16)value; break;
    case 0x7C6: spdif_mode = (u16)value; break;
    case 0x7C8: spdif_media = (u16)value; break;
    default: break;
    }
}

/* -------------------------------------------------------------------------------- interface */
void spu2_reset(void) {
    iop_register_job(IOP_JOB_SPU_TICK, tick_job);
    if (!ram) ram = calloc(RAM_WORDS, sizeof(u16));
    memset(ram, 0, RAM_WORDS * sizeof(u16));
    memset(cores, 0, sizeof cores);
    for (int c = 0; c < 2; c++) {
        Core *k = &cores[c];
        k->irqa = 0x800u;
        k->mvol[0] = k->mvol[1] = 0x3FFF;
        k->bvol[0] = k->bvol[1] = 0x7FFF;
        k->avol[0] = k->avol[1] = 0x7FFF;
    }
    spdif_out = spdif_mode = spdif_media = 0;
    next_tick = 0;
    tick_pending = 0;
    memset(&stats, 0, sizeof stats);
    const char *path = getenv("PS2_SPU2_WAV");
    if (path && *path && !wav) {
        wav = ant_wav_open(path, 48000, 2, 0);
        if (wav) { atexit(spu2_close); LOG("[spu2] writing the sound to %s", path); }
        else LOG("[spu2] can't write %s", path);
    }
}

u16 *spu2_ram(void) { return ram; }

u32 spu2_read(u32 a, unsigned size) {
    keep_ticking();
    const u32 off = a & 0x7FEu;
    u32 value = 0;
    if (off < 0x760u) value = read_core((off & 0x400u) ? 1 : 0, off & 0x3FEu);
    else if (off < 0x7B0u) { const u16 *reg = master_reg((int)((off - 0x760u) / 0x28), (off - 0x760u) % 0x28); if (reg) value = *reg; }
    else value = read_global(off);
    if (size == 4) value |= spu2_read(a + 2, 2) << 16;
    return value;
}

void spu2_write(u32 a, u32 v, unsigned size) {
    keep_ticking();
    if (size == 4) { spu2_write(a, v & 0xFFFFu, 2); spu2_write(a + 2, v >> 16, 2); return; }
    const u32 off = a & 0x7FEu;
    v &= 0xFFFFu;
    if (off < 0x760u) write_core((off & 0x400u) ? 1 : 0, off & 0x3FEu, v);
    else if (off < 0x7B0u) { u16 *reg = master_reg((int)((off - 0x760u) / 0x28), (off - 0x760u) % 0x28); if (reg) *reg = (u16)v; }
    else write_global(off, v);
}

/* a stream starts into an empty input buffer at the next half boundary of the ring, with silence before it */
static void align_input(Core *k) {
    const u32 pos = (u32)(next_tick / (BATCH * CYCLES_PER_SAMPLE) % (RING_WORDS / BATCH) * BATCH);
    const u32 silence = INPUT_FRAMES / 2 - pos % (INPUT_FRAMES / 2);
    k->input_read = pos;
    for (u32 i = 0; i < silence; ++i) k->input[(pos + i) % INPUT_FRAMES][0] = k->input[(pos + i) % INPUT_FRAMES][1] = 0;
    k->input_count = silence;
}

void spu2_dma(int core, u32 madr, u32 words, int to_spu, int channel) {
    keep_ticking();
    Core *k = &cores[core];
    if (to_spu && (k->admas & (1u << core))) {
        if (!k->input_count && !k->t_count) align_input(k);
        if (k->t_count < 64) {
            k->transfers[(k->t_head + k->t_count) % 64] = (Transfer){ madr, words * 4, channel };
            k->t_count++;
        }
        feed_input(core);
        return;
    }
    const u32 halfwords = words * 2;
    if (to_spu) check_irq(k->tsa, halfwords);
    for (u32 i = 0; i < halfwords; ++i) {
        u16 *spu = &ram[(k->tsa + i) & RAM_MASK];
        u8 *iop = iop_ram_ptr(madr + i * 2);
        if (to_spu) memcpy(spu, iop, 2); else memcpy(iop, spu, 2);
    }
    k->tsa = (k->tsa + halfwords) & RAM_MASK;
    if (to_spu) stats.upload_bytes += words * 4;
    if (channel >= 0) iop_schedule(iop_now() + 64 + words / 4, (IopJob){ IOP_JOB_DMA_DONE, (u32)channel, 0, 0, 0 });
}

void spu2_dma_stop(int core) { cores[core].t_count = 0; }
