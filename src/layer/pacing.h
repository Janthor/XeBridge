#pragma once
#include "common.h"

extern int g_pace_old, g_pace_mode;
extern double g_pace_slack;
void pace_set(int m);
extern volatile double g_fg_dt;
// dt: ms between the game's presents (g_fg_dt); mult: shown frames per game frame; tg: when the game presented it;
// behind: more outputs are already waiting for the presenter
void fg_pace_old(double dt, uint32_t mult);
void fg_pace(double tg, double dt, uint32_t mult, int behind);
