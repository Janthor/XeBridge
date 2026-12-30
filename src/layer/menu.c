#include "common.h"
#include "pacing.h"
#include "limiter.h"
#include "fg.h"
#include "swapchain.h"
#include "config.h"
#include "input_sdl.h"
#include "hud.h"
#include "menu.h"
#include "overlay.h"
#include "hudpass.h"
#include "xess.h"
#include "font.inc"

// the rows, tab by tab in the order they are drawn; the tab line itself is last so that row 0 stays XeSS
enum {
    R_XESS,
    R_SHARP,
    R_FG,
    R_LL,
    R_FPS,
    R_PACE,
    R_VSYNC,
    R_PERF,
    R_HFMT,
    R_HPOS,
    R_PSC,
    R_E0,
    R_E1,
    R_E2,
    R_E3,
    R_E4,
    R_E5,
    R_E6,
    R_UISC,
    R_HCOPY,
    R_KEY,
    R_PAD,
    R_IHUD,
    R_HWARN,
    R_INV,
    R_AEXP,
    R_MVS,
    R_JIT,
    R_RESET,
    R_TABS,
    R_N
};
_Static_assert(R_N == OV_N, "OV_N (overlay.h) counts the menu's rows");
// the options on the left, the explanation on the right; the size never depends on the tab or the row
#define LEFT_W 486
#define ROWS_Y 98
#define ROW_H 32
#define FOOT_Y 478
#define MENU_H (FOOT_Y + FONT_H + 8)
#define RIGHT (LEFT_W - 18) /* where the rows' values end */
#define PANEL_X (LEFT_W + 2)
#define PANEL_END (FOOT_Y - 12)
#define PANEL_LH 21
static const int k_first[] = {R_XESS, R_PERF, R_UISC, R_TABS}; // each tab's first row, and where the last one ends
static const char *const k_el[] = {
    "Upscaler", "Game fps", "Shown fps", "XeFG multiplier", "1% low", "Pacing graph: shown", "Pacing graph: game"};
int ov_us(void) {
    int s = OV.uis ? OV.uis : 1; /* (and never larger than what fits on the screen) */
    // (MENU_H, not OV.ph, which is 0 until the first draw: the menu's buffer is made before that)
    while (s > 1 && (MENU_H * s > (int)SW.h - 48 || OV_PW * s + 24 > (int)SW.w))
        s--;
    return s;
}
int ov_menu_x(void) { // beside the HUD while the screen has room for both, else over it
    int list = OV.note || (OV.perf && !OV.hfmt); // (the notice is as wide as the list)
    int x = OV.hh && list && OV.hpos % 3 == 0 ? 8 + HUD_W * ov_ps() + 16 : 24;
    int max = (int)SW.w - OV_PW * ov_us() - 8;
    return x < max ? x : max > 8 ? max : 8;
}
const char *sc_name(int sc) {
    static char b[24];
    if (sc >= 4 && sc <= 29) {
        snprintf(b, sizeof b, "%c", 'A' + sc - 4);
        return b;
    }
    if (sc >= 30 && sc <= 38) {
        snprintf(b, sizeof b, "%d", sc - 29);
        return b;
    }
    switch (sc) {
    case 39:
        return "0";
    case 73:
        return "Insert";
    case 74:
        return "Home";
    case 75:
        return "PageUp";
    case 76:
        return "Delete";
    case 77:
        return "End";
    case 78:
        return "PageDown";
    case 58 ... 69:
        snprintf(b, sizeof b, "F%d", sc - 57);
        return b;
    case 53:
        return "`";
    case 224:
        return "LCtrl";
    case 226:
        return "LAlt";
    }
    snprintf(b, sizeof b, "key %d", sc);
    return b;
}
// by position, which all controllers share: SDL's order
const char *pad_name(uint32_t buttons) {
    static const char *const k[PAD_N] = {"South", "East", "West",  "North", "Select", "Guide", "Start",
                                         "L3",    "R3",   "L1",    "R1",    "Up",     "Down",  "Left",
                                         "Right", "Misc", "R4",    "L4",    "R5",     "L5",    "Touchpad"};
    static char s[64];
    int n = 0;
    s[0] = 0;
    for (int i = 0; i < PAD_N; i++)
        if (buttons >> i & 1 && n < (int)sizeof s)
            n += snprintf(s + n, sizeof s - n, "%s%s", n ? "+" : "", k[i]);
    return s;
}
// ---- the four main controls as positions on a slider ----
static int ov_fg_off(void) {
    return g_sr_off || FG.mult < 2 || FG.state < 0 || !LV.sr;
} /* (the frames XeFG needs are captured after XeSS: with XeSS off there is nothing to generate from) */ /* the game was
                                                                                                            started with
                                                                                                            frame
                                                                                                            generation
                                                                                                            off, or it
                                                                                                            stopped for
                                                                                                            this run */
