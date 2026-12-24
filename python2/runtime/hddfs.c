/* hddfs: the Python 2's HDD as files, registered with runtime/iofs.c as the devices hdd0: (partitions) and pfsN:
   (a mounted partition's PFS). No ATA, APA or PFS disk model: partitions are host folders (python2/DESIGN.md,
   "HDD: hddfs"). Ours (Unlicense).

   Three roots, read in this order, the first that has a path wins:
     save   the layer's own copy (<share>/hdd), the only place anything is written
     plain  the player's decrypted files (the same tree, only the files that are encrypted on the disk)
     hdd    the player's unpacked partitions, one folder per partition named as on the disk
   The player's two folders are never written. A write goes to the save copy: an existing file is copied there
   first (copy-on-write). Writes are allowed only in the `_tmp` partition and below `__common/<mcode>/nvram` and
   `__common/<mcode>/raw` [verified: the TD3 port, the game's save is raw/gamedata.xml]; anything else answers
   EACCES and is logged. A removed or renamed file that only a lower root holds is hidden by a line in
   <save>/.hddfs-removed (lower roots are never touched).

   Names: path components match the host's case-insensitively. A partition named `PC.<rest>` that has no folder
   is the `PP.<rest>` folder [verified: TD3's boot program names its packages PC.KNAC_00001.00672.%s, the dump's
   folders are PP.KNAC_00001.00672.*; until the drive image says otherwise]. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "kernel.h"
#include "iofs.h"
#include "p2.h"

#define NROOT 3
enum { R_SAVE, R_PLAIN, R_HDD };
static char roots[NROOT][1024];          /* "" = not given */
static char mounts[16][256];             /* pfsN: -> canonical partition name ("" = not mounted) */
#define PATH_MAX_ 2048

/* ------------------------------------------------------------------------------- whiteouts */
static char **removed;
static int n_removed;
static void removed_path(char *out) { snprintf(out, PATH_MAX_, "%s/.hddfs-removed", roots[R_SAVE]); }
static void load_removed(void) {
    for (int i = 0; i < n_removed; i++) free(removed[i]);
    free(removed); removed = NULL; n_removed = 0;
    char p[PATH_MAX_]; removed_path(p);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!*line) continue;
        removed = realloc(removed, sizeof *removed * (size_t)(n_removed + 1));
        removed[n_removed++] = strdup(line);
    }
    fclose(f);
}
static int components(const char *rel, char comp[][256], int max);
/* key: "part/a/b": the canonical partition name and the path's components, lower case */
static void wkey(const char *part, const char *rel, char *out) {
    char c[64][256];
    const int n = components(rel, c, 64);
    snprintf(out, 1024, "%s", part);
    for (int i = 0; i < n; i++) { size_t l = strlen(out); snprintf(out + l, 1024 - l, "/%s", c[i]); }
    for (char *s = out; *s; s++) if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32);
}
static int is_removed(const char *part, const char *rel) {
    char k[1024]; wkey(part, rel, k);
    for (int i = 0; i < n_removed; i++) if (!strcmp(removed[i], k)) return 1;
    return 0;
}
static void set_removed(const char *part, const char *rel, int on) {
    char k[1024]; wkey(part, rel, k);
    int at = -1;
    for (int i = 0; i < n_removed; i++) if (!strcmp(removed[i], k)) at = i;
    if (on && at < 0) { removed = realloc(removed, sizeof *removed * (size_t)(n_removed + 1)); removed[n_removed++] = strdup(k); }
    else if (!on && at >= 0) { free(removed[at]); removed[at] = removed[--n_removed]; }
    else return;
    char p[PATH_MAX_]; removed_path(p);
    FILE *f = fopen(p, "w");
    if (!f) { LOG("hddfs: can't write %s", p); return; }
    for (int i = 0; i < n_removed; i++) fprintf(f, "%s\n", removed[i]);
    fclose(f);
}

/* ------------------------------------------------------------------------------- names */
/* `name` in directory `dir`, any case: the host's name into out; 1 found */
static int match_in(const char *dir, const char *name, size_t len, char *out) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d))) {
        if (strlen(e->d_name) == len && !strncasecmp(e->d_name, name, len)) {
            snprintf(out, 256, "%s", e->d_name);
            found = 1;
            if (!strncmp(e->d_name, name, len)) break;    /* an exact match wins over another case */
        }
    }
    closedir(d);
    return found;
}

