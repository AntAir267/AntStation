/* The IOP core: R3000 interpreter, HLE call table, IRX module loader and the toolkit-facing interface
   (iop_core_load / iop_core_cmd / iop_core_run, declared in game.h).

   Ported to C from ps2-native-recomp (runtime/src/iop/cpu.cpp: the instruction semantics of execute(),
   decode(), fetch(); kernel.cpp: register_hle, call_hle, link_imports, relocate, link_module, start_module,
   run), MIT licence:
     Copyright (c) 2026 Samir Nuri
     Copyright (c) 2026 exoteric33
   (licence text in LICENSES/LICENSE.ps2-native-recomp).

   Changes from the original: C; the interpreter is its one-by-one loop as a plain switch (the decode table,
   the block cache and the threaded dispatch, which are speed work, are left out; tests/iop_test.c checks it
   against the reference interpreter of the original's tests/iop_decode.cpp); IOP memory is the toolkit's
   g_iop_ram; the clock follows the EE kernel's (k_now_us); modules start inside iop_core_load; imports no HLE
   function provides are listed (iop_missing_*). runtime/IOP.md is the record. */
#include <stdarg.h>
#include <ctype.h>
#include "iopcore.h"

IopCpu g_iop_cpu;
int g_iop_trace;

void iop_ram_string(u32 a, char *out, u32 n) {
    u32 i = 0;
    for (; i + 1 < n; i++) { char ch = (char)*iop_ram_ptr(a + i); if (!ch) break; out[i] = ch; }
    out[i] = 0;
}

/* ------------------------------------------------------------------------------ interpreter */
static inline s32 simm(u32 w) { return (s16)(w & 0xFFFFu); }

static void bad(IopCpu *c, u32 pc, u32 w) {
    LOG("[iop] unknown instruction %08x at %08x (ra %08x)", w, pc, c->r[31]);
    (void)c;
    iop_fault("unknown instruction");
}

u32 iop_fetch(u32 pc) {
    u32 p = iop_phys(pc);
    if (p < 0x00800000u) return iop_ram32(p);
    LOG("[iop] fetch from %08x", pc);
    iop_fault("fetch outside RAM");
    return 0;
}

/* One instruction per step, delay slots through pc/npc (a branch sets npc; the instruction after it, already
   in pc, runs first). Loads are not delayed (as the original: compiled IOP modules never read a load's target
   in its delay slot). ADD/ADDI/SUB do not trap on overflow (as the original). */
