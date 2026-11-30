#!/usr/bin/env python3
"""R5900 (EE) instruction names: name(word) -> mnemonic, for the translator's dispatch, the
survey and disassembly listings.

  eedis.py SLUS_214.49 survey            count every mnemonic in the EE code
  eedis.py SLUS_214.49 dis ADDR [N]      disassemble N words from ADDR
"""
import collections, sys

SPECIAL = {
    0x00: "sll", 0x02: "srl", 0x03: "sra", 0x04: "sllv", 0x06: "srlv", 0x07: "srav",
    0x08: "jr", 0x09: "jalr", 0x0A: "movz", 0x0B: "movn", 0x0C: "syscall", 0x0D: "break",
    0x0F: "sync", 0x10: "mfhi", 0x11: "mthi", 0x12: "mflo", 0x13: "mtlo", 0x14: "dsllv",
    0x16: "dsrlv", 0x17: "dsrav", 0x18: "mult", 0x19: "multu", 0x1A: "div", 0x1B: "divu",
    0x20: "add", 0x21: "addu", 0x22: "sub", 0x23: "subu", 0x24: "and", 0x25: "or",
    0x26: "xor", 0x27: "nor", 0x28: "mfsa", 0x29: "mtsa", 0x2A: "slt", 0x2B: "sltu",
    0x2C: "dadd", 0x2D: "daddu", 0x2E: "dsub", 0x2F: "dsubu", 0x30: "tge", 0x31: "tgeu",
    0x32: "tlt", 0x33: "tltu", 0x34: "teq", 0x36: "tne", 0x38: "dsll", 0x3A: "dsrl",
    0x3B: "dsra", 0x3C: "dsll32", 0x3E: "dsrl32", 0x3F: "dsra32",
}
REGIMM = {0: "bltz", 1: "bgez", 2: "bltzl", 3: "bgezl", 8: "tgei", 9: "tgeiu", 0xA: "tlti",
          0xB: "tltiu", 0xC: "teqi", 0xE: "tnei", 0x10: "bltzal", 0x11: "bgezal",
          0x12: "bltzall", 0x13: "bgezall", 0x18: "mtsab", 0x19: "mtsah"}
OPS = {
    2: "j", 3: "jal", 4: "beq", 5: "bne", 6: "blez", 7: "bgtz", 8: "addi", 9: "addiu",
    0xA: "slti", 0xB: "sltiu", 0xC: "andi", 0xD: "ori", 0xE: "xori", 0xF: "lui",
    0x14: "beql", 0x15: "bnel", 0x16: "blezl", 0x17: "bgtzl", 0x18: "daddi", 0x19: "daddiu",
    0x1A: "ldl", 0x1B: "ldr", 0x1E: "lq", 0x1F: "sq", 0x20: "lb", 0x21: "lh", 0x22: "lwl",
    0x23: "lw", 0x24: "lbu", 0x25: "lhu", 0x26: "lwr", 0x27: "lwu", 0x28: "sb", 0x29: "sh",
    0x2A: "swl", 0x2B: "sw", 0x2C: "sdl", 0x2D: "sdr", 0x2E: "swr", 0x2F: "cache",
    0x31: "lwc1", 0x33: "pref", 0x36: "lqc2", 0x37: "ld", 0x39: "swc1", 0x3E: "sqc2",
    0x3F: "sd",
}
MMI = {0x00: "madd", 0x01: "maddu", 0x04: "plzcw", 0x10: "mfhi1", 0x11: "mthi1",
       0x12: "mflo1", 0x13: "mtlo1", 0x18: "mult1", 0x19: "multu1", 0x1A: "div1",
       0x1B: "divu1", 0x20: "madd1", 0x21: "maddu1", 0x30: "pmfhl", 0x31: "pmthl",
       0x34: "psllh", 0x36: "psrlh", 0x37: "psrah", 0x3C: "psllw", 0x3E: "psrlw", 0x3F: "psraw"}
MMI0 = ["paddw", "psubw", "pcgtw", "pmaxw", "paddh", "psubh", "pcgth", "pmaxh", "paddb",
        "psubb", "pcgtb", None, None, None, None, None, "paddsw", "psubsw", "pextlw", "ppacw",
        "paddsh", "psubsh", "pextlh", "ppach", "paddsb", "psubsb", "pextlb", "ppacb", None,
        None, "pext5", "ppac5"]
MMI1 = [None, "pabsw", "pceqw", "pminw", "padsbh", "pabsh", "pceqh", "pminh", None, None,
        "pceqb", None, None, None, None, None, "padduw", "psubuw", "pextuw", None, "padduh",
        "psubuh", "pextuh", None, "paddub", "psubub", "pextub", "qfsrv", None, None, None, None]
