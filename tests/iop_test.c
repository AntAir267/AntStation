/* IOP core unit tests, no game data: the R3000 interpreter (instruction results, delay slots, the load-delay
   choice, unaligned LWL/LWR/SWL/SWR, multiply/divide edge cases, HLE call words), the module loader and kernel
   (a hand-made IRX: relocation, import linking, a missing import, the start thread), and the SPU2 (ADPCM decode
   against values worked out by hand from the psx-spx formulas, ADSR steps, key off / release to 0).
   Build and run: make -f tests/iop.mk check. Prints "iop test: N checks, 0 failed".

   Instruction encodings and the shape of the module image follow ps2-native-recomp's tests/iop_decode.cpp and
   tests/iop_thbase.cpp (MIT; see NOTICE); the checks and expected values are ours. That project's random-program
   test compares its block/threaded interpreter with its plain loop; ours *is* the plain loop, so it is not
   repeated here. */
#include "iop_stubs.h"

static int checks, failed;
static void check(int ok, const char *what, u64 got, u64 want) {
    checks++;
    if (!ok) { failed++; printf("FAIL: %s (got %#llx, want %#llx)\n", what, (unsigned long long)got, (unsigned long long)want); }
}
#define EQ(got, want, what) do { u64 g_ = (u64)(got), w_ = (u64)(want); check(g_ == w_, what, g_, w_); } while (0)

/* ------------------------------------------------------------------------------- encodings */
static u32 I(u32 op, u32 rs, u32 rt, u32 imm) { return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFFu); }
static u32 R(u32 funct, u32 rs, u32 rt, u32 rd, u32 sa) { return rs << 21 | rt << 16 | rd << 11 | sa << 6 | funct; }
static u32 J(u32 op, u32 target) { return op << 26 | ((target >> 2) & 0x03FFFFFFu); }
#define NOP 0u
#define CODE 0x00010000u
#define DATA 0x00100000u

/* run a program at CODE until it reaches `stop` (or the budget ends) */
static IopCpu run_prog(const u32 *words, int n, IopCpu c, u32 stop) {
    for (int i = 0; i < n; i++) iop_set_ram32(CODE + 4u * (u32)i, words[i]);
    iop_set_ram32(CODE + 4u * (u32)n, 0x1000FFFFu);          /* b . */
    iop_set_ram32(CODE + 4u * (u32)n + 4, NOP);
    c.pc = CODE;
    c.npc = CODE + 4;
    for (int guard = 0; guard < 1000 && c.pc != stop; guard++) { s64 budget = 1; iop_execute(&c, &budget); }
    return c;
}
static u32 end_of(int n) { return CODE + 4u * (u32)n; }