void iop_execute(IopCpu *c, s64 *budget) {
    u32 *r = c->r;
    while ((*budget)-- > 0) {
        const u32 pc = c->pc;
        const u32 w = iop_fetch(pc);
        c->pc = c->npc;
        c->npc += 4;
        const u32 rs = (w >> 21) & 31u, rt = (w >> 16) & 31u, rd = (w >> 11) & 31u, sa = (w >> 6) & 31u;
        switch (w >> 26) {
        case 0x00:
            switch (w & 63u) {
            case 0x00: r[rd] = r[rt] << sa; break;
            case 0x02: r[rd] = r[rt] >> sa; break;
            case 0x03: r[rd] = (u32)((s32)r[rt] >> sa); break;
            case 0x04: r[rd] = r[rt] << (r[rs] & 31u); break;
            case 0x06: r[rd] = r[rt] >> (r[rs] & 31u); break;
            case 0x07: r[rd] = (u32)((s32)r[rt] >> (r[rs] & 31u)); break;
            case 0x08: c->npc = r[rs]; break;
            case 0x09: { const u32 t = r[rs]; r[rd] = pc + 8; c->npc = t; break; }
            case 0x0C: iop_syscall(c, pc); break;
            case 0x0D: LOG("[iop] break at %08x", pc); break;
            case 0x0F: break;                               /* sync */
            case 0x10: r[rd] = c->hi; break;
            case 0x11: c->hi = r[rs]; break;
            case 0x12: r[rd] = c->lo; break;
            case 0x13: c->lo = r[rs]; break;
            case 0x18: { const s64 p = (s64)(s32)r[rs] * (s32)r[rt]; c->lo = (u32)p; c->hi = (u32)((u64)p >> 32); break; }
            case 0x19: { const u64 p = (u64)r[rs] * r[rt]; c->lo = (u32)p; c->hi = (u32)(p >> 32); break; }
            case 0x1A: {
                const s32 n = (s32)r[rs], d = (s32)r[rt];
                if (d == 0) { c->lo = n < 0 ? 1u : 0xFFFFFFFFu; c->hi = (u32)n; }
                else if (n == INT32_MIN && d == -1) { c->lo = (u32)INT32_MIN; c->hi = 0; }
                else { c->lo = (u32)(n / d); c->hi = (u32)(n % d); }
                break;
            }
            case 0x1B:
                if (r[rt] == 0) { c->lo = 0xFFFFFFFFu; c->hi = r[rs]; }
                else { c->lo = r[rs] / r[rt]; c->hi = r[rs] % r[rt]; }
                break;
            case 0x20: case 0x21: r[rd] = r[rs] + r[rt]; break;
            case 0x22: case 0x23: r[rd] = r[rs] - r[rt]; break;
            case 0x24: r[rd] = r[rs] & r[rt]; break;
            case 0x25: r[rd] = r[rs] | r[rt]; break;
            case 0x26: r[rd] = r[rs] ^ r[rt]; break;
            case 0x27: r[rd] = ~(r[rs] | r[rt]); break;
            case 0x2A: r[rd] = (s32)r[rs] < (s32)r[rt]; break;
            case 0x2B: r[rd] = r[rs] < r[rt]; break;
            default: bad(c, pc, w); return;
            }
            break;
        case 0x01: {
            const int link = (rt & 0x1Eu) == 0x10u;
            const int taken = (rt & 1u) ? (s32)r[rs] >= 0 : (s32)r[rs] < 0;
            if (link) r[31] = pc + 8;
            if (taken) c->npc = pc + 4 + ((u32)simm(w) << 2);
            break;
        }
        case 0x02: c->npc = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x03: r[31] = pc + 8; c->npc = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2); break;
        case 0x04: if (r[rs] == r[rt]) c->npc = pc + 4 + ((u32)simm(w) << 2); break;
        case 0x05: if (r[rs] != r[rt]) c->npc = pc + 4 + ((u32)simm(w) << 2); break;
        case 0x06: if ((s32)r[rs] <= 0) c->npc = pc + 4 + ((u32)simm(w) << 2); break;
        case 0x07: if ((s32)r[rs] > 0) c->npc = pc + 4 + ((u32)simm(w) << 2); break;
        case 0x08: case 0x09: r[rt] = r[rs] + (u32)simm(w); break;
        case 0x0A: r[rt] = (s32)r[rs] < simm(w); break;
        case 0x0B: r[rt] = r[rs] < (u32)simm(w); break;
        case 0x0C: r[rt] = r[rs] & (w & 0xFFFFu); break;
        case 0x0D: r[rt] = r[rs] | (w & 0xFFFFu); break;
        case 0x0E: r[rt] = r[rs] ^ (w & 0xFFFFu); break;
        case 0x0F: r[rt] = w << 16; break;
        case 0x10:
            if (rs == 0) r[rt] = rd == 12 ? c->status : rd == 13 ? c->cause : rd == 14 ? c->epc : rd == 15 ? 0x1Fu : 0u;
            else if (rs == 4) {
                if (rd == 12) c->status = r[rt];
                else if (rd == 13) c->cause = r[rt];
                else if (rd == 14) c->epc = r[rt];
            } else if ((w & 63u) == 0x10) {
                c->status = (c->status & ~0xFu) | ((c->status >> 2) & 0xFu);   /* rfe */
            }
            break;
        case 0x20: r[rt] = (u32)(s8)iop_read8(r[rs] + (u32)simm(w)); break;
        case 0x21: r[rt] = (u32)(s16)iop_read16(r[rs] + (u32)simm(w)); break;
        case 0x22: {
            const u32 a = r[rs] + (u32)simm(w), shift = (3u - (a & 3u)) * 8u;
            const u32 mem = iop_read32(a & ~3u);
            r[rt] = (mem << shift) | (shift ? (r[rt] & ((1u << shift) - 1u)) : 0u);
            break;
        }
        case 0x23: r[rt] = iop_read32(r[rs] + (u32)simm(w)); break;
        case 0x24: r[rt] = iop_read8(r[rs] + (u32)simm(w)); break;
        case 0x25: r[rt] = iop_read16(r[rs] + (u32)simm(w)); break;
        case 0x26: {
            const u32 a = r[rs] + (u32)simm(w), shift = (a & 3u) * 8u;
            const u32 mem = iop_read32(a & ~3u);
            r[rt] = (mem >> shift) | (shift ? (r[rt] & ~(0xFFFFFFFFu >> shift)) : 0u);
            break;
        }
        case 0x28: iop_write8(r[rs] + (u32)simm(w), (u8)r[rt]); break;
        case 0x29: iop_write16(r[rs] + (u32)simm(w), (u16)r[rt]); break;
        case 0x2A: {
            const u32 a = r[rs] + (u32)simm(w), shift = (3u - (a & 3u)) * 8u;
            const u32 mem = iop_read32(a & ~3u);
            iop_write32(a & ~3u, (r[rt] >> shift) | (shift ? (mem & ~(0xFFFFFFFFu >> shift)) : 0u));
            break;
        }
        case 0x2B: iop_write32(r[rs] + (u32)simm(w), r[rt]); break;
        case 0x2E: {
            const u32 a = r[rs] + (u32)simm(w), shift = (a & 3u) * 8u;
            const u32 mem = iop_read32(a & ~3u);
            iop_write32(a & ~3u, (r[rt] << shift) | (shift ? (mem & ((1u << shift) - 1u)) : 0u));
            break;
        }
        case 0x2F: break;                                   /* cache */
        case IOP_HLE_OP:
            /* an import stub: the HLE function runs and returns to ra */
            c->pc = r[31];
            c->npc = c->pc + 4;
            r[0] = 0;
            iop_call_hle(c, w & 0x03FFFFFFu);
            r[0] = 0;
            if (iop_switch_pending()) return;
            continue;
        default:
            bad(c, pc, w);
            return;
        }
        r[0] = 0;
        if (iop_switch_pending()) return;
    }
}

