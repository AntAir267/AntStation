/* usbd HLE (python2/runtime/usbd.c) with the P2IO model behind it. A hand-made IRX imports usbd 4-11 and 13 (and
   thbase GetThreadId, intrman QueryIntrContext for the callback to report where it runs); hand-written R3000
   code in IOP memory acts as the driver (LDD): probe, connect and the transfer-done callback. The test registers
   the LDD and queues transfers from C as python2.irx would, runs the IOP core, and checks: probe then connect on
   the layer's thread with the driver's gp, the descriptor scan, pipe ids, private data, the port path, a
   GET_VERSION OUT/IN round trip through p2io.c, control requests, 100 EP3 polls 3 ms of IOP time apart with the
   heartbeat bit flipping, every callback on the layer's thread and not in interrupt context, a replug, and no
   missing usbd import. No game files.
   Build and run: make -f python2/tests/python2.mk check. Prints "usbd test: N checks, 0 failed". */
#include "iop_stubs.h"
#include "p2.h"
#undef A0
#undef A1
#undef A2
#undef A3
#undef T0
#undef T1

static int checks, failed;
static void check(int ok, const char *what, s64 got, s64 want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %lld / %#llx, want %lld / %#llx)\n", what, (long long)got, (unsigned long long)got, (long long)want, (unsigned long long)want); }
}
#define EQ(got, want, what) do { s64 g_ = (s64)(got), w_ = (s64)(want); check(g_ == w_, what, g_, w_); } while (0)

static u32 I(u32 op, u32 rs, u32 rt, u32 imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
static u32 R(u32 funct, u32 rs, u32 rt, u32 rd, u32 sa) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | funct; }
enum { ZERO, AT, V0, V1, A0, A1, A2, A3, T0, T1, T2, T3, GP = 28, SP = 29, RA = 31 };
#define NOP 0u
#define JR_RA R(0x08, RA, 0, 0, 0)
#define LUI(rt, v) I(0x0F, 0, rt, (v) >> 16)
#define ADDIU(rt, rs, v) I(0x09, rs, rt, v)
#define LW(rt, off, base) I(0x23, base, rt, off)
#define SW(rt, off, base) I(0x2B, base, rt, off)
#define ADDU(rd, rs, rt) R(0x21, rs, rt, rd, 0)
#define OR(rd, rs, rt) R(0x25, rs, rt, rd, 0)
#define SLL(rd, rt, sa) R(0x00, 0, rt, rd, sa)
#define ANDI(rt, rs, v) I(0x0C, rs, rt, v)

#define FLAGS 0x00160000u   /* +0 probe dev, +4 connects, +8 connect dev, +0xC probe gp, +0x10 callbacks, +0x14 disconnects,
                               +0x100 + 16 n: {result, count, arg, thread | interrupt << 16} */
#define LDD   0x00161000u
#define CODE  0x00162000u
#define BUF   0x00170000u
#define DRIVER_GP 0x00178000u

static u32 ids[16], stub_at[64];
static int link_module(void) {
    u8 elf[0x400];
    memset(elf, 0, sizeof elf);
#define PUT32(at, v) do { u32 v_ = (v); memcpy(elf + (at), &v_, 4); } while (0)
#define PUT16(at, v) do { u16 v_ = (v); memcpy(elf + (at), &v_, 2); } while (0)
    memcpy(elf, "\177ELF\1\1\1", 7);
    PUT16(16, 0xFF80); PUT16(18, 8); PUT32(20, 1);
    PUT32(28, 52); PUT16(40, 52); PUT16(42, 32); PUT16(44, 2);
    PUT32(52, 0x70000080u); PUT32(56, 0x80);
    PUT32(84, 1); PUT32(88, 0x100); PUT32(100, 0x200); PUT32(104, 0x200);
    PUT32(0x84, 0x180);
    static const u32 usbd_idx[] = { 4, 5, 6, 7, 8, 9, 10, 11, 13 };
    /* usbd at module +0, thbase at +0x70, intrman at +0xA0 */
    PUT32(0x100, 0x41E00000u); PUT32(0x108, 0x102); memcpy(elf + 0x10C, "usbd", 4);
    for (u32 i = 0; i < 9; i++) { PUT32(0x114 + i * 8, 0x03E00008u); PUT32(0x118 + i * 8, 0x24000000u | usbd_idx[i]); }
    PUT32(0x170, 0x41E00000u); PUT32(0x178, 0x101); memcpy(elf + 0x17C, "thbase", 6);
    PUT32(0x184, 0x03E00008u); PUT32(0x188, 0x24000000u | 20);
    PUT32(0x1A0, 0x41E00000u); PUT32(0x1A8, 0x101); memcpy(elf + 0x1AC, "intrman", 7);
    PUT32(0x1B4, 0x03E00008u); PUT32(0x1B8, 0x24000000u | 23);
    PUT32(0x280, JR_RA); PUT32(0x284, ADDIU(V0, ZERO, 0));
    const int id = iop_core_load("host:USBDTEST.IRX", elf, sizeof elf, "", 0);
    const IopModule *m = id > 0 ? iop_module_at(id - 1) : NULL;
    check(m && m->started && m->result == 0, "test driver module loads and starts", m ? m->result : 99, 0);
    if (!m) return -1;
    for (u32 i = 0; i < 9; i++) {
        const u32 w = iop_ram32(m->base + 0x14 + i * 8);
        check(w >> 26 == IOP_HLE_OP, "usbd export linked to an HLE function", w >> 26, IOP_HLE_OP);
        ids[usbd_idx[i]] = w & 0x03FFFFFFu;
    }
    stub_at[20] = m->base + 0x84; stub_at[23] = m->base + 0xB4;
    for (int i = 0; i < iop_missing_count(); i++) check(0, "a missing import", iop_missing_at(i)->index, 0);
    return 0;
#undef PUT32
#undef PUT16
}
static u32 hcall(u32 index, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5) {
    IopCpu c;
    memset(&c, 0, sizeof c);
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[29] = 0x1C0000u;
    iop_set_ram32(0x1C0010u, a4); iop_set_ram32(0x1C0014u, a5);
    iop_call_hle(&c, ids[index]);
    return c.r[2];
}
static u32 JAL(u32 a) { return 3u << 26 | ((a >> 2) & 0x03FFFFFFu); }
static void code(u32 at, const u32 *w, int n) { for (int i = 0; i < n; i++) iop_set_ram32(at + 4u * (u32)i, w[i]); }

