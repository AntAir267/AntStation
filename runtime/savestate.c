/* Guest save states: the chunked file format (savestate.h). 2026-11-25. */
#include "savestate.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SS_TOOLKIT_VERSION
#define SS_TOOLKIT_VERSION "unknown"
#endif

#define SS_MAX 64
static struct { char tag[8]; ss_fn save, load; } parts[SS_MAX];
static int nparts;
static uint8_t prog_hash[32];

/* the chunk being written or read */
static uint8_t *wbuf; static size_t wlen, wcap;
static const uint8_t *rbuf; static size_t rlen, rpos;
static uint32_t cur_format = SS_FORMAT;

static void tag8(char out[8], const char *tag) { memset(out, 0, 8); strncpy(out, tag, 8); }

void ss_register(const char *tag, ss_fn save_fn, ss_fn load_fn) {
    char t[8]; tag8(t, tag);
    for (int i = 0; i < nparts; i++)
        if (!memcmp(parts[i].tag, t, 8)) { parts[i].save = save_fn; parts[i].load = load_fn; return; }
    if (nparts == SS_MAX) { fprintf(stderr, "savestate: too many parts (%s)\n", tag); return; }
    memcpy(parts[nparts].tag, t, 8); parts[nparts].save = save_fn; parts[nparts].load = load_fn; nparts++;
}

void ss_put(const void *p, size_t n) {
    if (wlen + n > wcap) {
        size_t c = wcap ? wcap : 4096;
        while (c < wlen + n) c *= 2;
        uint8_t *b = realloc(wbuf, c);
        if (!b) { fprintf(stderr, "savestate: out of memory\n"); abort(); }
        wbuf = b; wcap = c;
    }
    memcpy(wbuf + wlen, p, n); wlen += n;
}

int ss_get(void *p, size_t n) {
    if (!rbuf || rpos + n > rlen) return 0;
    memcpy(p, rbuf + rpos, n); rpos += n;
    return 1;
}

uint32_t ss_file_format(void) { return cur_format; }
void ss_set_program_hash(const uint8_t sha256[32]) { memcpy(prog_hash, sha256, 32); }

static int wr(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n; }

int ss_save(const char *path) {
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    char ver[16] = {0}; strncpy(ver, SS_TOOLKIT_VERSION, sizeof ver);
    uint32_t fmt = SS_FORMAT, n = (uint32_t)nparts;
    int ok = wr(f, "ANTSTATE", 8) && wr(f, &fmt, 4) && wr(f, &n, 4) && wr(f, prog_hash, 32) && wr(f, ver, 16);
    for (int i = 0; ok && i < nparts; i++) {
        wlen = 0;
        if (parts[i].save) parts[i].save();
        uint64_t len = wlen;
        ok = wr(f, parts[i].tag, 8) && wr(f, &len, 8) && (len == 0 || wr(f, wbuf, wlen));
    }
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;      /* on the disk before it takes the old one's place */
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path)) { remove(tmp); return -1; }
    return 0;
}

int ss_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char magic[8], ver[16]; uint32_t fmt, n; uint8_t hash[32];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "ANTSTATE", 8) || fread(&fmt, 4, 1, f) != 1 ||
        fread(&n, 4, 1, f) != 1 || fread(hash, 1, 32, f) != 32 || fread(ver, 1, 16, f) != 16) { fclose(f); return -2; }
    if (fmt > SS_FORMAT) { fclose(f); return -4; }
    static const uint8_t zero[32];
    if (memcmp(prog_hash, zero, 32) && memcmp(hash, prog_hash, 32)) { fclose(f); return -3; }
    cur_format = fmt;
    for (uint32_t c = 0; c < n; c++) {
        char tag[8]; uint64_t len;
        if (fread(tag, 1, 8, f) != 8 || fread(&len, 8, 1, f) != 1) { fclose(f); return -2; }
        uint8_t *data = len ? malloc(len) : NULL;
        if (len && (!data || fread(data, 1, len, f) != len)) { free(data); fclose(f); return -2; }
        for (int i = 0; i < nparts; i++)
            if (!memcmp(parts[i].tag, tag, 8) && parts[i].load) {
                rbuf = data; rlen = len; rpos = 0;
                parts[i].load();
                rbuf = NULL; rlen = rpos = 0;
                break;
            }
        free(data);                       /* an unknown tag is skipped */
    }
    cur_format = SS_FORMAT;
    fclose(f);
    return 0;
}
