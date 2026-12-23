/* Native PSS movie player, in place of the game's libmpeg/IPU path.

   The game plays a movie with 0x13f910(manager, index) -> 0x143370(player), which starts a
   decode thread on Sony's libmpeg (IPU). We take over at 0x143370 (hooks.c): this file reads the
   same .PSS from the disc image, decodes the MPEG-2 video with libavcodec and the audio itself,
   and shows the frames full-size. The game's player flags stay its interface: 0x100 running,
   0x200 first picture shown, 0x400 = the game asks to stop (skip), 0x800 = finished
   [verified: decompile of the decode thread 0x143810 and 0x143370].

   PSS = MPEG-2 program stream. Video: stream 0xE0, MPEG-2 640x448 30 fps. Audio: private stream 1
   (0xBD), 4-byte substream header (ff a0 00 00), first packet starts with "SShd" (size 0x18: type 1
   = 16-bit little-endian PCM, 48000 Hz, 2 channels, interleave 0x200) and "SSbd" + size; then
   0x200-byte left and right blocks alternate [verified: LOGO.PSS bytes; the byte order verified
   2026-12-22: TXR0's first three movies step 117-298 between left samples read little-endian,
   ~19,500 read big-endian (noise); F&F's movies are the same]. */
#define _GNU_SOURCE
#include <string.h>
#include <pthread.h>
#include <SDL3/SDL.h>
#include <libavcodec/avcodec.h>
#include "kernel.h"
#include "iop.h"
#include "video.h"
#include "movie.h"

#define QFRAMES 8
static struct {
    int active, stop, eof;
    u32 player;                       /* EE address of the game's player object (flags at +0) */
    u32 lsn, size;
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    u8 *rgba[QFRAMES];
    int q_head, q_count, w, h;
    u64 start_us, shown;
    SDL_AudioStream *audio;
} M = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static FILE *iso;

/* ----------------------------------------------------------------------------- audio */
typedef struct Aud { int header_done, rate, ch, inter; u8 buf[0x2000]; int n; } Aud;

static void audio_out(Aud *a, const u8 *p, int len) {
    while (len > 0) {
        int take = (int)sizeof a->buf - a->n < len ? (int)sizeof a->buf - a->n : len;
        memcpy(a->buf + a->n, p, take); a->n += take; p += take; len -= take;
        int frame = a->inter * a->ch;
        while (a->n >= frame) {
            s16 pcm[0x200 * 2];
            int ns = a->inter / 2;
            for (int i = 0; i < ns; i++)
                for (int c = 0; c < a->ch && c < 2; c++) {
                    const u8 *s = a->buf + c * a->inter + i * 2;
                    pcm[i * 2 + c] = (s16)(s[1] << 8 | s[0]);
                }
            if (a->ch == 1) for (int i = 0; i < ns; i++) pcm[i * 2 + 1] = pcm[i * 2];
            if (M.audio) {
                while (!M.stop && SDL_GetAudioStreamQueued(M.audio) > a->rate * 4 / 2) SDL_Delay(5);   /* keep about 0.5 s queued */
                SDL_PutAudioStreamData(M.audio, pcm, ns * 4);
            }
            memmove(a->buf, a->buf + frame, a->n - frame); a->n -= frame;
        }
    }
}

static void audio_packet(Aud *a, const u8 *p, int len) {
    if (len < 4) return;
    p += 4; len -= 4;                                     /* substream header */
    if (!a->header_done && len >= 8 && !memcmp(p, "SShd", 4)) {
        u32 hs; memcpy(&hs, p + 4, 4);
        u32 type, rate, ch, inter;
        memcpy(&type, p + 8, 4); memcpy(&rate, p + 12, 4); memcpy(&ch, p + 16, 4); memcpy(&inter, p + 20, 4);
        if (type != 1) LOG("movie: audio type %u not supported (only 16-bit PCM)", type);
        a->rate = rate; a->ch = ch; a->inter = inter > 0x200 ? 0x200 : inter;
        p += 8 + hs; len -= 8 + hs;
        if (len >= 8 && !memcmp(p, "SSbd", 4)) { p += 8; len -= 8; }
        a->header_done = type == 1 ? 1 : -1;
        if (a->header_done == 1 && !video_headless()) {
            SDL_AudioSpec spec = { SDL_AUDIO_S16LE, 2, (int)rate };
            if (SDL_InitSubSystem(SDL_INIT_AUDIO))
                M.audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
            if (M.audio) SDL_ResumeAudioStreamDevice(M.audio);
            else LOG("movie: no audio device: %s", SDL_GetError());
        }
    }
    if (a->header_done == 1 && len > 0) audio_out(a, p, len);
}