#define PROBE (CODE)
#define CONNECT (CODE + 0x40)
#define DISCONNECT (CODE + 0x80)
#define DONE (CODE + 0x100)
static void write_driver(void) {
    const u32 probe[] = { LUI(T0, FLAGS), SW(A0, 0, T0), SW(GP, 0xC, T0), JR_RA, ADDIU(V0, ZERO, 1) };
    const u32 connect[] = { LUI(T0, FLAGS), LW(T1, 4, T0), ADDIU(T1, T1, 1), SW(T1, 4, T0), SW(A0, 8, T0), JR_RA, ADDIU(V0, ZERO, 0) };
    const u32 disconnect[] = { LUI(T0, FLAGS), LW(T1, 0x14, T0), ADDIU(T1, T1, 1), SW(T1, 0x14, T0), JR_RA, ADDIU(V0, ZERO, 0) };
    const u32 done[] = {
        ADDIU(SP, SP, -32), SW(RA, 16, SP), SW(A0, 20, SP), SW(A1, 24, SP), SW(A2, 28, SP),
        JAL(stub_at[20]), NOP, SW(V0, 12, SP),
        JAL(stub_at[23]), NOP,
        LUI(T0, FLAGS), LW(T1, 0x10, T0), ANDI(T2, T1, 63), SLL(T2, T2, 4), ADDU(T2, T2, T0),
        LW(T3, 20, SP), SW(T3, 0x100, T2), LW(T3, 24, SP), SW(T3, 0x104, T2), LW(T3, 28, SP), SW(T3, 0x108, T2),
        LW(T3, 12, SP), SLL(V0, V0, 16), OR(T3, T3, V0), SW(T3, 0x10C, T2),
        ADDIU(T1, T1, 1), SW(T1, 0x10, T0),
        LW(RA, 16, SP), JR_RA, ADDIU(SP, SP, 32),
    };
    code(PROBE, probe, 5); code(CONNECT, connect, 7); code(DISCONNECT, disconnect, 6); code(DONE, done, (int)(sizeof done / 4));
    memset(g_iop_ram + LDD, 0, 64);
    memcpy(g_iop_ram + LDD + 0x40, "p2test", 7);
    iop_set_ram32(LDD + 8, LDD + 0x40);
    iop_set_ram32(LDD + 12, PROBE); iop_set_ram32(LDD + 16, CONNECT); iop_set_ram32(LDD + 20, DISCONNECT);
    iop_set_ram32(LDD + 44, DRIVER_GP);
}
static u32 n_cb(void) { return iop_ram32(FLAGS + 0x10); }
static u32 cb(u32 i, u32 field) { return iop_ram32(FLAGS + 0x100 + (i & 63) * 16 + field * 4); }
static void run_us(u64 us) { iop_core_run_until(iop_now() + iop_usec_to_cycles(us)); }