static void test_cpu(void) {
    IopCpu z;
    memset(&z, 0, sizeof z);

    /* ALU basics, r0 stays 0 */
    {
        const u32 p[] = { I(0x09, 0, 1, 0xFFFF), I(0x09, 1, 2, 2), I(0x0F, 0, 3, 0x8000), R(0x03, 0, 3, 4, 4), R(0x02, 0, 3, 5, 4),
                          I(0x0A, 1, 6, 0), I(0x0B, 1, 7, 0xFFFF), I(0x09, 0, 0, 5), R(0x27, 1, 0, 8, 0), I(0x0D, 0, 9, 0x8001) };
        IopCpu c = run_prog(p, 10, z, end_of(10));
        EQ(c.r[1], 0xFFFFFFFFu, "addiu sign-extends");
        EQ(c.r[2], 1, "addiu wraps");
        EQ(c.r[4], 0xF8000000u, "sra keeps the sign");
        EQ(c.r[5], 0x08000000u, "srl fills with 0");
        EQ(c.r[6], 1, "slti -1 < 0");
        EQ(c.r[7], 0, "sltiu 0xffffffff < 0xffffffff is false");
        EQ(c.r[0], 0, "r0 stays 0");
        EQ(c.r[8], 0, "nor -1, 0");
        EQ(c.r[9], 0x8001, "ori zero-extends");
    }
    /* delay slots: the instruction after a taken branch runs; jal links pc + 8; a not-taken branch falls through */
    {
        const u32 p[] = { I(0x09, 0, 1, 1), I(0x04, 0, 0, 2), I(0x09, 0, 2, 7), I(0x09, 0, 3, 9), I(0x09, 0, 4, 5),
                          I(0x05, 0, 0, 1), I(0x09, 0, 5, 6), I(0x09, 0, 6, 8) };
        IopCpu c = run_prog(p, 8, z, end_of(8));
        EQ(c.r[2], 7, "beq: delay slot runs");
        EQ(c.r[3], 0, "beq: skipped instruction did not run");
        EQ(c.r[4], 5, "beq: target runs");
        EQ(c.r[5], 6, "bne not taken: next runs");
        EQ(c.r[6], 8, "bne not taken: falls through");
    }
    {
        const u32 p[] = { J(0x03, CODE + 16), I(0x09, 0, 2, 3), NOP, NOP, I(0x09, 0, 4, 4) };
        IopCpu c = run_prog(p, 5, z, end_of(5));
        EQ(c.r[31], CODE + 8, "jal links pc+8");
        EQ(c.r[2], 3, "jal delay slot");
        EQ(c.r[4], 4, "jal target");
    }
    {   /* bltzal: links even when not taken; bgez taken */
        const u32 p[] = { I(0x01, 0, 0x10, 3), NOP, I(0x01, 0, 0x01, 2), NOP, I(0x09, 0, 5, 1), I(0x09, 0, 6, 2) };
        IopCpu c = run_prog(p, 6, z, end_of(6));
        EQ(c.r[31], CODE + 8, "bltzal links when not taken");
        EQ(c.r[5], 0, "bgez 0 taken: skipped");
        EQ(c.r[6], 2, "bgez target");
    }
    {   /* jalr rd, rs: rd = pc + 8, target from rs read before the link */
        const u32 p[] = { I(0x0F, 0, 8, CODE >> 16), I(0x0D, 8, 8, (CODE + 20) & 0xFFFF), R(0x09, 8, 0, 8, 0), NOP, I(0x09, 0, 3, 1), I(0x09, 0, 4, 2) };
        IopCpu c = run_prog(p, 6, z, end_of(6));
        EQ(c.r[8], CODE + 16, "jalr rd = rs: link written after the target was read");
        EQ(c.r[3], 0, "jalr skipped");
        EQ(c.r[4], 2, "jalr target");
    }
    /* loads: no load delay (the value is there for the next instruction, as ps2-native-recomp does: compiled
       IOP modules never read a load's target in its delay slot); sign/zero extension */
    {
        iop_set_ram32(DATA, 0x8081F0F1u);
        const u32 p[] = { I(0x0F, 0, 1, DATA >> 16), I(0x23, 1, 2, 0), R(0x21, 2, 0, 3, 0), I(0x20, 1, 4, 0), I(0x24, 1, 5, 0),
                          I(0x21, 1, 6, 2), I(0x25, 1, 7, 2) };
        IopCpu c = run_prog(p, 7, z, end_of(7));
        EQ(c.r[3], 0x8081F0F1u, "lw: no load delay");
        EQ(c.r[4], 0xFFFFFFF1u, "lb sign-extends");
        EQ(c.r[5], 0xF1u, "lbu");
        EQ(c.r[6], 0xFFFF8081u, "lh sign-extends");
        EQ(c.r[7], 0x8081u, "lhu");
    }
    /* unaligned word through lwl/lwr at every offset, and swl/swr */
    {
        static const u8 bytes[8] = { 0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87 };
        memcpy(iop_ram_ptr(DATA), bytes, 8);
        for (u32 off = 0; off < 4; off++) {
            /* lwr t, off(a); lwl t, off+3(a) = the word at a+off */
            const u32 p[] = { I(0x0F, 0, 1, DATA >> 16), I(0x09, 0, 2, 0x5555), I(0x26, 1, 2, off), I(0x22, 1, 2, off + 3) };
            IopCpu c = run_prog(p, 4, z, end_of(4));
            u32 want; memcpy(&want, bytes + off, 4);
            char what[64]; snprintf(what, sizeof what, "lwr/lwl unaligned word at +%u", off);
            EQ(c.r[2], want, what);
        }
        {   /* lwl alone at +1 keeps the low 2 bytes of the register */
            const u32 p[] = { I(0x0F, 0, 1, DATA >> 16), I(0x0F, 0, 2, 0xAABB), I(0x0D, 2, 2, 0xCCDD), I(0x22, 1, 2, 1) };
            IopCpu c = run_prog(p, 4, z, end_of(4));
            EQ(c.r[2], 0x2110CCDDu, "lwl +1 merges");
        }
        for (u32 off = 0; off < 4; off++) {
            memset(iop_ram_ptr(DATA + 0x10), 0xEE, 8);
            const u32 p[] = { I(0x0F, 0, 1, DATA >> 16), I(0x0F, 0, 2, 0x4433), I(0x0D, 2, 2, 0x2211), I(0x2E, 1, 2, 0x10 + off), I(0x2A, 1, 2, 0x13 + off) };
            run_prog(p, 5, z, end_of(5));
            u8 want[8]; memset(want, 0xEE, 8);
            const u32 v = 0x44332211u; memcpy(want + off, &v, 4);
            char what[64]; snprintf(what, sizeof what, "swr/swl unaligned store at +%u", off);
            check(!memcmp(iop_ram_ptr(DATA + 0x10), want, 8), what, iop_ram32(DATA + 0x10 + off), v);
        }
        {   /* sb/sh store only their bytes */
            iop_set_ram32(DATA + 0x20, 0xFFFFFFFFu);
            const u32 p[] = { I(0x0F, 0, 1, DATA >> 16), I(0x09, 0, 2, 0x1234), I(0x28, 1, 2, 0x20), I(0x29, 1, 2, 0x22) };
            run_prog(p, 4, z, end_of(4));
            EQ(iop_ram32(DATA + 0x20), 0x1234FF34u, "sb/sh");
        }
    }
    /* multiply/divide */
    {
        IopCpu c = z;
        c.r[1] = 0xFFFFFFFEu; c.r[2] = 3; c.r[3] = 0x80000000u; c.r[4] = 0xFFFFFFFFu; c.r[5] = 7; c.r[6] = 0;
        const u32 p[] = { R(0x18, 1, 2, 0, 0), R(0x10, 0, 0, 7, 0), R(0x12, 0, 0, 8, 0),       /* mult -2*3 */
                          R(0x19, 1, 2, 0, 0), R(0x10, 0, 0, 9, 0), R(0x12, 0, 0, 10, 0),      /* multu */
                          R(0x1A, 3, 4, 0, 0), R(0x10, 0, 0, 11, 0), R(0x12, 0, 0, 12, 0),     /* div INT_MIN / -1 */
                          R(0x1A, 5, 6, 0, 0), R(0x10, 0, 0, 13, 0), R(0x12, 0, 0, 14, 0),     /* div 7 / 0 */
                          R(0x1A, 1, 6, 0, 0), R(0x12, 0, 0, 15, 0),                           /* div -2 / 0 */
                          R(0x1B, 5, 6, 0, 0), R(0x10, 0, 0, 16, 0), R(0x12, 0, 0, 17, 0),     /* divu 7 / 0 */
                          R(0x1A, 1, 2, 0, 0), R(0x10, 0, 0, 18, 0), R(0x12, 0, 0, 19, 0),     /* div -2 / 3 */
                          R(0x11, 5, 0, 0, 0), R(0x13, 2, 0, 0, 0), R(0x10, 0, 0, 20, 0), R(0x12, 0, 0, 21, 0) };
        c = run_prog(p, 24, c, end_of(24));
        EQ(c.r[7], 0xFFFFFFFFu, "mult hi"); EQ(c.r[8], 0xFFFFFFFAu, "mult lo");
        EQ(c.r[9], 2, "multu hi"); EQ(c.r[10], 0xFFFFFFFAu, "multu lo");
        EQ(c.r[11], 0, "div INT_MIN/-1 hi"); EQ(c.r[12], 0x80000000u, "div INT_MIN/-1 lo");
        EQ(c.r[13], 7, "div by 0: hi = dividend"); EQ(c.r[14], 0xFFFFFFFFu, "div positive by 0: lo = -1");
        EQ(c.r[15], 1, "div negative by 0: lo = 1");
        EQ(c.r[16], 7, "divu by 0 hi"); EQ(c.r[17], 0xFFFFFFFFu, "divu by 0 lo");
        EQ(c.r[18], 0xFFFFFFFEu, "div -2/3 remainder keeps the dividend's sign"); EQ(c.r[19], 0, "div -2/3 truncates");
        EQ(c.r[20], 7, "mthi"); EQ(c.r[21], 3, "mtlo");
    }
    /* COP0: mtc0/mfc0 Status, rfe pops the interrupt stack */
    {
        IopCpu c = z;
        c.r[1] = 0x3Cu;
        const u32 p[] = { 0x40816000u /* mtc0 r1, Status */, 0x42000010u /* rfe */, 0x40026000u /* mfc0 r2, Status */ };
        c = run_prog(p, 3, c, end_of(3));
        EQ(c.r[2], 0x3Fu, "rfe: Status (0x3c) -> 0x3f");
    }
}

