/* sceAtrac: streamed ATRAC3 music and ambience, decoded with FFmpeg. The guest buffer is a ring over
   the file: file offset p lives at buffer + p % bufsize. */
#define _GNU_SOURCE
#include "kernel.h"
#include <libavcodec/avcodec.h>
#include <stdlib.h>
enum { ERR_NO_ID = 0x80630001u, ERR_BAD_ID = 0x80630005u, ERR_NO_DATA = 0x80630010u, ERR_ALL_DONE = 0x80630024u, ERR_BUFFER_EMPTY = 0x80630023u, ERR_FORMAT = 0x80630006u };
#define MAX_ID 6
typedef struct At {
    int used, codec, channels, ba, bitrate, mono;          /* mono: the game asked for one output channel */
    u32 buf, bufsize, filesize, data_off, data_end;
    u32 loaded, consumed;
    int stream; u32 rpos, valid, hdr;    /* stream: the buffer is smaller than the file, see stream_end */
    u32 tail;                            /* bytes of the first fill past stream_end, still to go to the buffer's start */
    int fresh; u32 offer_pos, snap_len; u8 snap[8192];     /* the buffer at SetData, for its first add: see hle_sceAtracAddStreamData */
    u32 total, done, frame_samples;
    s32 loops; u32 loop_start, loop_end; int has_loop;
    AVCodecContext *ctx; AVPacket *pkt; AVFrame *frame;
    u8 tmp[8192];
} At;
static At at[MAX_ID];
#define ID At *a = A0 < MAX_ID && at[A0].used ? &at[A0] : NULL; if (!a) { V0 = ERR_BAD_ID; return; }