static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

/* the partition's canonical name (the host folder's, from the first root that has it), PC. -> PP.; 1 found */
static int part_find(const char *name, char *canon) {
    for (int pass = 0; pass < 2; pass++) {
        char want[256];
        if (pass == 0) snprintf(want, sizeof want, "%s", name);
        else if (!strncasecmp(name, "PC.", 3)) snprintf(want, sizeof want, "PP.%s", name + 3);
        else break;
        for (int r = 0; r < NROOT; r++) {
            if (!roots[r][0]) continue;
            char host[256], full[PATH_MAX_];
            if (match_in(roots[r], want, strlen(want), host)) {
                snprintf(full, sizeof full, "%s/%s", roots[r], host);
                if (is_dir(full)) { snprintf(canon, 256, "%s", host); return 1; }
            }
        }
    }
    return 0;
}

/* root r's host path of PART/rel, component by component, any case. Returns 1 when it exists; out always
   gets a path (the found prefix, then the rest as given), for creating it. */
static int resolve(int r, const char *part, const char *rel, char *out) {
    if (!roots[r][0]) return 0;
    char host[256];
    if (!match_in(roots[r], part, strlen(part), host)) { snprintf(out, PATH_MAX_, "%s/%s/%s", roots[r], part, rel); return 0; }
    snprintf(out, PATH_MAX_, "%s/%s", roots[r], host);
    const char *p = rel;
    int ok = 1;
    for (;;) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        const size_t n = strlen(out);
        if (e - p == 1 && *p == '.') { p = e; continue; }
        if (ok && match_in(out, p, (size_t)(e - p), host)) snprintf(out + n, PATH_MAX_ - n, "/%s", host);
        else { ok = 0; snprintf(out + n, PATH_MAX_ - n, "/%.*s", (int)(e - p), p); }
        p = e;
    }
    return ok;
}

/* the first root holding PART/rel (and its host path), -1 none; whiteouts hide the lower roots */
static int find(const char *part, const char *rel, char *out) {
    for (int r = 0; r < NROOT; r++) {
        if (r > R_SAVE && is_removed(part, rel)) return -1;
        if (resolve(r, part, rel, out)) return r;
    }
    return -1;
}

/* split rel into components (no empty, no "."); returns the count */
static int components(const char *rel, char comp[][256], int max) {
    int n = 0;
    const char *p = rel;
    for (;;) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p || n == max) break;
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        if (!(e - p == 1 && *p == '.')) { snprintf(comp[n], 256, "%.*s", (int)(e - p), p); n++; }
        p = e;
    }
    return n;
}

/* may PART/rel be written? `folder`: a mkdir, which may also make <mcode> itself on a fresh disk
   [guess: <mcode> is any one folder under __common] */
static int writable_as(const char *part, const char *rel, int folder) {
    if (!strcasecmp(part, "_tmp")) return 1;
    if (strcasecmp(part, "__common")) return 0;
    char c[4][256];
    const int n = components(rel, c, 4);
    if (n == 1) return folder;
    return n >= 2 && (!strcasecmp(c[1], "nvram") || !strcasecmp(c[1], "raw"));
}
static int writable(const char *part, const char *rel) { return writable_as(part, rel, 0); }

static int mkdirs(const char *path) {         /* mkdir -p */
    char p[PATH_MAX_];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1;
}
static void parent_of(const char *path, char *out) {
    snprintf(out, PATH_MAX_, "%s", path);
    char *s = strrchr(out, '/');
    if (s) *s = 0;
}

static int copy_file(const char *from, const char *to) {
    char dir[PATH_MAX_]; parent_of(to, dir);
    if (mkdirs(dir) != 0) return -1;
    const int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok = in >= 0 && out >= 0;
    char buf[65536];
    ssize_t n;
    while (ok && (n = read(in, buf, sizeof buf)) > 0) ok = write(out, buf, (size_t)n) == n;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return ok ? 0 : -1;
}

/* the save copy's host path of PART/rel, following the host names a lower root (or, for a new file, its
   folder in any root) already uses, so the copy doesn't fork a second spelling */
