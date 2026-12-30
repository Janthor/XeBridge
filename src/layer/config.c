#include "common.h"
#include "xess.h"
#include "pacing.h"
#include "fg.h"
#include "limiter.h"
#include "config.h"
#include "input_sdl.h"
#include "menu.h"
#include "overlay.h"
#include "swapchain.h"
#include "frametime.h"

float g_fps_limit;
int g_xell_on = 1;
volatile int g_want_mult;
static volatile float g_game_fps, g_shown_fps;
/* the overlay after frame generation (off by default): a compute blend on a queue that can run it, so XeFG never sees
 * the HUD */
/* the performance HUD as opaque pixels the presenter copies into every shown image (on by default; off: it is drawn
 * into the game's frame, with transparency, and XeFG may drop it from generated frames) */
volatile int g_hudcopy = 1;
volatile int g_sharpness;
volatile int g_vsync; // the menu's V-Sync, VS_* (swapchain.c)
volatile int g_interp_hud; // the menu's Interpolate Game HUD: XeFG's UI composition off
volatile int g_hud_warn;   // the menu's Warn on every HUD loss
volatile int g_old_present_wait;
volatile int g_old_hudless, g_test_hud_net, g_test_hud_show;
volatile int g_test_fg_release_ms;
struct Live LV = {1, -1, -1, -1, 1, 1, 1, 0, 0, 0, 0, 0, 0};
static char g_ctl[300], g_st[300];