static u32 stream_end(At *a) { return (a->bufsize - a->hdr) / a->ba * a->ba + a->hdr; }
static void open_codec(At *a, const u8 *extra, int extralen) {
    const AVCodec *cd = avcodec_find_decoder(a->codec == 0x270 ? AV_CODEC_ID_ATRAC3 : AV_CODEC_ID_ATRAC3P);
    if (!cd) { LOG("no ATRAC decoder"); return; }
    a->ctx = avcodec_alloc_context3(cd);
    a->ctx->sample_rate = 44100;
    av_channel_layout_default(&a->ctx->ch_layout, a->channels);
    a->ctx->block_align = a->ba;
    a->ctx->bit_rate = (s64)a->ba * 8 * 44100 / a->frame_samples;
    if (extralen) {
        a->ctx->extradata = av_mallocz(extralen + AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(a->ctx->extradata, extra, extralen);
        a->ctx->extradata_size = extralen;
    }
    if (avcodec_open2(a->ctx, cd, NULL) < 0) LOG("ATRAC decoder open failed");
    a->pkt = av_packet_alloc(); a->frame = av_frame_alloc();
}
/* readsize bytes of the file are in the buffer so far (all of it for SetData); bufsize is the buffer's size */
static void set_data(CPU *c, u32 buf, u32 size, u32 bufsize, int mono) {
    int id = -1;
    for (int i = 0; i < MAX_ID; i++) if (!at[i].used) { id = i; break; }
    if (id < 0) { V0 = ERR_NO_ID; return; }
    const u8 *p = HP(buf);
    if (memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4)) { V0 = ERR_FORMAT; return; }
    At *a = &at[id];
    memset(a, 0, offsetof(At, tmp));
    u32 fsize; memcpy(&fsize, p + 4, 4); a->filesize = fsize + 8;
    const u8 *extra = NULL; int extralen = 0;
    u32 o = 12;
    while (o + 8 <= size) {
        u32 sz; memcpy(&sz, p + o + 4, 4);
        const u8 *d = p + o + 8;
        if (!memcmp(p + o, "fmt ", 4)) {
            a->codec = d[0] | d[1] << 8; a->channels = d[2]; memcpy(&a->bitrate, d + 8, 4); a->ba = d[12] | d[13] << 8;
            int cb = d[16] | d[17] << 8;
            if (cb && sz >= 18u + cb) { extra = d + 18; extralen = cb; }
        } else if (!memcmp(p + o, "fact", 4)) {
            memcpy(&a->total, d, 4);
        } else if (!memcmp(p + o, "smpl", 4) && sz >= 52) {
            u32 n; memcpy(&n, d + 28, 4);
            if (n) { memcpy(&a->loop_start, d + 44, 4); memcpy(&a->loop_end, d + 48, 4); a->has_loop = 1; }
        } else if (!memcmp(p + o, "data", 4)) {
            a->data_off = o + 8; a->data_end = o + 8 + sz;
            break;
        }
        o += 8 + sz + (sz & 1);
    }
    if (!a->data_off || !a->ba) { V0 = ERR_FORMAT; return; }
    a->used = 1; a->buf = buf; a->bufsize = bufsize; a->mono = mono;
    a->frame_samples = a->codec == 0x270 ? 1024 : 2048;
    a->loaded = size < a->filesize ? size : a->filesize;
    a->consumed = a->data_off;
    a->stream = bufsize < a->filesize;
    a->fresh = 1;
    a->snap_len = bufsize <= sizeof a->snap ? bufsize : 0;
    a->hdr = a->data_off; a->rpos = a->data_off;
    /* The game may hand over more than the free space (2,212 bytes where 224 were free, right after a song starts); that is
       refused, as on a PSP, and the game then adds what fits. Accepting it lost a stem for the whole song, and neither a
       trimmed first fill nor a copy of the file kept here helped [verified: runs s9-s21]. */
    a->valid = a->loaded - a->data_off;
    open_codec(a, extra, extralen);
    /* The first fill's part past the last whole packet belongs at the buffer's start, where reading goes on (PPSSPP's WrapLastPacket).
       In MCLR it is longer than the header (176 bytes over 144), so it would cover the first packet: it moves once reading has passed it,
       before the game may write there (no free space is offered until then). (the MCLR port 1db7b9a; rbu moved it here at once.) */
    a->tail = a->stream && a->loaded > stream_end(a) ? a->loaded - stream_end(a) : 0;
    if (a->snap_len) memcpy(a->snap, HP(buf), a->snap_len);
    TRACE("atrac %d: codec %#x ch %d ba %d file %u data %u..%u samples %u loop %d mono %d buf %#x/%#x read %#x", id, a->codec, a->channels, a->ba, a->filesize, a->data_off, a->data_end, a->total, a->has_loop, mono, buf, bufsize, size);
    V0 = id;
}
void hle_sceAtracSetDataAndGetID(CPU *c) { set_data(c, A0, A1, A1, 0); }
void hle_sceAtracSetHalfwayBufferAndGetID(CPU *c) { set_data(c, A0, A1, A2, 0); }
void hle_sceAtracSetMOutHalfwayBufferAndGetID(CPU *c) { set_data(c, A0, A1, A2, 1); }
void hle_sceAtracSetMOutDataAndGetID(CPU *c) { set_data(c, A0, A1, A1, 1); }
void hle_sceAtracReinit(CPU *c) { TRACE("sceAtracReinit(at3 %d, at3plus %d)", (int)A0, (int)A1); V0 = 0; }
void hle_sceAtracGetInternalErrorInfo(CPU *c) { if (A1) WR32(A1, 0); V0 = at[A0 < MAX_ID ? A0 : 0].used ? 0 : ERR_BAD_ID; }
void hle_sceAtracReleaseAtracID(CPU *c) {
    ID;
    avcodec_free_context(&a->ctx); av_packet_free(&a->pkt); av_frame_free(&a->frame);
    a->used = 0; V0 = 0;
}
void hle_sceAtracGetChannel(CPU *c) { ID; WR32(A1, a->channels); V0 = 0; }
void hle_sceAtracGetOutputChannel(CPU *c) { ID; WR32(A1, a->mono ? 1 : 2); V0 = 0; }
void hle_sceAtracGetBitrate(CPU *c) { ID; WR32(A1, (u32)((u64)a->ba * 8 * 44100 / a->frame_samples / 1000)); V0 = 0; }
void hle_sceAtracSetLoopNum(CPU *c) { ID; a->loops = (s32)A1; V0 = 0; }
static s32 remain(At *a) {
    if (a->loaded >= a->filesize && (a->loops == 0 || !a->has_loop)) return -1;
    return (s32)((a->loaded - a->consumed) / a->ba);
}
void hle_sceAtracGetRemainFrame(CPU *c) { ID; WR32(A1, remain(a)); V0 = 0; }
/* A stream buffer is used in whole packets, as on a PSP (PPSSPP's StreamBufferEnd): after the header the first fill
   carries, as many packets as fit, then back to the buffer's start, where the header is gone. The tail too short for
   a packet stays unused. A plain ring over the file split packets at the wrap and a fifth of the song's stem packets
   failed to decode [verified: run s7, 42 "Sound Unit" errors a second]. */
