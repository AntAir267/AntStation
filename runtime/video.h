#pragma once
#include "ee.h"
void video_init(int headless, const char *dump_dir, int dump_every);
void video_present_rgba(const u8 *rgba, int w, int h);
void video_write_png(const char *path, const u8 *rgba, int w, int h);
void video_pump(void);
int video_headless(void);
/* The picture's shape in the window: width / height, 4/3 by default. A game that widens its camera
   sets the wider shape while that camera draws. Movies always show 4:3. */
extern float g_video_aspect;
/* the window's size in pixels; 0 when headless */
int video_window_size(int *w, int *h);
