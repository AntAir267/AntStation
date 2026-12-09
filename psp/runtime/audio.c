/* sceAudio and SAS: the game's mixer output goes to one SDL stream per channel. Blocking calls keep
   to the 44.1 kHz clock of the guest, as the PSP's DMA does. */
#define _GNU_SOURCE
#include "kernel.h"
#include <SDL3/SDL.h>
#include <stdlib.h>
extern int g_headless;
int g_no_audio;
u64 g_underruns, g_played;
#define NCH 9                   /* 8 channels and the Output2 channel */
static struct { u32 samples, fmt; u64 free_at; int used; s32 vl, vr; SDL_AudioStream *st; } ch[NCH];
static SDL_AudioDeviceID dev;
static s16 *mixbuf; static int mixcap;

static int audio_up(void) {
    static int tried;
    if ((g_headless && !genv("AUDIO_TEST")) || g_test || g_no_audio) return 0;
    if (tried) return dev != 0;
    tried = 1;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { LOG("SDL audio: %s", SDL_GetError()); return 0; }
    SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
    dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (!dev) LOG("SDL audio device: %s", SDL_GetError());
    return dev != 0;
}
static void play(int n, const s16 *src, u32 samples, int mono, s32 vl, s32 vr) {
    /* test aid: <prefix>WAV=path keeps raw stereo s16 of everything played, tagged by channel */
    static FILE *wav; static int winit;
    if (!winit) { winit = 1; const char *e = genv("WAV"); if (e) wav = fopen(e, "wb"); }
    if (wav) {
        u32 hdr[2] = {(u32)n, samples}; fwrite(hdr, 4, 2, wav);
        if (!mono) fwrite(src, 4, samples, wav);
        else for (u32 i = 0; i < samples; i++) { s16 p[2] = {src[i], src[i]}; fwrite(p, 2, 2, wav); }
    }
    if (!audio_up()) return;
    if (!ch[n].st) {
        SDL_AudioSpec spec = {SDL_AUDIO_S16, 2, 44100};
        ch[n].st = SDL_CreateAudioStream(&spec, &spec);
        SDL_BindAudioStream(dev, ch[n].st);
    }
    if ((int)samples * 2 > mixcap) { mixcap = samples * 2; mixbuf = realloc(mixbuf, mixcap * 2); }
    for (u32 i = 0; i < samples; i++) {
        int l = mono ? src[i] : src[i * 2], r = mono ? src[i] : src[i * 2 + 1];
        l = l * vl >> 15; r = r * vr >> 15;
        mixbuf[i * 2] = l < -32768 ? -32768 : l > 32767 ? 32767 : l;
        mixbuf[i * 2 + 1] = r < -32768 ? -32768 : r > 32767 ? 32767 : r;
    }
    if (SDL_GetAudioStreamQueued(ch[n].st) == 0) {
        /* ran dry (or just starting): a short silence rebuilds the cushion instead of stuttering on */
        static char zero[8192 * 2];
        g_underruns++;
        SDL_PutAudioStreamData(ch[n].st, zero, sizeof zero);
    }
    SDL_PutAudioStreamData(ch[n].st, mixbuf, samples * 4);
    g_played++;
}
/* A PSP's channel queues ahead of the DMA. Here: keep about two buffers queued in the output stream, since a
   busy game thread can hold the sound thread back for many milliseconds (nothing preempts it). The wait follows
   what the device has really played, so it can't drift. Without an output (tests), the clock paces it. */