MMI2 = ["pmaddw", None, "psllvw", "psrlvw", "pmsubw", None, None, None, "pmfhi", "pmflo",
        "pinth", None, "pmultw", "pdivw", "pcpyld", None, "pmaddh", "phmadh", "pand", "pxor",
        "pmsubh", "phmsbh", None, None, None, None, "pexeh", "prevh", "pmulth", "pdivbw",
        "pexew", "prot3w"]
MMI3 = ["pmadduw", None, None, "psravw", None, None, None, None, "pmthi", "pmtlo", "pinteh",
        None, "pmultuw", "pdivuw", "pcpyud", None, None, None, "por", "pnor", None, None,
        None, None, None, None, "pexch", "pcpyh", None, None, "pexcw", None]
COP1_S = {0x00: "add.s", 0x01: "sub.s", 0x02: "mul.s", 0x03: "div.s", 0x04: "sqrt.s",
          0x05: "abs.s", 0x06: "mov.s", 0x07: "neg.s", 0x16: "rsqrt.s", 0x18: "adda.s",
          0x19: "suba.s", 0x1A: "mula.s", 0x1C: "madd.s", 0x1D: "msub.s", 0x1E: "madda.s",
          0x1F: "msuba.s", 0x24: "cvt.w.s", 0x28: "max.s", 0x29: "min.s", 0x30: "c.f.s",
          0x32: "c.eq.s", 0x34: "c.lt.s", 0x36: "c.le.s"}
# COP2 macro mode (VU0), function field when the low 6 bits are below 0x3c
VU_SPECIAL1 = {
    0x00: "vaddx", 0x01: "vaddy", 0x02: "vaddz", 0x03: "vaddw", 0x04: "vsubx", 0x05: "vsuby",
    0x06: "vsubz", 0x07: "vsubw", 0x08: "vmaddx", 0x09: "vmaddy", 0x0A: "vmaddz", 0x0B: "vmaddw",
    0x0C: "vmsubx", 0x0D: "vmsuby", 0x0E: "vmsubz", 0x0F: "vmsubw", 0x10: "vmaxx", 0x11: "vmaxy",
    0x12: "vmaxz", 0x13: "vmaxw", 0x14: "vminix", 0x15: "vminiy", 0x16: "vminiz", 0x17: "vminiw",
    0x18: "vmulx", 0x19: "vmuly", 0x1A: "vmulz", 0x1B: "vmulw", 0x1C: "vmulq", 0x1D: "vmaxi",
    0x1E: "vmuli", 0x1F: "vminii", 0x20: "vaddq", 0x21: "vmaddq", 0x22: "vaddi", 0x23: "vmaddi",
    0x24: "vsubq", 0x25: "vmsubq", 0x26: "vsubi", 0x27: "vmsubi", 0x28: "vadd", 0x29: "vmadd",
    0x2A: "vmul", 0x2B: "vmax", 0x2C: "vsub", 0x2D: "vmsub", 0x2E: "vopmsub", 0x2F: "vmini",
    0x30: "viadd", 0x31: "visub", 0x32: "viaddi", 0x34: "viand", 0x35: "vior",
    0x38: "vcallms", 0x39: "vcallmsr",
}
# function 0x3c-0x3f: the 11-bit field (bits 0-1 and 6-10)
VU_SPECIAL2 = {
    0x00: "vaddax", 0x01: "vadday", 0x02: "vaddaz", 0x03: "vaddaw", 0x04: "vsubax", 0x05: "vsubay",
    0x06: "vsubaz", 0x07: "vsubaw", 0x08: "vmaddax", 0x09: "vmadday", 0x0A: "vmaddaz",
    0x0B: "vmaddaw", 0x0C: "vmsubax", 0x0D: "vmsubay", 0x0E: "vmsubaz", 0x0F: "vmsubaw",
    0x10: "vitof0", 0x11: "vitof4", 0x12: "vitof12", 0x13: "vitof15", 0x14: "vftoi0",
    0x15: "vftoi4", 0x16: "vftoi12", 0x17: "vftoi15", 0x18: "vmulax", 0x19: "vmulay",
    0x1A: "vmulaz", 0x1B: "vmulaw", 0x1C: "vmulaq", 0x1D: "vabs", 0x1E: "vmulai", 0x1F: "vclipw",
    0x20: "vaddaq", 0x21: "vmaddaq", 0x22: "vaddai", 0x23: "vmaddai", 0x24: "vsubaq",
    0x25: "vmsubaq", 0x26: "vsubai", 0x27: "vmsubai", 0x28: "vadda", 0x29: "vmadda",
    0x2A: "vmula", 0x2C: "vsuba", 0x2D: "vmsuba", 0x2E: "vopmula", 0x2F: "vnop", 0x30: "vmove",
    0x31: "vmr32", 0x34: "vlqi", 0x35: "vsqi", 0x36: "vlqd", 0x37: "vsqd", 0x38: "vdiv",
    0x39: "vsqrt", 0x3A: "vrsqrt", 0x3B: "vwaitq", 0x3C: "vmtir", 0x3D: "vmfir", 0x3E: "vilwr",
    0x3F: "viswr", 0x40: "vrnext", 0x41: "vrget", 0x42: "vrinit", 0x43: "vrxor",
}