/* ------------------------------------------------------------------------------- module + kernel */
static u32 hle_hits;
static void test_kernel(void) {
    u8 elf[0x300];
    memset(elf, 0, sizeof elf);
#define PUT32(at, v) do { u32 v_ = (v); memcpy(elf + (at), &v_, 4); } while (0)
#define PUT16(at, v) do { u16 v_ = (v); memcpy(elf + (at), &v_, 2); } while (0)
    memcpy(elf, "\177ELF\1\1\1", 7);
    PUT16(16, 0xFF80); PUT16(18, 8); PUT32(20, 1);
    PUT32(28, 52); PUT32(32, 0x200); PUT16(40, 52); PUT16(42, 32); PUT16(44, 2); PUT16(46, 40); PUT16(48, 2);
    PUT32(52, 0x70000080u); PUT32(56, 0x80);                               /* iopmod at 0x80 */
    PUT32(84, 1); PUT32(88, 0x100); PUT32(100, 0x100); PUT32(104, 0x100);   /* load: file 0x100, 0x100 bytes */
    PUT32(0x84, 0x40);                                                     /* entry */
    /* image 0x00: thbase import (GetThreadId #20); 0x20: foolib #7, which nothing provides */
    PUT32(0x100, 0x41E00000u); PUT32(0x108, 0x101); memcpy(elf + 0x10C, "thbase", 6); PUT32(0x114, 0x03E00008u); PUT32(0x118, 0x24000000u | 20);
    PUT32(0x120, 0x41E00000u); PUT32(0x128, 0x101); memcpy(elf + 0x12C, "foolib", 6); PUT32(0x134, 0x03E00008u); PUT32(0x138, 0x24000000u | 7);
    /* 0x40: start: addiu sp,-16; sw ra,12(sp); jal 0x14; nop; lui t0,2 (0x20000 - 0x1f00 = 0x1e100); sw v0,0xe100(t0); jal 0x34; nop;
       sw v0,0xe104(t0); lw ra,12(sp); addiu sp,16; jr ra; addu v0,zero,zero */
    const u32 code[] = { I(0x09, 29, 29, 0xFFF0), I(0x2B, 29, 31, 12), J(0x03, 0x14), NOP, I(0x0F, 0, 8, 2), I(0x2B, 8, 2, 0xE100),
                         J(0x03, 0x34), NOP, I(0x2B, 8, 2, 0xE104), I(0x23, 29, 31, 12), I(0x09, 29, 29, 16), R(0x08, 31, 0, 0, 0), R(0x21, 0, 0, 2, 0) };
    for (u32 i = 0; i < sizeof code / 4; i++) PUT32(0x140 + i * 4, code[i]);
    /* section headers at 0x200: [0] null, [1] SHT_REL at 0x280, 2 entries (R_MIPS_26 at the two jals) */
    PUT32(0x200 + 40 + 4, 9); PUT32(0x200 + 40 + 16, 0x280); PUT32(0x200 + 40 + 20, 16);
    PUT32(0x280, 0x48); PUT32(0x284, 4); PUT32(0x288, 0x58); PUT32(0x28C, 4);
    iop_set_ram32(0x1E100, 0xDEADu);
    iop_set_ram32(0x1E104, 0xDEADu);
    const int id = iop_core_load("host:TEST.IRX", elf, sizeof elf, "", 0);
    check(id > 0, "module loads", (u64)id, 1);
    const IopModule *m = id > 0 ? iop_module_at(id - 1) : NULL;
    check(m && m->started && m->result == 0, "module start routine returns 0", m ? (u64)m->result : 99, 0);
    check(iop_ram32(0x1E100) > 0 && iop_ram32(0x1E100) < 200, "GetThreadId through a relocated jal to the linked stub", iop_ram32(0x1E100), 1);
    EQ(iop_ram32(0x1E104), 0, "a missing import answers 0");
    int found = 0;
    for (int i = 0; i < iop_missing_count(); i++) {
        const IopMissing *x = iop_missing_at(i);
        if (!strcmp(x->lib, "foolib") && x->index == 7 && x->calls == 1 && !strcmp(x->module, "TEST")) found = 1;
    }
    check(found, "foolib #7 listed as missing, called once", (u64)iop_missing_count(), 1);

    /* start threads give back their stack and slot: far more loads than there are slots (128) */
    int ids[130];
    iop_core_run_until(iop_now() + 4096);
    const int threads0 = iop_thread_ids(ids, 130);
    for (int i = 0; i < 40; i++) iop_core_load("host:TEST.IRX", elf, sizeof elf, "", 0);
    iop_core_run_until(iop_now() + 4096);
    EQ(iop_thread_ids(ids, 130), threads0, "40 more module starts leave no thread behind");

    /* libraries: {magic, 0, u16 version, u16, name[8]}; the same or an older one is refused, a newer one takes over */
    static const u32 at[3] = { 0x1E200, 0x1E240, 0x1E280 }, ver[3] = { 0x0102, 0x0101, 0x0103 };
    for (int i = 0; i < 3; i++) { iop_set_ram32(at[i] + 8, ver[i]); memcpy(g_iop_ram + at[i] + 12, "twolib\0", 8); }
    EQ(iop_register_library("twolib", at[0]), 1, "a library registers");
    EQ(iop_register_library("twolib", at[0]), 0, "the same version again is refused");
    EQ(iop_register_library("twolib", at[1]), 0, "an older one is refused");
    EQ(iop_register_library("twolib", at[2]), 1, "a newer one takes over");
    iop_release_library("twolib", at[0]);
    EQ(iop_register_library("twolib", at[1]), 0, "releasing the replaced table changes nothing");
    iop_release_library("twolib", at[2]);
    EQ(iop_register_library("twolib", at[1]), 1, "released, an older one may register");

    /* the EE resets the IOP: nothing of the game stays, and a module loads again as the first */
    iop_core_reboot();
    EQ(iop_module_count(), 0, "a reset forgets the modules");
    EQ(iop_register_library("twolib", at[1]), 1, "and the libraries");
    EQ(iop_core_load("host:TEST.IRX", elf, sizeof elf, "", 0), 1, "a module loads after a reset");
    (void)hle_hits;
}