/* ----------------------------------------------------------------------------- video */
/* YUV 4:2:0 (MPEG-2, BT.601 limited range) to RGBA, in place of libswscale (not on every PC). */
static void yuv420_to_rgba(const AVFrame *f, u8 *dst) {
    for (int y = 0; y < f->height; y++) {
        const u8 *Y = f->data[0] + y * f->linesize[0];
        const u8 *U = f->data[1] + (y >> 1) * f->linesize[1];
        const u8 *V = f->data[2] + (y >> 1) * f->linesize[2];
        u8 *o = dst + (size_t)y * f->width * 4;
        for (int x = 0; x < f->width; x++) {
            int c = (Y[x] - 16) * 298, d = U[x >> 1] - 128, e = V[x >> 1] - 128;
            int r = (c + 409 * e + 128) >> 8, g = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;
            o[x * 4 + 0] = (u8)(r < 0 ? 0 : r > 255 ? 255 : r);
            o[x * 4 + 1] = (u8)(g < 0 ? 0 : g > 255 ? 255 : g);
            o[x * 4 + 2] = (u8)(b < 0 ? 0 : b > 255 ? 255 : b);
            o[x * 4 + 3] = 255;
        }
    }
}

static void push_frame(AVFrame *f) {
    pthread_mutex_lock(&M.mu);
    while (M.q_count == QFRAMES && !M.stop) pthread_cond_wait(&M.cv, &M.mu);
    if (M.stop) { pthread_mutex_unlock(&M.mu); return; }
    int slot = (M.q_head + M.q_count) % QFRAMES;
    pthread_mutex_unlock(&M.mu);
    if (!M.rgba[slot] || M.w != f->width || M.h != f->height) {
        M.w = f->width; M.h = f->height;
        for (int i = 0; i < QFRAMES; i++) { free(M.rgba[i]); M.rgba[i] = malloc((size_t)M.w * M.h * 4); }
    }
    if (f->format != AV_PIX_FMT_YUV420P) { LOG("movie: pixel format %d not handled", f->format); return; }
    yuv420_to_rgba(f, M.rgba[slot]);
    pthread_mutex_lock(&M.mu);
    M.q_count++;
    pthread_mutex_unlock(&M.mu);
}

