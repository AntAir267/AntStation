/* The P2IO board model (python2/runtime/p2io.c, acio.c, dallas.c, sci_thrilldrive.c, p2cfg.c) against bytes written
   out by hand: every command's reply as it leaves EP1, the EP3 report, coins, dongles in both file orders, the ACIO
   bus behind SCI port 1 (node count, wheel calibration, force, seat belt). No game files; the test writes its
   own dongle images and settings file. A mutation run (python2/tests/python2.mk `mutation`) builds this test
   against copies with the heartbeat toggle or the 0xAA escape removed and expects them to fail.
   Build and run: make -f python2/tests/python2.mk check. Prints "p2io test: N checks, 0 failed". */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "p2.h"

int g_log_level = 1;
static FILE *log_file;
void log_line(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(log_file ? log_file : stderr, fmt, ap); fputc('\n', log_file ? log_file : stderr);
    va_end(ap);
}

static int checks, failed;
static void check(int ok, const char *what, long long got, long long want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %lld / %#llx, want %lld / %#llx)\n", what, got, (unsigned long long)got, want, (unsigned long long)want); }
}
#define EQ(got, want, what) do { long long g_ = (long long)(got), w_ = (long long)(want); check(g_ == w_, what, g_, w_); } while (0)
static void same(const u8 *got, u32 gn, const u8 *want, u32 wn, const char *what) {
    int ok = gn == wn && !memcmp(got, want, wn);
    checks++;
    if (!ok) {
        failed++;
        printf("FAIL: %s\n  got ", what); for (u32 i = 0; i < gn; i++) printf("%02x ", got[i]);
        printf("\n want "); for (u32 i = 0; i < wn; i++) printf("%02x ", want[i]); printf("\n");
    }
}
#define SAME(got, gn, ...) do { const u8 w_[] = { __VA_ARGS__ }; same(got, gn, w_, sizeof w_, #__VA_ARGS__); } while (0)

/* send these OUT bytes, then read one IN transfer of up to 64 */
static u8 in[512]; static u32 in_n;
static void xfer(const u8 *o, u32 n) { p2io_out(o, n); in_n = p2io_in(in, 64); }
#define CMD(...) do { const u8 o_[] = { __VA_ARGS__ }; xfer(o_, sizeof o_); } while (0)

static int ffb_calls, ffb_last;
static void ffb(int f) { ffb_calls++; ffb_last = f; }

static P2Config base_cfg(void) { P2Config c; p2cfg_defaults(&c); strcpy(c.dips, "1010"); return c; }

static void test_escape(void) {
    u8 a[256], e[512], u[512];
    for (int i = 0; i < 256; i++) a[i] = (u8)i;
    const u32 en = acio_escape(a, 256, e);
    EQ(en, 258, "escape: 0xAA and 0xFF each take two bytes");
    int pend = 0;
    const u32 un = acio_unescape(e, en, u, &pend);
    same(u, un, a, 256, "unescape(escape(all 256 values)) is the identity");
    const u8 s[] = { 0xAA, 0xFF, 0x01, 0x55 };
    SAME(e, acio_escape(s, 4, e), 0xFF, 0x55, 0xFF, 0x00, 0x01, 0x55);
    const u8 x[] = { 0x10, 0xFF };
    pend = 0;
    u32 n1 = acio_unescape(x, 2, u, &pend);
    EQ(pend, 1, "a trailing 0xFF waits for the next transfer");
    const u8 y[] = { 0x55, 0x20 };
    n1 += acio_unescape(y, 2, u + n1, &pend);
    SAME(u, n1, 0x10, 0xAA, 0x20);
    EQ(acio_sum((const u8[]){ 0x80, 0x00, 0x01, 0x05, 0x01, 0x02 }, 6), 0x89, "ACIO checksum: byte sum");
}