static void save_path(const char *part, const char *rel, char *out) {
    char lower[PATH_MAX_];
    if (resolve(R_SAVE, part, rel, out)) return;
    for (int r = R_PLAIN; r <= R_HDD; r++) if (resolve(r, part, rel, lower)) {
        snprintf(out, PATH_MAX_, "%s/%s", roots[R_SAVE], lower + strlen(roots[r]) + 1);
        return;
    }
    char parent[1024];
    snprintf(parent, sizeof parent, "%s", rel);
    char *s = strrchr(parent, '/'), *b = strrchr(parent, '\\');
    if (b > s) s = b;
    if (s) {
        *s = 0;
        for (int r = R_SAVE; r <= R_HDD; r++) if (resolve(r, part, parent, lower)) {
            snprintf(out, PATH_MAX_, "%s/%s/%s", roots[R_SAVE], lower + strlen(roots[r]) + 1, s + 1);
            return;
        }
    }
    resolve(R_SAVE, part, rel, out);
}

/* All three times are the last write. Linux's own creation time can't be carried over to a copy, and a read moves its access time, but
   Thrill Drive 3 stores two of a settings file's times and throws the file away when they differ: a copied or restored save folder
   lost its settings. A copy that keeps the write times (cp -a, a backup, a sync) now keeps the saves. */
static void host_stat(const struct stat *hs, IofsStat *st) {
    memset(st, 0, sizeof *st);
    st->mode = (S_ISDIR(hs->st_mode) ? IOFS_S_IFDIR : IOFS_S_IFREG) | 0777;
    st->size = S_ISDIR(hs->st_mode) ? 0 : (u64)hs->st_size;
    iofs_time(hs->st_mtime, st->ctime); iofs_time(hs->st_mtime, st->atime); iofs_time(hs->st_mtime, st->mtime);
}

/* ------------------------------------------------------------------------------- pfsN: files */
typedef struct PfsFile { int fd, append; u64 pos; } PfsFile;
static const char *mounted(int unit) { return unit >= 0 && unit < 16 && mounts[unit][0] ? mounts[unit] : NULL; }

static int pfs_open(int unit, const char *rel, int flags, int mode, void **h) {
    (void)mode;
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    const int acc = flags & 3, wr = acc == IOFS_O_WRONLY || acc == IOFS_O_RDWR || (flags & (IOFS_O_CREAT | IOFS_O_TRUNC));
    const int r = find(part, rel, path);
    if (r >= 0 && is_dir(path)) return IOFS_EISDIR;
    if (r >= 0 && (flags & IOFS_O_CREAT) && (flags & IOFS_O_EXCL)) return IOFS_EEXIST;
    if (r < 0 && !(flags & IOFS_O_CREAT)) return IOFS_ENOENT;
    int fd;
    if (wr) {
        if (!writable(part, rel)) { LOG("hddfs: write to pfs%d:%s (%s) refused", unit, rel, part); return IOFS_EACCES; }
        char sp[PATH_MAX_];
        save_path(part, rel, sp);
        if (r > R_SAVE && !(flags & IOFS_O_TRUNC) && copy_file(path, sp) != 0) { LOG("hddfs: copy of %s failed", path); return IOFS_EIO; }
        if (r < 0) {                              /* a new file: its folder must exist in some root */
            char dir[PATH_MAX_], prel[1024], tmp[PATH_MAX_];
            snprintf(prel, sizeof prel, "%s", rel);
            char *s = strrchr(prel, '/'); if (!s) s = strrchr(prel, '\\');
            if (s) { *s = 0; if (find(part, prel, tmp) < 0 || !is_dir(tmp)) return IOFS_ENOENT; }
            parent_of(sp, dir);
            mkdirs(dir);
        } else { char dir[PATH_MAX_]; parent_of(sp, dir); mkdirs(dir); }
        fd = open(sp, (acc == IOFS_O_WRONLY ? O_WRONLY : O_RDWR) | O_CREAT | ((flags & IOFS_O_TRUNC) ? O_TRUNC : 0), 0644);
        if (fd >= 0) set_removed(part, rel, 0);
    } else fd = open(path, O_RDONLY);
    if (fd < 0) return IOFS_EIO;
    PfsFile *f = calloc(1, sizeof *f);
    f->fd = fd; f->append = (flags & IOFS_O_APPEND) != 0;
    *h = f;
    return 0;
}
static int pfs_close(void *h) { PfsFile *f = h; close(f->fd); free(f); return 0; }
static int pfs_read(void *h, void *buf, u32 n) {
    PfsFile *f = h;
    const ssize_t r = pread(f->fd, buf, n, (off_t)f->pos);
    if (r < 0) return IOFS_EIO;
    f->pos += (u64)r;
    return (int)r;
}
static int pfs_write(void *h, const void *buf, u32 n) {
    PfsFile *f = h;
    if (f->append) { struct stat st; if (fstat(f->fd, &st) == 0) f->pos = (u64)st.st_size; }
    const ssize_t r = pwrite(f->fd, buf, n, (off_t)f->pos);
    if (r < 0) return errno == EBADF ? IOFS_EBADF : IOFS_EIO;
    f->pos += (u64)r;
    return (int)r;
}
static s64 pfs_lseek(void *h, s64 off, int whence) {
    PfsFile *f = h;
    struct stat st;
    if (fstat(f->fd, &st) != 0) return IOFS_EIO;
    const s64 base = whence == 0 ? 0 : whence == 1 ? (s64)f->pos : (s64)st.st_size;
    if (base + off < 0) return IOFS_EINVAL;
    f->pos = (u64)(base + off);
    return (s64)f->pos;
}