/* ------------------------------------------------------------------------------- HLE table */
typedef struct HleEntry { char lib[16]; u32 index; const char *name; IopHleFn fn; } HleEntry;
#define MAX_HLE 2048
static HleEntry hle[MAX_HLE];
static u32 n_hle;
static char hle_libs[64][16];
static int n_hle_libs;

static int find_hle(const char *lib, u32 index) {
    for (u32 i = 0; i < n_hle; i++) if (hle[i].index == index && !strcmp(hle[i].lib, lib)) return (int)i;
    return -1;
}

u32 iop_register_hle(const char *lib, u32 index, const char *name, IopHleFn fn) {
    int i = find_hle(lib, index);
    if (i >= 0) { hle[i].fn = fn; hle[i].name = name; return (u32)i; }
    if (n_hle == MAX_HLE) fatal("IOP: too many HLE functions");
    HleEntry *e = &hle[n_hle];
    snprintf(e->lib, sizeof e->lib, "%s", lib);
    e->index = index; e->name = name; e->fn = fn;
    return n_hle++;
}

void iop_register_hle_library(const char *name, u32 version) {
    (void)version;
    for (int i = 0; i < n_hle_libs; i++) if (!strcmp(hle_libs[i], name)) return;
    if (n_hle_libs < 64) snprintf(hle_libs[n_hle_libs++], 16, "%s", name);
}

/* imports nothing provides: one entry per (module, library, index), counted when called */
static IopMissing missing[256];
static int n_missing;
int iop_missing_count(void) { return n_missing; }
const IopMissing *iop_missing_at(int i) { return &missing[i]; }

static void missing_fn(IopCpu *c);
static u32 missing_ids[256];

void iop_call_hle(IopCpu *c, u32 id) {
    if (id >= n_hle) { iop_fault("bad HLE id"); return; }
    if (hle[id].fn == missing_fn) {
        for (int i = 0; i < n_missing; i++) if (missing_ids[i] == id) {
            if (!missing[i].calls++) LOG("[iop] missing %s #%u called from %08x (answers 0)", hle[id].lib, hle[id].index, c->r[31]);
            break;
        }
        c->r[2] = 0;
        return;
    }
    if (g_iop_trace > 1) iop_trace_hle(hle[id].lib, hle[id].name, c);
    hle[id].fn(c);
}
static void missing_fn(IopCpu *c) { c->r[2] = 0; }

/* ----------------------------------------------------------------------------------- modules */
typedef struct GuestLib { char name[16]; u32 table; } GuestLib;
static GuestLib guest_libs[64];
static int n_guest_libs;
static IopModule modules[64];
static int n_modules;

/* A second library of the same name takes over only when it is newer (u16 version at table + 8); else it is refused, so a second LIBSD
   can't take the first one's DMA handlers (ps2-native-recomp bf66343, NOTICE) */