// ---- the options: each one is described here once, and the saved file, its loading and the live control all come from
// this table ----
enum {
    T_BOOL,       // v != 0
    T_TRUNC_BOOL, // (int)v != 0
    T_INT,        // (int)v, not limited here
    T_RANGE,      // (int)v in 0..lim, anything else is 0
    T_MOD,        // (int)v % lim
    T_MASK,       // (unsigned)v & lim
    T_FLOAT,
    T_PACE,  // goes through pace_set, which limits it
    T_PAD,   // buttons that may open the menu (pad_combo_ok), anything else is the default
    T_CLICK, // a new value clicks at mouse_x, mouse_y
    T_VSYNC_OFF, // an older file's vsync_off=1: what Mailbox does now
};
enum {
    IN_FILE = 1, // loaded from the config file and saved to it
    IN_CTL = 2,  // live control
    REDRAW = 4,  // a live change redraws the menu
    OLD = 8,     // a key of an older file: loaded, never saved
};
typedef struct {
    const char *key;
    int type, where;
    volatile void *var;
    unsigned lim;
    const char *env; // while this variable is set, the file does not override it
} Opt;
static int g_mouse_x, g_mouse_y, g_click;
static const Opt opts[] = {
    // the order of the IN_FILE entries is the order of the lines in the file
    {"perf", T_BOOL, IN_FILE | IN_CTL, &OV.perf},
    {"ui_scale", T_RANGE, IN_FILE | IN_CTL | REDRAW, &OV.uis, 4},
    {"perf_scale", T_RANGE, IN_FILE | IN_CTL, &OV.pscl, 4},
    {"perf_el", T_MASK, IN_FILE | IN_CTL, &OV.el, 0x7f},
    {"menu_key", T_INT, IN_FILE, &OV.key},
    {"menu_pad", T_PAD, IN_FILE, &OV.padkey},
    {"fg_mult", T_INT, IN_FILE | IN_CTL, &g_want_mult},
    {"fps_limit", T_FLOAT, IN_FILE | IN_CTL, &g_fps_limit},
    // no effect: XeLL is on whenever frame generation is. Kept so that existing files load and save as before
    {"xell", T_BOOL, IN_FILE | IN_CTL, &g_xell_on},
    // off by default, as both of its waits can cost FPS: at 1x the layer's own (limiter.c), with frame generation the
    // package's, which XeLL's markers set going
    {"low_latency", T_BOOL, IN_FILE | IN_CTL, &g_low_latency},
    {"sr", T_BOOL, IN_FILE | IN_CTL, &LV.sr},
    {"sharpness", T_RANGE, IN_FILE | IN_CTL, &g_sharpness, 100},
    {"inverted", T_INT, IN_FILE | IN_CTL, &LV.inv},
    {"autoexp", T_INT, IN_FILE | IN_CTL, &LV.autoexp},
    {"mv_scale", T_FLOAT, IN_FILE | IN_CTL, &LV.mvs},
    {"jitter_scale", T_FLOAT, IN_FILE | IN_CTL, &LV.jit},
    {"pace", T_PACE, IN_FILE | IN_CTL | REDRAW, &g_pace_mode, 0, "XESSB_PACE"},
    {"hudcopy", T_BOOL, IN_FILE | IN_CTL | REDRAW, &g_hudcopy, 0, "XESSB_HUDCOPY"},
    {"interp_hud", T_BOOL, IN_FILE | IN_CTL | REDRAW, &g_interp_hud},
    {"hud_warn", T_BOOL, IN_FILE | IN_CTL | REDRAW, &g_hud_warn},
    {"hud_fmt", T_TRUNC_BOOL, IN_FILE | IN_CTL, &OV.hfmt},
    {"hud_pos", T_RANGE, IN_FILE | IN_CTL, &OV.hpos, 5},
    {"vsync_off", T_VSYNC_OFF, IN_FILE | OLD, &g_vsync},
    {"vsync", T_RANGE, IN_FILE | IN_CTL | REDRAW, &g_vsync, VS_N - 1},
    {"ldr", T_INT, IN_CTL, &LV.ldr},
    {"exposure", T_FLOAT, IN_CTL, &LV.expo},
    {"reset", T_MASK, IN_CTL, &LV.reset_n, ~0u},
    {"quality", T_INT, IN_CTL, &g_q_force},
    // old against new for A/B runs, with the game open: never saved, not in the menu
    {"test_old_cap_wait", T_BOOL, IN_CTL, &g_old_cap_wait},
    {"test_old_frame_order", T_BOOL, IN_CTL, &g_old_frame_order},
    {"test_old_present_wait", T_BOOL, IN_CTL, &g_old_present_wait},
    // XeSS' output as it is for the HUD-less color; the safety net forced 8 frames in 16; what XeFG is given, shown
    {"test_old_hudless", T_BOOL, IN_CTL, &g_old_hudless},
    {"test_hud_net", T_BOOL, IN_CTL, &g_test_hud_net},
    {"test_hud_show", T_BOOL, IN_CTL, &g_test_hud_show},
    // test only: each new value makes the game's next acquire report an out-of-date swapchain, once
    {"test_out_of_date", T_INT, IN_CTL, &g_test_out_of_date},
    // shortens the 15 s at 1x or with XeSS off before frame generation's memory is freed (fg.c)
    {"test_fg_release_ms", T_RANGE, IN_CTL, &g_test_fg_release_ms, 60000},
    // the stall recorder (frametime.h): paused and resumed for its cost's A/B; test_stall plants a delay in it
    {"stall_rec", T_BOOL, IN_CTL, &g_stall_rec},
    {"test_stall", T_INT, IN_CTL, &g_test_stall},
    // test hooks: overlay=1 opens the panel, overlay_tab=N picks a tab, overlay_sel=N a row, and mouse_x, mouse_y and
    // click go through the real mouse path
    {"overlay", T_BOOL, IN_CTL | REDRAW, &OV.open},
    {"overlay_tab", T_RANGE, IN_CTL | REDRAW, &OV.tab, 2},
    {"overlay_sel", T_MOD, IN_CTL | REDRAW, &OV.sel, OV_N},
    {"mouse_x", T_INT, IN_CTL, &g_mouse_x},
    {"mouse_y", T_INT, IN_CTL, &g_mouse_y},
    {"click", T_CLICK, IN_CTL, &g_click},
};
#define N_OPTS (sizeof opts / sizeof *opts)