// without HUD-less color (XeSS' output is not the swapchain's size, or nothing can make one from it) the game's HUD is
// interpolated whatever is saved
static int ov_ihud_na(void) { return FG.state > 0 && !FG.hud; }
#define SHARP_STEP 5 // the slider's, in percent
static int ov_steps(int id) {
    return id == R_SHARP   ? 100 / SHARP_STEP + 1
           : id == R_FG    ? 4
           : id == R_PACE  ? 3
           : id == R_VSYNC ? VS_N
           : id == R_FPS   ? (g_refresh_max > 0 ? g_refresh_max : 165) + 1
                           : 2;
}
// rows with nothing to act on while the bridge stays out of the way: they show why instead
static int ov_dead(int id) {
    return g_sr_off && (id == R_XESS || id == R_SHARP || id == R_FG || id == R_PACE || (id >= R_IHUD && id <= R_RESET));
}
static int g_fps_pend = -1; /* the FPS Lock value while its slider is dragged: applied on release */
static int ov_pos(int id) {
    switch (id) {
    case R_XESS:
        return LV.sr && !g_sr_off;
    case R_SHARP:
        return (g_sharpness + SHARP_STEP / 2) / SHARP_STEP;
    case R_FG: {
        if (ov_fg_off())
            return 0;
        int m = g_want_mult ? g_want_mult : (int)FG.in.mult_ok;
        return (m < 1 ? 1 : m > 4 ? 4 : m) - 1;
    }
    case R_FPS:
        return g_fps_pend >= 0 ? g_fps_pend : (int)(g_fps_limit + 0.5f);
    case R_LL:
        return g_low_latency != 0;
    case R_PACE:
        return g_pace_mode;
    case R_VSYNC:
        return g_vsync;
    }
    return 0;
}
static void ov_setpos(int id, int p) {
    int n = ov_steps(id);
    if (ov_dead(id))
        return;
    p = p < 0 ? 0 : p >= n ? n - 1 : p;
    switch (id) {
    case R_XESS:
        LV.sr = p;
        break;
    case R_SHARP:
        if (!LV.sr)
            return;
        g_sharpness = p * SHARP_STEP;
        if (OV.drag == R_SHARP) { // seen as it is dragged, saved on release
            OV.dirty = 1;
            return;
        }
        break;
    case R_LL:
        g_low_latency = p;
        break;
    case R_FG:
        if (ov_fg_off())
            return;
        g_want_mult = p + 1;
        break;
    case R_FPS:
        if (OV.drag == R_FPS) {
            g_fps_pend = p;
            OV.dirty = 1;
            return;
        }
        g_fps_limit = (float)p;
        break;
    case R_PACE:
        pace_set(p);
        break;
    case R_VSYNC:
        g_vsync = p;
        break;
    }
    OV.dirty = 1;
    ov_save();
}
static void ov_adjust(int sel, int dir) {
    if (ov_dead(sel))
        return;
    switch (sel) {
    case R_SHARP:
    case R_FG:
    case R_FPS:
    case R_PACE:
        ov_setpos(sel, ov_pos(sel) + dir); // stops at both ends
        return;
    case R_XESS:
        ov_setpos(sel, dir ? dir > 0 : !LV.sr);
        return;
    case R_LL:
        ov_setpos(sel, dir ? dir > 0 : !g_low_latency);
        return;
    case R_VSYNC:
        ov_setpos(sel, dir ? g_vsync + dir : (g_vsync + 1) % VS_N); // Enter goes round
        return;
    case R_TABS:
        if (OV.tab + dir >= 0 && OV.tab + dir < 3)
            OV.tab += dir;
        OV.dirty = 1;
        return;
    case R_PERF:
        OV.perf = dir ? dir > 0 : !OV.perf;
        break;
    case R_UISC:
        OV.uis = (OV.uis + (dir ? dir : 1) + 5) % 5;
        break;
    case R_HCOPY:
        g_hudcopy = dir ? dir > 0 : !g_hudcopy;
        break;
    case R_IHUD:
        if (!ov_ihud_na())
            g_interp_hud = dir ? dir > 0 : !g_interp_hud;
        break;
    case R_HWARN:
        g_hud_warn = dir ? dir > 0 : !g_hud_warn;
        break;
    case R_HFMT:
        OV.hfmt = !OV.hfmt;
        break;
    case R_HPOS:
        OV.hpos = (OV.hpos + (dir ? dir : 1) + 6) % 6;
        break;
    case R_PSC:
        OV.pscl = (OV.pscl + (dir ? dir : 1) + 5) % 5;
        break;
    case R_E0 ... R_E6: {
        unsigned b = 1u << (sel - R_E0);
        OV.el = dir ? (dir > 0 ? OV.el | b : OV.el & ~b) : OV.el ^ b;
        break;
    }
    case R_INV:
        LV.inv += dir ? dir : 1;
        if (LV.inv < -1)
            LV.inv = 1;
        if (LV.inv > 1)
            LV.inv = -1;
        break;
    case R_AEXP:
        LV.autoexp += dir ? dir : 1;
        if (LV.autoexp < -1)
            LV.autoexp = 1;
        if (LV.autoexp > 1)
            LV.autoexp = -1;
        break;
    case R_MVS:
        LV.mvs += (dir ? dir : 1) * 0.05f;
        if (LV.mvs < 0)
            LV.mvs = 0;
        if (LV.mvs > 2)
            LV.mvs = 2;
        break;
    case R_JIT:
        LV.jit += (dir ? dir : 1) * 0.05f;
        if (LV.jit < 0)
            LV.jit = 0;
        if (LV.jit > 2)
            LV.jit = 2;
        break;
    case R_KEY:
        if (dir == 0)
            OV.rebind = 1;
        break;
    case R_PAD:
        if (dir == 0)
            OV.padbind = 1;
        break;
    case R_RESET:
        if (dir == 0)
            LV.reset_n++;
        break;
    }
    OV.dirty = 1;
    ov_save();
}
static int ov_vis(int id) { return id == R_TABS || (id >= k_first[OV.tab] && id < k_first[OV.tab + 1]); }
static void ov_toggle(void) {
    OV.open = !OV.open && ov_shows();
    OV.dirty = 1;
}
static void ov_nav(int sc);
void ov_key(int sc, int repeat) {
    OV.hov = -1; // the explanation follows the keyboard again, even with the pointer resting on another row
    if (OV.rebind) {
        if (sc != 41)
            OV.key = sc;
        OV.rebind = 0;
        OV.dirty = 1;
        ov_save();
        return;
    }
    if (OV.padbind) { // the keyboard can only give up on it
        if (sc == 41)
            OV.padbind = 0;
        OV.dirty = 1;
        return;
    }
    if (sc == OV.key) {
        if (!repeat)
            ov_toggle();
        return;
    }
    if (OV.open)
        ov_nav(sc);
}
// The gamepad's controls arrive as the keys they stand for, or as PAD_* (menu.h): none of them can become the menu key,
// or be taken for it
void ov_pad(int sc) {
    OV.hov = -1;
    if (sc == PAD_TOGGLE) {
        OV.rebind = OV.padbind = 0;
        ov_toggle();
    } else if (OV.rebind) {
        if (sc == 41) // B cancels, as Esc does
            OV.rebind = 0;
        OV.dirty = 1;
    } else if (OV.open)
        ov_nav(sc);
}
// what was held during the capture, once all of it is let go; a button of the menu's own, alone, keeps it waiting
void ov_pad_bound(uint32_t buttons) {
    if (buttons == 1u << 1) // B cancels
        OV.padbind = 0;
    else if (pad_combo_ok(buttons)) {
        OV.padkey = (int)buttons;
        OV.padbind = 0;
        ov_save();
    }
    OV.dirty = 1;
}
static void ov_nav(int sc) {
    if (!ov_vis(OV.sel)) // (a row of another tab)
        OV.sel = R_TABS;
    int first = k_first[OV.tab], last = k_first[OV.tab + 1] - 1;
    switch (sc) {
    case 82:
        OV.sel = OV.sel == R_TABS ? last : OV.sel == first ? R_TABS : OV.sel - 1;
        break;
    case 81:
        OV.sel = OV.sel == R_TABS ? first : OV.sel == last ? R_TABS : OV.sel + 1;
        break;
    case 80:
        ov_adjust(OV.sel, -1);
        break;
    case 79:
        ov_adjust(OV.sel, 1);
        break;
    case 40:
    case 44:
        if (OV.sel != R_TABS)
            ov_adjust(OV.sel, 0);
        break;
    case 41:
        OV.open = 0;
        break;
    case PAD_PREV_TAB:
    case PAD_NEXT_TAB: {
        int t = OV.tab + (sc == PAD_NEXT_TAB ? 1 : -1);
        if (t >= 0 && t < 3)
            OV.tab = t, OV.sel = k_first[t];
        break;
    }
    }
    OV.dirty = 1;
}
// ---- mouse ----
static int ov_hit(int mx, int my) {
    int S = ov_us();
    if (mx < OV_X || my < OV_Y)
        return -1;
    int x = (mx - OV_X) / S, y = (my - OV_Y) / S;
    if (x >= LEFT_W) // (the explanation is not part of the rows)
        return -1;
    for (int i = 0; i < OV_N; i++)
        if (ov_vis(i) && y >= OV.rc[i].y0 && y < OV.rc[i].y1)
            return i;
    return -1;
}
// which of a row's side by side values (or of the tabs) is at this x; -1 when none
static int ov_cell(const Rc *r, int mx) {
    int x = (mx - OV_X) / ov_us();
    return r->steps && x >= r->tx0 && x < r->tx1 ? (x - r->tx0) * r->steps / (r->tx1 - r->tx0) : -1;
}
static void ov_slide(int id, int mx) {
    Rc *r = &OV.rc[id];
    int n = ov_steps(id), w = r->tx1 - r->tx0;
    if (w <= 0 || n < 2)
        return;
    int p = (((mx - OV_X) / ov_us() - r->tx0) * (n - 1) + w / 2) / w;
    ov_setpos(id, p);
}
static int ov_switchlike(int id) { // a click does what Enter does
    return id == R_XESS || id == R_LL || id == R_PERF || id == R_HCOPY || id == R_KEY || id == R_PAD || id == R_IHUD ||
           id == R_HWARN || id == R_RESET || (id >= R_E0 && id <= R_E6);
}
void ov_release(void) {
    int d = OV.drag;
    OV.drag = -1;
    if (d == R_FPS && g_fps_pend >= 0) {
        int p = g_fps_pend;
        g_fps_pend = -1;
        ov_setpos(R_FPS, p);
    } else if (d == R_SHARP)
        ov_save();
}
void ov_mouse(int type, int button, int x, int y) {
    OV.mx = x;
    OV.my = y;
    OV.mouse = 1;
    OV.dirty = 1;
    if (OV.rebind || OV.padbind)
        return;
    if (type == 0x400) {
        OV.hov = ov_hit(x, y);
        if (OV.drag >= 0)
            ov_slide(OV.drag, x);
        return;
    }
    if (type == 0x402) {
        ov_release();
        return;
    }
    int id = ov_hit(x, y);
    if (id < 0)
        return;
    OV.sel = id;
    int k = ov_cell(&OV.rc[id], x);
    if (id == R_TABS) {
        if (k >= 0)
            OV.tab = k;
    } else if (id == R_FG || id == R_PACE) {
        if (k >= 0)
            ov_setpos(id, k);
    } else if (id == R_VSYNC) {
        if (k >= 0 && (y - OV_Y) / ov_us() >= OV.rc[id].y0 + 32) // (the line above the values holds the name)
            ov_setpos(id, k);
    } else if (id == R_FPS || id == R_SHARP) {
        // Sharpness is on its name's line: only the slider and its knob take the value from the pointer
        int px = (x - OV_X) / ov_us();
        if (button == 1 && (id == R_FPS || (px >= OV.rc[id].tx0 - 8 && px < OV.rc[id].tx1 + 8))) {
            OV.drag = id;
            ov_slide(id, x);
        }
    } else
        ov_adjust(id, ov_switchlike(id) ? 0 : button == 3 ? -1 : 1);
}
// ---- drawing ----
static void ov_rect(int x0, int y0, int x1, int y1, uint32_t c) {
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > OV_PW)
        x1 = OV_PW;
    if (y1 > OV_PHMAX)
        y1 = OV_PHMAX;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            OV.pix[y * OV_PW + x] = c;
}
static void ov_text(int x, int y, const char *s, uint32_t rgb) {
    for (; *s; s++, x += FONT_W) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 126)
            continue;
        const unsigned char *g = font_alpha[c - 32];
        for (int j = 0; j < FONT_H; j++)
            for (int i = 0; i < FONT_W; i++) {
                unsigned a = g[j * FONT_W + i];
                if (!a)
                    continue;
                int px = x + i, py = y + j;
                if (px < 0 || py < 0 || px >= OV_PW || py >= OV_PHMAX)
                    continue;
                uint32_t d = OV.pix[py * OV_PW + px];
                uint32_t o = 0xff000000u;
                for (int sh = 0; sh < 24; sh += 8) {
                    unsigned sc2 = (rgb >> sh) & 255, dc = (d >> sh) & 255;
                    o |= ((sc2 * a + dc * (255 - a)) / 255) << sh;
                }
                OV.pix[py * OV_PW + px] = o;
            }
    }
}
static int ov_tw(const char *s) { return (int)strlen(s) * FONT_W; }
// colours are 0xAABBGGRR; a BGRA swapchain swaps red and blue at the end. Measured on Intel's own captures of Intel
// Graphics Software, except the darker button fill (white text needs 4.5:1) and the locked switch
#define C_BG 0xff461f13u    /* page */
#define C_PANEL 0xff572a1du /* card; also the row under the pointer */
#define C_SEL 0xff602d1eu   /* card header */
#define C_EDGE 0xffe7ac00u  /* outline of a selected item */
#define C_FG 0xfffff4e6u
#define C_DIM 0xffcda497u
#define C_BTN 0xffbb7c00u
#define C_ON 0xfffffffbu  /* the app's white: C_FG on C_BTN is only 4.1:1 */
#define C_OFF 0xff25140eu /* dark segment and track */
#define C_WARN 0xff56d7feu /* the HUD graphs' yellow */