static void *decode_thread(void *arg) {
    (void)arg;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    avcodec_open2(ctx, codec, NULL);
    AVCodecParserContext *parser = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frm = av_frame_alloc();
    Aud aud = { 0 };
    u64 pos = (u64)M.lsn * 2048, end = pos + M.size;
    static u8 buf[0x20000];
    int have = 0;
    while (!M.stop) {
        /* refill */
        if (have < 0x10000 && pos < end) {
            u32 want = (u32)(sizeof buf - have);
            if (want > end - pos) want = (u32)(end - pos);
            fseeko(iso, (off_t)pos, SEEK_SET);
            size_t got = fread(buf + have, 1, want, iso);
            have += (int)got; pos += got;
            if (!got) pos = end;
        }
        if (have < 6) break;
        /* find a start code */
        int i = 0;
        while (i + 3 < have && !(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1)) i++;
        if (i + 6 > have) { memmove(buf, buf + i, have - i); have -= i; if (pos >= end) break; continue; }
        u8 sid = buf[i + 3];
        int plen;
        if (sid == 0xba) plen = 14 + (buf[i + 13] & 7);
        else if (sid == 0xb9) { memmove(buf, buf + i + 4, have - i - 4); have -= i + 4; break; }   /* program end */
        else plen = 6 + (buf[i + 4] << 8 | buf[i + 5]);
        if (i + plen > have) { memmove(buf, buf + i, have - i); have -= i; if (pos >= end) break; continue; }
        const u8 *p = buf + i;
        if (sid == 0xe0 || sid == 0xbd) {
            int hl = p[8];
            const u8 *pay = p + 9 + hl;
            int n = plen - 9 - hl;
            if (sid == 0xbd) audio_packet(&aud, pay, n);
            else {
                while (n > 0 && !M.stop) {
                    u8 *out; int outn;
                    int used = av_parser_parse2(parser, ctx, &out, &outn, pay, n, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
                    pay += used; n -= used;
                    if (outn) {
                        pkt->data = out; pkt->size = outn;
                        if (avcodec_send_packet(ctx, pkt) == 0)
                            while (avcodec_receive_frame(ctx, frm) == 0) push_frame(frm);
                    }
                }
            }
        }
        memmove(buf, buf + i + plen, have - i - plen);
        have -= i + plen;
    }
    avcodec_send_packet(ctx, NULL);
    while (!M.stop && avcodec_receive_frame(ctx, frm) == 0) push_frame(frm);
    pthread_mutex_lock(&M.mu); M.eof = 1; pthread_mutex_unlock(&M.mu);
    av_frame_free(&frm); av_packet_free(&pkt); av_parser_close(parser); avcodec_free_context(&ctx);
    return NULL;
}

/* ----------------------------------------------------------------------------- control */
static void set_flags(u32 or_bits, u32 keep_mask) {
    u32 f = RDF32(M.player);
    WRF32(M.player, (f & keep_mask) | or_bits);
}

int g_skip_movies;                  /* --skip-movies (tests): every movie ends at once */

int movie_start(u32 player, const char *path) {
    if (M.active) movie_stop_now();
    if (g_skip_movies) { LOG("movie: %s skipped (--skip-movies)", path); WRF32(player, (RDF32(player) & 0x1f) | 0x800); return 1; }
    if (!iso) { iso = fopen(cd_image_path(), "rb"); if (!iso) { LOG("movie: can't open the disc image"); return 0; } }
    if (cd_find(path, &M.lsn, &M.size) != 0) { LOG("movie: %s not found", path); return 0; }
    M.player = player; M.stop = 0; M.eof = 0; M.q_head = M.q_count = 0; M.shown = 0;
    M.start_us = 0;
    M.active = 1;
    set_flags(0x100, 0x1f);                     /* running */
    pthread_create(&M.th, NULL, decode_thread, NULL);
    LOG("movie: playing %s (lsn %u, %u bytes)", path, M.lsn, M.size);
    return 1;
}

static void finish(void) {
    pthread_mutex_lock(&M.mu); M.stop = 1; pthread_cond_broadcast(&M.cv); pthread_mutex_unlock(&M.mu);
    pthread_join(M.th, NULL);
    if (M.audio) { SDL_DestroyAudioStream(M.audio); M.audio = NULL; }
    M.active = 0;
    set_flags(0x800, 0x1f);                     /* finished */
    LOG("movie: finished after %llu frames", (unsigned long long)M.shown);
}

void movie_stop_now(void) { if (M.active) finish(); }

int movie_active(void) { return M.active; }

/* Main thread, every VBLANK: show the frame that is due; end on EOF or the game's stop flag. */
void movie_vsync(void) {
    if (!M.active) return;
    if (RDF32(M.player) & 0x400) { LOG("movie: skipped"); finish(); return; }
    u64 now = k_now_us();
    pthread_mutex_lock(&M.mu);
    int avail = M.q_count, eof = M.eof;
    pthread_mutex_unlock(&M.mu);
    if (!M.start_us) { if (!avail && !eof) return; M.start_us = now; }
    u64 due = (now - M.start_us) * 30 / 1000000 + 1;      /* frames that should be on screen by now (30 fps) */
    const u8 *show = NULL;
    while (M.shown < due && avail) {
        show = M.rgba[M.q_head];
        M.shown++;
        if (M.shown < due && avail > 1) {                  /* behind: drop this one */
            pthread_mutex_lock(&M.mu); M.q_head = (M.q_head + 1) % QFRAMES; M.q_count--; avail = M.q_count; pthread_cond_signal(&M.cv); pthread_mutex_unlock(&M.mu);
            show = NULL;
            continue;
        }
        video_present_rgba(show, M.w, M.h);
        if (M.shown == 1) set_flags(0x300, 0x1f);          /* first picture shown */
        pthread_mutex_lock(&M.mu); M.q_head = (M.q_head + 1) % QFRAMES; M.q_count--; avail = M.q_count; pthread_cond_signal(&M.cv); pthread_mutex_unlock(&M.mu);
        break;
    }
    if (eof && !avail) finish();
}
