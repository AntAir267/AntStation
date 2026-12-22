/* PS1 layer: SIO0, the controller and memory card port (psx-spx "Controllers and Memory Cards"). Our own code.

   The serial port: JOY_DATA (TX/RX, an 8-byte RX FIFO), JOY_STAT, JOY_MODE, JOY_CTRL, JOY_BAUD. A byte written
   while /JOYn is selected (CTRL bit 1; CTRL bit 13 picks the port) goes to the device on that port and its
   answer arrives in the RX FIFO 8 bit times later (BAUD x the mode's factor a bit); when the device acknowledges
   (more bytes to come) /ACK follows about 400 cycles after that, and with CTRL bit 12 set IRQ7 is raised
   (JOY_STAT bit 9 until CTRL bit 4 acknowledges). The first byte picks the device: 0x01 a controller, 0x81 a
   memory card. Deselecting resets the devices' command state.

   Controller (port 1; port 2 empty): a DualShock, starting in digital mode (ID 0x41: buttons) as the real pad
   does; the game switches it to analog (ID 0x73: buttons + sticks rx, ry, lx, ly) through the configuration
   commands: 0x43 enter/leave config (ID 0xF3), 0x44 set digital/analog (and lock), 0x45 status, 0x46, 0x47, 0x4C
   (the fixed tables), 0x4D the rumble mapping (which poll byte drives the small (0x00) and the large (0x01)
   motor). Rumble: the mapped bytes of each 0x42 poll; small on when the byte's bit 0 is set, large 0-255.
   Button state comes from video.c (sio_pad_set: runtime/pads.c, keyboard, scripts), active low on the wire.

   Memory card: 'R' read, 'W' write, 'S' id, 128-byte sectors of the card image in card.c (the FLAG byte: 0x08
   until the first write after insertion). A card absent: no answer, no /ACK (the BIOS and libcard time out). */
#include "ps1.h"

void card_init_default(void);
int card_present(int port);
const u8 *card_sector(int port, u32 sector);
int card_write_sector(int port, u32 sector, const u8 *data);
u8 card_get_flag(int port);

static u16 sio_mode = 0x000d, sio_ctrl, sio_baud = 0x88;
static u8 rx[8];
static int rx_n, irq_flag, ack_level, busy;
static u8 pending_byte;
static int pending_ack;
static s64 ack_at;
static u64 n_tx, n_ctrl, n_pad_polls, n_card_reads, n_card_writes;

/* ---------------------------------------------------------------- the controller */
typedef struct Pad {
    int connected;
    u16 buttons;                    /* pressed = 1 (pads.h order); inverted on the wire */
    u8 sticks[4];                   /* rx, ry, lx, ly */
    int analog, config, locked;
    u8 map[6], small, large;
    /* the command in progress */
    int idx; u8 cmd; u8 resp[32]; int n;
} Pad;
static Pad pads[2] = { { .map = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } }, { .map = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } } };

void sio_pad_set(int port, int connected, u16 buttons, const u8 sticks[4]) {
    if (port < 0 || port > 1) return;
    pads[port].connected = connected;
    pads[port].buttons = buttons;
    memcpy(pads[port].sticks, sticks, 4);
}
void sio_pad_motors(int port, u8 *small, u8 *large) { *small = pads[port & 1].small; *large = pads[port & 1].large; }

static u8 pad_id(const Pad *p) { return p->config ? 0xf3 : p->analog ? 0x73 : 0x41; }

/* the reply to the command byte: the whole answer is laid out at once (bytes 3.. may still change with what
   the host sends: 0x43/0x44/0x46/0x4C/0x4D act on byte 3 and later, see pad_byte) */
static void pad_begin(Pad *p, u8 cmd) {
    p->cmd = cmd;
    memset(p->resp, 0, sizeof p->resp);
    p->resp[0] = 0xff;
    p->resp[2] = 0x5a;
    const int poll = cmd == 0x42 || (cmd == 0x43 && !p->config);
    if (!p->config && cmd != 0x42 && cmd != 0x43) { p->n = 0; return; }   /* unknown outside config: no answer */
    p->resp[1] = pad_id(p);
    int words = pad_id(p) & 15;
    if (p->config) words = 3;
    p->n = 3 + 2 * words;
    if (poll || (p->config && cmd == 0x42)) {
        const u16 b = (u16)~p->buttons;
        p->resp[3] = (u8)b; p->resp[4] = (u8)(b >> 8);
        if (p->analog || p->config) { p->resp[5] = p->sticks[0]; p->resp[6] = p->sticks[1]; p->resp[7] = p->sticks[2]; p->resp[8] = p->sticks[3]; }
        if (cmd == 0x42) n_pad_polls++;
        return;
    }
    switch (cmd) {
    case 0x45: { const u8 r[6] = { 0x01, 0x02, (u8)(p->analog ? 1 : 0), 0x02, 0x01, 0x00 }; memcpy(p->resp + 3, r, 6); break; }
    case 0x47: { const u8 r[6] = { 0x00, 0x00, 0x02, 0x00, 0x01, 0x00 }; memcpy(p->resp + 3, r, 6); break; }
    case 0x4d: memcpy(p->resp + 3, p->map, 6); break;
    default: break;
    }
}

