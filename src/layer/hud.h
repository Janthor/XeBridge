#pragma once
#include "common.h"

extern const char *const k_pace[3];
int ov_ps(void);
const char *ov_up(char *b, size_t n);
void hud_origin(int w, int h, int *x, int *y);
void hud_draw(void);
double ov_rate(volatile double *ts, volatile unsigned *np);
// hp_notice()'s reason while the notice is on screen, else NULL (shown once per launch, or at every loss: g_hud_warn)
const char *hud_note(void);