static void test_commands(void) {
    P2Config c = base_cfg();
    p2io_init(&c);
    u8 b[64];
    EQ(p2io_in(b, 64), 1, "IN with nothing pending: one byte");
    EQ(b[0], 0, "IN with nothing pending: 0");

    CMD(0xAA, 0x02, 0x10, 0x01);                                               /* GET_VERSION */
    SAME(in, in_n, 0xAA, 0x09, 0x10, 0x00, 'D', '4', '4', 0x00, 0x01, 0x06, 0x04);
    /* split over two OUT transfers, with garbage before the AA */
    p2io_out((const u8[]){ 0x01, 0x02, 0xAA, 0x02 }, 4);
    EQ(p2io_in(in, 64), 1, "half a command: no reply yet");
    CMD(0x37, 0x01);
    SAME(in, in_n, 0xAA, 0x09, 0x37, 0x00, 'D', '4', '4', 0x00, 0x01, 0x06, 0x04);
    CMD(0xAA, 0x02, 0x38, 0x02);                                               /* RESEND: the last reply again */
    SAME(in, in_n, 0xAA, 0x09, 0x37, 0x00, 'D', '4', '4', 0x00, 0x01, 0x06, 0x04);
    CMD(0xAA, 0x03, 0x11, 0x03, 0xFF, 0x55);                                   /* FWRITEMODE 0xAA (escaped) */
    SAME(in, in_n, 0xAA, 0x03, 0x11, 0x00, 0x00);
    CMD(0xAA, 0x03, 0x12, 0x05, 0x01);                                         /* SET_WATCHDOG */
    SAME(in, in_n, 0xAA, 0x03, 0x12, 0x00, 0x00);
    CMD(0xAA, 0x03, 0x13, 0x22, 0x0F);                                         /* SET_AV_MASK */
    SAME(in, in_n, 0xAA, 0x03, 0x13, 0x00, 0x00);
    CMD(0xAA, 0x02, 0x14, 0x23);                                               /* GET_AV_REPORT: 31 kHz */
    SAME(in, in_n, 0xAA, 0x03, 0x14, 0x00, 0x00);
    CMD(0xAA, 0x07, 0x15, 0x24, 0xFF, 0x00, 0x78, 0x56, 0x34, 0x12);           /* LAMP_OUT all (0xFF escaped) */
    SAME(in, in_n, 0xAA, 0x03, 0x15, 0x00, 0x00);
    EQ(p2io_lamps(), 0x12345678, "lamps kept");
    CMD(0xAA, 0x03, 0x16, 0x26, 0x01);                                         /* SEND_IR */
    SAME(in, in_n, 0xAA, 0x03, 0x16, 0x00, 0x00);
    CMD(0xAA, 0x03, 0x17, 0x27, 0x00);                                         /* READ_DIPSWITCH 1010 */
    SAME(in, in_n, 0xAA, 0x03, 0x17, 0x00, 0x0A);
    CMD(0xAA, 0x02, 0x18, 0x28);                                               /* GET_JAMMA_POR */
    SAME(in, in_n, 0xAA, 0x06, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00);
    CMD(0xAA, 0x03, 0x19, 0x29, 0x00);                                         /* PORT_READ */
    SAME(in, in_n, 0xAA, 0x03, 0x19, 0x00, 0x00);
    CMD(0xAA, 0x03, 0x1A, 0x2A, 0x00);                                         /* PORT_READ_POR */
    SAME(in, in_n, 0xAA, 0x03, 0x1A, 0x00, 0x00);
    CMD(0xAA, 0x02, 0x1B, 0x2F);                                               /* JAMMA_START */
    SAME(in, in_n, 0xAA, 0x03, 0x1B, 0x00, 0x00);
    CMD(0xAA, 0x04, 0x1C, 0x32, 0x10, 0x01);                                   /* COIN_COUNTER merge */
    SAME(in, in_n, 0xAA, 0x03, 0x1C, 0x00, 0x00);
    CMD(0xAA, 0x04, 0x1D, 0x33, 0x00, 0x01);                                   /* COIN_BLOCKER */
    SAME(in, in_n, 0xAA, 0x03, 0x1D, 0x00, 0x00);
    CMD(0xAA, 0x04, 0x1E, 0x34, 0x00, 0x01);                                   /* COIN_COUNTER_OUT */
    SAME(in, in_n, 0xAA, 0x03, 0x1E, 0x00, 0x00);
    CMD(0xAA, 0x02, 0xFF, 0x00, 0x77);                                         /* unknown, seq 0xFF (escaped both ways) */
    SAME(in, in_n, 0xAA, 0x02, 0xFF, 0x00, 0x00);
    /* two commands in one transfer: answered one per IN */
    CMD(0xAA, 0x02, 0x20, 0x2F, 0xAA, 0x02, 0x21, 0x2F);
    SAME(in, in_n, 0xAA, 0x03, 0x20, 0x00, 0x00);
    in_n = p2io_in(in, 64);
    SAME(in, in_n, 0xAA, 0x03, 0x21, 0x00, 0x00);

    /* coins: a held key counts once */
    P2Inputs pi = { 0 }; pi.analog[0] = P2_WHEEL_CENTRE;
    u8 r[12];
    for (int k = 0; k < 3; k++) {
        pi.pressed = P2_IN_COIN1; p2io_set_inputs(&pi); p2io_report(r); p2io_report(r);
        pi.pressed = 0; p2io_set_inputs(&pi); p2io_report(r);
    }
    pi.pressed = P2_IN_COIN2; p2io_set_inputs(&pi); for (int k = 0; k < 5; k++) p2io_report(r);
    pi.pressed = 0; p2io_set_inputs(&pi); p2io_report(r);
    CMD(0xAA, 0x02, 0x22, 0x31);                                               /* COIN_STOCK */
    SAME(in, in_n, 0xAA, 0x07, 0x22, 0x00, 0x00, 0x00, 0x03, 0x00, 0x01);

    c.av_15k = 1; p2io_init(&c);
    CMD(0xAA, 0x02, 0x23, 0x23);                                               /* GET_AV_REPORT: 15 kHz */
    SAME(in, in_n, 0xAA, 0x03, 0x23, 0x00, 0x80);
}