/* host byte i (>= 3) of the command; returns the device's byte for it */
static u8 pad_byte(Pad *p, int i, u8 h) {
    const u8 r = i < p->n ? p->resp[i] : 0xff;
    const int k = i - 3;
    switch (p->cmd) {
    case 0x42:
        if (k >= 0 && k < 6) {
            if (p->map[k] == 0x00) p->small = (h & 1) ? 255 : 0;
            else if (p->map[k] == 0x01) p->large = h;
        }
        break;
    case 0x43: if (k == 0) { p->config = h == 1; } break;        /* takes effect for the next command */
    case 0x44:
        if (k == 0 && p->config) p->analog = h == 1;
        if (k == 1 && p->config) p->locked = h == 3;
        break;
    case 0x46:
        if (k == 0) { const u8 a[5] = { 0x00, 0x01, 0x02, 0x00, 0x0a }, b[5] = { 0x00, 0x01, 0x01, 0x01, 0x14 }; memcpy(p->resp + 4, h ? b : a, 5); }
        break;
    case 0x4c:
        if (k == 0) { memset(p->resp + 4, 0, 5); p->resp[6] = h ? 0x07 : 0x04; }
        break;
    case 0x4d:
        if (k >= 0 && k < 6) { p->map[k] = h; if (k == 5) { p->small = p->large = 0; } }
        break;
    default: break;
    }
    return r;
}

/* ---------------------------------------------------------------- the memory card */
typedef struct Card { int idx; u8 cmd; u32 sector; u8 buf[128]; u8 chk; } Card;
static Card cards[2];

static u8 card_byte(int port, int i, u8 h, int *ack) {
    Card *c = &cards[port];
    *ack = 1;
    if (i == 1) { c->cmd = h; return card_get_flag(port); }
    switch (c->cmd) {
    case 'R': {
        static const u8 hdr[] = { 0, 0, 0x5a, 0x5d, 0, 0, 0x5c, 0x5d };
        if (i == 4) { c->sector = (u32)h << 8; return 0; }
        if (i == 5) { c->sector |= h; c->sector &= 0x3ff; return c->sector >> 8 ? 0 : 0; }
        if (i < 8) return hdr[i];
        if (i == 8) { memcpy(c->buf, card_sector(port, c->sector), 128); n_card_reads++; c->chk = (u8)((c->sector >> 8) ^ (c->sector & 0xff)); return (u8)(c->sector >> 8); }
        if (i == 9) return (u8)c->sector;
        if (i < 138) { const u8 d = c->buf[i - 10]; c->chk ^= d; return d; }
        if (i == 138) return c->chk;
        *ack = 0;
        return 0x47;
    }
    case 'W': {
        if (i == 2) return 0x5a;
        if (i == 3) return 0x5d;
        if (i == 4) { c->sector = (u32)h << 8; c->chk = h; return 0; }
        if (i == 5) { c->sector |= h; c->chk ^= h; return 0; }
        if (i < 134) { c->buf[i - 6] = h; c->chk ^= h; return 0; }
        if (i == 134) { c->chk ^= h; return 0; }       /* the host's checksum: 0 left if it matches */
        if (i == 135) return 0x5c;
        if (i == 136) return 0x5d;
        *ack = 0;
        if (c->sector > 0x3ff) return 0xff;
        if (c->chk) return 0x4e;
        if (!card_write_sector(port, c->sector, c->buf)) return 0x4e;      /* the host couldn't: a bad write, not a good one */
        n_card_writes++;
        return 0x47;
    }
    case 'S': {
        static const u8 r[] = { 0, 0, 0x5a, 0x5d, 0x5c, 0x5d, 0x04, 0x00, 0x00, 0x80 };
        if (i >= 9) *ack = 0;
        return i < 10 ? r[i] : 0xff;
    }
    default: *ack = 0; return 0xff;
    }
}

/* ---------------------------------------------------------------- the port */
static int dev_kind = 0, dev_idx = 0;           /* 0 none chosen, 1 pad, 2 card, -1 nothing answers */

static void deselect(void) {
    dev_kind = 0; dev_idx = 0;
    for (int i = 0; i < 2; i++) { pads[i].idx = 0; pads[i].n = 0; cards[i].idx = 0; }
}