/* ------------------------------------------------------------------------------- directories */
typedef struct DirList { int n, at; IofsDirent *e; } DirList;
static int by_name(const void *a, const void *b) {
    const IofsDirent *x = a, *y = b;
    const int dx = !strcmp(x->name, ".") ? 0 : !strcmp(x->name, "..") ? 1 : 2, dy = !strcmp(y->name, ".") ? 0 : !strcmp(y->name, "..") ? 1 : 2;
    return dx != dy ? dx - dy : strcasecmp(x->name, y->name);
}
static void list_add(DirList *l, const char *name, const IofsStat *st) {
    for (int i = 0; i < l->n; i++) if (!strcasecmp(l->e[i].name, name)) return;   /* a higher root's entry wins */
    l->e = realloc(l->e, sizeof *l->e * (size_t)(l->n + 1));
    memset(&l->e[l->n], 0, sizeof *l->e);
    l->e[l->n].st = *st;
    snprintf(l->e[l->n].name, 256, "%s", name);
    l->n++;
}
/* PART/rel from every root, "." and ".." first, then by name, any case [guess: PFS lists in creation order
   with . and ..; sorted is stable across hosts] */
static int list_dir(const char *part, const char *rel, DirList *l) {
    int any = 0;
    for (int r = 0; r < NROOT; r++) {
        char path[PATH_MAX_];
        if (r > R_SAVE && *rel && is_removed(part, rel)) break;
        if (!resolve(r, part, rel, path) || !is_dir(path)) continue;
        if (!any) {
            struct stat hs; IofsStat st;
            stat(path, &hs); host_stat(&hs, &st);
            list_add(l, ".", &st); list_add(l, "..", &st);
        }
        any = 1;
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, ".hddfs-removed")) continue;
            char child[1024], full[PATH_MAX_ + 256];
            snprintf(child, sizeof child, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
            if (r > R_SAVE && is_removed(part, child)) continue;
            snprintf(full, sizeof full, "%s/%s", path, e->d_name);
            struct stat hs; IofsStat st;
            if (stat(full, &hs) != 0) continue;
            host_stat(&hs, &st);
            list_add(l, e->d_name, &st);
        }
        if (d) closedir(d);
    }
    if (!any) return IOFS_ENOENT;
    qsort(l->e, (size_t)l->n, sizeof *l->e, by_name);
    return 0;
}
static int pfs_dopen(int unit, const char *rel, void **h) {
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    const int r = find(part, rel, path);
    if (r < 0) return IOFS_ENOENT;
    if (!is_dir(path)) return IOFS_ENOTDIR;
    char c[64][256]; char norm[1024] = "";
    const int n = components(rel, c, 64);
    for (int i = 0; i < n; i++) { strcat(norm, i ? "/" : ""); strncat(norm, c[i], sizeof norm - strlen(norm) - 1); }
    DirList *l = calloc(1, sizeof *l);
    const int e = list_dir(part, norm, l);
    if (e < 0) { free(l->e); free(l); return e; }
    *h = l;
    return 0;
}
static int dir_close(void *h) { DirList *l = h; free(l->e); free(l); return 0; }
static int dir_read(void *h, IofsDirent *d) {
    DirList *l = h;
    if (l->at >= l->n) return 0;
    *d = l->e[l->at++];
    return 1;
}
static int pfs_getstat(int unit, const char *rel, IofsStat *st) {
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    struct stat hs;
    if (find(part, rel, path) < 0 || stat(path, &hs) != 0) return IOFS_ENOENT;
    host_stat(&hs, st);
    return 0;
}
static int pfs_chstat(int unit, const char *rel, const IofsStat *st, u32 mask) {
    (void)st;
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    if (find(part, rel, path) < 0) return IOFS_ENOENT;
    LOG("hddfs: chstat pfs%d:%s mask %#x ignored [guess: times and modes don't matter here]", unit, rel, mask);
    return 0;
}
static int pfs_mkdir(int unit, const char *rel, int mode) {
    (void)mode;
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    if (find(part, rel, path) >= 0) return IOFS_EEXIST;
    if (!writable_as(part, rel, 1)) { LOG("hddfs: mkdir pfs%d:%s (%s) refused", unit, rel, part); return IOFS_EACCES; }
    save_path(part, rel, path);
    set_removed(part, rel, 0);
    return mkdirs(path) == 0 ? 0 : IOFS_EIO;
}
static int pfs_remove_any(int unit, const char *rel, int dir) {
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char path[PATH_MAX_];
    const int r = find(part, rel, path);
    if (r < 0) return IOFS_ENOENT;
    if (dir != is_dir(path)) return dir ? IOFS_ENOTDIR : IOFS_EISDIR;
    if (!writable_as(part, rel, dir)) { LOG("hddfs: remove pfs%d:%s (%s) refused", unit, rel, part); return IOFS_EACCES; }
    if (dir) {
        DirList l = { 0 };
        char c[64][256]; char norm[1024] = "";
        const int n = components(rel, c, 64);
        for (int i = 0; i < n; i++) { strcat(norm, i ? "/" : ""); strncat(norm, c[i], sizeof norm - strlen(norm) - 1); }
        list_dir(part, norm, &l);
        const int empty = l.n <= 2;
        free(l.e);
        if (!empty) return IOFS_ENOTEMPTY;
    }
    char lower[PATH_MAX_];
    int below = 0;
    for (int k = R_PLAIN; k <= R_HDD; k++) below |= resolve(k, part, rel, lower);
    if (r == R_SAVE && (dir ? rmdir(path) : unlink(path)) != 0) return IOFS_EIO;
    if (below) set_removed(part, rel, 1);
    return 0;
}
static int pfs_remove(int unit, const char *rel) { return pfs_remove_any(unit, rel, 0); }
static int pfs_rmdir(int unit, const char *rel) { return pfs_remove_any(unit, rel, 1); }
static int pfs_rename(int unit, const char *from, const char *to) {
    const char *part = mounted(unit);
    if (!part) return IOFS_ENODEV;
    char src[PATH_MAX_], dst[PATH_MAX_];
    const int r = find(part, from, src);
    if (r < 0) return IOFS_ENOENT;
    if (!writable(part, from) || !writable(part, to)) { LOG("hddfs: rename pfs%d:%s -> %s (%s) refused", unit, from, to, part); return IOFS_EACCES; }
    if (is_dir(src)) { LOG("hddfs: rename of a folder pfs%d:%s not supported", unit, from); return IOFS_EIO; }
    save_path(part, to, dst);
    char dir[PATH_MAX_]; parent_of(dst, dir); mkdirs(dir);
    if (r == R_SAVE) { if (rename(src, dst) != 0) return IOFS_EIO; }
    else if (copy_file(src, dst) != 0) return IOFS_EIO;
    char lower[PATH_MAX_];
    int below = 0;
    for (int k = R_PLAIN; k <= R_HDD; k++) below |= resolve(k, part, from, lower);
    if (below) set_removed(part, from, 1);
    set_removed(part, to, 0);
    return 0;
}

