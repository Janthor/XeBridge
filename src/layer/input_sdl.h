#pragma once
#include "common.h"

extern volatile int g_refresh_max;
void ov_hook_sdl(void);
void ov_pad_tick(void);
void ov_refresh(void);
int ov_shows(void);
