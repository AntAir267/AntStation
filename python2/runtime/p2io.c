/* The P2IO board ("Python 210" USB I/O) as a device behind the usbd HLE (python2/DESIGN.md "The P2IO device
   model"): its USB descriptors, the command parser on EP2 OUT / EP1 IN, the JAMMA report on EP3, coins, DIP
   switches, AV mode, lamps, the two Dallas dongles and the SCI ports. Ours (Unlicense). The protocol as the design
   describes it [verified: fork usb-python2.cpp/.h and devices/acio.cpp, read 2026-11-30 for behaviour only, unless
   marked]; the game's own traffic is the final check.

   Commands (host to board, after ACIO unescaping): AA len seq cmd params..., len + 2 bytes in all; bytes before an
   AA are dropped; a command may span OUT transfers. Replies (board to host): AA, then escaped [n][seq][0][payload],
   n = the byte count after it. One complete command is answered per IN transfer that finds no reply bytes waiting;
   a reply longer than the transfer continues in the next [guess: the driver reads 64 at a time]. */
#include <string.h>
#include "kernel.h"
#include "p2.h"

static P2Config cfg;
static P2Inputs inputs;
static u32 jamma = P2_JAMMA_IDLE;
static u16 coins[2];
static int coin_held[2];
static u32 lamps;
static P2Dongle dongles[2];
static int dongle_sel = -1;
static AcioBus sci[4];
void (*p2io_ffb_hook)(int force);

static u8 cmd[4096]; static u32 cmd_n; static int cmd_ff;    /* unescaped command bytes waiting */
static u8 out[4096]; static u32 out_n;                        /* framed reply bytes waiting for EP1 IN */
static u8 last[1024]; static u32 last_n;                      /* the last framed reply (RESEND) */

/* our own descriptor block: device, configuration, one vendor-class interface, EP3 interrupt IN 16 bytes every
   3 ms, EP1 bulk IN 64, EP2 bulk OUT 64; VID 0x0000, PID 0x7305 [verified: fork descriptor table for the ids,
   endpoints and sizes; the rest (bcdUSB, power, order) is ours, a guess] */
static const u8 descriptors[] = {
    18, 1, 0x10, 0x01, 0, 0, 0, 8, 0x00, 0x00, 0x05, 0x73, 0x00, 0x01, 0, 0, 0, 1,
    9, 2, 39, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 3, 0xFF, 0, 0, 0,
    7, 5, 0x83, 3, 16, 0, 3,
    7, 5, 0x81, 2, 64, 0, 0,
    7, 5, 0x02, 2, 64, 0, 0,
};
const u8 *p2io_descriptors(u32 *len) { *len = sizeof descriptors; return descriptors; }

void p2io_set_inputs(const P2Inputs *in) { inputs = *in; }
const P2Inputs *p2io_inputs(void) { return &inputs; }
u16 p2io_coins(int slot) { return slot >= 0 && slot < 2 ? coins[slot] : 0; }
u32 p2io_lamps(void) { return lamps; }
const P2Dongle *p2io_dongle(int slot) { return slot >= 0 && slot < 2 ? &dongles[slot] : NULL; }

void p2io_init(const P2Config *c) {
    cfg = *c;
    memset(&inputs, 0, sizeof inputs);
    inputs.analog[0] = P2_WHEEL_CENTRE;
    jamma = P2_JAMMA_IDLE;
    coins[0] = coins[1] = 0; coin_held[0] = coin_held[1] = 0;
    lamps = 0; dongle_sel = -1;
    cmd_n = out_n = last_n = 0; cmd_ff = 0;
    const char *paths[2] = { cfg.dongle_black, cfg.dongle_white };
    for (int s = 0; s < 2; s++) {
        if (!paths[s][0]) dallas_blank(&dongles[s], s);
        else if (dallas_load(&dongles[s], paths[s]) == 0) LOG("p2io: dongle %d from %s", s, paths[s]);
    }
    memset(sci, 0, sizeof sci);
    if (!strcmp(cfg.sci1, "thrilldrive")) sci_thrilldrive_attach(&sci[1]);
    else if (cfg.sci1[0]) LOG("p2io: sci1 = %s: no such board", cfg.sci1);
}

