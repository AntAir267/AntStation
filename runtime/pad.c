/* PADMAN (RPC 0x80000100 / 0x80000101) and the pad data it delivers.

   The game's libpad is the PS2 SDK's "new" one (padman 2.x) [verified: decompiles of 0x111ba0
   init, 0x111ce0, 0x111e00 open, 0x112d48 version]: each call sends a 128-byte block, command at
   +0, port +4, slot +8, results at +0xc (and +0x14). Open passes the address of a 256-byte area
   in EE memory (two 128-byte frames) that the IOP rewrites every frame; libpad reads the frame
   with the higher frame counter. The frame is what the disc's own PADMAN.IRX builds for a
   configured DualShock 2 in analog mode [verified 2026-11-18: F&F's PADMAN.IRX frame builder and
   both games' libpads (3000 and 2130) read the same offsets; fastfurious-native/work/pad/PAD.md]. */
#include <string.h>
#include "kernel.h"
#include "iop.h"
#include "pad.h"

static u32 areas[2][4];         /* [port][slot] -> EE address of the pad area, 0 = closed */
static u32 actbuf[2][4];        /* IOP buffer per port/slot where libpad DMAs actuator (rumble) data */
static u32 frame_no;
static PadState g_pad[2];

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static void wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }

void pad_set_state(int port, const PadState *s) { if (port >= 0 && port < 2) g_pad[port] = *s; }

void rpc_pad(u32 fno, const u8 *in, u32 insize, u8 *out, u32 *outsize, u32 ee_recv) {
    (void)fno; (void)insize; (void)ee_recv;
    memcpy(out, in, *outsize < 128 ? *outsize : 128);
    u32 cmd = rd32(in), port = rd32(in + 4), slot = rd32(in + 8);
    switch (cmd) {
    case 0x12: wr32(out + 0xc, 0x0400); break;                 /* version: libpad wants 4.x */
    case 0x10: case 0x0f: wr32(out + 0xc, 1); break;            /* init, end */
    case 0x01:                                                  /* open */
        if (port < 2 && slot < 4) {
            areas[port][slot] = rd32(in + 0x10);
            if (!actbuf[port][slot]) actbuf[port][slot] = iop_alloc(64);
        }
        TRACE("pad open port %u slot %u area %08x", port, slot, rd32(in + 0x10));
        /* +0x14: the IOP address libpad's SetActDirect DMAs 32 bytes to every frame (small motor
           at +12, large at +13 of the half it picks) [verified: PAD.md] */
        wr32(out + 0xc, 1); wr32(out + 0x14, port < 2 && slot < 4 ? actbuf[port][slot] : 0);
        break;
    case 0x0a:                                                  /* SetButtonInfo (enter/exit press mode): result at +0x10 */
        wr32(out + 0xc, 1); wr32(out + 0x10, 1); wr32(out + 0x14, 1);
        break;
    case 0x0e:                                                  /* close */
        if (port < 2 && slot < 4) areas[port][slot] = 0;
        wr32(out + 0xc, 1);
        break;
    default:
        TRACE("pad command %#x port %u slot %u [%08x %08x]", cmd, port, slot, rd32(in + 0xc), rd32(in + 0x10));
        wr32(out + 0xc, 1); wr32(out + 0x14, 1);
    }
}

/* Every frame: write each open pad's current state into its area (both frames). */
void pad_vsync(void) {
    frame_no++;
    for (int port = 0; port < 2; port++) for (int slot = 0; slot < 4; slot++) {
        u32 a = areas[port][slot];
        if (!a) continue;
        u8 f[128];
        memset(f, 0, sizeof f);
        int connected = slot == 0 && (port == 0 || g_pad[port].connected);
        const PadState *s = &g_pad[port];
        if (connected) {
            f[0] = 0; f[1] = 0x73;                            /* ok, DualShock analog */
            u16 b = (u16)~s->buttons;                         /* active low */
            f[2] = (u8)b; f[3] = (u8)(b >> 8);                  /* Select..Left, then L2..Square [verified: Start ignored at the title when swapped] */
            f[4] = s->rx; f[5] = s->ry; f[6] = s->lx; f[7] = s->ly;
            memcpy(f + 8, s->pressure, 12);
            memset(f + 20, 0, 12);
        } else memset(f, 0xff, 32);
        wr32(f + 0x58, frame_no);
        wr32(f + 0x60, connected ? 32 : 0);                   /* length */
        if (connected) {                                      /* a configured DualShock 2, as PADMAN.IRX reports it */
            static const u8 act[8] = { 0x01, 0x02, 0x00, 0x0a, 0x01, 0x01, 0x01, 0x14 };   /* actuator info (2 motors) */
            static const u8 comb[4] = { 0x02, 0x00, 0x01, 0x00 };
            static const u8 align[6] = { 0x00, 0x01, 0xff, 0xff, 0xff, 0xff };
            memcpy(f + 0x30, act, 8); memcpy(f + 0x40, comb, 4); memcpy(f + 0x28, align, 6);
            u16 modes[4] = { 4, 7, 0, 0 };                    /* mode ids: digital, DualShock */
            memcpy(f + 0x50, modes, 8);
            f[0x64] = 2;                                      /* modeConfig: read from the pad */
            f[0x65] = 0x73;                                   /* modeCurId */
            f[0x66] = 3;                                      /* model: DualShock 2 */
            f[0x67] = 1;                                      /* buttonDataReady */
            f[0x68] = 2;                                      /* nrOfModes */
            f[0x69] = 1;                                      /* modeCurOffs: analog */
            f[0x6a] = 2;                                      /* nrOfActuators */
            f[0x6b] = 1;                                      /* numActComb */
            f[0x72] = 1;                                      /* ok: mode/actuator info read (every info call checks it) */
            f[0x79] = 0xff; f[0x7a] = 0xff; f[0x7b] = 0x03; f[0x7c] = 0x00;   /* button mask: pressure-capable */
        }
        f[0x70] = connected ? 6 : 0;                          /* state: stable / disconnected */
        f[0x71] = 0;                                          /* reqState: complete */
        sif_ee_write(a, f, 128);
        sif_ee_write(a + 128, f, 128);
    }
}
