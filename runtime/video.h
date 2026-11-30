#pragma once
#include "ee.h"
void video_init(int headless, const char *dump_dir, int dump_every);
void video_present_rgba(const u8 *rgba, int w, int h);
void video_write_png(const char *path, const u8 *rgba, int w, int h);
void video_pump(void);
int video_headless(void);
