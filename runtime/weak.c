/* Defaults for toolkit parts that aren't in this build: replaced by the real ones (video.c,
   movie.c) as soon as those files are present. */
#include <string.h>
#include "game.h"

__attribute__((weak)) void video_init(int headless, const char *dump_dir, int dump_every) { (void)headless; (void)dump_dir; (void)dump_every; }
__attribute__((weak)) void video_pump(void) {}
__attribute__((weak)) void movie_vsync(void) {}
__attribute__((weak)) int movie_active(void) { return 0; }
__attribute__((weak)) void gs_vsync(void) {}
/* GS -> EE readback (BITBLTBUF local -> host) through VIF1: zeros until the GS exists */
__attribute__((weak)) u32 gif_read_local(u8 *dst, u32 qwc) { memset(dst, 0, (size_t)qwc * 16); return qwc; }
__attribute__((weak)) int g_skip_movies;
/* the IOP core (iopcore.c) */
__attribute__((weak)) int iop_core_load(const char *path, const u8 *irx, u32 size, const char *args, u32 argsize) { (void)path; (void)irx; (void)size; (void)args; (void)argsize; return -1; }
__attribute__((weak)) void iop_core_cmd(const u8 *pkt, u32 size) { (void)pkt; (void)size; }
__attribute__((weak)) void iop_core_run(void) {}
__attribute__((weak)) int iop_core_on(void) { return 0; }