// side by side values, the current one lit; those in `na` cannot be had: greyed, the current one outlined only
static void ov_cells(Rc *r, int x0, int y, int w, int n, const char *const *label, int cur, unsigned na) {
    r->tx0 = x0;
    r->tx1 = x0 + n * w;
    r->steps = n;
    for (int k = 0; k < n; k++) {
        int x = x0 + k * w;
        int no = na >> k & 1;
        ov_rect(x + 2, y - 4, x + w - 2, y + FONT_H + 4, k == cur ? (no ? C_EDGE : C_BTN) : C_OFF);
        if (no && k == cur)
            ov_rect(x + 4, y - 2, x + w - 4, y + FONT_H + 2, C_OFF);
        ov_text(x + (w - ov_tw(label[k])) / 2, y, label[k], no ? C_DIM : k == cur ? C_ON : C_FG);
    }
}
// the tabs: plain words, the current one underlined
static void ov_tabs(Rc *r, int x0, int y, int w, int cur) {
    static const char *const k[] = {"Main", "HUD", "Advanced"};
    r->tx0 = x0;
    r->tx1 = x0 + 3 * w;
    r->steps = 3;
    for (int i = 0; i < 3; i++) {
        int x = x0 + i * w + (w - ov_tw(k[i])) / 2;
        ov_text(x, y, k[i], i == cur ? C_FG : C_DIM);
        if (i == cur)
            ov_rect(x, y + FONT_H + 2, x + ov_tw(k[i]), y + FONT_H + 5, OV_ACCENT);
    }
}
// an on/off switch
static void ov_switch(int y, int on) {
    int x = RIGHT - 30 - 48;
    ov_rect(x, y + 2, x + 40, y + 18, on ? OV_ACCENT : C_OFF);
    ov_rect(x + (on ? 24 : 2), y + 4, x + (on ? 38 : 16), y + 16, on ? C_FG : OV_ACCENT);
    ov_text(RIGHT - 30, y, on ? "On" : "Off", on ? C_FG : C_DIM);
}
static const char *ov_name(int id) {
    static const char *const k[R_N] = {
        [R_XESS] = "XeSS Upscaling",  [R_FG] = "Frame Generation",      [R_LL] = "Low Latency",
        [R_SHARP] = "Sharpness",
        [R_FPS] = "FPS Lock (shown)", [R_PACE] = "Frame Pacing",        [R_PERF] = "Show performance HUD",
        [R_VSYNC] = "V-Sync",
        [R_HFMT] = "HUD format",      [R_HPOS] = "HUD position",        [R_PSC] = "HUD scale",
        [R_UISC] = "Interface scale", [R_HCOPY] = "HUD copy",           [R_KEY] = "Menu key",           [R_PAD] = "Menu button",
        [R_IHUD] = "Interpolate Game HUD",
        [R_HWARN] = "Warn on every HUD loss",
        [R_INV] = "Inverted depth",   [R_AEXP] = "Auto exposure",       [R_MVS] = "Motion vector scale",
        [R_JIT] = "Jitter scale",     [R_RESET] = "Reset XeSS history", [R_TABS] = "Tabs"};
    return id >= R_E0 && id <= R_E6 ? k_el[id - R_E0] : k[id];
}
// what the panel says about a row: up to 17 lines of 42 columns (under the pacing text, the lag table is some of them).
// The lag figures are the test app's, 23/12/2026
static void ov_help(int id, char *t, size_t n) {
    static const char *const k[R_N] = {
        [R_XESS] = "Replaces the game's FSR/DLSS upscaler\nwith Intel XeSS.\n\n"
                   "Render resolution still comes from the\ngame's settings.\n\n"
                   "Off: the game's own upscaler runs, and\nthere is no frame generation.\n\n"
                   "Adds about 0.2 frame of lag at 120 fps if\nfps does not rise; it usually does, and\n"
                   "that makes up for it.\n\n"
                   "Test app numbers; a game can add lag\nof its own.",
        [R_SHARP] = "Makes XeSS's image crisper. 0% is off\n(default).\n\n"
                    "With XeSS on, the sharpening of the game's\nFSR does not run: this takes its place.\n\n"
                    "If the game also sharpens after the\nupscaler, the two add up.\n\n"
                    "Adds about 0.1 ms to each game frame at\n1440p (Arc B580, measured outside a game).",
        [R_FG] = "Adds generated frames between the\ngame's: 2x to 4x.\n\n"
                 "More fps shown and smoother motion, but\nthe game responds at its own fps.\n\n"
                 "It uses GPU time, so the game's own\nfps may drop.\n\n"
                 "Adds about 1 frame of lag: 0.2 to 1.6, by\nmultiplier and fps (see Frame Pacing).\n\n"
                 "Test app numbers; a game can add lag\nof its own.",
        [R_LL] = "Holds the game until the GPU is nearly\nfree, so what you see follows a fresher\n"
                 "input. Helps when the GPU is at its limit.\n\n"
                 "Test app, GPU at its limit:\n  1x  -1.0 frame\n  3x  -0.5 to -0.8 frame\n\n"
                 "With Frame Generation it can cost FPS and\nmake pacing uneven.\n\n"
                 "Some games already do this on their own:\nthen nothing changes.\n\n"
                 "A game can add lag of its own.",
        [R_PACE] = "With FG, when each frame is shown:\n"
                   "Legacy    older: uneven, more lag with\n          FPS Lock\n"
                   "Balanced  even, first one sent at once\n          (default)\n"
                   "Smooth    first one may wait up to 8 ms:\n          flattest. Same as Balanced at\n"
                   "          very high fps (4x at 120).\n\n"
                   "Lag FG adds over 1x, in game frames",
        [R_VSYNC] = "Game     as the game asks (default).\n"
                    "On       no tearing. Adds lag, much more\n"
                    "         with Frame Generation; an FPS\n"
                    "         Lock a bit under the screen's\n"
                    "         refresh rate avoids that.\n"
                    "Off      shortest queue; may tear.\n"
                    "Relaxed  like On, but a late image shows\n"
                    "         at once and may tear.\n"
                    "Mailbox  newest image, no tearing; those\n"
                    "         over the screen's rate are\n"
                    "         dropped. Recommended.",
        [R_PERF] = "On-screen performance readout. It stays\nwhen the menu is closed.\n\n"
                   "The items below choose what it shows.",
        [R_HFMT] = "Vertical list, or a single line with a\nshort graph.",
        [R_HPOS] = "Where the HUD sits: a corner, or the\nmiddle of the top or bottom edge.",
        [R_PSC] = "Size of the HUD. Auto follows the window\nheight.",
        [R_E0] = "The game's upscaler, and XeSS when it\nreplaces it.",
        [R_E1] = "Frames per second the game renders, and\nms per frame.",
        [R_E2] = "Frames per second sent to the screen,\ngenerated included.",
        [R_E3] = "Frame generation multiplier, and a\nsecond line with Low Latency, the FPS cap\n"
                 "and the frame pacing in use.",
        [R_E4] = "The fps of the slowest 1% of recent\nshown frames.",
        [R_E5] = "Time between shown frames.\n\nGreen: near the median.\nYellow and red: farther from it.",
        [R_E6] = "Time between game frames.\n\nGreen: near the median.\nYellow and red: farther from it.",
        [R_UISC] = "Size of this menu. It is made smaller\nwhen it does not fit the window.",
        [R_HCOPY] = "On: HUD and menu stay intact on\ngenerated frames.\n\n"
                    "Off: drawn into the game frame; may\nbreak up with FG.",
        [R_KEY] = "The key that opens and closes this menu.\n\n"
                  "Enter or click, then press the new key.\nEsc cancels.",
        [R_PAD] = "The controller button, or buttons held\ntogether, that open and close this menu.\n\n"
                  "Confirm (South, Enter or click), then\npress the new ones and let go.\n\n"
                  "South, East, the d-pad, L1 and R1 only\ncount in a combination. Triggers do not\ncount.\n\n"
                  "East alone, or Esc, cancels.",
        [R_IHUD] = "Frame Generation also interpolates the\ngame's HUD, together with the scene.\n\n"
                   "Turn on if the HUD flickers or leaves\ntrails with Frame Generation.\n\n"
                   "Price: the game's HUD may warp when the\ncamera moves.",
        [R_HWARN] = "Say each time the game's HUD is lost and\ninterpolated, even after it was found.\n\n"
                    "Off: only if it was never found, once on\nscreen and in the menu.",
        [R_INV] = "Which way the game's depth buffer runs,\nas told to XeSS.\n\n"
                  "Leave on auto unless the image looks\nwrong.",
        [R_AEXP] = "XeSS works out the scene's brightness by\nitself.\n\n"
                   "Leave on auto unless the image looks\nwrong.",
        [R_MVS] = "Multiplies the game's motion vectors\nbefore XeSS.\n\n"
                  "Leave at 1.00 unless you see ghosting or\nshimmer.",
        [R_JIT] = "Multiplies the game's sub-pixel camera\noffsets before XeSS.\n\n"
                  "Leave at 1.00 unless you see ghosting or\nshimmer.",
        [R_RESET] = "Clears XeSS's memory of past frames.",
        [R_TABS] = "Left and Right, or a click, change the\ntab."};
    if (ov_dead(id))
        snprintf(t, n,
                 "Not available: %s.\n\n"
                 "The bridge stays out of the way: the\ngame's own upscaler runs, and there is no\n"
                 "frame generation.",
                 g_sr_off);
    else if (id == R_FPS) {
        int m = ov_pos(R_FG) + 1;
        int cap = ov_pos(R_FPS) ? ov_pos(R_FPS) : 60;
        snprintf(t, n,
                 "Caps the fps SHOWN, generated frames\nincluded.\n\n"
                 "At %dx, %d shown means the game runs\nat %.3g.\n\n"
                 "0 = no cap. Applies when you release\nthe slider.\n\n"
                 "A cap a bit under what the GPU reaches\ncuts lag (test app):\n"
                 "  1x  -0.9 frame\n  3x  about -0.8 frame\nA game can add lag of its own.",
                 m, cap, (double)cap / m);
    } else if (id == R_VSYNC) {
        int na = 0;
        for (int v = 0; v < VS_N; v++)
            na |= !sw_vsync_has(v);
        snprintf(t, n, "%s%s%s", k[id],
                 !sw_vsync_has(g_vsync) ? "\n\nNot available here: the game's own V-Sync\nstays."
                 : na                   ? "\n\nGreyed out: not available on this display."
                                        : "",
                 sw_vsync_waits() ? "\n\nHere it changes when the game remakes its\nswapchain." : "");
    } else if (id == R_IHUD)
        snprintf(t, n, "%s%s", k[id],
                 ov_ihud_na() ? "\n\nIt is already so in this game: the switch\nchanges nothing." : "");
    else
        snprintf(t, n, "%s", k[id]);
}
static int ov_lines(int x, int y, const char *s, uint32_t rgb) { // returns where the next line goes
    char l[64];
    while (*s) {
        int n = (int)strcspn(s, "\n");
        snprintf(l, sizeof l, "%.*s", n, s);
        ov_text(x, y, l, rgb);
        s += n + (s[n] == '\n');
        y += PANEL_LH;
    }
    return y;
}
// lag frame generation adds over 1x, in game frames (test app, 23/12/2026): by pacing mode, the game's fps (60, 120)
// and the multiplier (2x, 3x, 4x)
static const float k_lag[3][2][3] = {
    {{0.2f, 0.7f, 0.7f}, {1.2f, 1.4f, 1.6f}}, // Legacy
    {{0.2f, 0.7f, 0.8f}, {1.1f, 1.3f, 1.5f}}, // Balanced
    {{0.3f, 0.8f, 1.2f}, {1.3f, 1.5f, 1.5f}}, // Smooth
};
// the table under the pacing text, the column of the multiplier in use lit (none at 1x)
static void ov_lag(int x, int y, int mult) {
    for (int b = 0; b < 2; b++) {
        int gx = x + (b ? 24 : 10) * FONT_W; // after the mode's name; the two groups of three 4-column cells
        ov_text(gx, y, b ? "120 fps base" : "60 fps base", C_DIM);
        for (int i = 0; i < 3; i++) {
            int cx = gx + i * 4 * FONT_W, lit = mult == i + 2;
            char s[8];
            if (lit)
                ov_rect(cx - 4, y + PANEL_LH, cx + 3 * FONT_W + 4, y + 5 * PANEL_LH, C_BTN);
            snprintf(s, sizeof s, "%dx", i + 2);
            ov_text(cx + FONT_W / 2, y + PANEL_LH, s, lit ? C_ON : C_DIM);
            for (int m = 0; m < 3; m++) {
                snprintf(s, sizeof s, "%.1f", k_lag[m][b][i]);
                ov_text(cx, y + (2 + m) * PANEL_LH, s, lit ? C_ON : C_FG);
            }
        }
    }
    for (int m = 0; m < 3; m++)
        ov_text(x, y + (2 + m) * PANEL_LH, k_pace[m], C_FG);
    ov_lines(x, y + 5 * PANEL_LH, "Test app numbers; 1x adds 0. A game can\nadd lag of its own.", C_FG);
}
void ov_draw(void) {
    for (int i = 0; i < OV_PW * OV_PHMAX; i++)
        OV.pix[i] = C_BG;
    char v[96];
    ov_text(14, 8, "XeBridge", OV_ACCENT);
    ov_text(14, 30, OV.status, C_DIM);
    const char *why = hp_notice();
    if (why) { // top right, for as long as it lasts; the reason under it, when the status line leaves room
        static const char t[] = "Game HUD not found: it is interpolated with the scene";
        ov_text(OV_PW - 14 - ov_tw(t), 8, t, C_WARN);
        if (OV_PW - 14 - ov_tw(why) >= 14 + ov_tw(OV.status) + 2 * FONT_W)
            ov_text(OV_PW - 14 - ov_tw(why), 30, why, C_DIM);
    }
    int y = ROWS_Y;
    int tab = OV.tab, first = k_first[tab], end = k_first[tab + 1]; // (read once: the event thread changes it)
    for (int i = first - 1; i < end; i++) {
        int id = i < first ? R_TABS : i, tabs = id == R_TABS,
            h = tabs                             ? 32
                : id == R_FPS || id == R_VSYNC ? 66
                : id <= R_PACE                 ? 48
                                               : ROW_H;
        if (id == R_E0)
            y += 12;
        Rc r = {tabs ? 54 : y, (tabs ? 54 : y) + h, 0, 0, 0};
        int ty = r.y0 + (id == R_FPS || id == R_VSYNC ? 12 : (h - FONT_H) / 2); // where the row's text goes
        if (id == OV.sel || id == OV.hov)
            ov_rect(8, r.y0, LEFT_W - 8, r.y1, id == OV.sel ? C_SEL : C_PANEL);
        if (id == OV.sel) {
            ov_rect(8, r.y0, LEFT_W - 8, r.y0 + 2, C_EDGE);
            ov_rect(8, r.y1 - 2, LEFT_W - 8, r.y1, C_EDGE);
            ov_rect(LEFT_W - 10, r.y0, LEFT_W - 8, r.y1, C_EDGE);
            ov_rect(8, r.y0, 14, r.y1, C_EDGE);
        }
        int p = ov_pos(id);
        v[0] = 0;
        if (ov_dead(id))
            snprintf(v, sizeof v, "%s", g_sr_off);
        switch (ov_dead(id) ? R_N : id) {
        case R_TABS:
            ov_tabs(&r, 18, ty - 2, 116, tab);
            break;
        case R_XESS: {
            char u[48];
            const char *up = ov_up(u, sizeof u) + strlen("Upscaler: ");
            ov_text(RIGHT - 90 - ov_tw(up), ty, up, C_DIM);
            ov_switch(ty, p);
            break;
        }
        case R_SHARP: {
            if (!LV.sr) {
                snprintf(v, sizeof v, "needs XeSS on");
                break;
            }
            int s = g_sharpness; // (read once: the event thread changes it)
            snprintf(v, sizeof v, "%d%%", s);
            r.tx0 = RIGHT - 300;
            r.tx1 = RIGHT - 60;
            int hx = r.tx0 + s * (r.tx1 - r.tx0) / 100, sy = ty + 8;
            ov_rect(r.tx0, sy, r.tx1, sy + 4, C_OFF);
            ov_rect(r.tx0, sy, hx, sy + 4, OV_ACCENT);
            ov_rect(hx - 6, sy - 6, hx + 6, sy + 10, OV_ACCENT);
            break;
        }
        case R_FG:
            if (ov_fg_off())
                snprintf(v, sizeof v, "unavailable (%s)",
                         FG.mult < 2    ? "XESSB_FG=off"
                         : FG.state < 0 ? "off for this run"
                                        : "needs XeSS on");
            else {
                static const char *const k_mult[] = {"1x", "2x", "3x", "4x"};
                ov_cells(&r, RIGHT - 4 * 56, ty, 56, 4, k_mult, p, 0);
            }
            break;
        case R_LL:
            ov_switch(ty, p);
            break;
        case R_FPS: {
            int m = ov_pos(R_FG) + 1, n = ov_steps(id), sy = r.y0 + 46;
            if (p == 0)
                snprintf(v, sizeof v, "no cap");
            else if (m > 1)
                snprintf(v, sizeof v, "%d fps (game %.3g)", p, (double)p / m);
            else
                snprintf(v, sizeof v, "%d fps", p);
            r.tx0 = 24;
            r.tx1 = RIGHT - 4;
            int hx = r.tx0 + p * (r.tx1 - r.tx0) / (n - 1);
            ov_rect(r.tx0, sy, r.tx1, sy + 4, C_OFF);
            ov_rect(r.tx0, sy, hx, sy + 4, OV_ACCENT);
            ov_rect(hx - 6, sy - 6, hx + 6, sy + 10, OV_ACCENT);
            break;
        }
        case R_PACE:
            ov_cells(&r, RIGHT - 3 * 100, ty, 100, 3, k_pace, p, 0);
            break;
        case R_VSYNC: { // two lines: five values do not fit beside the name
            static const char *const k_vsync[VS_N] = {"Game", "On", "Off", "Relaxed", "Mailbox"};
            unsigned na = 0;
            for (int k = 0; k < VS_N; k++)
                na |= !sw_vsync_has(k) << k;
            snprintf(v, sizeof v, "recommended"); // right above Mailbox, the last one
            ov_cells(&r, RIGHT - VS_N * 88, r.y0 + 40, 88, VS_N, k_vsync, p, na);
            break;
        }
        case R_PERF:
            ov_switch(ty, OV.perf);
            break;
        case R_HFMT:
            snprintf(v, sizeof v, "%s", OV.hfmt ? "One-line bar" : "Vertical list");
            break;
        case R_HPOS: {
            static const char *const k_hp[] = {"Top left",    "Top center",    "Top right",
                                               "Bottom left", "Bottom center", "Bottom right"};
            snprintf(v, sizeof v, "%s", k_hp[OV.hpos % 6]);
            break;
        }
        case R_PSC:
            if (OV.pscl)
                snprintf(v, sizeof v, "%dx", OV.pscl);
            else
                snprintf(v, sizeof v, "auto (%dx)", ov_ps());
            break;
        case R_E0 ... R_E6:
            ov_switch(ty, OV.el >> (id - R_E0) & 1);
            break;
        case R_UISC:
            if (OV.uis)
                snprintf(v, sizeof v, "%dx", OV.uis);
            else
                snprintf(v, sizeof v, "default (%dx)", ov_us());
            break;
        case R_HCOPY:
            ov_switch(ty, g_hudcopy);
            break;
        case R_KEY:
            if (OV.rebind)
                snprintf(v, sizeof v, "press a key (Esc cancels)");
            else
                snprintf(v, sizeof v, "[ %s ]", sc_name(OV.key));
            break;
        case R_PAD:
            if (OV.padbind)
                snprintf(v, sizeof v, "press, let go (East cancels)");
            else
                snprintf(v, sizeof v, "[ %s ]", pad_name((uint32_t)OV.padkey));
            break;
        case R_IHUD:
            if (ov_ihud_na())
                snprintf(v, sizeof v, "already interpolated");
            else
                ov_switch(ty, g_interp_hud);
            break;
        case R_HWARN:
            ov_switch(ty, g_hud_warn);
            break;
        case R_INV:
            snprintf(v, sizeof v, "%s", LV.inv < 0 ? "auto" : LV.inv ? "on" : "off");
            break;
        case R_AEXP:
            snprintf(v, sizeof v, "%s", LV.autoexp < 0 ? "auto" : LV.autoexp ? "on" : "off");
            break;
        case R_MVS:
            snprintf(v, sizeof v, "%.2f", LV.mvs);
            break;
        case R_JIT:
            snprintf(v, sizeof v, "%.2f", LV.jit);
            break;
        case R_RESET:
            snprintf(v, sizeof v, "[ Reset ]");
            break;
        }
        if (!tabs) {
            ov_text(22, ty, ov_name(id), C_FG);
            int dim = id == R_FG || id == R_VSYNC || id == R_IHUD || (id == R_SHARP && !LV.sr) || ov_dead(id);
            ov_text(RIGHT - ov_tw(v), ty, v, dim ? C_DIM : C_FG);
            y += h;
        }
        OV.rc[id] = r; // (written whole: the event thread reads it)
    }
    ov_rect(8, ROWS_Y - 7, LEFT_W - 8, ROWS_Y - 5, C_SEL);
    {
        // the row being dragged, else the one under the pointer, else the keyboard's
        int id = OV.drag >= 0 ? OV.drag : OV.hov >= 0 && ov_vis(OV.hov) ? OV.hov : ov_vis(OV.sel) ? OV.sel : R_TABS;
        char t[768];
        ov_help(id, t, sizeof t);
        ov_rect(PANEL_X, 54, OV_PW - 8, PANEL_END, C_PANEL);
        ov_text(PANEL_X + 12, 64, ov_name(id), OV_ACCENT);
        int ty = ov_lines(PANEL_X + 12, 96, t, C_FG);
        if (id == R_PACE && !ov_dead(id))
            ov_lag(PANEL_X + 12, ty, ov_pos(R_FG) + 1);
    }
    snprintf(v, sizeof v, "Up/Down: select  Left/Right or click: change  %s: close", sc_name(OV.key));
    ov_text(14, FOOT_Y, v, C_DIM);
    OV.ph = MENU_H;
    _Static_assert(MENU_H <= OV_PHMAX && MENU_H * 2 <= 1080 - 48, "the menu has to fit 1080 lines at scale 2");
}