static u8 transfer(u8 h, int *ack) {
    const int port = (sio_ctrl >> 13) & 1;
    *ack = 0;
    if (dev_idx == 0) {
        if (h == 0x01 && pads[port].connected) dev_kind = 1;
        else if (h == 0x81 && card_present(port)) dev_kind = 2;
        else dev_kind = -1;
        dev_idx = 1;
        if (dev_kind > 0) { *ack = 1; return 0xff; }
        return 0xff;
    }
    const int i = dev_idx++;
    if (dev_kind == 1) {
        Pad *p = &pads[port];
        if (i == 1) { pad_begin(p, h); if (!p->n) return 0xff; *ack = 1; return p->resp[1]; }
        if (i >= p->n) return 0xff;
        const u8 r = i == 2 ? p->resp[2] : pad_byte(p, i, h);
        *ack = i < p->n - 1;
        return r;
    }
    if (dev_kind == 2) return card_byte(port, i, h, ack);
    return 0xff;
}

static s64 byte_cycles(void) {
    static const int factor[4] = { 1, 1, 16, 64 };
    const int b = sio_baud ? sio_baud : 0x88;
    return (s64)b * factor[sio_mode & 3] * 8;
}

void sio_event(void) {
    const s64 now = ps1_cpu.cycles;
    if (busy && now >= ack_at - 400) {          /* the byte has arrived */
        busy = 0;
        if (rx_n < 8) rx[rx_n++] = pending_byte;
        if (!pending_ack) { ack_at = 0; return; }
    }
    if (ack_at && now >= ack_at) {
        ack_at = 0;
        ack_level = 1;
        if (sio_ctrl & 0x1000) { irq_flag = 1; irq_raise(IRQ_SIO0); }
        return;
    }
    if (busy) sched_at(EV_SIO, ack_at - 400);
    else if (ack_at) sched_at(EV_SIO, ack_at);
}

static void tx(u8 h) {
    n_tx++;
    ack_level = 0;
    if (!(sio_ctrl & 2)) { pending_byte = 0xff; pending_ack = 0; }
    else pending_byte = transfer(h, &pending_ack);
    busy = 1;
    const s64 t = ps1_cpu.cycles + byte_cycles();
    ack_at = t + 400;
    sched_at(EV_SIO, t);
}

void sio_stats(FILE *f) {
    fprintf(f, "sio0: %llu bytes sent, %llu control writes, %llu pad polls (pad %s, ID %02x), card reads %llu, writes %llu\n",
            (unsigned long long)n_tx, (unsigned long long)n_ctrl, (unsigned long long)n_pad_polls,
            pads[0].connected ? "in" : "out", pad_id(&pads[0]), (unsigned long long)n_card_reads, (unsigned long long)n_card_writes);
}

static u32 stat_word(void) {
    return (busy ? 0 : 0x5u) | 0x1u | (rx_n ? 0x2u : 0) | (ack_level ? 0x80u : 0) | (irq_flag ? 0x200u : 0);
}

u32 sio_read(u32 a, int size) {
    if (a >= 0x1f801050) {                                         /* SIO1: nothing attached */
        switch (a & 0xf) { case 0x0: return 0xff; case 0x4: return 0x5; default: return 0; }
    }
    switch (a & 0xf) {
    case 0x0: {
        u32 v = 0xff;
        if (rx_n) { v = rx[0]; memmove(rx, rx + 1, (size_t)--rx_n); }
        (void)size;
        return size == 1 ? v : v | 0xffffff00u;
    }
    case 0x4: return stat_word();
    case 0x8: return sio_mode;
    case 0xa: return sio_ctrl;
    case 0xe: return sio_baud;
    }
    return 0;
}

void sio_write(u32 a, u32 v, int size) {
    (void)size;
    if (a >= 0x1f801050) return;
    switch (a & 0xf) {
    case 0x0: tx((u8)v); break;
    case 0x8: sio_mode = (u16)v; break;
    case 0xa:
        n_ctrl++;
        if (v & 0x40) {                                            /* reset */
            sio_ctrl = 0; rx_n = 0; irq_flag = 0; ack_level = 0; busy = 0; ack_at = 0; deselect();
            sio_mode = 0x000d; sio_baud = 0x88;
            return;
        }
        if (v & 0x10) { irq_flag = 0; ack_level = 0; }             /* acknowledge */
        if (!(v & 2) || ((v ^ sio_ctrl) & 0x2000)) deselect();     /* /JOY released or the port changed */
        sio_ctrl = (u16)(v & ~0x50u);
        break;
    case 0xe: sio_baud = (u16)v; break;
    }
}
