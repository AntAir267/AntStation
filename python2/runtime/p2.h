/* The Konami Python 2 layer's interface (python2/DESIGN.md). Ours (Unlicense). */
#pragma once
#include "ee.h"

/* hddfs.c: hdd0: and pfsN: over the player's folders; writes go to save_dir only. Any root may be NULL. */
void hddfs_init(const char *hdd_dir, const char *plain_dir, const char *save_dir);
void hddfs_unmount_all(void);

/* ---------------------------------------------------------------------------------------- p2cfg.c */
/* <share>/python2.ini, plain `key = value` lines, # comments. A game sets its defaults first; the file wins. */
typedef struct P2Config {
    char hdd_dir[1024], plain_dir[1024], save_dir[1024];
    char dongle_black[1024], dongle_white[1024];
    char dips[8];                      /* "0000": DIP 1..4, '1' = on */
    int av_15k;                        /* av_mode = 15k (else 31k) */
    int auto_coin, ffb_rumble, wheel_deadzone;
    char sci1[32];                     /* the board on SCI port 1: "thrilldrive" or "" */
    char version[8]; u8 ver[3];        /* p2io_version = D44:1.6.4 */
    char boot_args[256];
} P2Config;
void p2cfg_defaults(P2Config *c);
int p2cfg_load(P2Config *c, const char *path);       /* 0 read, -1 no file (defaults kept) */
int p2cfg_set(P2Config *c, const char *key, const char *value);   /* 0 known key, -1 unknown */

/* ---------------------------------------------------------------------------------------- acio.c */
/* ACIO framing: 0xFF escapes the next byte (sent inverted); 0xAA and 0xFF are escaped on the way out */
u32 acio_escape(const u8 *in, u32 n, u8 *out);       /* out needs 2n bytes */
u32 acio_unescape(const u8 *in, u32 n, u8 *out, int *pending_ff);   /* *pending_ff carries a trailing 0xFF */
u8 acio_sum(const u8 *p, u32 n);
/* A node bus on one SCI port: packets `AA node code(BE16) seq len payload sum` (unescaped), replies queued for
   SCI_READ already framed and escaped. A node handler fills its reply payload and returns its length, or -1 for
   no reply. */
typedef int (*AcioNodeFn)(void *ctx, u16 code, const u8 *payload, u32 len, u8 *reply);
typedef struct AcioBus {
    int open;
    AcioNodeFn node[8]; void *ctx[8]; int n_nodes;   /* node 1.. (0 is the bus itself) */
    u8 q[4096]; u32 qn;                              /* bytes waiting for SCI_READ */
    u8 in[1024]; u32 inn;                            /* unescaped bytes of a packet still arriving */
} AcioBus;
void acio_bus_reset(AcioBus *b);
void acio_bus_add(AcioBus *b, int node, AcioNodeFn fn, void *ctx);
void acio_bus_write(AcioBus *b, const u8 *escaped, u32 n);
u32 acio_bus_read(AcioBus *b, u8 *out, u32 max);

/* ---------------------------------------------------------------------------------------- dallas.c */
/* a 40-byte dongle image, in reply order: serial (8: family, 6 bytes, CRC-8) then payload (32, CRC in byte 31) */
typedef struct P2Dongle { int loaded; u8 b[40]; } P2Dongle;
u8 dallas_crc8(u8 crc, const u8 *p, u32 n);          /* Dallas/Maxim 1-wire CRC-8 */
int dallas_serial_ok(const u8 s[8]);
int dallas_payload_ok(const u8 p[32]);
int dallas_from_bytes(P2Dongle *d, const u8 *img, u32 n);   /* either byte order; 0 ok, -1 rejected */
int dallas_load(P2Dongle *d, const char *path);      /* 0 ok, -1 missing or bad (then an empty slot) */
void dallas_blank(P2Dongle *d, int slot);            /* our own present blank dongle */

/* ---------------------------------------------------------------------------------------- p2io.c */
/* cabinet inputs as the P2IO sees them (stage 7 fills them from runtime/pads.c) */
#define P2_IN_START   0x00000100u
#define P2_IN_SHIFTDN 0x00000200u
#define P2_IN_SHIFTUP 0x00000400u
#define P2_IN_TEST    0x10000000u
#define P2_IN_COIN1   0x20000000u
#define P2_IN_SERVICE 0x40000000u
#define P2_IN_COIN2   0x80000000u
#define P2_JAMMA_IDLE 0xF0FFFF80u
typedef struct P2Inputs {
    u32 pressed;                       /* P2_IN_* bits held */
    u16 analog[4];                     /* 0 wheel (0xFFFF left .. 0 right), 1 accelerator, 2 brake, 3 unused */
    int belt_open;                     /* the seat belt is unfastened [guess: fastened by default] */
} P2Inputs;
#define P2_WHEEL_CENTRE 0x7FDF
void p2io_init(const P2Config *cfg);                 /* also loads the dongles and the SCI boards */
void p2io_set_inputs(const P2Inputs *in);
extern void (*p2io_ffb_hook)(int force);             /* the wheel's force command (-128..127), outside calibration */
const u8 *p2io_descriptors(u32 *len);                /* device, configuration, interface, 3 endpoints */
void p2io_out(const u8 *data, u32 n);                /* EP2 bulk OUT */
u32 p2io_in(u8 *buf, u32 max);                       /* EP1 bulk IN: the next reply bytes, or one 0 byte */
void p2io_report(u8 out[12]);                        /* EP3 interrupt IN: one poll */
u16 p2io_coins(int slot);
u32 p2io_lamps(void);
const P2Dongle *p2io_dongle(int slot);
const P2Inputs *p2io_inputs(void);

/* sci_thrilldrive.c: TD3's wheel (node 1) and seat-belt (node 2) boards on an ACIO bus */
void sci_thrilldrive_attach(AcioBus *b);
int sci_thrilldrive_calibrating(void);
int sci_thrilldrive_force(void);

/* usbd.c: Sony's usbd as HLE on the IOP core, one device (the P2IO). Register with iop_add_installer(usbd_install)
   before the core starts; it is installed again on every core reset. */
void usbd_install(void);
int usbd_thread_id(void);              /* the IOP thread that runs the driver's callbacks */
u64 usbd_polls(void);                  /* EP3 reports sent */
void usbd_replug(void);                /* a test switch: disconnect, then probe and connect again */
