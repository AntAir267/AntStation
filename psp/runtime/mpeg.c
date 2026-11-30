/* sceMpeg: PSMF movies. Whatever the game reads into the ring is taken out at once and demuxed here;
   video goes through FFmpeg's H.264 decoder into the buffer the game names, audio through ATRAC3+. */
#define _GNU_SOURCE
#include "kernel.h"
#include "vk.h"
#include <libavcodec/avcodec.h>
#include <stdlib.h>
enum { MPEG_NO_DATA = 0x80618001u };
typedef struct Q { u8 *d; size_t n, cap, rd; } Q;
static Q vq, aq;
typedef struct { size_t at; s64 pts; } Mark;
static Mark vmarks[4096]; static int nv, vhead; static s64 apts = -1; static s64 next_apts;
static u32 rb_addr, rb_packets, rb_cb, rb_arg, rb_size, rb_data;
static AVCodecContext *vctx, *actx; static AVPacket *pkt; static AVFrame *frame;
static u8 *au_v; static size_t au_vn, au_vcap; static u8 *au_a; static int au_an;
static s64 last_vpts;
/* A press skips any movie. The reader thread counts packets to the stream's end and the player stops when
   the ring is empty after that, so saying each read succeeded without keeping anything ends it cleanly. */
static int g_playing, g_skip;
/* streams the game registered (sceMpegRegistStream type 0 = AVC, 1 = ATRAC3+); -1 = none registered yet, keep all */
static int reg_video = -1, reg_audio = -1;
/* Stream sizes from PSMF headers (QueryStreamSize) and the bytes put so far: at the end of the data the last access
   unit has no type-9 NAL after it and is handed out whole. A game may query the next movie's header before the
   current one plays (Burnout Legends: start.pmf, then startB.pmf), and the query names no handle, so the last few
   sizes are kept and the stream ends when the bytes put reach one of them exactly [verified by its chat: run r5]. */
static u64 sizes[8]; static int nsizes;
static u64 bytes_put, end_base;   /* a game may chain movies in one stream (Burnout: start.pmf then startB.pmf, then
                                     startB again to loop) [verified by its chat: run r8], so each end re-bases the count */
