#pragma once
#include "common.h"

// ---- live control: a small panel (xessb-panel.py) writes ctl.<pid>, the layer writes stats.<pid>; both in
// $XDG_RUNTIME_DIR/xessb ----
struct Live {
    int sr, inv, ldr, autoexp;
    float jit, mvs, expo;
    unsigned reset_n, seen_reset;
    double next, t0;
    unsigned long exec0, shown0;
};

extern float g_fps_limit;
extern int g_xell_on;
extern volatile int g_want_mult;
extern volatile int g_hudcopy;
extern volatile int g_sharpness; // of XeSS' output, 0 (off) to 100 % (sharpen.c)
extern volatile int g_interp_hud;
extern volatile int g_hud_warn;
// live control only: the game's present wait answered with a frame's last image, as before (presenter.c)
extern volatile int g_old_present_wait;
// live control only, for tests of the HUD-less color (hudpass.c)
extern volatile int g_old_hudless, g_test_hud_net, g_test_hud_show;
// live control only: the wait before frame generation's memory is freed (fg.c), in ms; 0: the normal one
extern volatile int g_test_fg_release_ms;
enum { VS_GAME, VS_ON, VS_OFF, VS_RELAXED, VS_MAILBOX, VS_N }; // the menu's V-Sync values, as saved
extern volatile int g_vsync;
extern struct Live LV;
void env_load(void); // the XESSB_* overrides, read once
void live_poll(void);
void ov_save(void);
void ov_load(void);
