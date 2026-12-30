#pragma once
#include "common.h"

#define OV_X ov_menu_x() /* the menu moves right of the performance HUD */

int ov_us(void);
int ov_menu_x(void);
const char *sc_name(int sc);
void ov_key(int sc, int repeat);
// ov_pad's other argument than the keys the pad's controls stand for
enum { PAD_TOGGLE = -1, PAD_PREV_TAB = -2, PAD_NEXT_TAB = -3 };
void ov_pad_bound(uint32_t buttons);
const char *pad_name(uint32_t buttons);
void ov_pad(int sc);
void ov_release(void);
void ov_mouse(int type, int button, int x, int y);
void ov_draw(void);