int iop_register_library(const char *name, u32 table) {
    for (int i = 0; i < n_guest_libs; i++) if (!strcmp(guest_libs[i].name, name)) {
        const u32 have = iop_read16(guest_libs[i].table + 8), got = iop_read16(table + 8);
        if (have >= got) { LOG("[iop] library %s %04x refused: %04x is registered", name, got, have); return 0; }
        guest_libs[i].table = table;
        return 1;
    }
    if (n_guest_libs >= 64) { LOG("[iop] library %s refused: 64 are registered", name); return 0; }
    snprintf(guest_libs[n_guest_libs].name, 16, "%s", name); guest_libs[n_guest_libs++].table = table;
    if (g_iop_trace) LOG("[iop] library %s at %08x", name, table);
    return 1;
}
void iop_release_library(const char *name, u32 table) {
    for (int i = 0; i < n_guest_libs; i++) if (!strcmp(guest_libs[i].name, name) && guest_libs[i].table == table) { guest_libs[i] = guest_libs[--n_guest_libs]; return; }
}
int iop_module_count(void) { return n_modules; }
const IopModule *iop_module_at(int i) { return &modules[i]; }

/* Import tables: 0x41e00000, 0, version, name[8], then `jr ra; addiu zero, zero, index` pairs. A library a
   loaded module exported (RegisterLibraryEntries) is linked as a jump into its export table; else an HLE
   function; else an entry that answers 0 and is listed as missing. */
static void link_imports(const char *module, u32 base, u32 size) {
    for (u32 a = base; a + 20 <= base + size; a += 4) {
        if (iop_ram32(a) != 0x41E00000u) continue;
        char lib[9] = { 0 };
        memcpy(lib, iop_ram_ptr(a + 12), 8);
        int g = -1;
        for (int i = 0; i < n_guest_libs; i++) if (!strcmp(guest_libs[i].name, lib)) g = i;
        for (u32 stub = a + 20; stub + 8 <= base + size; stub += 8) {
            const u32 w0 = iop_ram32(stub), w1 = iop_ram32(stub + 4);
            if (w0 != 0x03E00008u || (w1 & 0xFFFF0000u) != 0x24000000u) break;
            const u32 index = w1 & 0xFFFFu;
            if (g >= 0) {
                const u32 target = iop_ram32(guest_libs[g].table + 20 + index * 4);
                iop_set_ram32(stub, 0x08000000u | ((target >> 2) & 0x03FFFFFFu));
                iop_set_ram32(stub + 4, 0);
                continue;
            }
            int id = find_hle(lib, index);
            if (id < 0 || hle[id].fn == missing_fn) {
                if (id < 0) id = (int)iop_register_hle(lib, index, "missing", missing_fn);
                int known = 0;
                for (int i = 0; i < n_missing; i++)
                    if (missing_ids[i] == (u32)id && !strcmp(missing[i].module, module)) known = 1;
                if (!known && n_missing < 256) {
                    IopMissing *m = &missing[n_missing];
                    snprintf(m->module, sizeof m->module, "%s", module);
                    snprintf(m->lib, sizeof m->lib, "%s", lib);
                    m->index = index; m->calls = 0;
                    missing_ids[n_missing++] = (u32)id;
                    LOG("[iop] %s imports %s #%u: not provided (answers 0)", module, lib, index);
                }
            }
            iop_set_ram32(stub, (IOP_HLE_OP << 26) | (u32)id);
        }
    }
}

static u32 elf32(const u8 *d, u32 size, u32 o, int *bad_) { u32 v = 0; if (o + 4 <= size && o + 4 > o) memcpy(&v, d + o, 4); else *bad_ = 1; return v; }
static u16 elf16(const u8 *d, u32 size, u32 o, int *bad_) { u16 v = 0; if (o + 2 <= size && o + 2 > o) memcpy(&v, d + o, 2); else *bad_ = 1; return v; }

/* MIPS relocations of the IRX (SHT_REL): 2 R_MIPS_32, 4 R_MIPS_26, 5 HI16, 6 LO16; v2 (type 0xff81) pairs each
   HI16 with the next entry */