static int stream_complete(void) {
    u64 b = bytes_put - end_base;
    for (int i = 0; i < 8; i++) if (sizes[i] && b >= sizes[i] && b < sizes[i] + 2048) return 1;
    return 0;
}
int mpeg_playing(void) { return g_playing && !g_skip; }
static void q_reset(void);
void mpeg_skip(void) { g_skip = 1; q_reset(); }
static void q_add(Q *q, const u8 *p, size_t n) {
    if (q->n + n > q->cap) {
        if (q->rd) { memmove(q->d, q->d + q->rd, q->n - q->rd); q->n -= q->rd; for (int i = vhead; i < nv && q == &vq; i++) vmarks[i].at -= q->rd; q->rd = 0; }
        if (q->n + n > q->cap) { q->cap = (q->n + n) * 2; q->d = realloc(q->d, q->cap); }
    }
    memcpy(q->d + q->n, p, n); q->n += n;
}
static void q_reset(void) { vq.n = vq.rd = 0; aq.n = aq.rd = 0; nv = vhead = 0; apts = -1; next_apts = 0; last_vpts = 0; }
static s64 rd_pts(const u8 *p) { return ((s64)(p[0] >> 1 & 7) << 30) | (p[1] << 22) | ((p[2] >> 1) << 15) | (p[3] << 7) | (p[4] >> 1); }
static void demux(const u8 *s, int len) {
    int o = 0;
    while (o + 6 <= len) {
        if (s[o] || s[o + 1] || s[o + 2] != 1) { o++; continue; }
        int id = s[o + 3];
        if (id == 0xba) { o += 14 + (s[o + 13] & 7); continue; }
        int plen = s[o + 4] << 8 | s[o + 5];
        if (id == 0xe0 || id == 0xbd) {
            const u8 *h = s + o + 6;
            int hl = h[2], has = h[1] & 0x80;
            const u8 *pay = h + 3 + hl; int n = plen - 3 - hl;
            s64 pts = has ? rd_pts(h + 3) : -1;
            if (id == 0xe0 && reg_video == 0) { o += 6 + plen; continue; }
            if (id == 0xbd && reg_audio == 0) { o += 6 + plen; continue; }
            if (id == 0xe0) {
                if (pts >= 0 && nv < 4096) { vmarks[nv].at = vq.n; vmarks[nv].pts = pts; nv++; }
                q_add(&vq, pay, n);
            } else {
                if (pts >= 0 && apts < 0) apts = pts;
                q_add(&aq, pay + 4, n - 4);
            }
        }
        o += 6 + plen;
    }
}
void hle_sceMpegInit(CPU *c) { V0 = 0; }
void hle_sceMpegFinish(CPU *c) { TRACE("mpeg Finish"); V0 = 0; }
void hle_sceMpegQueryMemSize(CPU *c) { V0 = 0x10000; }
void hle_sceMpegRingbufferQueryMemSize(CPU *c) { V0 = A0 * 2152; }
void hle_sceMpegRingbufferConstruct(CPU *c) {
    u32 r = A0, packets = A1, data = A2, cb = A4, arg = A5;
    WR32(r, packets); WR32(r + 4, 0); WR32(r + 8, 0); WR32(r + 12, packets); WR32(r + 16, 2048);
    WR32(r + 20, data); WR32(r + 24, cb); WR32(r + 28, arg); WR32(r + 32, data + packets * 2048); WR32(r + 36, 0); WR32(r + 40, 0);
    TRACE("mpeg RingbufferConstruct ring %#x packets %u (bytes_put was %llu)", r, packets, (unsigned long long)bytes_put);
    bytes_put = end_base = 0;
    rb_addr = r; rb_packets = packets; rb_cb = cb; rb_arg = arg; rb_data = data; rb_size = A3;
    V0 = 0;
}
void hle_sceMpegRingbufferDestruct(CPU *c) { TRACE("mpeg RingbufferDestruct %#x", A0); V0 = 0; }
void hle_sceMpegCreate(CPU *c) {
    TRACE("mpeg Create %#x ring %#x (bytes_put was %llu)", A0, A3, (unsigned long long)bytes_put);
    q_reset(); reg_video = reg_audio = -1; bytes_put = end_base = 0;
    g_playing = 1; g_skip = 0;
    if (!vctx) {
        const AVCodec *cd = avcodec_find_decoder(AV_CODEC_ID_H264);
        vctx = avcodec_alloc_context3(cd); vctx->thread_count = 1;
        if (avcodec_open2(vctx, cd, NULL) < 0) LOG("H.264 open failed");
        pkt = av_packet_alloc(); frame = av_frame_alloc();
    } else avcodec_flush_buffers(vctx);
    avcodec_free_context(&actx);
    V0 = 0;
}
void hle_sceMpegDelete(CPU *c) { TRACE("mpeg Delete %#x (bytes_put %llu)", A0, (unsigned long long)bytes_put); q_reset(); g_playing = 0; g_skip = 0; V0 = 0; }
void hle_sceMpegQueryStreamOffset(CPU *c) {
    const u8 *h = HP(A1);
    if (memcmp(h, "PSMF", 4)) { WR32(A2, 0); V0 = 0x806101fe; return; }
    WR32(A2, h[8] << 24 | h[9] << 16 | h[10] << 8 | h[11]); V0 = 0;
}
void hle_sceMpegQueryStreamSize(CPU *c) {
    const u8 *h = HP(A0);
    u32 s = h[12] << 24 | h[13] << 16 | h[14] << 8 | h[15];
    WR32(A1, s); if (s) sizes[nsizes++ & 7] = s; TRACE("mpeg QueryStreamSize %#x -> %u", A0, s); V0 = 0;
}
/* A PSP demuxes only registered streams; data of the others is dropped, so it never holds ring packets. Burnout
   Legends registers only the video and plays the sound from a separate .at3: keeping its audio made the ring look
   32 packets short at the movie's end forever [verified by its chat: run r3, disassembly at 0x08a65250]. */