/* ------------------------------------------------------------------------------- EP2 OUT */
void p2io_out(const u8 *data, u32 n) {
    u8 tmp[1024];
    while (n) {
        const u32 take = n < sizeof tmp ? n : (u32)sizeof tmp;
        const u32 u = acio_unescape(data, take, tmp, &cmd_ff);
        if (cmd_n + u > sizeof cmd) { LOG("p2io: command buffer overflow, %u bytes dropped", cmd_n); cmd_n = 0; }
        memcpy(cmd + cmd_n, tmp, u); cmd_n += u;
        data += take; n -= take;
    }
}

/* ------------------------------------------------------------------------------- commands */
static void frame(const u8 *body, u32 n) {
    u8 f[600], e[1300];
    f[0] = (u8)n;
    memcpy(f + 1, body, n);
    e[0] = 0xAA;
    const u32 en = acio_escape(f, n + 1, e + 1) + 1;
    if (out_n + en > sizeof out) { LOG("p2io: reply queue full"); return; }
    memcpy(out + out_n, e, en); out_n += en;
    if (en <= sizeof last) { memcpy(last, e, en); last_n = en; }
}

static u8 dip_bits(void) {
    u8 v = 0;
    for (int i = 0; i < 4; i++) if (cfg.dips[i] == '1') v |= (u8)(1u << (3 - i));
    return v & 0x7F;
}

/* the oldest complete command, answered into out[]; 0 when none is complete */
static int answer(void) {
    u32 at = 0;
    while (at < cmd_n && cmd[at] != 0xAA) at++;
    if (at) { memmove(cmd, cmd + at, cmd_n - at); cmd_n -= at; }
    if (cmd_n < 4) return 0;
    const u32 total = (u32)cmd[1] + 2;
    if (total < 4) { memmove(cmd, cmd + 1, --cmd_n); return 0; }
    if (cmd_n < total) return 0;
    const u8 seq = cmd[2], c = cmd[3], *p = cmd + 4;
    const u32 np = total - 4;
    u8 P[64] = { 0 };
    memcpy(P, p, np < sizeof P ? np : sizeof P);
    u8 r[512];
    u32 n = 0;
    r[n++] = seq; r[n++] = 0;                    /* status: ok */
    switch (c) {
    case 0x01:                                   /* GET_VERSION: product code (4), major, minor, revision */
        memset(r + n, 0, 4); memcpy(r + n, cfg.version, strnlen(cfg.version, 3)); n += 4;
        r[n++] = cfg.ver[0]; r[n++] = cfg.ver[1]; r[n++] = cfg.ver[2];
        break;
    case 0x02:                                   /* RESEND [guess: the last reply again, as it was] */
        memmove(cmd, cmd + total, cmd_n - total); cmd_n -= total;
        if (last_n && out_n + last_n <= sizeof out) { memcpy(out + out_n, last, last_n); out_n += last_n; }
        return 1;
    case 0x03:                                   /* FWRITEMODE (0xAA): never entered */
        LOG("p2io: firmware write mode asked for (%02x): answered 0, not entered", P[0]);
        r[n++] = 0;
        break;
    case 0x05: LOG("p2io: watchdog %02x", P[0]); r[n++] = 0; break;
    case 0x22: TRACE("p2io: AV mask %02x", P[0]); r[n++] = 0; break;
    case 0x23: r[n++] = cfg.av_15k ? 0x80 : 0x00; break;
    case 0x24:                                   /* LAMP_OUT: 0xFF + u32 = all, else lamp, state [guess: layout] */
        if (P[0] == 0xFF) memcpy(&lamps, P + 1, 4);
        else if (P[0] < 32) lamps = P[1] ? lamps | (1u << P[0]) : lamps & ~(1u << P[0]);
        r[n++] = 0;
        break;
    case 0x25: {                                 /* DALLAS: 0/1 select and read, 2 read the selected, 3 write */
        const u8 sub = P[0];
        if (sub <= 2) {
            if (sub != 2) dongle_sel = sub;
            if (dongle_sel >= 0) { r[n++] = (u8)dongles[dongle_sel].loaded; memcpy(r + n, dongles[dongle_sel].b, 40); }
            else { r[n++] = 0; memset(r + n, 0, 40); memcpy(r + n, p + 1, np > 1 ? (np - 1 < 40 ? np - 1 : 40) : 0); }
            n += 40;
        } else {
            if (sub == 3) LOG("p2io: dongle write ignored (the image is never rewritten)");
            else LOG("p2io: DALLAS sub-command %u", sub);
            r[n++] = 0; memset(r + n, 0, 40); memcpy(r + n, p + 1, np > 1 ? (np - 1 < 40 ? np - 1 : 40) : 0); n += 40;
        }
        break;
    }
    case 0x26: r[n++] = 0; break;                /* SEND_IR */
    case 0x27: r[n++] = dip_bits(); break;       /* READ_DIPSWITCH: DIP n at bit 4 - n */
    case 0x28: memset(r + n, 0, 4); n += 4; break;   /* GET_JAMMA_POR */
    case 0x29: case 0x2A: r[n++] = 0; break;     /* PORT_READ, PORT_READ_POR */
    case 0x2F: r[n++] = 0; break;                /* JAMMA_START: success */
    case 0x31:                                   /* COIN_STOCK: 0, then both slots' counts big-endian */
        r[n++] = 0;
        r[n++] = (u8)(coins[0] >> 8); r[n++] = (u8)coins[0]; r[n++] = (u8)(coins[1] >> 8); r[n++] = (u8)coins[1];
        break;
    case 0x32: case 0x33: case 0x34:             /* COIN_COUNTER (0x1x merge), BLOCKER, COUNTER_OUT */
        TRACE("p2io: coin command %02x %02x %02x", c, P[0], P[1]);
        r[n++] = 0;
        break;
    case 0x38: {                                 /* SCI_SETUP port, op, param: op 0 opens, 0xFF closes [guess] */
        const u8 port = P[0], op = P[1];
        LOG("p2io: SCI port %u setup %02x %02x", port, op, P[2]);
        if (port < 4 && op == 0) { acio_bus_reset(&sci[port]); sci[port].open = 1; }
        else if (port < 4 && op == 0xFF) sci[port].open = 0;
        r[n++] = 0;
        break;
    }
    case 0x3A: {                                 /* SCI_WRITE port, len, bytes: answers len */
        const u8 port = P[0];
        u32 len = P[1];
        if (len > np - 2) len = np >= 2 ? np - 2 : 0;
        if (port < 4) acio_bus_write(&sci[port], p + 2, len);
        r[n++] = P[1];
        break;
    }
    case 0x3B: {                                 /* SCI_READ port, len: count, then up to len bytes */
        const u8 port = P[0];
        u32 want = P[1]; if (want > 255) want = 255;
        const u32 got = port < 4 ? acio_bus_read(&sci[port], r + n + 1, want) : 0;
        r[n++] = (u8)got;
        n += got;
        break;
    }
    default:
        LOG("p2io: command %02x (%u parameter bytes) not known: status only", c, np);
    }
    memmove(cmd, cmd + total, cmd_n - total); cmd_n -= total;
    frame(r, n);
    return 1;
}