/* ------------------------------------------------------------------------------- SPU2 */
#define SPU(off) (0x1F900000u + (off))
static void reg(u32 off, u32 v) { spu2_write(SPU(off), v, 2); }
static u32 rreg(u32 off) { return spu2_read(SPU(off), 2); }
static void upload(u32 word_addr, const u16 *w, int n) {
    reg(0x1A8, word_addr >> 16); reg(0x1AA, word_addr & 0xFFFF);
    for (int i = 0; i < n; i++) reg(0x1AC, w[i]);
}
static void run_batches(int n) { iop_core_run_until(iop_now() + (u64)n * 32 * 768); }

/* the ADPCM formula written out from psx-spx ("SPU ADPCM"): independent of spu2.c's code */
static void ref_decode(const u16 *block, s32 *s1, s32 *s2, s32 *out) {
    static const int k0[5] = { 0, 60, 115, 98, 122 }, k1[5] = { 0, 0, -52, -55, -60 };
    const int shift = block[0] & 15, f = (block[0] >> 4) & 15;
    for (int i = 0; i < 28; i++) {
        int nib = (block[1 + i / 4] >> ((i % 4) * 4)) & 15;
        if (nib >= 8) nib -= 16;
        s32 s = (nib * 4096) >> shift;
        s += (*s1 * k0[f] + *s2 * k1[f] + 32) >> 6;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        *s2 = *s1; *s1 = s;
        out[i] = s;
    }
}