void hle_sceMpegRegistStream(CPU *c) {
    if (reg_video < 0) { reg_video = 0; reg_audio = 0; }
    if (A1 == 0) reg_video = 1; else if (A1 == 1) reg_audio = 1;
    V0 = A1 + 1;
}
void hle_sceMpegUnRegistStream(CPU *c) { V0 = 0; }
void hle_sceMpegMallocAvcEsBuf(CPU *c) { V0 = 1; }
void hle_sceMpegFreeAvcEsBuf(CPU *c) { V0 = 0; }
void hle_sceMpegFlushAllStream(CPU *c) { TRACE("mpeg FlushAllStream %#x ra=%#x (bytes_put was %llu)", A0, c->r[31], (unsigned long long)bytes_put); q_reset(); bytes_put = end_base = 0; if (vctx) avcodec_flush_buffers(vctx); V0 = 0; }
void hle_sceMpegQueryAtracEsSize(CPU *c) { WR32(A1, 2112); WR32(A2, 8192); V0 = 0; }
static void au_write(u32 au, s64 pts) {
    /* high word first, as the PSP stores it */
    WR32(au, (u32)(pts >> 32)); WR32(au + 4, (u32)pts); WR32(au + 8, (u32)(pts >> 32)); WR32(au + 12, (u32)pts);
}
void hle_sceMpegInitAu(CPU *c) { au_write(A2, -1); WR32(A2 + 16, A1); WR32(A2 + 20, 0x800); V0 = 0; }
static u32 pending_packets(void) {
    size_t b = (vq.n - vq.rd) + (aq.n - aq.rd);
    u32 p = (u32)(b / 2048);
    return p > rb_packets ? rb_packets : p;
}
void hle_sceMpegRingbufferAvailableSize(CPU *c) { k_poll(); c->r[2] = rb_packets - pending_packets(); }
void hle_sceMpegRingbufferPut(CPU *c) {
    u32 want = A1, avail = A2, total = 0;
    if (want > avail) want = avail;
    if (g_skip) { V0 = want; return; }
    while (want) {
        u32 n = want > rb_packets ? rb_packets : want;
        CPU saved = *c;
        c->r[29] -= 0x40; c->r[4] = rb_data; c->r[5] = n; c->r[6] = rb_arg;
        guest_fn(rb_cb)(c);
        s32 got = (s32)c->r[2];
        *c = saved;
        if (got <= 0) break;
        for (s32 i = 0; i < got; i++) demux((const u8 *)HP(rb_data) + (size_t)i * 2048, 2048);
        total += got; want -= got; bytes_put += (u64)got * 2048;
        if ((u32)got < n) break;
    }
    WR32(rb_addr + 12, rb_packets - pending_packets());
    TRACE("mpeg put -> %u, video %zu audio %zu pending %u", total, vq.n - vq.rd, aq.n - aq.rd, pending_packets());
    V0 = total;
}
void hle_sceMpegGetAvcAu(CPU *c) {
    u32 au = A2, attr = A3;
    /* one access unit: from this NAL type 9 up to the next */
    const u8 *d = vq.d; size_t rd = vq.rd, n = vq.n;
    size_t i = rd + 4, end = 0;
    for (; i + 4 <= n; i++) if (!d[i] && !d[i + 1] && d[i + 2] == 1 && (d[i + 3] & 31) == 9) { end = i; if (end && !d[end - 1]) end--; break; }
    if (!end && n - rd > 4 && stream_complete()) { end = n; end_base = bytes_put; TRACE("mpeg last AU at end of stream (bytes_put %llu)", (unsigned long long)bytes_put); }
    if (!end) { TRACE("mpeg avc au: no data (%zu, bytes_put %llu)", n - rd, (unsigned long long)bytes_put); V0 = MPEG_NO_DATA; return; }
    size_t len = end - rd;
    if (len > au_vcap) { au_vcap = len * 2; au_v = realloc(au_v, au_vcap + 64); }
    memcpy(au_v, d + rd, len); memset(au_v + len, 0, 64); au_vn = len;
    s64 pts = last_vpts + 3003;
    while (vhead < nv && vmarks[vhead].at < end) { pts = vmarks[vhead].pts; vhead++; }
    last_vpts = pts;
    vq.rd = end;
    au_write(au, pts);
    if (attr) WR32(attr, 1);
    V0 = 0;
}
static void yuv_to_rgba(const AVFrame *f, u8 *out, int stride, int w, int h) {
    for (int y = 0; y < h; y++) {
        const u8 *Y = f->data[0] + y * f->linesize[0], *U = f->data[1] + (y / 2) * f->linesize[1], *V_ = f->data[2] + (y / 2) * f->linesize[2];
        u32 *o = (u32 *)(out + (size_t)y * stride * 4);
        for (int x = 0; x < w; x++) {
            int yy = (Y[x] - 16) * 298, u = U[x / 2] - 128, v = V_[x / 2] - 128;
            int r = (yy + 409 * v + 128) >> 8, g = (yy - 100 * u - 208 * v + 128) >> 8, b = (yy + 516 * u + 128) >> 8;
            r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
            o[x] = (u32)r | (u32)g << 8 | (u32)b << 16 | 0xff000000u;
        }
    }
}
void hle_sceMpegAvcDecode(CPU *c) {
    u32 fw = A2, pbuf = A3, pinit = A4;
    u32 buf = RD32(pbuf);
    if (pinit) WR32(pinit, 0);
    pkt->data = au_v; pkt->size = (int)au_vn;
    if (au_vn && avcodec_send_packet(vctx, pkt) >= 0 && avcodec_receive_frame(vctx, frame) >= 0) {
        int w = frame->width, h = frame->height;
        if (w > (int)fw) w = fw;
        yuv_to_rgba(frame, HP(buf), fw, w, h);
        vk_rt_forget(buf, fw * h * 4);
        if (pinit) WR32(pinit, 1);
    }
    au_vn = 0;
    V0 = 0;
}
void hle_sceMpegAvcDecodeStop(CPU *c) { if (A3) WR32(A3, 0); V0 = 0; }
/* audio: frames with an 8-byte header giving the size */
void hle_sceMpegGetAtracAu(CPU *c) {
    u32 au = A2, attr = A3;
    size_t have = aq.n - aq.rd;
    if (have < 8) { TRACE("mpeg atrac au: no data"); V0 = MPEG_NO_DATA; return; }
    const u8 *h = aq.d + aq.rd;
    int size = (((h[2] & 3) << 8 | h[3]) + 1) * 8;
    if (have < (size_t)size + 8) { V0 = MPEG_NO_DATA; return; }
    if (!actx) {
        const AVCodec *cd = avcodec_find_decoder(AV_CODEC_ID_ATRAC3P);
        actx = avcodec_alloc_context3(cd);
        actx->sample_rate = 44100; av_channel_layout_default(&actx->ch_layout, 2); actx->block_align = size;
        if (avcodec_open2(actx, cd, NULL) < 0) LOG("ATRAC3+ open failed");
        next_apts = apts < 0 ? 0 : apts;
    }
    au_a = realloc(au_a, size + 64); memcpy(au_a, h + 8, size); memset(au_a + size, 0, 64); au_an = size;
    aq.rd += 8 + size;
    au_write(au, next_apts); next_apts += 4180;     /* 2048 samples at 90 kHz */
    if (attr) WR32(attr, 0);
    V0 = 0;
}
void hle_sceMpegAtracDecode(CPU *c) {
    u32 out = A2;
    memset(HP(out), 0, 8192);
    if (au_an && actx) {
        pkt->data = au_a; pkt->size = au_an;
        if (avcodec_send_packet(actx, pkt) >= 0 && avcodec_receive_frame(actx, frame) >= 0) {
            s16 *o = HP(out);
            const float *l = (const float *)frame->extended_data[0], *r = (const float *)frame->extended_data[frame->ch_layout.nb_channels > 1];
            for (int i = 0; i < frame->nb_samples && i < 2048; i++) {
                int x = (int)lrintf(l[i] * 32767.f), y = (int)lrintf(r[i] * 32767.f);
                o[i * 2] = x < -32768 ? -32768 : x > 32767 ? 32767 : x;
                o[i * 2 + 1] = y < -32768 ? -32768 : y > 32767 ? 32767 : y;
            }
        }
    }
    au_an = 0;
    V0 = 0;
}