static void opt_set(const Opt *o, float v) {
    volatile int *i = o->var;
    switch (o->type) {
    case T_BOOL:
        *i = v != 0;
        break;
    case T_TRUNC_BOOL:
        *i = (int)v != 0;
        break;
    case T_INT:
        *i = (int)v;
        break;
    case T_RANGE:
        *i = (int)v < 0 || (int)v > (int)o->lim ? 0 : (int)v;
        break;
    case T_MOD:
        *i = (int)v % (int)o->lim;
        break;
    case T_MASK:
        *(volatile unsigned *)o->var = (unsigned)v & o->lim;
        break;
    case T_FLOAT:
        *(volatile float *)o->var = v;
        break;
    case T_PACE:
        pace_set((int)v);
        break;
    case T_PAD:
        *i = v > 0 && v < 1 << PAD_N && pad_combo_ok((uint32_t)v) ? (int)v : (int)PAD_DEFAULT;
        break;
    case T_VSYNC_OFF:
        if (v != 0)
            *i = VS_MAILBOX;
        break;
    case T_CLICK:
        if ((int)v != *i) {
            *i = (int)v;
            ov_mouse(0x400, 0, g_mouse_x, g_mouse_y);
            ov_mouse(0x401, 1, g_mouse_x, g_mouse_y);
            ov_mouse(0x402, 1, g_mouse_x, g_mouse_y);
        }
        break;
    }
}
// "key=value" lines; src says which of the two they come from
static void opts_read(FILE *f, int src) {
    char l[96];
    while (fgets(l, sizeof l, f)) {
        char k[32];
        float v;
        if (sscanf(l, "%31[a-z_]=%f", k, &v) != 2)
            continue;
        for (const Opt *o = opts; o < opts + N_OPTS; o++) {
            if (!(o->where & src) || strcmp(k, o->key))
                continue;
            if (src == IN_FILE && o->env && getenv(o->env))
                break;
            opt_set(o, v);
            if (src == IN_CTL && (o->where & REDRAW))
                OV.dirty = 1;
            break;
        }
    }
}
void env_load(void) {
    static int env_done;
    if (env_done)
        return;
    env_done = 1;
    const char *e = getenv("XESSB_FPS_LIMIT");
    if (e)
        g_fps_limit = (float)atof(e);
    if ((e = getenv("XESSB_HUDCOPY")))
        g_hudcopy = atoi(e) != 0;
    {
        const char *m = getenv("XESSB_PACE");
        if (m)
            pace_set(!strcmp(m, "old") ? 0 : !strcmp(m, "smooth") ? 2 : 1);
        if ((m = getenv("XESSB_PACE_SLACK")))
            g_pace_slack = atof(m);
    }
    e = getenv("XESSB_XELL");
    if (e)
        g_xell_on = atoi(e) != 0;
    g_old_cap_wait = env_on("XESSB_TEST_OLD_CAP_WAIT", 0);
    g_old_frame_order = env_on("XESSB_TEST_OLD_FRAME_ORDER", 0);
}
void live_poll(void) {
    double t = now_ms();
    if (t < LV.next)
        return;
    LV.next = t + 250;
    ov_hook_sdl();
    if (!g_ctl[0]) {
        const char *r = getenv("XDG_RUNTIME_DIR");
        char d[240];
        snprintf(d, sizeof d, "%s/xessb", r && *r ? r : "/tmp");
        mkdir(d, 0700);
        snprintf(g_ctl, sizeof g_ctl, "%s/ctl.%d", d, (int)getpid());
        snprintf(g_st, sizeof g_st, "%s/stats.%d", d, (int)getpid());
        LV.t0 = t;
    }
    FILE *f = fopen(g_ctl, "r");
    if (f) {
        // an A/B run proves from this line that the switch was read
        static char last[512];
        char text[sizeof last];
        text[fread(text, 1, sizeof text - 1, f)] = 0;
        if (strcmp(text, last)) {
            strcpy(last, text);
            for (char *p = text; *p; p++)
                if (*p == '\n')
                    *p = ' ';
            LOG("live control: %s", text);
        }
        rewind(f);
        opts_read(f, IN_CTL);
        fclose(f);
    }
    static double lt;
    static unsigned long le, ls;
    double dt = (t - lt) / 1000.0;
    if (lt && dt > 0.5) {
        char tmp[320];
        snprintf(tmp, sizeof tmp, "%s.tmp", g_st);
        FILE *o = fopen(tmp, "w");
        unsigned long sh = FG.state > 0 ? FG.shown : 0;
        g_game_fps = (g_exec - le) / dt;
        g_shown_fps = (sh - ls) / dt;
        if (o) {
            fprintf(
                o,
                "pid=%d\nsr=%d\nxess_fps=%.1f\nrender=%dx%d\noutput=%dx%d\nquality=%d\nflags=0x%x\nfg_state=%d\nfg_mult=%d\nshown_fps=%.1f\nheld=%d\n",
                (int)getpid(), LV.sr, (g_exec - le) / dt, g_ctx_rw, g_ctx_rh, g_ctx_ow, g_ctx_oh, g_ctx_q, g_ctx_flags,
                FG.state, FG.in.mult_ok ? (int)FG.in.mult_ok : FG.mult, (sh - ls) / dt, FG.nheld);
            fclose(o);
            rename(tmp, g_st);
        }
        ls = sh;
        le = g_exec;
        lt = t;
    } else if (!lt)
        lt = t;
}
// The saved settings are per game: ~/.config/xessb/<executable>.conf, by the name alone, as an AppImage is mounted at
// another path at every launch. shared is the one file all games had before: read until a game has its own, and written
// only if the executable's name cannot be read. 0 without HOME
// shortcut: programs with one executable (emulator, interpreter, Proton) share a file, until telling them apart matters
static int cfg_paths(char own[600], char shared[320]) {
    const char *h = getenv("HOME");
    if (!h)
        return 0;
    snprintf(shared, 320, "%s/.config/xessb/config", h);
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    // the kernel's mark on an executable replaced while it runs, as by an update
    char *gone = strstr(exe, " (deleted)");
    if (gone && !gone[10])
        *gone = 0;
    const char *name = strrchr(exe, '/');
    if (name && name[1])
        snprintf(own, 600, "%s/.config/xessb/%.250s.conf", h, name + 1);
    else
        snprintf(own, 600, "%s", shared);
    return 1;
}
void ov_save(void) {
    char own[600], shared[320], d[300];
    if (!cfg_paths(own, shared))
        return;
    snprintf(d, sizeof d, "%s/.config/xessb", getenv("HOME"));
    mkdir(d, 0755);
    FILE *f = fopen(own, "w");
    if (!f)
        return;
    for (const Opt *o = opts; o < opts + N_OPTS; o++) {
        if (!(o->where & IN_FILE) || (o->where & OLD))
            continue;
        if (o->type == T_FLOAT)
            fprintf(f, "%s=%g\n", o->key, *(volatile float *)o->var);
        else if (o->type == T_MASK)
            fprintf(f, "%s=%u\n", o->key, *(volatile unsigned *)o->var);
        else
            fprintf(f, "%s=%d\n", o->key, *(volatile int *)o->var);
    }
    fclose(f);
}
void ov_load(void) {
    char own[600], shared[320];
    if (!cfg_paths(own, shared))
        return;
    const char *p = access(own, F_OK) ? shared : own;
    FILE *f = fopen(p, "r");
    LOG("settings: read %s, saved to %s", f ? p : "no file", own);
    if (!f)
        return;
    opts_read(f, IN_FILE);
    fclose(f);
}