static void block_for(CPU *c, int n, u64 *free_at, u32 samples) {
    if (ch[n].st && audio_up()) {
        int bytes = (int)samples * 4, lead = bytes * 2 < 8192 * 2 ? 8192 * 2 : bytes * 2;
        for (;;) {
            int q = SDL_GetAudioStreamQueued(ch[n].st);
            if (q <= lead) break;
            k_delay_cur((u64)(q - lead) * 1000000 / 4 / 44100 + 200, 0);
        }
        return;
    }
    u64 now = k_now(), dur = (u64)samples * 1000000 / 44100;
    if (*free_at > now) k_delay_cur(*free_at - now, 0);
    now = k_now();
    *free_at = (*free_at > now ? *free_at : now) + dur;
}
void hle_sceAudioChReserve(CPU *c) {
    int n = (s32)A0;
    if (n < 0) { for (n = 0; n < 8 && ch[n].used; n++); if (n == 8) { V0 = 0x80260005; return; } }
    if (n >= 8) { V0 = 0x80260002; return; }
    if (ch[n].used) { V0 = 0x80260003; return; }
    ch[n].used = 1; ch[n].samples = A1; ch[n].fmt = A2; ch[n].vl = ch[n].vr = 0x8000; V0 = n;
}
void hle_sceAudioChRelease(CPU *c) {
    if (A0 >= 8) { V0 = 0x80260002; return; }
    ch[A0].used = 0;
    if (ch[A0].st) SDL_ClearAudioStream(ch[A0].st);
    V0 = 0;
}
void hle_sceAudioSetChannelDataLen(CPU *c) { if (A0 < 8) ch[A0].samples = A1; V0 = 0; }
void hle_sceAudioChangeChannelConfig(CPU *c) { if (A0 < 8) ch[A0].fmt = A1; V0 = 0; }
void hle_sceAudioChangeChannelVolume(CPU *c) { if (A0 < 8) { ch[A0].vl = A1; ch[A0].vr = A2; } V0 = 0; }
/* Samples of a channel not yet heard. With sound on, block_for keeps the SDL stream a cushion ahead and never moves
   free_at, so the answer is what the stream still holds plus the device's own buffer. Games take their song clock
   from this (Rock Band Unplugged f_08a35de8: samples written minus rest, over the rate [verified: translated code]);
   answering 0 there put the clock ahead of the sound by the whole queue. */
static u32 rest_frames(u32 n) {
    static int devframes = -1;
    if (devframes < 0) { SDL_AudioSpec s; int f = 0; devframes = dev && SDL_GetAudioDeviceFormat(dev, &s, &f) ? f : 0; }
    int q = ch[n].st ? SDL_GetAudioStreamQueued(ch[n].st) : 0;
    /* an empty stream answers 0: the games wait for 0 when they stop a sound (Rock Band 0x088d5330, 0x089b6548) */
    return q > 0 ? (u32)(q / 4) + (u32)devframes : 0;
}
void hle_sceAudioGetChannelRestLength(CPU *c) {
    u64 now = k_now();
    u32 clock = A0 < 8 && ch[A0].free_at > now ? (u32)((ch[A0].free_at - now) * 44100 / 1000000) : 0;
    u32 rest = A0 < 8 && ch[A0].st && audio_up() && !genv("AUDIO_REST_OLD") ? rest_frames(A0) : clock;
    if (genv("AUDIO_REST_LOG") && A0 < 8) {
        static u64 last;
        if (now - last > 1000000) { last = now; LOG("audio rest ch%u: answered %u, queued+device %u (%.1f ms)", (unsigned)A0, rest,
            ch[A0].st && audio_up() ? rest_frames(A0) : 0, (ch[A0].st && audio_up() ? rest_frames(A0) : 0) * 1000.0 / 44100); }
    }
    V0 = rest;
}
static void output(CPU *c, u32 chan, u32 buf, s32 vl, s32 vr) {
    if (chan >= 8) { V0 = 0x80260002; return; }
    u32 n = ch[chan].samples;
    block_for(c, chan, &ch[chan].free_at, n);
    if (buf) play(chan, HP(buf), n, ch[chan].fmt == 0x10, vl, vr);
    c->r[2] = n;
}
void hle_sceAudioOutputBlocking(CPU *c) { output(c, A0, A2, A1, A1); }
void hle_sceAudioOutputPannedBlocking(CPU *c) { output(c, A0, A3, A1, A2); }
void hle_sceAudioOutputPanned(CPU *c) {
    u32 n = A0 & 7; u64 now = k_now();
    if (ch[n].free_at > now) { V0 = 0x80260006; return; }
    ch[n].free_at = now + (u64)ch[n].samples * 1000000 / 44100;
    if (A3) play(n, HP(A3), ch[n].samples, ch[n].fmt == 0x10, A1, A2);
    V0 = ch[n].samples;
}
static u32 o2_samples; static u64 o2_free;
void hle_sceAudioOutput2Reserve(CPU *c) { o2_samples = A0; V0 = 0; }
void hle_sceAudioOutput2Release(CPU *c) { V0 = 0; }
void hle_sceAudioOutput2ChangeLength(CPU *c) { o2_samples = A0; V0 = 0; }
void hle_sceAudioOutput2OutputBlocking(CPU *c) {
    u32 vol = A0, buf = A1, n = o2_samples;
    block_for(c, 8, &o2_free, n);
    if (buf) play(8, HP(buf), n, 0, vol, vol);
    c->r[2] = n;
}