static void test_usbd(void) {
    write_driver();
    EQ(hcall(4, LDD, 0, 0, 0, 0, 0), 0, "RegisterLdd");
    EQ(hcall(4, LDD + 0x80, 0, 0, 0, 0, 0), 0x121, "a second driver: busy");
    run_us(500);
    EQ(iop_ram32(FLAGS), 1, "probe(1) called");
    EQ(iop_ram32(FLAGS + 0xC), DRIVER_GP, "probe runs with the driver's gp");
    EQ(iop_ram32(FLAGS + 4), 1, "connect called once after probe accepted");
    EQ(iop_ram32(FLAGS + 8), 1, "connect(1)");

    /* descriptors */
    const u32 dev = hcall(6, 1, 0, 1, 0, 0, 0);
    check(dev != 0, "scan: the device descriptor", dev, 1);
    EQ(iop_read8(dev), 18, "device descriptor length");
    EQ(iop_read8(dev + 8) | iop_read8(dev + 9) << 8, 0x0000, "vendor 0x0000");
    EQ(iop_read8(dev + 10) | iop_read8(dev + 11) << 8, 0x7305, "product 0x7305");
    const u32 itf = hcall(6, 1, 0, 4, 0, 0, 0);
    EQ(iop_read8(itf + 1), 4, "scan: an interface");
    EQ(iop_read8(itf + 4), 3, "the interface has 3 endpoints");
    u32 ep[3], p = 0;
    for (int i = 0; i < 3; i++) { p = hcall(6, 1, p, 5, 0, 0, 0); ep[i] = p; check(p != 0, "scan: an endpoint", p, 1); }
    EQ(hcall(6, 1, p, 5, 0, 0, 0), 0, "scan: three endpoints, then none");
    EQ(iop_read8(ep[0] + 2), 0x83, "EP3 IN"); EQ(iop_read8(ep[0] + 3), 3, "interrupt"); EQ(iop_read8(ep[0] + 4), 16, "16 bytes");
    EQ(iop_read8(ep[0] + 6), 3, "interval 3");
    EQ(iop_read8(ep[1] + 2), 0x81, "EP1 IN"); EQ(iop_read8(ep[1] + 4), 64, "64 bytes");
    EQ(iop_read8(ep[2] + 2), 0x02, "EP2 OUT"); EQ(iop_read8(ep[2] + 3), 2, "bulk");
    EQ(hcall(6, 2, 0, 1, 0, 0, 0), 0, "scan on a device that isn't there");

    /* pipes, private data, location */
    EQ(hcall(9, 1, 0, 0, 0, 0, 0), 0, "OpenPipe(NULL): the control pipe");
    EQ(hcall(9, 1, ep[0], 0, 0, 0, 0), 3, "OpenPipe EP3");
    EQ(hcall(9, 1, ep[1], 0, 0, 0, 0), 1, "OpenPipe EP1");
    EQ(hcall(9, 1, ep[2], 0, 0, 0, 0), 2, "OpenPipe EP2");
    EQ(hcall(9, 5, ep[2], 0, 0, 0, 0), (u32)-1, "OpenPipe on a bad device");
    EQ(hcall(7, 1, 0xCAFE, 0, 0, 0, 0), 0, "SetPrivateData");
    EQ(hcall(8, 1, 0, 0, 0, 0, 0), 0xCAFE, "GetPrivateData");
    memset(g_iop_ram + BUF, 0xEE, 8);
    EQ(hcall(13, 1, BUF, 0, 0, 0, 0), 0, "GetDeviceLocation");
    EQ(g_iop_ram[BUF] | g_iop_ram[BUF + 6] << 8, 1, "port 1, no hubs");

    /* GET_VERSION: OUT on pipe 2, IN on pipe 1 */
    const u8 cmd[] = { 0xAA, 0x02, 0x42, 0x01 };
    memcpy(g_iop_ram + BUF, cmd, 4);
    memset(g_iop_ram + BUF + 0x100, 0, 64);
    const u32 c0 = n_cb();
    const u64 t0 = iop_now();
    EQ(hcall(11, 2, BUF, 4, 0, DONE, 0x1111), 0, "TransferPipe OUT queued");
    EQ(hcall(11, 1, BUF + 0x100, 64, 0, DONE, 0x2222), 0, "TransferPipe IN queued");
    run_us(100);
    EQ(n_cb(), c0, "no callback before 125 us");
    run_us(100);
    EQ(n_cb(), c0 + 2, "both callbacks after 125 us");
    EQ(cb(c0, 0), 0, "OUT: result 0"); EQ(cb(c0, 1), 4, "OUT: 4 bytes"); EQ(cb(c0, 2), 0x1111, "OUT: its argument");
    EQ(cb(c0 + 1, 0), 0, "IN: result 0"); EQ(cb(c0 + 1, 1), 11, "IN: 11 bytes"); EQ(cb(c0 + 1, 2), 0x2222, "IN: its argument");
    const u8 want[] = { 0xAA, 0x09, 0x42, 0x00, 'D', '4', '4', 0x00, 0x01, 0x06, 0x04 };
    check(!memcmp(g_iop_ram + BUF + 0x100, want, sizeof want), "IN: the GET_VERSION reply in IOP memory", g_iop_ram[BUF + 0x102], 0x42);
    EQ(cb(c0, 3) & 0xFFFF, usbd_thread_id(), "callbacks run on the layer's thread");
    EQ(cb(c0, 3) >> 16, 0, "callbacks are not in interrupt context");
    (void)t0;

    /* control requests */
    const u8 setcfg[8] = { 0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 }, getdev[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00 };
    memcpy(g_iop_ram + BUF + 0x200, setcfg, 8); memcpy(g_iop_ram + BUF + 0x208, getdev, 8);
    const u32 c1 = n_cb();
    EQ(hcall(11, 0, 0, 0, BUF + 0x200, DONE, 0x3333), 0, "SET_CONFIGURATION queued");
    EQ(hcall(11, 0, BUF + 0x300, 18, BUF + 0x208, DONE, 0x4444), 0, "GET_DESCRIPTOR queued");
    run_us(200);
    EQ(n_cb(), c1 + 2, "control callbacks");
    EQ(cb(c1, 1), 0, "SET_CONFIGURATION: 0 bytes");
    EQ(cb(c1 + 1, 1), 18, "GET_DESCRIPTOR: 18 bytes");
    EQ(iop_read8(BUF + 0x300 + 10) | iop_read8(BUF + 0x300 + 11) << 8, 0x7305, "GET_DESCRIPTOR: the product id");
    EQ(hcall(11, 7, BUF, 4, 0, DONE, 0), 0x102, "TransferPipe on a bad pipe");

    /* 100 EP3 polls, each re-queued when its callback has run, as a driver does */
    u64 times[101];
    u32 bits[101];
    int irregular = 0, flips = 0, wrong_thread = 0;
    const u64 polls0 = usbd_polls();
    for (int k = 0; k <= 100; k++) {
        const u32 before = n_cb();
        EQ(hcall(11, 3, BUF + 0x400, 16, 0, DONE, (u32)k) == 0, 1, k == 0 ? "EP3 queued" : "EP3 re-queued");
        int seen = 0;
        for (int step = 0; step < 400 && !seen; step++) { run_us(10); seen = n_cb() != before; }
        times[k] = iop_now();
        bits[k] = iop_ram32(BUF + 0x400);
        if ((cb(before, 3) & 0xFFFF) != (u32)usbd_thread_id()) wrong_thread++;
        if (cb(before, 1) != 12) irregular += 1000;
        if (k > 0) {
            const u64 d = times[k] - times[k - 1], want_ = iop_usec_to_cycles(3000);
            if (d + iop_usec_to_cycles(20) < want_ || d > want_ + iop_usec_to_cycles(20)) irregular++;
            flips += ((bits[k] ^ bits[k - 1]) & 2) != 0;
        }
    }
    EQ(usbd_polls() - polls0, 101, "101 EP3 reports");
    EQ(irregular, 0, "EP3 reports 3 ms of IOP time apart, 12 bytes each");
    EQ(flips, 100, "the heartbeat bit flips between every two reports");
    EQ(wrong_thread, 0, "every EP3 callback on the layer's thread");
    EQ(bits[100] & ~2u, 0xF0FFFF80u, "an idle report");

    /* replug: disconnect, then probe and connect again */
    usbd_replug();
    run_us(500);
    EQ(iop_ram32(FLAGS + 0x14), 1, "replug: disconnect");
    EQ(iop_ram32(FLAGS + 4), 2, "replug: connect again");
    EQ(hcall(11, 2, BUF, 4, 0, DONE, 0), 0x102, "replug closed the pipes");
    EQ(hcall(10, 3, 0, 0, 0, 0, 0), 0x102, "ClosePipe of a closed pipe");
    EQ(hcall(9, 1, ep[0], 0, 0, 0, 0), 3, "reopen EP3");
    EQ(hcall(10, 3, 0, 0, 0, 0, 0), 0, "ClosePipe");
    EQ(hcall(5, LDD, 0, 0, 0, 0, 0), 0, "UnregisterLdd");
    run_us(200);
    EQ(iop_ram32(FLAGS + 0x14), 2, "unregister: disconnect");
}

int main(void) {
    stub_log = fopen(getenv("IOP_TEST_LOG") ? getenv("IOP_TEST_LOG") : "/dev/null", "w");
    if (getenv("PS2_IOP_TRACE")) g_iop_trace = atoi(getenv("PS2_IOP_TRACE"));
    P2Config cfg;
    p2cfg_defaults(&cfg);
    p2io_init(&cfg);
    iop_add_installer(usbd_install);
    if (link_module() == 0) test_usbd();
    printf("usbd test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
