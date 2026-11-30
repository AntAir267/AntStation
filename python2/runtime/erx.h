/* ERX modules at run time (python2/runtime/erx.c) and the build's record of every image (eec.py --image writes
   erx_table.c). Ours (Unlicense). */
#pragma once
#include "ee.h"

typedef struct ErxImage { const char *name; int erx; u32 addr, size; u64 hash; } ErxImage;
extern const ErxImage erx_images[] __attribute__((weak));
extern const u32 erx_n_images __attribute__((weak));

u64 erx_fnv64(const u8 *p, u32 n);
/* place an ERX file's allocated sections at `base` in dst (zeroed first) and relocate them as tools/liberx.py
   does; *size = the image's size, *entry = its entry address. 0 ok, -1 not a usable ERX */
int erx_place(const u8 *file, u32 n, u32 base, u8 *dst, u32 dst_max, u32 *size, u32 *entry);
/* link the liberx import stubs in EE memory [lo, hi) to the export tables of the images present (main images
   always, ERX images once loaded). Returns the stubs linked; *left gets the ones that couldn't be */
int erx_link(u32 lo, u32 hi, int *left);
/* the build's ERX image `name`: place the file's bytes at the build's address in EE memory, relocate, link,
   check the hash against the build's (a mismatch is fatal, naming the module). Returns the entry address. */
u32 erx_load_bytes(const char *name, const u8 *file, u32 n);
u32 erx_load_file(const char *name, const char *path);   /* the same, the file read through iofs */
const ErxImage *erx_image(const char *name);