/* ------------------------------------------------------------------------------- EP1 IN */
u32 p2io_in(u8 *buf, u32 max) {
    if (!max) return 0;
    if (!out_n) answer();
    if (!out_n) { buf[0] = 0; return 1; }        /* nothing pending: one 0 byte, as the fork [guess: a real board NAKs] */
    const u32 n = out_n < max ? out_n : max;
    memcpy(buf, out, n);
    memmove(out, out + n, out_n - n);
    out_n -= n;
    return n;
}

/* ------------------------------------------------------------------------------- EP3 IN */
#define KNOWN (P2_IN_START | P2_IN_SHIFTDN | P2_IN_SHIFTUP | P2_IN_TEST | P2_IN_COIN1 | P2_IN_SERVICE | P2_IN_COIN2)
static void be16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
void p2io_report(u8 o[12]) {
    jamma ^= 2;                                  /* the board's heartbeat: a board that stops flipping it is a security error */
    jamma = (jamma & ~KNOWN) | (KNOWN & ~inputs.pressed);    /* active low */
    const u32 cbit[2] = { P2_IN_COIN1, P2_IN_COIN2 };
    for (int s = 0; s < 2; s++) {                /* one coin per press [verified: fork counts edges here] */
        if (inputs.pressed & cbit[s]) { if (!coin_held[s]) { coins[s]++; coin_held[s] = 1; } }
        else coin_held[s] = 0;
    }
    memcpy(o, &jamma, 4);
    u16 wheel = inputs.analog[0];
    if (sci_thrilldrive_calibrating() && !strcmp(cfg.sci1, "thrilldrive")) {
        /* the wheel follows its motor while the game calibrates [verified: fork; guess on the real board] */
        int f = sci_thrilldrive_force();
        if (f < 0) f = 0;
        wheel = (u16)(0xFFFF - (0xFFFF * f) / 127);
    }
    be16(o + 4, wheel); be16(o + 6, inputs.analog[1]); be16(o + 8, inputs.analog[2]); be16(o + 10, inputs.analog[3]);
}