static void relocate(const u8 *d, u32 size, u32 base, u32 msize, int v2, int *badp) {
    const u32 shoff = elf32(d, size, 32, badp);
    const u16 shentsize = elf16(d, size, 46, badp), shnum = elf16(d, size, 48, badp);
    for (u32 i = 0; i < shnum; ++i) {
        const u64 sh = shoff + (u64)i * shentsize;
        if (sh + 24 > size) { *badp = 1; return; }
        if (elf32(d, size, (u32)sh + 4, badp) == 9 && (u64)elf32(d, size, (u32)sh + 16, badp) + elf32(d, size, (u32)sh + 20, badp) / 8 * 8 > size) { *badp = 1; return; }
    }
#define RGET(o) ((o) < 0 || (o) + 4 > (s64)msize ? 0u : iop_ram32(base + (u32)(o)))
#define RPUT(o, v) do { if ((o) >= 0 && (o) + 4 <= (s64)msize) iop_set_ram32(base + (u32)(o), (v)); } while (0)
    for (u32 i = 0; i < shnum; ++i) {
        const u32 sh = shoff + i * shentsize;
        if (elf32(d, size, sh + 4, badp) != 9) continue;
        const u32 off = elf32(d, size, sh + 16, badp), count = elf32(d, size, sh + 20, badp) / 8;
        s64 hi_at = -1;
        u32 hi_word = 0;
        for (u32 k = 0; k < count; ++k) {
            const s64 at = (s32)elf32(d, size, off + k * 8, badp);
            const u32 type = elf32(d, size, off + k * 8 + 4, badp) & 0xFFu;
            const u32 insn = RGET(at);
            switch (type) {
            case 2: RPUT(at, insn + base); break;
            case 4: RPUT(at, (insn & ~0x03FFFFFFu) | (((insn & 0x03FFFFFFu) + (base >> 2)) & 0x03FFFFFFu)); break;
            case 5:
                if (v2 && k + 1 < count) {
                    const s64 nx = (s32)elf32(d, size, off + (k + 1) * 8, badp);
                    u32 value = (u32)(s32)(s16)RGET(nx) + (insn << 16) + base;
                    if (value & 0x8000u) value += 0x10000u;
                    RPUT(at, (insn & ~0xFFFFu) | (value >> 16));
                } else { hi_at = at; hi_word = insn; }
                break;
            case 6:
                if (v2) RPUT(at, (insn & ~0xFFFFu) | (((u32)(s32)(s16)insn + base) & 0xFFFFu));
                else if (hi_at >= 0) {
                    u32 value = (u32)(s32)(s16)insn + (hi_word << 16) + base;
                    RPUT(at, (insn & ~0xFFFFu) | (value & 0xFFFFu));
                    if (value & 0x8000u) value += 0x10000u;
                    RPUT(hi_at, (hi_word & ~0xFFFFu) | (value >> 16));
                    hi_at = -1;
                } else RPUT(at, (insn & ~0xFFFFu) | (((u32)(s32)(s16)insn + base) & 0xFFFFu));
                break;
            default:
                if (g_iop_trace) LOG("[iop] relocation type %u ignored", type);
                break;
            }
        }
    }
#undef RGET
#undef RPUT
}

static void module_name_of(const char *path, char *out, u32 n) {
    const char *s = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\' || *p == ':') s = p + 1;
    u32 i = 0;
    for (; s[i] && s[i] != ';' && s[i] != '.' && i + 1 < n; i++) out[i] = (char)toupper((unsigned char)s[i]);
    out[i] = 0;
}