/* pfsN: on hdd0:PART[,fields...] */
static int pfs_mount(int unit, const char *source, int flag) {
    (void)flag;
    if (unit < 0 || unit >= 16) return IOFS_EINVAL;
    if (mounts[unit][0]) return IOFS_EBUSY;
    const char *colon = strchr(source, ':');
    const char *name = colon ? colon + 1 : source;
    char want[256];
    snprintf(want, sizeof want, "%.*s", (int)strcspn(name, ","), name);
    char canon[256];
    if (!part_find(want, canon)) { LOG("hddfs: mount pfs%d: on %s: no such partition", unit, source); return IOFS_ENOENT; }
    snprintf(mounts[unit], sizeof mounts[unit], "%s", canon);
    LOG("hddfs: pfs%d: = %s%s", unit, canon, strcasecmp(canon, want) ? " (asked for the PC. name)" : "");
    return 0;
}
static int pfs_umount(int unit) {
    if (unit < 0 || unit >= 16 || !mounts[unit][0]) return IOFS_ENODEV;
    mounts[unit][0] = 0;
    return 0;
}

/* PFS devctl codes [guess: ps2sdk pfs-opt.h]: zone size and free zones of a generous disk */
static int pfs_devctl(int unit, const char *path, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen) {
    (void)path; (void)arg; (void)arglen;
    int r = 0;
    switch (cmd) {
    case 0x5001: r = 8192; break;                        /* PDIOC_ZONESZ */
    case 0x5002: r = 0x100000; break;                    /* PDIOC_ZONEFREE: 8 GB free */
    case 0x5003: case 0x5004: case 0x5005: r = 0; break;  /* CLOSEALL, GETFSCKSTAT, CLRFSCKSTAT */
    default: r = 0;
    }
    if (buflen >= 4) memcpy(buf, &r, 4);
    LOG("hddfs: devctl pfs%d: %#x -> %d", unit, cmd, r);
    return r;
}
static int any_ioctl2(void *h, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen) {
    (void)h; (void)arg; (void)arglen; (void)buf; (void)buflen;
    LOG("hddfs: ioctl2 %#x answered 0 [guess]", cmd);
    return 0;
}