/* <prefix>ATRAC_WATCH=id (RBU_ATRAC_WATCH): log the stream calls for that stem during a song and which buffer bytes the game changed since the last call */
static void watch(At *a, int id, const char *what, u32 v1, u32 v2) {
    static const char *e; static int init; static u8 shadow[MAX_ID][16384]; static int n;
    if (!init) { e = genv("ATRAC_WATCH"); init = 1; }
    if (!e || atoi(e) != id || a->codec != 0x270 || g_vblanks < 2600 || n > 400) return;
    n++;
    const u8 *b = HP(a->buf); u32 len = a->bufsize < 16384 ? a->bufsize : 16384;
    char ch[256]; int k = 0; ch[0] = 0;
    for (u32 i = 0; i < len && k < 200; ) {
        if (b[i] == shadow[id][i]) { i++; continue; }
        u32 j = i; while (j < len && (b[j] != shadow[id][j] || (j + 8 < len && memcmp(b + j, shadow[id] + j, 8)))) j++;
        k += snprintf(ch + k, sizeof ch - k, " %u..%u", i, j); i = j;
    }
    memcpy(shadow[id], b, len);
    LOG("watch %d %s %u %u | rpos %u valid %u loaded %u consumed %u | changed:%s", id, what, v1, v2, a->rpos, a->valid, a->loaded, a->consumed, ch);
}
void hle_sceAtracGetStreamDataInfo(CPU *c) {
    ID;
    u32 pos, w;
    if (a->stream) {
        u32 end = stream_end(a), ext = a->rpos + a->valid;
        if (ext < end) { pos = ext; w = end - ext; }
        else { pos = ext - end; w = a->rpos > pos ? a->rpos - pos : 0; }
    } else {
        u32 inring = a->loaded - a->consumed;
        pos = a->loaded % a->bufsize;
        w = a->bufsize > inring ? a->bufsize - inring : 0;
        if (w > a->bufsize - pos) w = a->bufsize - pos;
    }
    if (w > a->filesize - a->loaded) w = a->filesize - a->loaded;
    watch(a, A0, "info", pos, w);
    a->offer_pos = pos;
    if (A1) WR32(A1, a->buf + pos);
    if (A2) WR32(A2, w);
    if (A3) WR32(A3, a->loaded);
    V0 = 0;
}
/* More than the free space is refused, as the PSP does (SCE_ERROR_ATRAC_ADD_DATA_IS_TOO_BIG) */
static u32 stream_free(At *a) {
    u32 end = stream_end(a), ext = a->rpos + a->valid;
    return ext < end ? end - ext : (a->rpos > ext - end ? a->rpos - (ext - end) : 0);
}
void hle_sceAtracAddStreamData(CPU *c) {
    ID;
    u32 n = A1;
    watch(a, A0, "add", n, stream_free(a));
    /* A song's stems reuse the IDs of the music before it, and the game's refill thread can still hold a read it did for that
       stream: it adds it to the new one first thing, with nothing written (2,212 bytes on stem 0, 384 on stem 2). Too big, it
       is refused below; when it happened to fit, it was taken and that stem decoded nothing for the rest of the song
       [verified: RBU_ATRAC_WATCH runs s23/s24, stem 3 in run s22]. So the first add of a stream must have changed the bytes it
       was offered since SetData. */
    u32 cmp = a->offer_pos < a->snap_len ? a->snap_len - a->offer_pos : 0; if (cmp > n) cmp = n;
    if (a->stream && a->fresh && cmp >= 64 && !memcmp(a->snap + a->offer_pos, HP(a->buf + a->offer_pos), cmp)) {
        static int k; if (k++ < 10) LOG("atrac %d: add %u with nothing written, refused", A0, n);
        V0 = 0x80630018; return;
    }
    if (a->stream && n > stream_free(a)) {
        static int k; if (k++ < 10) LOG("atrac %d: add %u refused, %u free", A0, n, stream_free(a));
        V0 = 0x80630018; return;
    }
    a->loaded += n; a->valid += n; a->fresh = 0;
    V0 = 0;
}
void hle_sceAtracDecodeData(CPU *c) {
    ID;
    u32 out = A1, psamples = A2, pfinish = A3, premain = A4;
    u32 got = 0, finish = 0;
    if (a->consumed + a->ba > a->data_end || (a->total && a->done >= a->total)) {
        if (a->loops != 0 && a->has_loop) {
            /* back to the loop start, in whole packets */
            u32 pk = a->loop_start / a->frame_samples;
            a->consumed = a->data_off + pk * a->ba;
            a->done = pk * a->frame_samples;
            if (a->loops > 0) a->loops--;
            if (a->stream) { a->loaded = a->consumed; a->valid = 0; }   /* refilled from the loop start */
            else if (a->loaded - a->consumed > a->bufsize) a->loaded = a->consumed;
        } else finish = 1;
    }
    if (!finish) {
        if (a->loaded - a->consumed < (u32)a->ba && a->loaded < a->filesize) {
            if (psamples) WR32(psamples, 0);
            if (pfinish) WR32(pfinish, 0);
            if (premain) WR32(premain, remain(a));
            /* a streamed buffer without a whole packet left: "buffer is empty", the answer a game waits on before
               refilling. Burnout Legends' decoder thread retries at once on anything else, so with NO_DATA here it
               never let the refill run [verified by its port: runs r10-r12, disassembly 0x08a78580-0x08a7873c];
               the code is SCE_ERROR_ATRAC_BUFFER_IS_EMPTY in zmbkilla's psprecomp fork (src/hle/atrac.c) */
            V0 = a->stream ? ERR_BUFFER_EMPTY : ERR_NO_DATA;
            return;
        }
        /* copy the packet out of the buffer */
        const u8 *rb = HP(a->buf);
        if (a->stream) {
            watch(a, A0, "decode", a->rpos, 0);
            memcpy(a->tmp, rb + a->rpos, a->ba);
            a->rpos += a->ba; a->valid = a->valid > (u32)a->ba ? a->valid - a->ba : 0;
            if (a->tail && a->rpos >= a->tail) { memmove(HP(a->buf), HP(a->buf + stream_end(a)), a->tail); a->tail = 0; }
            if (a->rpos >= stream_end(a)) { a->rpos -= stream_end(a); a->hdr = 0; }
        } else {
            u32 pos = a->consumed % a->bufsize;
            if (pos + a->ba <= a->bufsize) memcpy(a->tmp, rb + pos, a->ba);
            else { memcpy(a->tmp, rb + pos, a->bufsize - pos); memcpy(a->tmp + a->bufsize - pos, rb, a->ba - (a->bufsize - pos)); }
        }
        a->consumed += a->ba;
        a->pkt->data = a->tmp; a->pkt->size = a->ba;
        if (a->ctx && avcodec_send_packet(a->ctx, a->pkt) >= 0 && avcodec_receive_frame(a->ctx, a->frame) >= 0) {
            got = a->frame->nb_samples;
            s16 *o = HP(out);
            int ch = a->frame->ch_layout.nb_channels;
            const float *l = (const float *)a->frame->extended_data[0], *r = (const float *)a->frame->extended_data[ch > 1 ? 1 : 0];
            if (a->mono) for (u32 i = 0; i < got; i++) {
                int x = (int)lrintf((l[i] + r[i]) * 0.5f * 32767.f);
                o[i] = x < -32768 ? -32768 : x > 32767 ? 32767 : x;
            } else for (u32 i = 0; i < got; i++) {
                int x = (int)lrintf(l[i] * 32767.f), y = (int)lrintf(r[i] * 32767.f);
                o[i * 2] = x < -32768 ? -32768 : x > 32767 ? 32767 : x;
                o[i * 2 + 1] = y < -32768 ? -32768 : y > 32767 ? 32767 : y;
            }
        } else {
            got = a->frame_samples, memset(HP(out), 0, a->frame_samples * (a->mono ? 2 : 4));
            static u32 bad[MAX_ID]; int id = (int)(a - at);
            if (genv("ATLOG")) LOG("atrac %d: bad packet at file offset %u", id, a->consumed - a->ba);
            if (genv("ATRAC_DEBUG") && (++bad[id] % 200) == 1) LOG("atrac %d: %u bad packets, at file offset %u, first bytes %02x %02x %02x %02x", id, bad[id], a->consumed - a->ba, a->tmp[0], a->tmp[1], a->tmp[2], a->tmp[3]);
        }
        a->done += got;
    }
    if (psamples) WR32(psamples, got);
    if (pfinish) WR32(pfinish, finish);
    if (premain) WR32(premain, remain(a));
    V0 = finish ? ERR_ALL_DONE : 0;
}