/* ---- SAS: 32 voices of PSP ADPCM with envelopes, mixed into the game's buffer */
enum { A_INC, A_DEC, A_BENT, A_EXPDEC, A_EXPINC, A_DIRECT };
enum { E_ATT, E_DEC, E_SUS, E_REL, E_OFF };
#define HMAX 0x40000000
typedef struct Voice {
    int on, paused, ended;
    u32 addr, blocks, block, loop_block; int loop, loop_next, vag_end;
    int hist1, hist2; s16 buf[28]; int cur;
    int s0, s1; u32 frac; int started;
    u32 pitch; int vl, vr, el, er;
    int estate; s32 h;
    u32 rate[4]; int mode[4]; s32 sl;
    u32 noise; int is_noise;
} Voice;
static Voice V[32];
static u32 sas_grain = 256, sas_mode, sas_end;
static const s8 vag_f[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
static void vag_block(Voice *v) {
    if (v->block >= v->blocks) { v->vag_end = 1; return; }
    const u8 *p = HP(v->addr + v->block * 16);
    int pred = p[0] >> 4, shift = p[0] & 15, flags = p[1];
    if (pred > 4) pred = 0;
    if (flags == 7) { v->vag_end = 1; return; }
    if (flags == 6) v->loop_block = v->block;
    else if (flags == 3 && v->loop) v->loop_next = 1;
    int c0 = vag_f[pred][0], c1 = vag_f[pred][1], h1 = v->hist1, h2 = v->hist2;
    for (int i = 0; i < 28; i++) {
        int nib = p[2 + i / 2] >> ((i & 1) * 4);
        int s = (s16)((nib & 15) << 12) >> shift;
        s += (h1 * c0 + h2 * c1) >> 6;
        s = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
        v->buf[i] = s; h2 = h1; h1 = s;
    }
    v->hist1 = h1; v->hist2 = h2; v->cur = 0;
    v->block++;
    if (v->block == v->blocks && !v->loop_next) v->vag_end = 1;
}
static int vag_next(Voice *v) {
    if (v->cur >= 28) {
        if (v->vag_end) return 0;
        if (v->loop_next) { v->block = v->loop_block; v->loop_next = 0; }
        vag_block(v);
        if (v->cur >= 28) return 0;
    }
    return v->buf[v->cur++];
}
static void walk(Voice *v, int st) {
    u32 r = v->rate[st];
    s64 h = v->h;
    switch (v->mode[st]) {
    case A_INC: h += r; break;
    case A_DEC: h -= r; break;
    case A_BENT: h += h < 0x30000000 ? r : r / 4; break;
    case A_EXPDEC: h -= (h * r) >> 31; break;
    case A_EXPINC: h += h < 0x30000000 ? r : r / 4; break;
    default: h = r; break;
    }
    v->h = h < 0 ? 0 : h > 0x7fffffff ? 0x7fffffff : (s32)h;
}
static void env_step(Voice *v) {
    switch (v->estate) {
    case E_ATT: walk(v, E_ATT); if (v->h >= HMAX) { v->h = HMAX; v->estate = E_DEC; } break;
    case E_DEC: walk(v, E_DEC); if (v->h <= v->sl) { v->h = v->sl; v->estate = E_SUS; } break;
    case E_SUS: walk(v, E_SUS); if (v->h <= 0 && v->mode[E_SUS] != A_INC) { v->h = 0; v->estate = E_REL; } else if (v->h > HMAX) v->h = HMAX; break;
    case E_REL: walk(v, E_REL); if (v->h <= 0) { v->h = 0; v->estate = E_OFF; } break;
    }
}
static void sas_mix(s32 *mix, u32 n) {
    for (int i = 0; i < 32; i++) {
        Voice *v = &V[i];
        if (!v->on || v->paused) continue;
        for (u32 k = 0; k < n; k++) {
            if (v->estate == E_OFF) { v->on = 0; sas_end |= 1u << i; break; }
            int s;
            if (v->is_noise) {
                v->noise = v->noise * 1103515245u + 12345u;
                s = (s16)(v->noise >> 16);
            } else {
                while (v->frac >= 0x1000 || !v->started) {
                    v->s0 = v->s1; v->s1 = vag_next(v);
                    if (!v->started) { v->started = 1; continue; }
                    v->frac -= 0x1000;
                }
                s = v->s0 + (((v->s1 - v->s0) * (int)v->frac) >> 12);
                v->frac += v->pitch;
                if (v->vag_end && v->cur >= 28 && !v->loop_next) {
                    v->on = 0; v->estate = E_OFF; sas_end |= 1u << i;
                    break;
                }
            }
            env_step(v);
            s = (int)(((s64)s * (v->h >> 15)) >> 15);
            mix[k * 2] += (s * v->vl) >> 12;
            mix[k * 2 + 1] += (s * v->vr) >> 12;
        }
    }
}
static s32 *sas_tmp; static u32 sas_tmp_n;
static void sas_core(u32 out, int keep, s32 lvol, s32 rvol) {
    u32 n = sas_grain;
    if (n > sas_tmp_n) { sas_tmp_n = n; sas_tmp = realloc(sas_tmp, n * 8); }
    memset(sas_tmp, 0, n * 8);
    sas_mix(sas_tmp, n);
    s16 *o = HP(out);
    for (u32 k = 0; k < n * 2; k++) {
        int s = sas_tmp[k];
        if (keep) s = (k & 1 ? (o[k] * rvol) : (o[k] * lvol)) / 0x1000 + s;
        o[k] = s < -32768 ? -32768 : s > 32767 ? 32767 : s;
    }
}
/* The PSP mixes on its media engine and the caller waits: that wait is when lower priority threads run, and the
   game's music thread depends on it to refill the buffer the mixer hands over in the middle of each block. */
static void sas_wait(CPU *c) { k_delay_cur(240, 0); c->r[2] = 0; }
void hle___sceSasInit(CPU *c) { memset(V, 0, sizeof V); sas_grain = A1; sas_mode = A3; sas_end = 0xffffffffu; V0 = 0; }
void hle___sceSasCore(CPU *c) { sas_core(A1, 0, 0, 0); sas_wait(c); }
void hle___sceSasCoreWithMix(CPU *c) { sas_core(A1, 1, A2, A3); sas_wait(c); }
void hle___sceSasGetEndFlag(CPU *c) { V0 = sas_end; }
void hle___sceSasGetGrain(CPU *c) { V0 = sas_grain; }
void hle___sceSasSetGrain(CPU *c) { sas_grain = A1; V0 = 0; }
void hle___sceSasGetOutputmode(CPU *c) { V0 = sas_mode; }
void hle___sceSasSetOutputmode(CPU *c) { sas_mode = A1; V0 = 0; }
#define VOICE Voice *v = A1 < 32 ? &V[A1] : NULL; if (!v) { V0 = 0x80420010; return; }
void hle___sceSasSetVoice(CPU *c) {
    VOICE;
    v->addr = A2; v->blocks = A3 / 16; v->loop = A4; v->is_noise = 0;
    v->block = 0; v->loop_block = 0; v->loop_next = 0; v->vag_end = 0; v->cur = 28; v->hist1 = v->hist2 = 0;
    V0 = 0;
}
void hle___sceSasSetNoise(CPU *c) { VOICE; v->is_noise = 1; v->noise = 12345; V0 = 0; }
void hle___sceSasSetVolume(CPU *c) { VOICE; if ((s32)A4 || (s32)A5) { static int once; if (!once++) LOG("sas effect send voice %u: %d %d", A1, (s32)A4, (s32)A5); } v->vl = (s32)A2; v->vr = (s32)A3; v->el = (s32)A4; v->er = (s32)A5; V0 = 0; }
void hle___sceSasSetPitch(CPU *c) { VOICE; v->pitch = A2; V0 = 0; }
void hle___sceSasSetKeyOn(CPU *c) {
    VOICE;
    v->on = 1; v->paused = 0; v->estate = E_ATT; v->h = 0; v->frac = 0; v->started = 0; v->s0 = v->s1 = 0;
    v->block = 0; v->loop_next = 0; v->vag_end = 0; v->cur = 28; v->hist1 = v->hist2 = 0;
    sas_end &= ~(1u << A1);
    V0 = 0;
}
void hle___sceSasSetKeyOff(CPU *c) { VOICE; if (v->on) v->estate = E_REL; V0 = 0; }
void hle___sceSasSetPause(CPU *c) {
    for (int i = 0; i < 32; i++) if (A1 & (1u << i)) V[i].paused = A2 != 0;
    V0 = 0;
}
void hle___sceSasGetPauseFlag(CPU *c) { u32 m = 0; for (int i = 0; i < 32; i++) if (V[i].paused) m |= 1u << i; V0 = m; }
void hle___sceSasSetADSR(CPU *c) {
    VOICE;
    if (A2 & 1) v->rate[E_ATT] = A3;
    if (A2 & 2) v->rate[E_DEC] = A4;
    if (A2 & 4) v->rate[E_SUS] = A5;
    if (A2 & 8) v->rate[E_REL] = A6;
    V0 = 0;
}
void hle___sceSasSetADSRmode(CPU *c) {
    VOICE;
    if (A2 & 1) v->mode[E_ATT] = A3;
    if (A2 & 2) v->mode[E_DEC] = A4;
    if (A2 & 4) v->mode[E_SUS] = A5;
    if (A2 & 8) v->mode[E_REL] = A6;
    V0 = 0;
}
void hle___sceSasSetSL(CPU *c) { VOICE; v->sl = (s32)A2; V0 = 0; }
static int simple_rate(int n) { n &= 0x7f; if (n == 0x7f) return 0; int r = ((7 - (n & 3)) << 26) >> (n >> 2); return r ? r : 1; }
void hle___sceSasSetSimpleADSR(CPU *c) {
    VOICE;
    u32 e1 = A2, e2 = A3;
    v->mode[E_ATT] = (e1 & 0x8000) ? A_BENT : A_INC;
    v->rate[E_ATT] = simple_rate(e1 >> 8);
    int d = (e1 >> 4) & 15;
    v->mode[E_DEC] = A_EXPDEC; v->rate[E_DEC] = d ? 0x80000000u >> d : 0x7fffffff;
    v->sl = ((e1 & 15) + 1) << 26;
    static const int st[4] = {A_INC, A_DEC, A_BENT, A_EXPDEC};
    v->mode[E_SUS] = st[(e2 >> 14) & 3]; v->rate[E_SUS] = simple_rate(e2 >> 6);
    int rl = e2 & 31;
    if (e2 & 0x20) { v->mode[E_REL] = A_EXPDEC; v->rate[E_REL] = rl == 31 ? 0 : rl ? 0x80000000u >> rl : 0x7fffffff; }
    else { v->mode[E_REL] = A_DEC; v->rate[E_REL] = rl == 31 ? 0 : rl == 30 ? 0x40000000 : rl == 29 ? 1 : 0x10000000 >> rl; }
    V0 = 0;
}
void hle___sceSasGetEnvelopeHeight(CPU *c) { VOICE; V0 = v->h; }
void hle___sceSasGetAllEnvelopeHeights(CPU *c) { for (int i = 0; i < 32; i++) WR32(A1 + i * 4, V[i].h); V0 = 0; }
/* reverb is not mixed yet: the game's effect sends are ignored */
static void revlog(const char *w, u32 a, u32 b) { static u32 last[4][2]; int i = w[0] == 'T' ? 0 : w[0] == 'P' ? 1 : w[0] == 'E' ? 2 : 3; if (last[i][0] != a + 1 || last[i][1] != b + 1) { last[i][0] = a + 1; last[i][1] = b + 1; LOG("sas rev %s %#x %#x", w, a, b); } }
void hle___sceSasRevType(CPU *c) { revlog("Type", A1, 0); V0 = 0; }
void hle___sceSasRevParam(CPU *c) { revlog("Param", A1, A2); V0 = 0; }
void hle___sceSasRevEVOL(CPU *c) { revlog("EVOL", A1, A2); V0 = 0; }
void hle___sceSasRevVON(CPU *c) { revlog("VON", A1, A2); V0 = 0; }