static int sink_min;
static void sink(const s16 *s, u32 frames) { for (u32 i = 0; i < frames * 2; i++) if (s[i] < sink_min) sink_min = s[i]; }
static void test_spu2(void) {
    /* two blocks at word 0x8000: block 0 filter 0 shift 12 (nibbles as they are) with the loop-start flag;
       block 1 filter 1 shift 0, end + repeat back to block 0 */
    u16 blk[16];
    blk[0] = 0x040C;                                    /* flags 4 (loop start), filter 0, shift 12 */
    for (int i = 1; i < 8; i++) blk[i] = (u16)(0x7654 + i * 0x1111);
    blk[8] = 0x0310;                                    /* flags 3 (end, repeat), filter 1, shift 0 */
    for (int i = 9; i < 16; i++) blk[i] = (u16)(0x1F2E + i * 0x0101);
    upload(0x8000, blk, 16);
    reg(0x1B0, 0);                                      /* no stream */
    reg(0x19A, 0x8000);                                 /* core 0 on */
    reg(0x188, 0xFFFF); reg(0x18A, 0xFF);               /* voices to the dry mix */
    reg(0x190, 0xFFFF); reg(0x192, 0xFF);
    reg(0x760, 0x3FFF); reg(0x762, 0x3FFF);             /* master volume */
    /* voice 1 of core 0: its raw output (sample * envelope) lands in the ring at 0x400 + position */
    const u32 v = 1 << 4, va = 0x1C0 + 12;
    reg(v + 0x0, 0x3FFF); reg(v + 0x2, 0x3FFF);
    reg(v + 0x4, 0x1000);                               /* pitch 1.0: one sample per output sample */
    reg(v + 0x6, 0x00FF);                               /* attack rate 0, decay rate 15, sustain level 15 */
    reg(v + 0x8, 0x1FC0);                               /* sustain rate 0x7f (stands still), release linear rate 0 */
    reg(va + 0, 0x0000); reg(va + 2, 0x8000);           /* SSA = word 0x8000 */
    /* key on, then hold the envelope at full: the first sample's attack step clamps it, decay moves on to
       sustain at once (level <= (15+1) * 0x800), and sustain rate 0x7f never steps in this test */
    run_batches(1);
    const u64 tick_before = iop_now();
    reg(0x1A0, 1u << 1);
    reg(v + 0xA, 0x7FFF);
    const u32 pos = (u32)(((tick_before + 32 * 768 - 1) / (32 * 768) * (32 * 768)) / (32 * 768) % 16 * 32);
    (void)pos;
    run_batches(1);
    /* find our 32 samples in the voice-1 ring (0x400..0x5ff): the batch just written */
    s32 want[56], s1 = 0, s2 = 0;
    ref_decode(blk, &s1, &s2, want);
    ref_decode(blk + 8, &s1, &s2, want + 28);
    /* at pitch 1.0 the chip's Gaussian filter weighs the last four samples 12C7h, 59B3h, 1307h and -1 (oldest first), each >> 15 */
    s32 heard[56];
    for (int n = 0; n < 56; n++) {
#define W(k) (n >= (k) ? want[n - (k)] : 0)
        heard[n] = (0x12C7 * W(3) >> 15) + (0x59B3 * W(2) >> 15) + (0x1307 * W(1) >> 15) + (-1 * W(0) >> 15);
#undef W
    }
    const u16 *ram = spu2_ram();
    int best = -1;
    for (u32 p = 0; p < 16; p++) {
        int ok = 1;
        for (int n = 0; n < 32 && ok; n++) ok = (s16)ram[0x400 + p * 32 + (u32)n] == (s16)((heard[n] * 0x7FFF) >> 15);
        if (ok) best = (int)p;
    }
    check(best >= 0, "ADPCM: 32 decoded samples (filter 0 shift 12, then filter 1 shift 0) match the psx-spx formulas (decode, then the filter)", (u64)best, 1);
    if (best < 0) {
        printf("  ring:");
        for (int n = 0; n < 8; n++) printf(" %d", (s16)ram[0x400 + (u32)n]);
        printf("\n  want:");
        for (int n = 0; n < 8; n++) printf(" %d", (heard[n] * 0x7FFF) >> 15);
        printf("\n");
    }
    EQ(rreg(v + 0xA), 0x7FFF, "envelope held at full in sustain (rate 0x7f)");

    /* ADSR: linear attack rate 0x28 (shift 10): +14 every sample; rate 0x30 (shift 12): +7 every 2nd sample */
    const u32 v2 = 2 << 4, va2 = 0x1C0 + 24;
    reg(va2 + 0, 0); reg(va2 + 2, 0x8000);
    reg(v2 + 0x4, 0x1000);
    reg(v2 + 0x6, 0x28FF); reg(v2 + 0x8, 0x1FC0);
    run_batches(1);
    reg(0x1A0, 1u << 2);
    run_batches(1);
    EQ(rreg(v2 + 0xA), 32 * 14, "linear attack rate 0x28: 32 samples * 14");
    reg(v2 + 0x6, 0x30FF);
    run_batches(1);
    reg(0x1A0, 1u << 2);
    run_batches(1);
    EQ(rreg(v2 + 0xA), 16 * 7, "linear attack rate 0x30: 16 steps * 7");
    /* key off: linear release rate 10 << 2 = 40 (shift 10): -16 every sample, from where it is */
    reg(v2 + 0x8, 0x1FC0 | 10);
    run_batches(1);
    const u32 before = rreg(v2 + 0xA);
    reg(0x1A4, 1u << 2);
    run_batches(1);
    EQ(rreg(v2 + 0xA), before >= 512 ? before - 512 : 0, "linear release rate 40: 32 samples * -16");
    /* exponential release reaches 0 and the voice goes off (the original's rounding fix) */
    reg(v2 + 0x8, 0x1FC0 | 0x20 | 8);
    reg(0x1A0, 1u << 2);
    reg(v2 + 0xA, 0x7FFF);
    reg(0x1A4, 1u << 2);
    run_batches(400);
    EQ(rreg(v2 + 0xA), 0, "exponential release ends at 0");

    /* end flag: a block with flags 1 (end, no repeat) sets ENDX and releases at once */
    u16 one[8] = { 0x0100, 0x1111, 0x1111, 0x1111, 0x1111, 0x1111, 0x1111, 0x1111 };
    upload(0x9000, one, 8);
    const u32 v3 = 3 << 4, va3 = 0x1C0 + 36;
    reg(va3 + 0, 0); reg(va3 + 2, 0x9000);
    reg(v3 + 0x4, 0x1000); reg(v3 + 0x6, 0x00FF); reg(v3 + 0x8, 0x1FC0);
    reg(0x1A0, 1u << 3);
    run_batches(2);
    check((rreg(0x340) >> 3) & 1, "ENDX set after the end block", rreg(0x340), 8);
    EQ(rreg(v3 + 0xA), 0, "a voice past its end block without repeat is silent");

    /* the stopped voice reads on at its pitch (NAX moves), and stands still at pitch 0 */
    const u32 nax = rreg(va3 + 8) << 16 | rreg(va3 + 10);
    run_batches(2);
    check((rreg(va3 + 8) << 16 | rreg(va3 + 10)) != nax, "NAX moves on after the envelope stopped", nax, 0);
    EQ(rreg(v3 + 0xA), 0, "and the voice stays silent");
    reg(v3 + 0x4, 0);
    const u32 nax0 = rreg(va3 + 8) << 16 | rreg(va3 + 10);
    run_batches(4);
    EQ(rreg(va3 + 8) << 16 | rreg(va3 + 10), nax0, "a stopped voice at pitch 0 stands still");

    /* a mix past 16 bits: 3 voices of a near-full-scale constant sample (about 83,000 together, whose product with the master volume
       lands in the negative half of 32 bits when it isn't saturated first) must sit at full scale, never wrap */
    u16 loud[8] = { 0x0700, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777, 0x7777 };
    upload(0x9100, loud, 8);
    for (u32 i = 0; i < 3; i++) {
        const u32 b = i << 4, a = 0x1C0 + i * 12;
        reg(b, 0x3FFF); reg(b + 2, 0x3FFF); reg(b + 4, 0x1000); reg(b + 6, 0x00FF); reg(b + 8, 0x1FC0); reg(a, 0); reg(a + 2, 0x9100);
    }
    run_batches(1);
    reg(0x1A0, 7);
    for (u32 i = 0; i < 3; i++) reg((i << 4) + 0xA, 0x7FFF);
    sink_min = 32767; g_spu2_sink = sink; run_batches(1); sink_min = 32767; run_batches(3); g_spu2_sink = NULL;
    check(sink_min > 30000, "3 loud voices stay at full scale (no wrap)", (u64)(s64)sink_min, 30000);
    reg(0x1A4, 7);
    for (u32 i = 0; i < 3; i++) reg((i << 4) + 4, 0);

    /* block DMA on channel 4 into sound memory, then read back through the data port's address */
    for (u32 i = 0; i < 64; i++) g_iop_ram[0x40000 + i] = (u8)(i * 3 + 1);
    reg(0x1A8, 0x0000); reg(0x1AA, 0xA000);
    iop_write32(0x1F8010C0u, 0x40000);                    /* MADR */
    iop_write32(0x1F8010C4u, 0x00010010u);                /* BCR: 16 words x 1 */
    iop_write32(0x1F8010C8u, 0x01000201u);                /* CHCR: to SPU, start */
    run_batches(1);
    check(!memcmp(spu2_ram() + 0xA000, g_iop_ram + 0x40000, 64), "DMA ch4 to sound memory at TSA", 0, 0);
    EQ(iop_read32(0x1F8010C8u) & 0x01000000u, 0, "DMA ch4 finished");
    EQ((rreg(0x1A8) << 16 | rreg(0x1AA)), 0xA000 + 32, "TSA moved on by the transfer");

    /* core 0's input by auto DMA: the left half then the right half, and interleaved in S/PDIF bypass */
    for (int bypass = 0; bypass < 2; bypass++) {
        for (u32 i = 0; i < 512; i++) { const u16 v = (u16)(0x1000 * (bypass + 1) + i); memcpy(g_iop_ram + 0x40000 + i * 2, &v, 2); }
        reg(0x7C0, bypass ? 0x100 : 0);
        reg(0x1B0, 0); reg(0x1B0, 1);
        spu2_dma(0, 0x40000, 256, 1, -1);
        const u16 *in = (const u16 *)spu2_ram() + 0x2000, first = (u16)(0x1000 * (bypass + 1));
        int at = -1;
        for (int i = 0; i < 512; i++) if (in[i] == first) at = i;
        check(at >= 0 && in[0x200 + at] == first + (bypass ? 1 : 256), bypass ? "S/PDIF bypass input is interleaved" : "auto DMA input is two halves", at < 0 ? 0 : in[0x200 + at], first + (bypass ? 1 : 256));
        reg(0x1B0, 0);
    }
    reg(0x7C0, 0);
}

