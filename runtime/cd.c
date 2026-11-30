/* The game disc: 2048-byte sectors read from the ISO image, and ISO9660 path lookup (what the
   IOP's CDVD driver and cdrom0: file system did). */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "kernel.h"
#include "iop.h"

static FILE *iso;
static char iso_name[1024];

const char *cd_image_path(void) { return iso_name; }

int cd_open(const char *iso_path) {
    snprintf(iso_name, sizeof iso_name, "%s", iso_path);
    iso = fopen(iso_path, "rb");
    if (!iso) { LOG("can't open disc image %s", iso_path); return -1; }
    return 0;
}

int cd_read(u32 lsn, u32 count, void *dst) {
    if (!iso) return -1;
    if (fseeko(iso, (off_t)lsn * 2048, SEEK_SET) != 0) return -1;
    size_t n = fread(dst, 2048, count, iso);
    if (n < count) memset((u8 *)dst + n * 2048, 0, (count - n) * 2048);
    return n == count ? 0 : -1;
}

static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

/* Find "\DIR\FILE.EXT;1" (any case, version optional, either slash). */
int cd_find(const char *path, u32 *lsn, u32 *size) {
    u8 pvd[2048];
    if (cd_read(16, 1, pvd) != 0) return -1;
    u32 dir_lsn = le32(pvd + 156 + 2), dir_size = le32(pvd + 156 + 10);
    const char *p = path;
    if (!strncasecmp(p, "cdrom0:", 7)) p += 7;
    for (;;) {
        while (*p == '\\' || *p == '/') p++;
        const char *e = p;
        while (*e && *e != '\\' && *e != '/' && *e != ';') e++;
        size_t len = e - p;
        int last = !*e || *e == ';';
        int found = 0;
        static u8 buf[64 * 2048];
        u32 secs = (dir_size + 2047) / 2048;
        if (secs > 64) secs = 64;
        cd_read(dir_lsn, secs, buf);
        for (u32 off = 0; off < secs * 2048;) {
            u8 rl = buf[off];
            if (!rl) { off = (off / 2048 + 1) * 2048; continue; }
            u8 nl = buf[off + 32];
            const char *nm = (const char *)buf + off + 33;
            size_t cmp = nl;
            for (size_t k = 0; k < nl; k++) if (nm[k] == ';') { cmp = k; break; }
            if (cmp == len && !strncasecmp(nm, p, len)) {
                dir_lsn = le32(buf + off + 2); dir_size = le32(buf + off + 10);
                found = 1;
                break;
            }
            off += rl;
        }
        if (!found) return -1;
        if (last) { *lsn = dir_lsn; *size = dir_size; return 0; }
        p = e;
    }
}