/* ------------------------------------------------------------------------------- hdd0: */
typedef struct HddPart { char name[256]; } HddPart;
static int creatable(const char *name) { return !strncasecmp(name, "_tmp", 4) || !strncasecmp(name, "__common", 8); }
/* "NAME,fpwd,rpwd,SIZE,FS": the first field is the partition */
static int hdd_open(int unit, const char *path, int flags, int mode, void **h) {
    (void)unit; (void)mode;
    char want[256], canon[256];
    while (*path == '/' || *path == '\\') path++;
    snprintf(want, sizeof want, "%.*s", (int)strcspn(path, ","), path);
    if (!*want) return IOFS_EINVAL;
    int fields = 1;
    for (const char *s = path; *s; s++) fields += *s == ',';
    if (!part_find(want, canon)) {
        const int create = (flags & IOFS_O_CREAT) || fields >= 4;
        if (!create || !creatable(want)) return IOFS_ENOENT;
        char p[PATH_MAX_];
        snprintf(p, sizeof p, "%s/%s", roots[R_SAVE], want);
        if (!roots[R_SAVE][0] || mkdirs(p) != 0) return IOFS_EIO;
        snprintf(canon, sizeof canon, "%s", want);
        LOG("hddfs: partition %s created in the save copy", want);
    }
    HddPart *pp = calloc(1, sizeof *pp);
    snprintf(pp->name, sizeof pp->name, "%s", canon);
    *h = pp;
    return 0;
}
static int hdd_close(void *h) { free(h); return 0; }
static int hdd_read(void *h, void *buf, u32 n) { (void)buf; LOG("hddfs: raw read of partition %s (%u bytes) not modelled", ((HddPart *)h)->name, n); return IOFS_EIO; }
static void part_stat(IofsStat *st) {
    memset(st, 0, sizeof *st);
    st->mode = 0x0100;                  /* APA_TYPE_PFS [guess: hdd's dread/getstat give the type in mode] */
    st->size = 0x40000;                 /* sectors: 128 MB [guess: nothing reads it yet] */
}
static int hdd_dopen(int unit, const char *path, void **h) {
    (void)unit;
    while (*path == '/' || *path == '\\') path++;
    if (*path) return IOFS_ENOTDIR;
    DirList *l = calloc(1, sizeof *l);
    for (int r = 0; r < NROOT; r++) {
        if (!roots[r][0]) continue;
        DIR *d = opendir(roots[r]);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            char full[PATH_MAX_ + 256];
            snprintf(full, sizeof full, "%s/%s", roots[r], e->d_name);
            if (e->d_name[0] == '.' || !is_dir(full)) continue;
            IofsStat st; part_stat(&st);
            list_add(l, e->d_name, &st);
        }
        if (d) closedir(d);
    }
    qsort(l->e, (size_t)l->n, sizeof *l->e, by_name);
    *h = l;
    return 0;
}
static int hdd_getstat(int unit, const char *path, IofsStat *st) {
    (void)unit;
    char want[256], canon[256];
    while (*path == '/' || *path == '\\') path++;
    snprintf(want, sizeof want, "%.*s", (int)strcspn(path, ","), path);
    if (!part_find(want, canon)) return IOFS_ENOENT;
    part_stat(st);
    return 0;
}
static int hdd_remove(int unit, const char *path) { (void)unit; LOG("hddfs: removing partition %s refused", path); return IOFS_EACCES; }
static int hdd_format(int unit, const char *path, const char *blockdev, const void *arg, u32 arglen) {
    (void)unit; (void)arg; (void)arglen;
    LOG("hddfs: format %s %s refused", path, blockdev);
    return IOFS_EACCES;
}
/* a 40 GB disk with plenty free [guess: ps2sdk hdd-ioctl.h codes; the boot program's calls will tell] */
#define DISK_SECTORS 78140160u
static int hdd_devctl(int unit, const char *path, int cmd, const void *arg, u32 arglen, void *buf, u32 buflen) {
    (void)path; (void)arg; (void)arglen;
    int r = 0;
    u32 out = 0;
    switch (cmd) {
    case 0x4801: r = 0x00800000; break;                  /* HDIOC_MAXSECTOR: the largest partition, 4 GB */
    case 0x4802: r = (int)DISK_SECTORS; break;           /* HDIOC_TOTALSECTOR */
    case 0x4807: r = 0; break;                           /* HDIOC_STATUS: fine */
    case 0x4808: r = 2; break;                           /* HDIOC_FORMATVER [guess] */
    case 0x4809: r = 0; break;                           /* HDIOC_SMARTSTAT: fine */
    case 0x480A: out = DISK_SECTORS / 2; r = 0; break;   /* HDIOC_FREESECTOR: half the disk, in buf */
    default: r = 0;                                      /* idle, flush, swaptmp, dev9off... */
    }
    if (cmd == 0x480A && buflen >= 4) memcpy(buf, &out, 4);
    LOG("hddfs: devctl hdd%d: %#x -> %d", unit, cmd, r);
    return r;
}