/* link an IRX into IOP memory without running it; module index or -1 */
static int link_module(const u8 *d, u32 size, const char *path) {
    char name[32];
    module_name_of(path, name, sizeof name);
    if (size < 52 || memcmp(d, "\x7f" "ELF", 4)) { LOG("[iop] %s is not an ELF module", path); return -1; }
    int badf = 0;
    const u16 type = elf16(d, size, 16, &badf);
    const u32 phoff = elf32(d, size, 28, &badf);
    const u16 phnum = elf16(d, size, 44, &badf), phentsize = elf16(d, size, 42, &badf);
    u32 iopmod = 0, load_off = 0, load_size = 0, mem_size = 0;
    for (u32 i = 0; i < phnum; ++i) {
        const u32 ph = phoff + i * phentsize;
        const u32 ptype = elf32(d, size, ph, &badf);
        if (ptype == 0x70000080u) iopmod = elf32(d, size, ph + 4, &badf);
        if (ptype == 1 && !load_size) {
            load_off = elf32(d, size, ph + 4, &badf);
            load_size = elf32(d, size, ph + 16, &badf);
            mem_size = elf32(d, size, ph + 20, &badf);
        }
    }
    if (badf || !iopmod || !load_size) { LOG("[iop] %s has no iopmod/load segment (type %#x)", path, type); return -1; }
    const u32 entry = elf32(d, size, iopmod + 4, &badf), gp = elf32(d, size, iopmod + 8, &badf);
    const u64 sizes = (u64)elf32(d, size, iopmod + 12, &badf) + elf32(d, size, iopmod + 16, &badf) + elf32(d, size, iopmod + 20, &badf);
    const u64 whole = mem_size > sizes ? mem_size : sizes;
    if (badf || (u64)load_off + load_size > size || whole >= IOP_RAM_SIZE || load_size > whole) { LOG("[iop] %s is damaged (module refused)", path); return -1; }
    const u32 total = (u32)whole;
    const u32 base = iop_mem_alloc(total + 0x40u, 0, 0);
    if (!base) return -1;
    memset(iop_ram_ptr(base), 0, total);
    memcpy(iop_ram_ptr(base), d + load_off, load_size);
    relocate(d, size, base, total, type == 0xFF81u, &badf);
    if (badf) { LOG("[iop] %s: a relocation table lies past the end of the file (module refused)", path); return -1; }
    link_imports(name, base, total);
    if (n_modules == 64) return -1;
    IopModule *m = &modules[n_modules];
    memset(m, 0, sizeof *m);
    m->id = n_modules + 1;
    snprintf(m->name, sizeof m->name, "%s", name);
    m->base = base; m->size = total; m->entry = base + entry; m->gp = base + gp;
    LOG("[iop] module %d %s at %08x size %#x entry %08x", m->id, m->name, base, total, base + entry);
    return n_modules++;
}

/* called by the kernel when a start thread exits (iop_kernel.c) */
void iop_module_started(int id, u32 result, u32 argv) {
    iop_mem_free(argv);
    if (id < 1 || id > n_modules) return;
    IopModule *m = &modules[id - 1];
    m->started = 1;
    m->result = (int)result;
    LOG("[iop] module %d %s started, result %d%s", id, m->name, (s32)result, (result & 3u) == 1u ? " (does not stay resident)" : "");
    if ((result & 3u) == 1u) iop_mem_free(m->base);
}

/* run a linked module's start routine on its own thread, argv = path then the 0-separated args */
static int start_module(int idx, const char *path, const char *args, u32 argsize) {
    IopModule *m = &modules[idx];
    const char *argv[32];
    u32 lens[32];
    int argc = 0;
    argv[argc] = path; lens[argc++] = (u32)strlen(path);
    for (u32 s = 0; s < argsize && argc < 32;) {
        u32 e = s;
        while (e < argsize && args[e]) e++;
        argv[argc] = args + s; lens[argc++] = e - s;
        s = e + 1;
    }
    u32 argv_size = 4u * (u32)(argc + 1);
    for (int i = 0; i < argc; i++) argv_size += lens[i] + 1;
    const u32 argv_at = iop_mem_alloc(argv_size, 0, 0);
    u32 text = argv_at + 4u * (u32)(argc + 1);
    for (int i = 0; i < argc; i++) {
        iop_set_ram32(argv_at + 4u * (u32)i, text);
        memcpy(iop_ram_ptr(text), argv[i], lens[i]);
        *iop_ram_ptr(text + lens[i]) = 0;
        text += lens[i] + 1;
    }
    iop_set_ram32(argv_at + 4u * (u32)argc, 0);
    /* 4 KB, as LOADCORE gives a start routine; thread and stack go when it returns (iop_thread_exit; ps2-native-recomp 9a9c0b5, NOTICE) */
    const int tid = iop_create_thread(m->entry, 0x1000u, 8, m->gp, 0x02000000u, 0);
    IopThread *t = iop_thread(tid);
    t->start_module = m->id;
    t->start_argv = argv_at;
    iop_start_thread(tid, (u32)argc, argv_at);
    return tid;
}

/* ------------------------------------------------------------------------------- the clock */
/* The IOP runs at 36.864 MHz of the EE kernel's clock (k_now_us; under --test that is whatever the kernel's
   clock is). One instruction is one cycle of the budget, as in the original. On the wall clock a run never
   catches up more than MAX_CATCH_UP at once: after a host stall the IOP skips ahead instead of running seconds
   of guest time. It was 1/20 s until v0.6.1; that dropped sound in any frame slower than 50 ms (TXR0's race
   kept 86% of its audio under PS2_VCLOCK, whose charged VU1/GS work makes long frames). Now 1/4 s on the wall
   clock (sound keeps pace down to 4 fps), and no cap under PS2_VCLOCK, where there are no host stalls and
   every IOP cycle must run for the run to be deterministic. Skipped IOP time is counted and logged at exit. */
