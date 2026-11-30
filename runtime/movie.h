#pragma once
#include "ee.h"
int movie_start(u32 player, const char *path);
void movie_vsync(void);
void movie_stop_now(void);
int movie_active(void);