static const IofsDevice hdd_dev = {
    .name = "hdd", .open = hdd_open, .close = hdd_close, .read = hdd_read, .dopen = hdd_dopen, .dclose = dir_close,
    .dread = dir_read, .getstat = hdd_getstat, .remove = hdd_remove, .devctl = hdd_devctl, .ioctl2 = any_ioctl2,
    .format = hdd_format,
};
static const IofsDevice pfs_dev = {
    .name = "pfs", .open = pfs_open, .close = pfs_close, .read = pfs_read, .write = pfs_write, .lseek = pfs_lseek,
    .dopen = pfs_dopen, .dclose = dir_close, .dread = dir_read, .getstat = pfs_getstat, .chstat = pfs_chstat,
    .mkdir = pfs_mkdir, .rmdir = pfs_rmdir, .remove = pfs_remove, .rename = pfs_rename, .mount = pfs_mount,
    .umount = pfs_umount, .devctl = pfs_devctl, .ioctl2 = any_ioctl2,
};

void hddfs_init(const char *hdd_dir, const char *plain_dir, const char *save_dir) {
    snprintf(roots[R_HDD], sizeof roots[R_HDD], "%s", hdd_dir ? hdd_dir : "");
    snprintf(roots[R_PLAIN], sizeof roots[R_PLAIN], "%s", plain_dir ? plain_dir : "");
    snprintf(roots[R_SAVE], sizeof roots[R_SAVE], "%s", save_dir ? save_dir : "");
    if (roots[R_SAVE][0]) mkdirs(roots[R_SAVE]);
    memset(mounts, 0, sizeof mounts);
    load_removed();
    iofs_register(&hdd_dev);
    iofs_register(&pfs_dev);
    LOG("hddfs: hdd %s, plain %s, saves %s", roots[R_HDD][0] ? roots[R_HDD] : "-", roots[R_PLAIN][0] ? roots[R_PLAIN] : "-",
        roots[R_SAVE][0] ? roots[R_SAVE] : "-");
}

void hddfs_unmount_all(void) { memset(mounts, 0, sizeof mounts); }