static int g_core_on;
int iop_core_on(void) { return g_core_on; }
static u64 g_target;
#define MAX_CATCH_UP (IOP_CLOCK / 4)
extern int g_vclock;
static u64 g_skipped;                       /* IOP cycles skipped by the cap */
static void report_skipped(void) {
    if (g_skipped) LOG("[iop] catch-up cap skipped %.3f s of IOP time", (double)g_skipped / IOP_CLOCK);
}

static u64 ee_clock_cycles(void) { return k_now_us() * IOP_CLOCK / 1000000ull; }

static void core_boot(void) {
    if (g_core_on) return;
    g_core_on = 1;
    if (getenv("PS2_IOP_TRACE")) g_iop_trace = atoi(getenv("PS2_IOP_TRACE")) ? atoi(getenv("PS2_IOP_TRACE")) : 1;
    iop_core_reset();
    g_target = 0;
}

static int have_offset;                      /* iop_core_run's clock offset is set */
/* The game reset the IOP (SIF command 0x80000003, with or without an image): a console forgets every module, thread, RPC server and
   block (ps2-native-recomp 1e76b1d, NOTICE). Nothing to do while no module has run here. */
void iop_core_reboot(void) {
    if (!g_core_on) return;
    LOG("[iop] reset: %d modules gone", n_modules);
    n_modules = 0; n_guest_libs = 0;
    iop_mem_reset();
    iop_alloc_reset();
    iop_core_reset();
    g_target = 0; have_offset = 0;
}

/* ------------------------------------------------------------------- toolkit interface (game.h) */
int iop_core_load(const char *path, const u8 *irx, u32 size, const char *args, u32 argsize) {
    core_boot();
    /* the IOP catches up to now before the module arrives, so its start runs at the EE's time */
    iop_core_run();
    const int idx = link_module(irx, size, path);
    if (idx < 0) return -1;
    start_module(idx, path, args, argsize);
    /* the start routine runs inside the call: until its thread exits (module start routines return quickly;
       a guard of 2 s of IOP time) */
    const int id = modules[idx].id;
    u64 guard = iop_now() + 2 * IOP_CLOCK;
    while (!modules[idx].started && iop_now() < guard) iop_core_run_until(iop_now() + 4096);
    if (!modules[idx].started) LOG("[iop] %s: start routine still running after 2 s of IOP time", modules[idx].name);
    if (g_target < iop_now()) g_target = iop_now();
    return id;
}

void iop_core_cmd(const u8 *pkt, u32 size) {
    if (!g_core_on) return;
    iop_core_run();
    iop_sif_ee_command(pkt, size);
    /* the IOP takes the command at once: let it run what the command woke */
    iop_core_run_until(iop_now() + 2048);
}

void iop_core_run(void) {
    if (!g_core_on) return;
    u64 want = ee_clock_cycles();
    static u64 offset;                       /* EE clock - IOP clock at the core's start, and after skips */
    static int told_exit;
    if (!have_offset) { offset = want - iop_now(); have_offset = 1; if (!told_exit++) atexit(report_skipped); }
    u64 t = want - offset;
    if (!g_vclock && t > iop_now() + MAX_CATCH_UP) {
        u64 skip = t - (iop_now() + MAX_CATCH_UP);
        offset += skip; g_skipped += skip; t = iop_now() + MAX_CATCH_UP;
    }
    if (t > iop_now()) iop_core_run_until(t);
}

/* ---------------------------------------------------------------- IOP -> EE packet (weak) */
__attribute__((weak)) void sif_ee_send(const void *pkt, u32 size) {
    if (size <= 32) {
        u32 p[8] = { 0 };
        memcpy(p, pkt, size);
        sif_ee_packet(p);
        return;
    }
    static int said;
    if (!said++) LOG("[iop] a %u-byte IOP->EE packet (cid %08x) needs sif.c's sized sif_ee_send; truncated to 32", size, ((const u32 *)pkt)[2]);
    u32 p[8];
    memcpy(p, pkt, 32);
    sif_ee_packet(p);
}
