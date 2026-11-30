/* <share>/python2.ini: the Python 2 layer's settings (python2/DESIGN.md "Settings"). Ours (Unlicense). */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "kernel.h"
#include "p2.h"

void p2cfg_defaults(P2Config *c) {
    memset(c, 0, sizeof *c);
    strcpy(c->dips, "0000");
    c->auto_coin = 1; c->ffb_rumble = 100; c->wheel_deadzone = 4;
    strcpy(c->sci1, "thrilldrive");
    strcpy(c->version, "D44"); c->ver[0] = 1; c->ver[1] = 6; c->ver[2] = 4;
}

#define STR(k, f) if (!strcasecmp(key, k)) { snprintf(c->f, sizeof c->f, "%s", value); return 0; }
int p2cfg_set(P2Config *c, const char *key, const char *value) {
    STR("hdd_dir", hdd_dir) STR("plain_dir", plain_dir) STR("save_dir", save_dir)
    STR("dongle_black", dongle_black) STR("dongle_white", dongle_white) STR("sci1", sci1) STR("boot_args", boot_args)
    if (!strcasecmp(key, "dips")) {
        if (strlen(value) != 4 || strspn(value, "01") != 4) { LOG("python2.ini: dips = %s is not four 0/1 digits", value); return 0; }
        snprintf(c->dips, sizeof c->dips, "%s", value);
        return 0;
    }
    if (!strcasecmp(key, "av_mode")) { c->av_15k = !strcasecmp(value, "15k"); return 0; }
    if (!strcasecmp(key, "auto_coin")) { c->auto_coin = atoi(value); return 0; }
    if (!strcasecmp(key, "ffb_rumble")) { c->ffb_rumble = atoi(value); return 0; }
    if (!strcasecmp(key, "wheel_deadzone")) { c->wheel_deadzone = atoi(value); return 0; }
    if (!strcasecmp(key, "p2io_version")) {         /* CODE:major.minor.revision */
        char code[8] = { 0 }; unsigned a, b, r;
        if (sscanf(value, "%7[^:]:%u.%u.%u", code, &a, &b, &r) != 4 || strlen(code) > 3) { LOG("python2.ini: p2io_version = %s not understood", value); return 0; }
        snprintf(c->version, sizeof c->version, "%s", code);
        c->ver[0] = (u8)a; c->ver[1] = (u8)b; c->ver[2] = (u8)r;
        return 0;
    }
    return -1;
}

int p2cfg_load(P2Config *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[1300];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        n++;
        char *h = strchr(line, '#'); if (h) *h = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = line, *v = eq + 1;
        while (*k == ' ' || *k == '\t') k++;
        for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
        while (*v == ' ' || *v == '\t') v++;
        for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
        if (*k && p2cfg_set(c, k, v) != 0) LOG("%s:%d: unknown setting %s", path, n, k);
    }
    fclose(f);
    return 0;
}
