/* ERX (EE relocatable module) placement, relocation and liberx linking at run time, giving the same bytes the
   build translated (tools/liberx.py does the same at build time; python2/DESIGN.md "Overlays and ERX modules").
   Ours (Unlicense). The formats and their [verified]/[guess] status are described in tools/liberx.py. A game's
   config/patches.py replaces the boot program's ERX loader (PATCH_ENTRY) with a call to erx_load_file, then
   starts the module through guest_fn(entry). */
#include <string.h>
#include "kernel.h"
#include "erx.h"
#include "iofs.h"

static u32 rd(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static u16 rd16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }
static void wr(u8 *p, u32 v) { memcpy(p, &v, 4); }

u64 erx_fnv64(const u8 *p, u32 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

int erx_place(const u8 *f, u32 n, u32 base, u8 *dst, u32 dst_max, u32 *size, u32 *entry) {
    if (n < 52 || memcmp(f, "\177ELF", 4)) return -1;
    const u32 shoff = rd(f + 32), shes = rd16(f + 46), shn = rd16(f + 48);
    if (!shoff || (u64)shoff + (u64)shes * shn > n || shes < 40) return -1;
    u32 sz = 0;
    for (u32 i = 0; i < shn; i++) {
        const u8 *s = f + shoff + i * shes;
        if ((rd(s + 8) & 2) && rd(s + 20) && rd(s + 12) + rd(s + 20) > sz) sz = rd(s + 12) + rd(s + 20);
    }
    if (sz > dst_max) return -1;
    memset(dst, 0, sz);
    for (u32 i = 0; i < shn; i++) {
        const u8 *s = f + shoff + i * shes;
        const u32 type = rd(s + 4), flags = rd(s + 8), addr = rd(s + 12), off = rd(s + 16), ssz = rd(s + 20);
        if (!(flags & 2) || !ssz || type == 8) continue;
        if ((u64)off + ssz > n) return -1;
        memcpy(dst + addr, f + off, ssz);
    }
    /* relocations: module-relative offsets, the IRX loader's rules (non-v2 HI16/LO16 pairs) */
#define GET(at) ((at) >= 0 && (s64)(at) + 4 <= (s64)sz ? rd(dst + (at)) : 0u)
#define PUT(at, v) do { if ((at) >= 0 && (s64)(at) + 4 <= (s64)sz) wr(dst + (at), (v)); } while (0)
    for (u32 i = 0; i < shn; i++) {
        const u8 *s = f + shoff + i * shes;
        if (rd(s + 4) != 9) continue;
        const u32 off = rd(s + 16), count = rd(s + 20) / 8;
        if ((u64)off + (u64)count * 8 > n) return -1;
        s64 hi_at = -1;
        u32 hi_word = 0;
        for (u32 k = 0; k < count; k++) {
            const s64 at = (s32)rd(f + off + k * 8);
            const u32 type = rd(f + off + k * 8 + 4) & 0xFF, insn = GET(at);
            switch (type) {
            case 2: PUT(at, insn + base); break;
            case 4: PUT(at, (insn & ~0x03FFFFFFu) | (((insn & 0x03FFFFFFu) + (base >> 2)) & 0x03FFFFFFu)); break;
            case 5: hi_at = at; hi_word = insn; break;
            case 6:
                if (hi_at >= 0) {
                    u32 value = (hi_word << 16) + (u32)(s32)(s16)insn + base;
                    PUT(at, (insn & ~0xFFFFu) | (value & 0xFFFFu));
                    if (value & 0x8000u) value += 0x10000u;
                    PUT(hi_at, (hi_word & ~0xFFFFu) | (value >> 16));
                } else PUT(at, (insn & ~0xFFFFu) | (((u32)(s32)(s16)insn + base) & 0xFFFFu));
                break;
            default:
                LOG("erx: relocation type %u at %#llx not supported", type, (long long)at);
                return -1;
            }
        }
    }
#undef GET
#undef PUT
    *size = sz;
    *entry = base + rd(f + 24);
    return 0;
}

/* ------------------------------------------------------------------------------- linking */
static u8 present[64];
static u32 g32(u32 a) { const u8 *p = guest_ptr(a); return p ? rd(p) : 0; }
static int is_present(u32 k) { return k < erx_n_images && k < 64 && (!erx_images[k].erx || present[k]); }
static const char *gstr(u32 a, char *out, u32 n) {
    u32 i = 0;
    for (; i + 1 < n; i++) { const u8 *p = guest_ptr(a + i); if (!p || !*p) break; out[i] = (char)*p; }
    out[i] = 0;
    return out;
}
/* entry `idx` of library `name`, from the export tables of the images present; 0 none */
static u32 export_entry(const char *name, u32 idx) {
    for (u32 k = 0; &erx_n_images && k < erx_n_images; k++) {
        if (!is_present(k)) continue;
        const u8 *b = guest_ptr(erx_images[k].addr);
        if (!b) continue;
        for (u32 o = 0; o + 32 <= erx_images[k].size; o += 4) {
            if (memcmp(b + o, "eRxLiB", 7)) continue;
            char lib[32];
            if (strcmp(gstr(rd(b + o + 16), lib, sizeof lib), name)) continue;
            for (u32 i = 0; o + 32 + 4 * i + 4 <= erx_images[k].size; i++) {
                const u32 v = rd(b + o + 32 + 4 * i);
                if (v == 0xFFFFFFFFu) return 0;
                if (i == idx) return v;
            }
        }
    }
    return 0;
}
int erx_link(u32 lo, u32 hi, int *left) {
    int done = 0, miss = 0;
    for (u32 a = lo; a + 32 <= hi; a += 4) {
        const u8 *p = guest_ptr(a);
        if (!p || memcmp(p, "ErXsTuB", 8)) continue;
        char lib[32];
        gstr(rd(p + 16), lib, sizeof lib);
        const u32 s0 = rd(p + 24), s1 = rd(p + 28);
        for (u32 s = s0; s + 8 <= s1; s += 8) {
            u8 *w = guest_ptr(s);
            if (!w || rd(w) != 0x0000004Du || rd(w + 4) >> 16 != 0x2400u) continue;
            const u32 t = export_entry(lib, rd(w + 4) & 0xFFFF);
            if (!t || (t & 0xF0000000u) != ((s + 4) & 0xF0000000u)) { miss++; continue; }
            wr(w, 0x08000000u | ((t >> 2) & 0x03FFFFFFu));
            wr(w + 4, 0);
            done++;
        }
    }
    if (left) *left = miss;
    return done;
}

/* ------------------------------------------------------------------------------- loading */
const ErxImage *erx_image(const char *name) {
    for (u32 k = 0; &erx_n_images && k < erx_n_images; k++) if (!strcmp(erx_images[k].name, name)) return &erx_images[k];
    return NULL;
}

u32 erx_load_bytes(const char *name, const u8 *file, u32 n) {
    const ErxImage *im = erx_image(name);
    if (!im || !im->erx) fatal("ERX %s: not an ERX image of this build", name);
    u8 *dst = guest_ptr(im->addr), *last = guest_ptr(im->addr + im->size - 1);
    if (!dst || !last) fatal("ERX %s: %08x+%#x is not EE memory", name, im->addr, im->size);
    u32 size, entry;
    if (erx_place(file, n, im->addr, dst, im->size, &size, &entry) != 0 || size != im->size)
        fatal("ERX %s: the file doesn't place as the build's (%#x bytes at %08x)", name, im->size, im->addr);
    present[im - erx_images] = 1;
    int left = 0;
    const int linked = erx_link(im->addr, im->addr + im->size, &left);
    const u64 h = erx_fnv64(dst, size);
    if (h != im->hash) fatal("ERX %s: its bytes differ from the build's (hash %016llx, build %016llx)", name,
                             (unsigned long long)h, (unsigned long long)im->hash);
    LOG("erx: %s at %08x (%#x bytes, %d stubs linked, %d left), entry %08x", name, im->addr, size, linked, left, entry);
    return entry;
}

u32 erx_load_file(const char *name, const char *path) {
    const int fd = iofs_open(path, IOFS_O_RDONLY, 0);
    if (fd < 0) fatal("ERX %s: can't open %s (%d)", name, path, fd);
    const s64 n = iofs_lseek(fd, 0, 2);
    iofs_lseek(fd, 0, 0);
    static u8 buf[16u << 20];
    if (n <= 0 || n > (s64)sizeof buf || iofs_read(fd, buf, (u32)n) != (int)n) fatal("ERX %s: can't read %s", name, path);
    iofs_close(fd);
    return erx_load_bytes(name, buf, (u32)n);
}