def name(w):
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    f = w & 0x3F
    if op == 0:
        if w == 0:
            return "nop"
        return SPECIAL.get(f, "?special%02x" % f)
    if op == 1:
        return REGIMM.get(rt, "?regimm%02x" % rt)
    if op == 0x10:  # COP0
        if rs == 0: return "mfc0"
        if rs == 4: return "mtc0"
        if rs == 8: return ["bc0f", "bc0t", "bc0fl", "bc0tl"][rt & 3]
        if rs == 0x10:
            return {0x18: "eret", 0x38: "ei", 0x39: "di", 0x01: "tlbr", 0x02: "tlbwi",
                    0x06: "tlbwr", 0x08: "tlbp"}.get(f, "?c0%02x" % f)
        return "?cop0"
    if op == 0x11:  # COP1
        if rs == 0: return "mfc1"
        if rs == 2: return "cfc1"
        if rs == 4: return "mtc1"
        if rs == 6: return "ctc1"
        if rs == 8: return ["bc1f", "bc1t", "bc1fl", "bc1tl"][rt & 3]
        if rs == 0x10: return COP1_S.get(f, "?s%02x" % f)
        if rs == 0x14: return "cvt.s.w" if f == 0x20 else "?w%02x" % f
        return "?cop1"
    if op == 0x12:  # COP2
        if rs == 1: return "qmfc2"
        if rs == 2: return "cfc2"
        if rs == 5: return "qmtc2"
        if rs == 6: return "ctc2"
        if rs == 8: return ["bc2f", "bc2t", "bc2fl", "bc2tl"][rt & 3]
        if rs >= 0x10:
            if f < 0x3C:
                return VU_SPECIAL1.get(f, "?vu1_%02x" % f)
            return VU_SPECIAL2.get((f & 3) | (((w >> 6) & 0x1F) << 2), "?vu2_%03x" % ((f & 3) | (((w >> 6) & 0x1F) << 2)))
        return "?cop2"
    if op == 0x1C:  # MMI
        sa = (w >> 6) & 31
        if f == 0x08: return MMI0[sa] or "?mmi0_%02x" % sa
        if f == 0x28: return MMI1[sa] or "?mmi1_%02x" % sa
        if f == 0x09: return MMI2[sa] or "?mmi2_%02x" % sa
        if f == 0x29: return MMI3[sa] or "?mmi3_%02x" % sa
        if f == 0x30: return ("pmfhl.lw", "pmfhl.uw", "pmfhl.slw", "pmfhl.lh", "pmfhl.sh")[sa] if sa < 5 else "?pmfhl%02x" % sa
        if f == 0x31: return "pmthl.lw" if sa == 0 else "?pmthl%02x" % sa
        return MMI.get(f, "?mmi%02x" % f)
    return OPS.get(op, "?op%02x" % op)


def main():
    sys.path.insert(0, __file__.rsplit("/", 1)[0])
    from ps2elf import Elf
    e = Elf(sys.argv[1])
    if sys.argv[2] == "survey":
        c = collections.Counter()
        for n, a, b in e.code_ranges():
            for w in e.words(a, b):
                c[name(w)] += 1
        unknown = {k: v for k, v in c.items() if k.startswith("?")}
        print(len(c), "different mnemonics;", sum(unknown.values()), "words undecoded", unknown)
        for k, v in sorted(c.items(), key=lambda kv: -kv[1]):
            print(f"{v:8} {k}")
    elif sys.argv[2] == "dis":
        a = int(sys.argv[3], 16)
        n = int(sys.argv[4]) if len(sys.argv) > 4 else 16
        for i in range(n):
            w = e.u32(a + 4 * i)
            print(f"{a + 4 * i:08x}: {w:08x}  {name(w)}")


if __name__ == "__main__":
    main()