/* ---- The YCbCr path (Burnout Legends' movies, 2026-11-18): the game decodes each picture into a YCbCr buffer
   (sceMpegAvcDecodeYCbCr), then has it converted into its frame buffer in the pixel format sceMpegAvcDecodeMode
   chose (sceMpegAvcCsc). The picture stays on the host here: DecodeYCbCr keeps it as RGBA and Csc converts from
   that copy, so the game's YCbCr buffer is never filled (nothing else reads it [guess]). This is the approach
   psprecomp's fork by zmbkilla takes (read for comparison; this code is our own). Pixel modes: 0 = 565,
   1 = 5551, 2 = 4444, 3 = 8888; alpha written opaque, as sceMpegAvcDecode's path does (proven in MCLA and Rock
   Band): with alpha 0 Burnout Legends' movies came out black [guess: drawn with alpha test or blending]. */
static int pixel_mode = 3;
static u32 *pic; static int pic_w, pic_h, pic_cap;
void hle_sceMpegAvcDecodeMode(CPU *c) {
    if (A1) { u32 m = RD32(A1 + 4); if (m <= 3) pixel_mode = (int)m; }
    V0 = 0;
}
void hle_sceMpegAvcDecodeFlush(CPU *c) { V0 = 0; }
void hle_sceMpegAvcQueryYCbCrSize(CPU *c) {
    u32 w = A2, h = A3, out = A4;
    if ((w & 15) || (h & 15) || w > 480 || h > 272) { V0 = 0x80618006u; return; }   /* [guess] invalid value */
    if (out) WR32(out, (w / 2) * (h / 2) * 6 + 128);
    V0 = 0;
}
void hle_sceMpegAvcInitYCbCr(CPU *c) { V0 = 0; }
void hle_sceMpegAvcDecodeYCbCr(CPU *c) {
    u32 au = A1, pinit = A3;
    int got = 0;
    pkt->data = au_v; pkt->size = (int)au_vn;
    if (au_vn && avcodec_send_packet(vctx, pkt) >= 0 && avcodec_receive_frame(vctx, frame) >= 0) {
        int w = frame->width, h = frame->height;
        if (w * h > pic_cap) { pic_cap = w * h; pic = realloc(pic, (size_t)pic_cap * 4); }
        pic_w = w; pic_h = h;
        yuv_to_rgba(frame, (u8 *)pic, w, w, h);
        got = 1;
    }
    au_vn = 0;
    (void)au;
    if (pinit) WR32(pinit, got);
    V0 = 0;
}
void hle_sceMpegAvcDecodeStopYCbCr(CPU *c) { if (A2) WR32(A2, 0); V0 = 0; }
void hle_sceMpegAvcCsc(CPU *c) {
    u32 range = A2, dest = A4; int fw = (int)A3;
    int x = (int)RD32(range), y = (int)RD32(range + 4), w = (int)RD32(range + 8), h = (int)RD32(range + 12);
    if (x < 0 || y < 0 || w < 0 || h < 0 || fw <= 0 || fw > 2048) { V0 = 0x80000107u; return; }   /* [guess] */
    int bpp = pixel_mode == 3 ? 4 : 2;
    if (w > pic_w - x) w = pic_w - x;
    if (h > pic_h - y) h = pic_h - y;
    if (w > fw) w = fw;
    for (int r = 0; r < h; r++) {
        u8 *o = HP(dest + (u32)(r * fw * bpp));
        const u32 *s = pic + (size_t)(y + r) * pic_w + x;
        for (int i = 0; i < w; i++) {
            u32 p = s[i], R = p & 255, G = p >> 8 & 255, B = p >> 16 & 255; u16 v;
            switch (pixel_mode) {
            case 0: v = (u16)(R >> 3 | (G >> 2) << 5 | (B >> 3) << 11); break;
            case 1: v = (u16)(R >> 3 | (G >> 3) << 5 | (B >> 3) << 10 | 0x8000); break;
            case 2: v = (u16)(R >> 4 | (G >> 4) << 4 | (B >> 4) << 8 | 0xf000); break;
            default: ((u32 *)o)[i] = p | 0xff000000u; continue;
            }
            o[i * 2] = (u8)v; o[i * 2 + 1] = (u8)(v >> 8);
        }
    }
    if (h > 0) vk_rt_forget(dest, (u32)(h * fw * bpp));
    V0 = 0;
}