/* PS2_SPU2_WAV (set by `make -f tests/iop.mk check`): the recorder through AntTools ant_wav makes a 48 kHz
   stereo 16-bit WAV whose sizes agree with the frames mixed */
static void test_spu2_wav(void) {
    const char *path = getenv("PS2_SPU2_WAV");
    if (!path || !*path) return;
    spu2_close();                                       /* the core reset at start opened one already */
    remove(path);
    spu2_reset();                                       /* opens a new recording */
    run_batches(8);
    spu2_close();
    FILE *f = fopen(path, "rb");
    u8 h[44] = {0};
    const size_t got = f ? fread(h, 1, sizeof h, f) : 0;
    long size = 0;
    if (f) { fseek(f, 0, SEEK_END); size = ftell(f); fclose(f); }
    const u32 riff = h[4] | h[5] << 8 | h[6] << 16 | (u32)h[7] << 24, data = h[40] | h[41] << 8 | h[42] << 16 | (u32)h[43] << 24;
    EQ(got, 44, "WAV header written");
    check(!memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WAVEfmt ", 8) && !memcmp(h + 36, "data", 4), "WAV chunk names", 0, 0);
    EQ(h[22] | h[23] << 8, 2, "WAV channels");
    EQ(h[24] | h[25] << 8 | h[26] << 16 | (u32)h[27] << 24, 48000, "WAV rate");
    EQ(h[34], 16, "WAV bits");
    check(data > 0 && data % 4 == 0, "WAV holds whole stereo frames", data, 0);
    EQ(riff, data + 36, "RIFF size matches the data");
    EQ((u64)size, (u64)data + 44, "file size matches the data");
}

int main(void) {
    stub_log = fopen("/dev/null", "w");
    stub_now_us = 0;
    iop_core_reset();
    test_cpu();
    iop_core_reset();
    test_kernel();
    test_spu2();
    test_spu2_wav();
    printf("iop test: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
