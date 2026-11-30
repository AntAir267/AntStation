/* Thrill Drive's cabinet boards on SCI port 1, an ACIO bus (python2/DESIGN.md): node 1 the wheel board, node 2
   the seat-belt board. Ours (Unlicense). Codes and replies as the fork answers them [verified: fork devices/
   thrilldrive_handle.cpp, thrilldrive_belt.cpp, read 2026-11-30, behaviour only]; the identity blocks (code
   0x0002) are our own bytes, as the fork's are invented too [guess: the game doesn't check them]. */
#include <string.h>
#include "kernel.h"
#include "p2.h"

static int force, calibrating;
int sci_thrilldrive_calibrating(void) { return calibrating; }
int sci_thrilldrive_force(void) { return force; }

/* code 0x0002: device id (4), flag, version major/minor/revision, product (4), date (16), time (16) */
static int identity(u8 *r, const char *product) {
    memset(r, 0, 44);
    r[0] = 0x03; r[5] = 1; r[6] = 1; r[7] = 0;
    memcpy(r + 8, product, 4);
    memcpy(r + 12, "Nov 30 2026", 11);
    memcpy(r + 28, "00 : 00 : 00", 12);
    return 44;
}

static int wheel(void *ctx, u16 code, const u8 *p, u32 len, u8 *r) {
    (void)ctx;
    switch (code) {
    case 0x0002: return identity(r, "HNDL");
    case 0x0100: force = 0; calibrating = 0; r[0] = 0; return 1;            /* init */
    case 0x0120:                                                             /* force feedback */
        /* payload byte 0 = signed force, byte 3 = 0xFE while calibrating [verified: fork, packet bytes 6 and 9] */
        force = len > 0 ? (s8)p[0] : 0;
        calibrating = len > 3 && p[3] == 0xFE;
        if (!calibrating && p2io_ffb_hook) p2io_ffb_hook(force);
        memset(r, 0, 4);
        return 4;
    }
    r[0] = 0;
    return 1;
}

static int belt(void *ctx, u16 code, const u8 *p, u32 len, u8 *r) {
    (void)ctx; (void)p; (void)len;
    switch (code) {
    case 0x0002: return identity(r, "BELT");
    case 0x0111: memset(r, 0, 4); return 4;
    case 0x0113: {                                                           /* belt state: third byte 0 = fastened */
        const P2Inputs *in = p2io_inputs();
        r[0] = 0; r[1] = 0; r[2] = in && in->belt_open ? 0xFF : 0;
        return 3;
    }
    }
    r[0] = 0;                                                                /* 0x0100 init, 0x0102, 0x0110, ... */
    return 1;
}

void sci_thrilldrive_attach(AcioBus *b) {
    force = calibrating = 0;
    acio_bus_add(b, 1, wheel, NULL);
    acio_bus_add(b, 2, belt, NULL);
}