static void test_report(void) {
    P2Config c = base_cfg();
    p2io_init(&c);
    u8 r[12];
    p2io_report(r);
    SAME(r, 12, 0x82, 0xFF, 0xFF, 0xF0, 0x7F, 0xDF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
    int flips = 0;
    u32 prev = r[0] | r[1] << 8 | r[2] << 16 | (u32)r[3] << 24;
    for (int k = 0; k < 100; k++) {
        p2io_report(r);
        const u32 v = r[0] | r[1] << 8 | r[2] << 16 | (u32)r[3] << 24;
        flips += ((v ^ prev) & 2) != 0;
        prev = v;
    }
    EQ(flips, 100, "bit 1 flips on every one of 100 polls");
    P2Inputs pi = { 0 };
    pi.pressed = P2_IN_START | P2_IN_SHIFTUP | P2_IN_TEST;
    pi.analog[0] = 0xFFFF; pi.analog[1] = 0x1234; pi.analog[2] = 0xABCD; pi.analog[3] = 0x0001;
    p2io_set_inputs(&pi);
    p2io_report(r);                                                            /* poll 102: bit 1 clear */
    SAME(r, 12, 0x80, 0xFA, 0xFF, 0xE0, 0xFF, 0xFF, 0x12, 0x34, 0xAB, 0xCD, 0x00, 0x01);
    pi.pressed = P2_IN_SERVICE | P2_IN_SHIFTDN; p2io_set_inputs(&pi);
    p2io_report(r);
    SAME(r, 4, 0x82, 0xFD, 0xFF, 0xB0);
}

static void put_file(const char *path, const u8 *b, u32 n) { FILE *f = fopen(path, "wb"); if (!f) { printf("can't write %s\n", path); exit(2); } fwrite(b, 1, n, f); fclose(f); }

static void test_dallas(const char *dir) {
    EQ(dallas_crc8(0, (const u8[]){ 0x02, 0x1C, 0xB8, 0x01, 0x00, 0x00, 0x00 }, 7), 0xA2, "1-wire CRC-8 of Maxim's example ROM");
    P2Config c = base_cfg();
    p2io_init(&c);                                                             /* no images: present blank dongles */
    CMD(0xAA, 0x03, 0x30, 0x25, 0x00);
   
    SAME(in, in_n, 0xAA, 0x2B, 0x30, 0x00, 0x01, 0x14, 0x41, 0x4E, 0x54, 0x53, 0x00, 0x00, 0x4F,
         0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x3A);
    p2io_out((const u8[]){ 0xAA, 0x03, 0x31, 0x25, 0x02 }, 5);                 /* read the selected (slot 0) again */
    in_n = p2io_in(in, 16);
    EQ(in_n, 16, "a 45-byte reply read 16 bytes at a time: first part");
    in_n += p2io_in(in + in_n, 16); in_n += p2io_in(in + in_n, 16);
    EQ(in_n, 45, "the rest follows in the next transfers");
    check(in[2] == 0x31 && in[4] == 1 && in[44] == 0x3A, "sub 2: slot 0 again, present", in[2], 0x31);
    EQ(p2io_in(in, 16), 1, "then nothing pending");
    CMD(0xAA, 0x03, 0x32, 0x25, 0x01);
    SAME(in + 4, 10, 0x01, 0x14, 0x41, 0x4E, 0x54, 0x53, 0x01, 0x00, 0x8B, 0x00);

    /* the player's images: slot 0 serial first, slot 1 payload first (MAME's order) */
    u8 img[40], rev[40];
    const u8 serial[8] = { 0x02, 0x1C, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xA2 };
    memcpy(img, serial, 8);
    for (int i = 0; i < 31; i++) img[8 + i] = (u8)(i + 1);
    img[39] = 0xEE;
    memcpy(rev, img + 8, 32); memcpy(rev + 32, serial, 8);
    char a[1200], b[1200], bad[1200], shortf[1200];
    snprintf(a, sizeof a, "%s/black.bin", dir); snprintf(b, sizeof b, "%s/white.bin", dir);
    snprintf(bad, sizeof bad, "%s/bad.bin", dir); snprintf(shortf, sizeof shortf, "%s/short.bin", dir);
    put_file(a, img, 40); put_file(b, rev, 40);
    u8 flip[40]; memcpy(flip, img, 40); flip[20] ^= 0x04; put_file(bad, flip, 40);
    put_file(shortf, img, 39);
    snprintf(c.dongle_black, sizeof c.dongle_black, "%s", a); snprintf(c.dongle_white, sizeof c.dongle_white, "%s", b);
    p2io_init(&c);
    const u8 want[] = { 0x01, 0x02, 0x1C, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xA2, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                        16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 0xEE };
    CMD(0xAA, 0x03, 0x33, 0x25, 0x00);
    same(in + 4, in_n - 4, want, sizeof want, "slot 0 (serial-first file): flag, serial, payload");
    CMD(0xAA, 0x03, 0x34, 0x25, 0x01);
    same(in + 4, in_n - 4, want, sizeof want, "slot 1 (payload-first file): the same bytes, serial first");
    P2Dongle d;
    EQ(dallas_from_bytes(&d, flip, 40), -1, "one flipped payload bit is rejected");
    flip[20] ^= 0x04; flip[3] ^= 0x80;
    EQ(dallas_from_bytes(&d, flip, 40), -1, "one flipped serial bit is rejected");
    EQ(dallas_from_bytes(&d, img, 39), -1, "39 bytes are rejected");
    EQ(dallas_from_bytes(&d, img, 40), 0, "the good image is accepted");
    snprintf(c.dongle_black, sizeof c.dongle_black, "%s", bad); snprintf(c.dongle_white, sizeof c.dongle_white, "%s/none.bin", dir);
    p2io_init(&c);
    CMD(0xAA, 0x03, 0x35, 0x25, 0x00);
    EQ(in[4], 0, "a bad image reads as an empty slot");
    EQ(in_n, 45, "an empty slot still answers 40 bytes");
    CMD(0xAA, 0x03, 0x36, 0x25, 0x01);
    EQ(in[4], 0, "a missing file reads as an empty slot");
    /* write: 0 then the 40 bytes sent, the image unchanged */
    u8 w[48] = { 0xAA, 0x2B, 0x37, 0x25, 0x03 };
    for (int i = 0; i < 40; i++) w[5 + i] = (u8)(0x40 + i);
    xfer(w, 45);
    EQ(in_n, 45, "DALLAS write answers 45 bytes");
    check(in[4] == 0 && in[5] == 0x40 && in[44] == 0x67, "DALLAS write: 0 and the bytes echoed", in[5], 0x40);
}

/* one ACIO packet on SCI port 1, escaped twice (ACIO inside, P2IO outside), then a read of up to 64 */
static u8 seq = 0x40;
static void sci_send(const u8 *acio, u32 n) {
    u8 e1[256], cmd[600];
    const u32 n1 = acio[0] == 0xAA ? 1 + acio_escape(acio + 1, n - 1, e1 + 1) : acio_escape(acio, n, e1);
    e1[0] = acio[0];
    u8 body[300]; u32 b = 0;
    body[b++] = 0x3A; body[b++] = 0x01; body[b++] = (u8)n1;
    memcpy(body + b, e1, n1); b += n1;
    cmd[0] = 0xAA; cmd[1] = (u8)(b + 1); cmd[2] = seq++;
    const u32 en = acio_escape(body, b, cmd + 3);
    xfer(cmd, 3 + en);
}
static void sci_read(void) { CMD(0xAA, 0x04, 0x60, 0x3B, 0x01, 0x40); }

static void test_sci(void) {
    P2Config c = base_cfg();
    p2io_init(&c);
    p2io_ffb_hook = ffb;
    CMD(0xAA, 0x05, 0x50, 0x38, 0x01, 0x00, 0x00);                             /* SCI_SETUP port 1 open */
    SAME(in, in_n, 0xAA, 0x03, 0x50, 0x00, 0x00);
    /* node 0 code 0x0001: the node count. On the wire: AA 0B 51 3A 01 07 FF 55 00 00 01 05 00 06 */
    CMD(0xAA, 0x0B, 0x51, 0x3A, 0x01, 0x07, 0xFF, 0x55, 0x00, 0x00, 0x01, 0x05, 0x00, 0x06);
    SAME(in, in_n, 0xAA, 0x03, 0x51, 0x00, 0x07);
    CMD(0xAA, 0x04, 0x52, 0x3B, 0x01, 0x20);                                   /* SCI_READ: 8 bytes, the AA escaped */
    SAME(in, in_n, 0xAA, 0x0B, 0x52, 0x00, 0x08, 0xFF, 0x55, 0x80, 0x00, 0x01, 0x05, 0x01, 0x02, 0x89);
    CMD(0xAA, 0x04, 0x53, 0x3B, 0x01, 0x20);
    SAME(in, in_n, 0xAA, 0x03, 0x53, 0x00, 0x00);
    /* a bad checksum: no reply */
    CMD(0xAA, 0x0B, 0x54, 0x3A, 0x01, 0x07, 0xFF, 0x55, 0x00, 0x00, 0x01, 0x05, 0x00, 0x07);
    CMD(0xAA, 0x04, 0x55, 0x3B, 0x01, 0x20);
    SAME(in, in_n, 0xAA, 0x03, 0x55, 0x00, 0x00);

    /* wheel: init, then force with the calibration flag; the reported wheel follows the force */
    sci_send((const u8[]){ 0xAA, 0x01, 0x01, 0x00, 0x06, 0x00, 0x08 }, 7);
    sci_read();
    SAME(in + 4, in_n - 4, 0x08, 0xFF, 0x55, 0x81, 0x01, 0x00, 0x06, 0x01, 0x00, 0x89);
    sci_send((const u8[]){ 0xAA, 0x01, 0x01, 0x20, 0x07, 0x04, 0x40, 0x00, 0x00, 0xFE, 0x6B }, 11);
    sci_read();
    SAME(in + 4, in_n - 4, 0x0B, 0xFF, 0x55, 0x81, 0x01, 0x20, 0x07, 0x04, 0x00, 0x00, 0x00, 0x00, 0xAD);
    u8 r[12];
    p2io_report(r);
    SAME(r + 4, 2, 0x7E, 0xFE);
    EQ(ffb_calls, 0, "no rumble while calibrating");
    sci_send((const u8[]){ 0xAA, 0x01, 0x01, 0x20, 0x08, 0x04, 0xE0, 0x00, 0x00, 0x00, 0x0E }, 11);
    sci_read();
    p2io_report(r);
    SAME(r + 4, 2, 0x7F, 0xDF);
    EQ(ffb_calls, 1, "a force command outside calibration reaches the force hook");
    EQ(ffb_last, -32, "the signed force");
    /* seat belt: fastened, then open */
    sci_send((const u8[]){ 0xAA, 0x02, 0x01, 0x13, 0x09, 0x00, 0x1F }, 7);
    sci_read();
    SAME(in + 4, in_n - 4, 0x0A, 0xFF, 0x55, 0x82, 0x01, 0x13, 0x09, 0x03, 0x00, 0x00, 0x00, 0xA2);
    P2Inputs pi = { 0 }; pi.analog[0] = P2_WHEEL_CENTRE; pi.belt_open = 1; p2io_set_inputs(&pi);
    sci_send((const u8[]){ 0xAA, 0x02, 0x01, 0x13, 0x0A, 0x00, 0x20 }, 7);
    sci_read();
    SAME(in + 4, in_n - 4, 0x0B, 0xFF, 0x55, 0x82, 0x01, 0x13, 0x0A, 0x03, 0x00, 0x00, 0xFF, 0x00, 0x00, 0xA2);
    sci_send((const u8[]){ 0xAA, 0x02, 0x01, 0x11, 0x0B, 0x00, 0x1F }, 7);
    sci_read();
    SAME(in + 4, in_n - 4, 0x0B, 0xFF, 0x55, 0x82, 0x01, 0x11, 0x0B, 0x04, 0x00, 0x00, 0x00, 0x00, 0xA3);
    sci_send((const u8[]){ 0xAA, 0x02, 0x00, 0x02, 0x0C, 0x00, 0x10 }, 7);         /* identity: our 44 bytes */
    sci_read();
    EQ(in[4], 51, "identity: 7 header bytes + 44");
    check(!memcmp(in + 5 + 2 + 5 + 8, "BELT", 4), "identity: the belt board's product code", in[20], 'B');
    /* closed: writes are ignored */
    CMD(0xAA, 0x05, 0x56, 0x38, 0x01, 0xFF, 0x00);
    sci_send((const u8[]){ 0xAA, 0x02, 0x01, 0x13, 0x0D, 0x00, 0x23 }, 7);
    sci_read();
    EQ(in[4], 0, "a closed port answers nothing");
    p2io_ffb_hook = NULL;
}

static void test_cfg(const char *dir) {
    char p[1200];
    snprintf(p, sizeof p, "%s/python2.ini", dir);
    FILE *f = fopen(p, "w");
    fputs("# settings\nhdd_dir = /x/hdd\n  dips=0110  # comment\nav_mode = 15k\np2io_version = E11:2.0.1\nsci1 =\nnope = 1\n", f);
    fclose(f);
    P2Config c;
    p2cfg_defaults(&c);
    EQ(p2cfg_load(&c, p), 0, "python2.ini read");
    check(!strcmp(c.hdd_dir, "/x/hdd"), "hdd_dir", c.hdd_dir[0], '/');
    check(!strcmp(c.dips, "0110"), "dips", c.dips[1], '1');
    EQ(c.av_15k, 1, "av_mode 15k");
    check(!strcmp(c.version, "E11") && c.ver[0] == 2 && c.ver[1] == 0 && c.ver[2] == 1, "p2io_version", c.ver[0], 2);
    EQ(c.sci1[0], 0, "sci1 empty: no board");
    EQ(c.auto_coin, 1, "defaults kept");
    p2io_init(&c);
    CMD(0xAA, 0x02, 0x70, 0x01);
    SAME(in, in_n, 0xAA, 0x09, 0x70, 0x00, 'E', '1', '1', 0x00, 0x02, 0x00, 0x01);
    CMD(0xAA, 0x03, 0x71, 0x27, 0x00);
    SAME(in, in_n, 0xAA, 0x03, 0x71, 0x00, 0x06);
    P2Config d; p2cfg_defaults(&d);
    EQ(p2cfg_load(&d, "/nonexistent/python2.ini"), -1, "no file: -1, defaults");
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "work/python2/build";
    log_file = fopen(getenv("P2_TEST_LOG") ? getenv("P2_TEST_LOG") : "/dev/null", "w");
    test_escape();
    test_commands();
    test_report();
    test_dallas(dir);
    test_sci();
    test_cfg(dir);
    printf("p2io test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
