// The overlay menu drawn and driven outside any game (no Vulkan): keyboard, mouse, layout, and, with a directory as
// argument, a picture of each state (PPM). Built and run by test_menu.py
#include "../src/layer/common.h"
#include "../src/layer/config.h"
#include "../src/layer/fg.h"
#include "../src/layer/swapchain.h"
#include "../src/layer/frametime.h"
#include "../src/layer/pacing.h"
#include "../src/layer/limiter.h"
#include "../src/layer/input_sdl.c" // for its static filter
#include "../src/layer/hud.h"
#include "../src/layer/hudmatch.h"
#include "../src/layer/menu.h"
#include "../src/layer/overlay.h"
#include "../src/layer/font.inc"
#include <assert.h>

// what the menu and the HUD reach in the rest of the layer
struct OvState OV = {.key = 74, .padkey = PAD_DEFAULT, .hov = -1, .drag = -1, .el = 0x7f, .ok = 1, .hudok = 1};
struct FgState FG;
struct Live LV = {1, -1, -1, -1, 1, 1, 1, 0, 0, 0, 0, 0, 0};
struct GameSc SW;
float g_fps_limit;
volatile int g_low_latency;
volatile int g_want_mult, g_hudcopy = 1, g_vsync, g_interp_hud, g_hud_warn, g_sharpness;
static int vsync_waits; // the driver cannot switch: the change waits for the next swapchain
int sw_vsync_waits(void) { return vsync_waits; }
static unsigned vsync_na; // the values the surface does not have, a bit each
int sw_vsync_has(int v) { return !(vsync_na >> v & 1); }
volatile double g_gts[TS_N], g_sts[TS_N], g_pts[TS_N];
volatile unsigned g_gn, g_sn, g_pn;
int g_up_in = 3;
const char *volatile g_sr_off; // why the bridge stands aside (xess.c)
// hudpass.c's notice: the state itself, or through hm_say as there (toast)
static const char *notice;
static HmSay said;
static int say;
const char *hp_notice(void) { return say ? hm_say(&said, now_ms(), notice) : notice; }
unsigned hp_notices(void) { return said.n; }
static int saves;
void ov_save(void) { saves++; }
int fg_bypass(void) { return FG.state == 1 && (g_want_mult < 2 || !LV.sr); }
unsigned mu_now(void) { return g_want_mult; }
static double clk = 1000;
double now_ms(void) { return clk; }
static char logged[8192];
void LOG(const char *f, ...) {
    size_t n = strlen(logged);
    va_list a;
    va_start(a, f);
    vsnprintf(logged + n, sizeof logged - n, f, a);
    va_end(a);
}

// menu.c's rows and SDL scancodes
enum {
    XESS,
    SHARP,
    FGEN,
    LOWLAT,
    FPS,
    PACE,
    VSYNC,
    PERF,
    HFMT,
    HPOS,
    PSC,
    E0,
    E6 = E0 + 6,
    UISC,
    HCOPY,
    KEY,
    PADKEY,
    IHUD,
    HWARN,
    INV,
    AEXP,
    MVS,
    JIT,
    RESET,
    TABS
};
enum { ENTER = 40, ESC = 41, RIGHT = 79, LEFT = 80, DOWN = 81, UP = 82, HOME = 74 };

#define BG 0xff461f13u
#define PANEL 0xff572a1du
static void draw(void) {
    ov_draw();
    for (int y = 0; y < OV.ph; y++) { // nothing may reach the margins, the gap between the columns or the panel's edge
        for (int x = 0; x < 8; x++) {
            assert(OV.pix[y * OV_PW + x] == BG);
            assert(OV.pix[y * OV_PW + OV_PW - 1 - x] == BG);
        }
        for (int x = 478; x < 488; x++)
            assert(y < 54 || y >= 466 || OV.pix[y * OV_PW + x] == BG);
        for (int x = 922; x < 932; x++)
            assert(y < 54 || y >= 466 || OV.pix[y * OV_PW + x] == PANEL);
        for (int x = 488; x < 932; x++) // no text runs out at the panel's bottom
            assert(y < 466 || y >= 478 || OV.pix[y * OV_PW + x] == BG);
    }
}
static void press(int sc) {
    ov_key(sc, 0);
    draw();
}
// a point of a row on screen: at a panel x, in the middle of its height (the slider of FPS Lock is lower)
static void at(int type, int button, int id, int px) {
    // (the slider of FPS Lock and the values of V-Sync are on their rows' second line)
    int S = ov_us(), y = id == FPS || id == VSYNC ? OV.rc[id].y0 + 48 : (OV.rc[id].y0 + OV.rc[id].y1) / 2;
    ov_mouse(type, button, OV_X + px * S, OV_Y + y * S);
    draw();
}
static void click(int id, int px) { at(0x400, 0, id, px), at(0x401, 1, id, px), at(0x402, 1, id, px); }
static void cell(int id, int k) {
    Rc *r = &OV.rc[id];
    click(id, r->tx0 + (2 * k + 1) * (r->tx1 - r->tx0) / (2 * r->steps));
}
static uint32_t *panel_copy(void) {
    uint32_t *p = malloc(OV_PW * OV.ph * 4);
    memcpy(p, OV.pix, OV_PW * OV.ph * 4);
    return p;
}
static int same(uint32_t *a) { // the explanation panel is the same picture
    int r = 1;
    for (int y = 54; y < 466; y++)
        r &= !memcmp(a + y * OV_PW + 488, OV.pix + y * OV_PW + 488, (OV_PW - 488) * 4);
    return free(a), r;
}

// the last row of a glyph that has ink, -1 when it has none
static int ink_bottom(char c) {
    for (int i = FONT_W * FONT_H - 1; i >= 0; i--)
        if (font_alpha[c - 32][i])
            return i / FONT_W;
    return -1;
}

static const char *out;
static void ppm(const char *name, const uint32_t *p, int w, int h) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", out, name);
    FILE *f = fopen(path, "wb");
    assert(f);
    fprintf(f, "P6 %d %d 255\n", w, h);
    for (int i = 0; i < w * h; i++)
        fputc(p[i] & 255, f), fputc(p[i] >> 8 & 255, f), fputc(p[i] >> 16 & 255, f);
    fclose(f);
}
// an opaque or translucent picture, scaled in whole steps, over a screen (what the layer's shader does)
static void paste(uint32_t *dst, int dw, int dh, const uint32_t *src, int w, int h, int x0, int y0, int S) {
    for (int y = 0; y < h * S; y++)
        for (int x = 0; x < w * S; x++) {
            if (x0 + x >= dw || y0 + y >= dh)
                continue;
            uint32_t v = src[y / S * w + x / S], d = dst[(y0 + y) * dw + x0 + x], o = 0xff000000u, a = v >> 24;
            for (int sh = 0; sh < 24; sh += 8)
                o |= ((v >> sh & 255) * a + (d >> sh & 255) * (255 - a)) / 255 << sh;
            dst[(y0 + y) * dw + x0 + x] = o;
        }
}
static void shot(const char *name) {
    if (!out)
        return;
    draw();
    for (int s = 1; s <= 2; s++) { // interface scale 1x and 2x
        char n[96];
        uint32_t *p = calloc(OV_PW * s * OV.ph * s, 4);
        paste(p, OV_PW * s, OV.ph * s, OV.pix, OV_PW, OV.ph, 0, 0, s);
        snprintf(n, sizeof n, "%s_scale%d", name, s);
        ppm(n, p, OV_PW * s, OV.ph * s);
        free(p);
    }
}
// the HUD's frame times: mostly steady, with some frames far enough from the median for yellow and for red
static void frames(void) {
    double t = 0;
    for (int i = 0; i < 200; i++) {
        t += i % 23 == 5 ? 15 : i % 11 == 3 ? 10 : i % 17 == 9 ? 5 : 7 + i % 3 * 0.3;
        g_gts[i] = g_sts[i] = t - 1500; // (all of them in the last 4 s)
    }
    g_gn = g_sn = 200;
}
// the game under the overlay: from a dark scene at the top to a bright one at the bottom
static uint32_t *scene(int w, int h) {
    uint32_t *p = malloc((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        uint32_t c = 25 + 205 * y / h;
        for (int x = 0; x < w; x++)
            p[y * w + x] = 0xff000000u | c << 16 | c << 8 | c;
    }
    return p;
}
static const uint32_t *hud_picture(void) {
    hud_draw();
    return OV.hud + (size_t)OV.hslot * HUD_W * HUD_H;
}
static void hud_shots(void) {
    const int W = 1600, H = 900;
    uint32_t *p = scene(W, H);
    OV.hfmt = 0, OV.el = 0x7f;
    const uint32_t *h = hud_picture();
    paste(p, W, H, h, OV.hw, OV.hh, 8, 44, 1);
    paste(p, W, H, h, OV.hw, OV.hh, 400, H - OV.hh - 44, 1); // the same list over the bright part
    OV.hfmt = 1, OV.pscl = 1;                                // (at 2x the whole line does not fit this screen)
    h = hud_picture();
    assert(OV.hw <= W); // the whole bar is in the picture, graph included
    paste(p, W, H, h, OV.hw, OV.hh, (W - OV.hw) / 2, 8, 1);
    paste(p, W, H, h, OV.hw, OV.hh, (W - OV.hw) / 2, H - OV.hh - 8, 1);
    ppm("hud_list_and_bar_dark_and_bright", p, W, H);
    free(p);
    OV.hfmt = 0, OV.pscl = 0;
}
// the notice: after 3 s of the state, for 3 s, once per launch or (Warn on every HUD loss) once a loss
static void at_time(double ms, const char *state, int menu, int screen) {
    clk = ms, notice = state;
    const char *h = hud_note(), *m = hp_notice();
    assert(!!m == menu && !!h == screen && (!h || h == m));
}
static void toast(void) {
    const char *a = "upscale is not the screen size";
    say = 1;
    at_time(1000, a, 0, 0);
    at_time(2000, NULL, 0, 0); // a passing state starts the wait again
    at_time(3000, a, 0, 0);
    at_time(5999, a, 0, 0);
    at_time(6000, a, 1, 1);
    at_time(8999, a, 1, 1);
    at_time(9000, a, 1, 0); // 3 s on screen, the menu's line for as long as it lasts
    at_time(10000, NULL, 1, 0);
    at_time(13000, NULL, 0, 0);
    at_time(20000, a, 0, 0);
    at_time(23000, a, 1, 0); // once
    at_time(24000, NULL, 1, 0);
    at_time(27000, NULL, 0, 0);
    g_hud_warn = 1; // every loss
    at_time(30000, a, 0, 0);
    at_time(33000, a, 1, 1);
    for (int ms = 33500; ms < 36000; ms += 500) // one that comes and goes: no blink, no second notice
        at_time(ms, ms / 500 & 1 ? NULL : a, 1, 1);
    at_time(36000, NULL, 1, 0);
    for (int ms = 36500; ms < 45000; ms += 500)
        at_time(ms, ms / 500 & 1 ? NULL : a, 1, 0);
    at_time(45000, NULL, 1, 0);
    at_time(48000, NULL, 0, 0);
    at_time(50000, a, 0, 0);
    at_time(53000, a, 1, 1); // the next loss
    at_time(60000, NULL, 0, 0);
    g_hud_warn = 0, say = 0, notice = NULL, clk = 1000;
}
// the notice as it is on screen, over the dark and the bright end of the scene, opaque as the presenter copies it (HUD
// copy on, the default), and the menu with its line
static void notice_shots(void) {
    static const struct {
        const char *name, *why;
    } k[] = {{"not_found", ""}, {"size", "upscale is not the screen size"}, {"net", "the HUD match is not stable"}};
    const int W = 1920, H = 1080;
    SW.w = W, SW.h = H;
    for (int i = 0; i < 3; i++) {
        notice = OV.note = k[i].why;
        for (int perf = 0; perf < 2; perf++) {
            OV.perf = perf;
            hud_picture();
            assert(OV.hw == HUD_W && OV.hh == 8 + (*k[i].why ? 4 : 3) * (FONT_H + 1)); // the same, HUD on or off
        }
        const uint32_t *h = hud_picture();
        const int nw = OV.hw, nh = OV.hh;
        uint32_t *o = malloc((size_t)nw * nh * 4);
        for (int q = 0; q < nw * nh; q++)
            o[q] = h[q] | 0xff000000u;
        for (int bright = 0; bright < 2; bright++) {
            char name[96];
            uint32_t *p = scene(W, H);
            OV.hpos = bright ? 3 : 0; // top left is over the dark part, bottom left over the bright one
            int x, y;
            hud_origin(nw, nh, &x, &y);
            paste(p, W, H, o, nw, nh, x, y, 1);
            snprintf(name, sizeof name, "notice_%s_%s", k[i].name, bright ? "bright" : "dark");
            if (out)
                ppm(name, p, W, H);
            OV.note = NULL, OV.hh = 0, OV.tab = 0, OV.sel = XESS, OV.hov = -1;
            draw();
            free(p);
            p = scene(W, H);
            paste(p, W, H, OV.pix, OV_PW, OV.ph, 24, bright ? H - OV.ph - 24 : 24, 1);
            snprintf(name, sizeof name, "menu_%s_%s", k[i].name, bright ? "bright" : "dark");
            if (out)
                ppm(name, p, W, H);
            OV.note = k[i].why;
            free(p);
        }
        free(o);
    }
    // the longest status line leaves no room for the reason under the message: the message stays
    notice = "inputs go through host memory";
    snprintf(OV.status, sizeof OV.status, "game 999 fps, shown 999 fps, XeSS 2560x1440 -> 3840x2160, and more");
    draw();
    notice = OV.note = NULL, OV.hpos = 0, OV.status[0] = 0;
    SW.w = 2560, SW.h = 1440;
}
// the one-line bar on a screen too narrow for it: the graph stays inside, at the end, and never wraps to the start
static void narrow_bar(void) {
    SW.w = 1280, SW.h = 720, OV.hfmt = 1, OV.el = 0x7f;
    const uint32_t *h = hud_picture();
    int plots = 0;
    for (int y = 0; y < OV.hh; y++)
        for (int x = 0; x < OV.hw; x++)
            if (h[y * OV.hw + x] == 0xff2d0c06u) { // the graph's background
                assert(x >= OV.hw - 6 - 120);
                plots++;
            }
    assert(OV.hw == 1280 && plots);
    SW.w = 2560, SW.h = 1440, OV.hfmt = 0;
}
// the opaque copy, in a slot of exactly the size ov_fit makes for each scale, in both formats of the HUD
static void opaque_copy(void) {
    for (int ps = 1; ps <= 4; ps++)
        for (int fmt = 0; fmt < 2; fmt++) {
            OV.hps = OV.pscl = ps, OV.hfmt = fmt, OV.el = 0x7f;
            OV.hslotb = (uint64_t)HUD_W * HUD_H * 4 * ps * ps;
            OV.hobp = malloc(OV.hslotb * HUD_SLOTS);
            for (int i = 0; i < HUD_SLOTS; i++) {
                hud_draw();
                assert(OV.hobw[OV.hslot] == OV.hw * ps && OV.hobh[OV.hslot] == OV.hh * ps);
                assert((uint64_t)OV.hobw[OV.hslot] * OV.hobh[OV.hslot] * 4 <= OV.hslotb);
            }
            free(OV.hobp);
        }
    OV.hobp = NULL, OV.hps = OV.pscl = OV.hfmt = 0;
}
// the scale is the same before the menu was ever drawn: its buffer is sized with it, and opening must not resize that
static void scale_before_drawing(void) {
    SW.w = 2560, SW.h = 1000, OV.uis = 2; // too low for the menu at 2x
    int ph = OV.ph;
    OV.ph = 0;
    int before = ov_us();
    draw();
    assert(before == 1 && ov_us() == before);
    OV.ph = ph, OV.uis = 0, SW.h = 1440;
}
// a 1080p screen, interface scale 2x, HUD on the left: the menu moves as far as the screen lets it and covers the HUD
static void screen_1080p(void) {
    const int W = 1920, H = 1080;
    SW.w = W, SW.h = H, OV.uis = 2, OV.perf = 1, OV.hpos = 0, OV.hfmt = 0;
    const uint32_t *h = hud_picture();
    uint32_t *p = scene(W, H);
    paste(p, W, H, h, OV.hw, OV.hh, 8, 8, ov_ps());
    draw();
    assert(ov_us() == 2 && OV_X + OV_PW * 2 <= W && OV_Y + OV.ph * 2 <= H);
    paste(p, W, H, OV.pix, OV_PW, OV.ph, OV_X, OV_Y, 2);
    if (out)
        ppm("1080p_scale2_hud_left", p, W, H);
    free(p);
    SW.w = 2560, SW.h = 1440, OV.uis = 0;
}

// ---- gamepad: fake SDL2 and SDL3 events through the real filter ----
static uint8_t ev[128]; // the last event, as the filter left it
static int reached;     // events the game got
static int game_filter(void *ud, void *e) { return reached++, 1; }
// sends one event; 1 when the game gets it
static int send(uint32_t type, uint32_t which, int code, int value) {
    memset(ev, 0, sizeof ev);
    memcpy(ev, &type, 4);
    memcpy(ev + (OV.sdl3 ? 16 : 8), &which, 4);
    int16_t v = (int16_t)value;
    ev[OV.sdl3 ? 20 : 12] = (uint8_t)code;
    if (type == 0x650)
        memcpy(ev + (OV.sdl3 ? 24 : 16), &v, 2);
    else
        ev[OV.sdl3 ? 21 : 13] = type == 0x651;
    int n = reached, r = ov_filter(NULL, ev);
    assert(r == (reached > n));
    draw();
    return r;
}
static int down(int b) { return send(0x651, 0, b, 0); }
static int up(int b) { return send(0x652, 0, b, 0); }
static int axis(int a, int v) { return send(0x650, 0, a, v); }
static int axis_value(void) {
    int16_t v;
    memcpy(&v, ev + (OV.sdl3 ? 24 : 16), 2);
    return v;
}
// a press and its release, both kept from the game
static void tap(int b) { assert(!down(b) && !up(b)); }
static void wait_ms(double ms) { clk += ms, ov_pad_tick(); }
static void gamepad(int sdl3) {
    OV.sdl3 = sdl3, OV.old = game_filter, OV.open = 0, OV.tab = 0, OV.sel = XESS, OV.key = 74;
    LV.sr = 1, g_low_latency = 0, g_fps_limit = 60;

    // closed: everything reaches the game, sticks included, and joystick events always do
    for (int b = 0; b < 15; b++)
        assert(down(b) && up(b) && !OV.open);
    assert(axis(0, 20000) && axis_value() == 20000 && axis(0, 0));
    for (uint32_t j = 0x600; j <= 0x604; j++)
        assert(send(j, 0, 0, 0));

    // Start+Select, either order, once per press; the first button's release still reaches the game
    for (int first = 0; first < 2; first++) {
        int a = first ? PAD_BACK : PAD_START, b = first ? PAD_START : PAD_BACK;
        assert(down(a) && !OV.open);
        assert(!down(b) && OV.open);
        for (int i = 0; i < 100; i++)
            wait_ms(50);
        assert(OV.open);
        assert(up(a) && !up(b)); // no stuck button, and no release of a press the game never saw
        assert(!down(a) && OV.open);
        assert(!down(b) && !OV.open);
        assert(!up(b) && !up(a));
    }
    // one of the two held from before the menu opened, released after it closed
    assert(down(PAD_START) && !down(PAD_BACK) && !up(PAD_BACK));
    assert(!down(PAD_BACK) && !OV.open && up(PAD_START) && !up(PAD_BACK));
    // two pads do not mix
    assert(send(0x651, 1, PAD_START, 0) && send(0x651, 2, PAD_BACK, 0) && !OV.open);
    assert(send(0x652, 1, PAD_START, 0) && send(0x652, 2, PAD_BACK, 0));

    // navigating: a button held when the menu opens is released to the game while it is open
    assert(down(PAD_A));
    assert(down(PAD_START) && !down(PAD_BACK));
    assert(up(PAD_A) && up(PAD_START) && !up(PAD_BACK));
    assert(send(0x603, 0, 0, 0)); // the joystick's event goes on: SDL makes the gamepad's from it
    tap(PAD_DOWN), assert(OV.sel == SHARP);
    assert(!down(PAD_RIGHT) && g_sharpness == 5); // held, it repeats
    wait_ms(PAD_DELAY), assert(g_sharpness == 10);
    assert(!up(PAD_RIGHT));
    tap(PAD_LEFT), tap(PAD_LEFT), assert(!g_sharpness);
    tap(PAD_DOWN), tap(PAD_DOWN), assert(OV.sel == LOWLAT && !g_low_latency);
    tap(PAD_RIGHT), assert(g_low_latency);
    tap(PAD_LEFT), assert(!g_low_latency);
    tap(PAD_A), assert(g_low_latency);
    tap(PAD_A), assert(!g_low_latency);
    tap(PAD_UP), assert(OV.sel == FGEN);
    for (int b = 2; b < 15; b++) // the others are swallowed and do nothing (L1 and R1 change tabs, tested below)
        if (b != PAD_BACK && b != PAD_START && b != PAD_L1 && b != PAD_R1 && b < PAD_UP)
            tap(b), assert(OV.open && OV.sel == FGEN);
    tap(PAD_B), assert(!OV.open);

    // a held direction repeats after a delay, and stops on release
    OV.open = 1, OV.sel = FPS;
    assert(!down(PAD_RIGHT) && g_fps_limit == 61);
    wait_ms(PAD_DELAY - 1), assert(g_fps_limit == 61);
    wait_ms(1), assert(g_fps_limit == 62);
    wait_ms(PAD_EVERY - 1), assert(g_fps_limit == 62);
    wait_ms(1), assert(g_fps_limit == 63);
    for (int i = 0; i < 200; i++)
        wait_ms(PAD_EVERY);
    assert(g_fps_limit == 165);
    assert(!up(PAD_RIGHT));
    assert(!down(PAD_LEFT) && !up(PAD_LEFT));
    for (int i = 0; i < 10; i++)
        wait_ms(PAD_DELAY);
    assert(g_fps_limit == 164);
    // and stops when the menu closes: by B, by the combo, by the keyboard
    for (int how = 0; how < 3; how++) {
        OV.open = 1, g_fps_limit = 60;
        assert(!down(PAD_RIGHT));
        if (how == 0)
            tap(PAD_B);
        else if (how == 1)
            assert(!down(PAD_START) && !down(PAD_BACK) && !up(PAD_START) && !up(PAD_BACK));
        else
            ov_key(HOME, 0);
        assert(!OV.open);
        wait_ms(PAD_DELAY * 3);
        OV.open = 1, wait_ms(PAD_DELAY * 3);
        assert(g_fps_limit == 61 && !up(PAD_RIGHT));
    }
    // other buttons do not repeat
    OV.sel = XESS, LV.sr = 1;
    assert(!down(PAD_A) && !LV.sr);
    wait_ms(PAD_DELAY * 3), assert(!LV.sr && !up(PAD_A));
    LV.sr = 1, OV.open = 0;

    // sticks and triggers off center when the menu opens: one release to the game, then nothing
    assert(axis(0, -30000) && axis(5, 32767) && axis(2, 0));
    assert(down(PAD_START) && !down(PAD_BACK) && up(PAD_START) && !up(PAD_BACK));
    assert(axis(0, -29000) && axis_value() == 0);
    assert(!axis(0, -30000) && !axis(0, 0));
    assert(axis(5, 0) && axis_value() == 0);
    assert(!axis(5, 20000) && !axis(2, 20000) && !axis(1, 20000));
    tap(PAD_B);
    assert(axis(1, 21000) && axis_value() == 21000 && axis(1, 0) && axis(0, 0) && axis(2, 0));

    // the menu key is not taken from the pad: B cancels, the rest is ignored, Start+Select closes
    OV.open = 1, OV.tab = 2, OV.sel = KEY;
    tap(PAD_A), assert(OV.rebind);
    saves = 0;
    for (int b = 0; b < 15; b++)
        if (b != PAD_B && b != PAD_BACK && b != PAD_START)
            tap(b), assert(OV.rebind && OV.key == 74);
    tap(PAD_B), assert(!OV.rebind && OV.open && OV.key == 74 && !saves);
    tap(PAD_A), assert(OV.rebind);
    assert(!down(PAD_START) && !down(PAD_BACK) && !OV.open && !OV.rebind && OV.key == 74);
    assert(!up(PAD_START) && !up(PAD_BACK));
    // a menu key that is one of the pad's keys changes nothing for the pad
    OV.key = 81, OV.open = 1, OV.tab = 0, OV.sel = XESS;
    tap(PAD_DOWN), assert(OV.open && OV.sel == SHARP);
    OV.key = 74;

    // a pad unplugged mid-press leaves nothing behind
    OV.open = 1, OV.sel = FPS, g_fps_limit = 60;
    assert(!send(0x651, 7, PAD_RIGHT, 0));
    assert(send(0x654, 7, 0, 0));
    wait_ms(PAD_DELAY * 3), assert(g_fps_limit == 61);
    assert(send(0x652, 7, PAD_RIGHT, 0));
    OV.open = 0, OV.tab = 0, OV.sel = XESS;
    for (int i = 0; i < 8; i++)
        assert(!(g_pads[i].down | g_pads[i].hidden | g_pads[i].axes));
}

// ---- the menu's button, L1/R1 and the left stick ----
enum { PAD_X = 2, PAD_Y, PAD_GUIDE = 5, PAD_L3 = 7 };
static void frame(void) { ov_pad_tick(), draw(); }
// the stick moved, then a present
static void lean(int x, int y) { axis(0, x), axis(1, y), frame(); }
static void press_together(int a, int b) { down(a), down(b); }
static void let_go(int a, int b) { up(a), up(b); }
static void capture(void) {
    OV.open = 1, OV.tab = 2, OV.sel = PADKEY;
    tap(PAD_A), assert(OV.padbind);
}
static void pad_options(int sdl3) {
    OV.sdl3 = sdl3, OV.old = game_filter, OV.open = 0, OV.key = 74, OV.padkey = PAD_DEFAULT, SW.w = 2560;
    lean(0, 0), frame();

    // L1 and R1: the tab before or after, from any row, stopping at the ends; the selection goes to its first row
    OV.open = 1, OV.tab = 0, OV.sel = FPS;
    tap(PAD_L1), assert(OV.tab == 0 && OV.sel == FPS);
    tap(PAD_R1), assert(OV.tab == 1 && OV.sel == PERF);
    OV.sel = E6, tap(PAD_R1), assert(OV.tab == 2 && OV.sel == UISC);
    OV.sel = JIT, tap(PAD_R1), assert(OV.tab == 2 && OV.sel == JIT);
    OV.sel = TABS, tap(PAD_L1), assert(OV.tab == 1 && OV.sel == PERF);
    tap(PAD_L1), assert(OV.tab == 0 && OV.sel == XESS && OV.open);
    wait_ms(PAD_DELAY * 3), assert(OV.tab == 0); // they do not repeat
    OV.open = 0;
    assert(down(PAD_R1) && up(PAD_R1) && OV.tab == 0); // closed, they are the game's

    // the left stick goes as the d-pad does, repeat included
    OV.open = 1, OV.tab = 0, OV.sel = SHARP;
    lean(0, STICK_ON - 1), assert(OV.sel == SHARP); // not far enough
    lean(0, STICK_ON), assert(OV.sel == FGEN);
    lean(0, STICK_OFF), frame(), assert(OV.sel == FGEN); // between the two points: still the same push
    lean(0, STICK_ON), assert(OV.sel == FGEN);
    clk += PAD_DELAY, frame(), assert(OV.sel == LOWLAT);
    clk += PAD_EVERY, frame(), assert(OV.sel == FPS);
    lean(0, STICK_OFF - 1), assert(OV.sel == FPS);
    wait_ms(PAD_DELAY * 3), assert(OV.sel == FPS);
    lean(0, -32768), assert(OV.sel == LOWLAT);
    lean(0, 0), lean(32767, 0), assert(g_low_latency);
    lean(0, 0), lean(-32767, 0), assert(!g_low_latency);
    // only the axis tilted most, which then holds until it comes back
    lean(0, 0), lean(20000, -30000), assert(OV.sel == FGEN && !g_low_latency);
    lean(30000, -20000), lean(31000, -16000), assert(OV.sel == FGEN && g_want_mult == 3);
    lean(30000, 0), assert(g_want_mult == 4); // up let go, right is the direction now
    lean(-30000, 0), assert(g_want_mult == 3); // flicked across
    lean(0, 0);
    // tilted when the menu opens: nothing until it has been back at the center, however it was opened
    for (int how = 0; how < 2; how++) {
        OV.open = 0, OV.tab = 0, OV.sel = SHARP;
        assert(axis(1, 30000));
        if (how == 0)
            press_together(PAD_START, PAD_BACK), let_go(PAD_START, PAD_BACK);
        else
            ov_key(HOME, 0);
        assert(OV.open);
        frame(), lean(0, 32767), lean(0, STICK_OFF), wait_ms(PAD_DELAY * 3);
        assert(OV.sel == SHARP);
        lean(0, 0), lean(0, 30000), assert(OV.sel == FGEN);
        lean(0, 0);
    }
    // closing stops its repeat, and reopening does not take it up again
    OV.sel = SHARP, lean(0, 30000), assert(OV.sel == FGEN);
    tap(PAD_B), frame(), assert(!OV.open);
    OV.open = 1, frame(), wait_ms(PAD_DELAY * 3), assert(OV.sel == FGEN);
    lean(0, 0);

    // capture: what is pressed does not navigate, open, close or reach the game, and counts once all is let go
    capture();
    saves = 0; // (starting the capture saves the unchanged file, as any row does)
    assert(!down(PAD_START) && !down(PAD_BACK) && OV.open && OV.padbind); // the current ones do not close
    assert(!up(PAD_BACK) && OV.padbind);
    assert(!up(PAD_START) && !OV.padbind && OV.open && OV.padkey == PAD_DEFAULT && saves == 1);
    capture();
    saves = 0;
    tap(PAD_DOWN), tap(PAD_R1), tap(PAD_L1), tap(PAD_A), assert(OV.padbind && OV.sel == PADKEY && OV.tab == 2);
    lean(0, 30000), lean(30000, 0), wait_ms(PAD_DELAY * 3), assert(OV.sel == PADKEY && OV.padbind);
    lean(0, 0);
    tap(PAD_B), assert(!OV.padbind && OV.open && OV.padkey == PAD_DEFAULT && !saves); // B alone cancels
    // a combination with the menu's own buttons: all of them, in any order of release
    capture();
    saves = 0;
    press_together(PAD_B, PAD_L1), up(PAD_B), assert(OV.padbind);
    up(PAD_L1), assert(!OV.padbind && OV.padkey == (1 << PAD_B | 1 << PAD_L1) && saves == 1 && OV.open);
    // it opens and closes, pressed in either order, and the old one does not
    for (int first = 0; first < 2; first++) {
        int a = first ? PAD_B : PAD_L1, b = first ? PAD_L1 : PAD_B;
        OV.open = 0;
        press_together(PAD_START, PAD_BACK), assert(!OV.open), let_go(PAD_START, PAD_BACK);
        press_together(a, b), assert(OV.open), let_go(a, b), assert(OV.open);
        press_together(a, b), assert(!OV.open), let_go(a, b), assert(!OV.open);
    }
    OV.open = 1, OV.tab = 1;
    assert(!down(PAD_B) && OV.open && !up(PAD_B) && !OV.open); // alone, B still closes: on release
    OV.open = 1;
    assert(!down(PAD_L1) && OV.tab == 1 && !up(PAD_L1) && OV.tab == 0 && OV.open);
    // one button the menu has no use for; its press toggles
    capture();
    tap(PAD_GUIDE), assert(!OV.padbind && OV.padkey == 1 << PAD_GUIDE);
    tap(PAD_GUIDE), assert(!OV.open);
    assert(!down(PAD_GUIDE) && OV.open && !up(PAD_GUIDE));
    OV.tab = 0, OV.sel = XESS, tap(PAD_DOWN), assert(OV.sel == SHARP);
    // no more than 4, and none past the ones all controllers number alike
    capture();
    for (int b = PAD_X; b <= PAD_START; b++)
        down(b);
    for (int b = PAD_X; b <= PAD_START; b++)
        up(b);
    assert(OV.padkey == (1 << PAD_X | 1 << PAD_Y | 1 << PAD_BACK | 1 << PAD_GUIDE));
    capture();
    tap(PAD_N), tap(31), assert(OV.padbind);
    // pads do not mix
    assert(!send(0x651, 1, PAD_X, 0) && !send(0x651, 2, PAD_Y, 0));
    assert(!send(0x652, 1, PAD_X, 0) && OV.padkey == 1 << PAD_X);
    assert(!send(0x652, 2, PAD_Y, 0) && OV.padkey == 1 << PAD_X);
    // unplugged mid-capture, and the menu closed by other means
    capture();
    assert(!send(0x651, 3, PAD_Y, 0) && send(0x654, 3, 0, 0) && send(0x652, 3, PAD_Y, 0));
    assert(OV.padbind && OV.padkey == 1 << PAD_X);
    OV.open = 0, frame(), assert(!OV.padbind);
    // a held d-pad stops repeating when a click starts the capture
    OV.open = 1, OV.tab = 2, OV.sel = UISC, frame();
    down(PAD_DOWN), assert(OV.sel == HCOPY);
    click(PADKEY, 440), wait_ms(PAD_DELAY * 3), assert(OV.padbind && OV.sel == PADKEY);
    up(PAD_DOWN), press(ESC);
    OV.open = 0, OV.padkey = PAD_DEFAULT, OV.tab = 0, OV.sel = XESS;
    frame();

    // A in the combination still starts the capture: when it is let go
    OV.padkey = 1 << PAD_A | 1 << PAD_X;
    OV.open = 1, OV.tab = 2, OV.sel = PADKEY;
    assert(!down(PAD_A) && !OV.padbind && !up(PAD_A) && OV.padbind);
    tap(PAD_B), OV.open = 0, OV.padkey = PAD_DEFAULT, OV.tab = 0, OV.sel = XESS, frame();

    // the Advanced tab holds the new row above the footer, at both scales
    for (int scale = 1; scale <= 2; scale++) {
        OV.uis = scale, OV.tab = 2, draw();
        assert(ov_us() == scale && OV.rc[PADKEY].y1 - OV.rc[PADKEY].y0 == 32 && OV.rc[RESET].y1 <= 466);
    }
    OV.uis = 0, OV.tab = 0;

    // every combination's name fits its row, beside "Menu button"
    int longest = 0;
    for (uint32_t m = 1; m < 1u << PAD_N; m++)
        if (pad_combo_ok(m) && (int)strlen(pad_name(m)) > longest)
            longest = (int)strlen(pad_name(m));
    assert((longest + 4) * FONT_W <= 486 - 18 - 22 - 11 * FONT_W - 10);
    assert(!strcmp(pad_name(PAD_DEFAULT), "Select+Start"));
}

// ---- the queries: a fake SDL built into this program, its public functions coded as SDL's are (jumps through a table
// of pointers, in the two forms), driven through the real hooking ----
static struct {
    uint8_t button[64], keys[512], hat, finger;
    int16_t axis;
    int mod, rel_x, rel_y, ball, numkeys;
    uint32_t mouse, x, y;
} fk;
static uint8_t f_button(void *d, int b) { return fk.button[b]; }
static int16_t f_axis(void *d, int a) { return fk.axis; }
static int f_finger(void *d, int t, int n, uint8_t *down, float *x, float *y, float *pr) {
    if (down)
        *down = fk.finger;
    if (x)
        *x = *y = *pr = 0.5f;
    return 1;
}
static int f_sensor(void *d, int t, float *v, int n) {
    for (int i = 0; i < n; i++)
        v[i] = 9.8f;
    return 1;
}
static int f_sensor_ts(void *d, int t, uint64_t *ts, float *v, int n) { return f_sensor(d, t, v, n); }
static uint8_t f_hat(void *d, int n) { return fk.hat; }
static int f_ball(void *d, int b, int *x, int *y) {
    *x = *y = fk.ball;
    fk.ball = 0;
    return 1;
}
static const uint8_t *f_keys(int *n) {
    if (n)
        *n = fk.numkeys;
    return fk.keys;
}
static int f_mod(void) { return fk.mod; }
static uint32_t f_mouse(uint32_t *x, uint32_t *y) {
    if (x)
        *x = fk.x;
    if (y)
        *y = fk.y;
    return fk.mouse;
}
static uint32_t f_rel(uint32_t *x, uint32_t *y) {
    if (x)
        *x = (uint32_t)fk.rel_x;
    if (y)
        *y = (uint32_t)fk.rel_y;
    fk.rel_x = fk.rel_y = 0;
    return fk.mouse;
}
static void *f_filter, *f_filter_ud;
static void f_set(void *f, void *ud) { f_filter = f, f_filter_ud = ud; }
static void f_init(void **f, void **ud);
enum {
    FS_BUTTON,
    FS_AXIS,
    FS_FINGER,
    FS_SENSOR,
    FS_JBUTTON,
    FS_JAXIS,
    FS_HAT,
    FS_BALL,
    FS_KEYS,
    FS_MOD,
    FS_MOUSE,
    FS_REL,
    FS_SET,
    FS_GET,
    FS2_BUTTON,
    FS2_AXIS,
    FS2_SENSOR_TS,
    FS2_JBUTTON,
    FS_N
};
// SDL fills its table at the first public call: until then only that function's pointer leads anywhere
void *fake_table[FS_N] = {[FS_SET] = f_set, [FS_GET] = f_init};
void *const fake_rodata[1] = {f_mouse}; // a pointer that cannot be written
static void *const k_real[FS_N] = {f_button, f_axis, f_finger, f_sensor, f_button, f_axis, f_hat,
                                  f_ball,   f_keys, f_mod,    f_mouse,  f_rel,    f_set,  NULL,
                                  f_button, f_axis, f_sensor_ts, f_button};
static void f_get(void **f, void **ud) { *f = f_filter, *ud = f_filter_ud; }
static void fill_table(void) {
    memcpy(fake_table, k_real, sizeof fake_table);
    fake_table[FS_GET] = f_get;
}
static void f_init(void **f, void **ud) { fill_table(), f_get(f, ud); }
#define ENDBR "endbr64\n"
#define JMP(slot) "jmp *fake_table+8*" #slot "(%rip)\n"
#define MOV(slot) "mov fake_table+8*" #slot "(%rip), %rax\n jmp *%rax\n"
#define PUBLIC(name, code) __asm__(".text\n.globl " #name "\n.type " #name ", @function\n" #name ":\n" code);
PUBLIC(SDL_GetGamepadButton, ENDBR JMP(0))
PUBLIC(SDL_GetGamepadAxis, MOV(1))
PUBLIC(SDL_GetGamepadTouchpadFinger, ENDBR MOV(2))
PUBLIC(SDL_GetGamepadSensorData, JMP(3))
PUBLIC(SDL_GetJoystickButton, ENDBR JMP(4))
PUBLIC(SDL_GetJoystickAxis, MOV(5))
PUBLIC(SDL_GetJoystickHat, ENDBR JMP(6))
PUBLIC(SDL_GetJoystickBall, "nop\n" JMP(7)) // a form the layer does not know
PUBLIC(SDL_GetKeyboardState, ENDBR JMP(8))
PUBLIC(SDL_GetModState, MOV(9))
PUBLIC(SDL_GetMouseState, MOV(10))
PUBLIC(SDL_GetRelativeMouseState, ENDBR JMP(11))
PUBLIC(SDL_SetEventFilter, ENDBR JMP(12))
PUBLIC(SDL_GetEventFilter, ENDBR JMP(13))
PUBLIC(SDL_GameControllerGetButton, ENDBR JMP(14))
PUBLIC(SDL_GameControllerGetAxis, MOV(15))
PUBLIC(SDL_GameControllerGetSensorDataWithTimestamp, ENDBR JMP(16))
PUBLIC(SDL_JoystickGetButton, ENDBR JMP(17))
PUBLIC(SDL_GetGlobalMouseState, ENDBR "jmp *fake_rodata(%rip)\n")
uint32_t SDL_GetPrimaryDisplay(void) { return 1; } // (only SDL3 has it)
int SDL_GetJoystickAxisInitialState(void *j, int a, int16_t *v) { return *v = a ? -32768 : 0, 1; }
extern uint8_t SDL_GetGamepadButton(void *, int), SDL_GetJoystickButton(void *, int), SDL_GetJoystickHat(void *, int);
extern uint8_t SDL_GameControllerGetButton(void *, int), SDL_JoystickGetButton(void *, int);
extern int16_t SDL_GetGamepadAxis(void *, int), SDL_GetJoystickAxis(void *, int);
extern int16_t SDL_GameControllerGetAxis(void *, int);
extern int SDL_GetGamepadTouchpadFinger(void *, int, int, uint8_t *, float *, float *, float *);
extern int SDL_GetGamepadSensorData(void *, int, float *, int), SDL_GetJoystickBall(void *, int, int *, int *);
extern int SDL_GameControllerGetSensorDataWithTimestamp(void *, int, uint64_t *, float *, int);
extern const uint8_t *SDL_GetKeyboardState(int *);
extern int SDL_GetModState(void);
extern uint32_t SDL_GetMouseState(uint32_t *, uint32_t *), SDL_GetGlobalMouseState(uint32_t *, uint32_t *);
extern uint32_t SDL_GetRelativeMouseState(uint32_t *, uint32_t *);

static int pad1, pad2, joy; // handles
enum { B_A, B_B, KEY_W = 26, KEY_ESC = 41 };
// a key's event, through the filter; 1 when the game gets it
static int key_event(uint32_t type, int sc, int repeat) {
    memset(ev, 0, sizeof ev);
    memcpy(ev, &type, 4);
    memcpy(ev + (OV.sdl3 ? 24 : 16), &sc, 4);
    ev[OV.sdl3 ? 36 : 12] = type == 0x300;
    ev[OV.sdl3 ? 37 : 13] = (uint8_t)repeat;
    int n = reached, r = ov_filter(NULL, ev);
    assert(r == (reached > n));
    return r;
}
static void queries(void) {
    OV.old = NULL, OV.hooked = 0, OV.open = 0, OV.key = 74, SW.w = 2560;
    clk += 5000, logged[0] = 0;
    ov_hook_sdl();
    assert(OV.hooked && OV.sdl3 && f_filter == (void *)ov_filter);
    // the known forms are pointed at the layer; the unknown one and the read-only pointer are left, and said so
    for (int i = FS_BUTTON; i <= FS_REL; i++)
        assert((fake_table[i] != k_real[i]) == (i != FS_BALL));
    for (int i = FS2_BUTTON; i < FS_N; i++)
        assert(fake_table[i] == k_real[i]); // SDL2's names are not SDL3's to hook
    assert(fake_rodata[0] == (void *)f_mouse);
    assert(strstr(logged, "SDL_GetJoystickBall left to the game (unknown code)"));
    assert(strstr(logged, "SDL_GetGlobalMouseState left to the game (pointer not writable)"));
    assert(strstr(logged, "11 queries held back"));

    // closed: the same answers as SDL's, with and without the optional outputs
    memset(&fk, 0, sizeof fk);
    fk.numkeys = 512, fk.button[B_A] = 1, fk.keys[KEY_W] = 1, fk.hat = 4, fk.finger = 1, fk.axis = 12345;
    fk.mod = 0x1041, fk.mouse = 5, fk.x = 111, fk.y = 222, fk.rel_x = 7, fk.rel_y = -3;
    uint8_t down;
    float fx, fy, pr, data[3];
    uint32_t x, y;
    int n;
    assert(SDL_GetGamepadButton(&pad1, B_A) == 1 && !SDL_GetGamepadButton(&pad1, B_B));
    assert(SDL_GetJoystickButton(&joy, B_A) == 1 && SDL_GetJoystickHat(&joy, 0) == 4);
    assert(SDL_GetGamepadAxis(&pad1, 0) == 12345 && SDL_GetJoystickAxis(&joy, 1) == 12345);
    assert(SDL_GetGamepadTouchpadFinger(&pad1, 0, 0, &down, &fx, &fy, &pr) == 1 && down && fx == 0.5f && pr == 0.5f);
    assert(SDL_GetGamepadSensorData(&pad1, 1, data, 3) == 1 && data[2] == 9.8f);
    assert(SDL_GetKeyboardState(&n) == fk.keys && n == 512 && SDL_GetKeyboardState(NULL) == fk.keys);
    assert(SDL_GetModState() == 0x1041);
    assert(SDL_GetMouseState(&x, &y) == 5 && x == 111 && y == 222 && SDL_GetMouseState(NULL, NULL) == 5);
    assert(SDL_GetRelativeMouseState(&x, &y) == 5 && (int)x == 7 && (int)y == -3);

    // open: everything at rest
    assert(!key_event(0x300, 74, 0) && OV.open);
    fk.x = 500, fk.y = 600, fk.rel_x = 40, fk.rel_y = 40;
    assert(!SDL_GetGamepadButton(&pad1, B_A) && !SDL_GetJoystickButton(&joy, B_A) && !SDL_GetJoystickHat(&joy, 0));
    assert(!SDL_GetGamepadAxis(&pad1, 0) && !SDL_GetJoystickAxis(&joy, 0));
    assert(SDL_GetJoystickAxis(&joy, 1) == -32768); // a raw trigger rests at the bottom
    assert(SDL_GetGamepadTouchpadFinger(&pad1, 0, 0, &down, &fx, &fy, &pr) == 1 && !down && !fx && !fy && !pr);
    assert(SDL_GetGamepadTouchpadFinger(&pad1, 0, 0, NULL, NULL, NULL, NULL) == 1);
    assert(SDL_GetGamepadSensorData(&pad1, 1, data, 3) == 1 && !data[0] && !data[1] && !data[2]);
    const uint8_t *k = SDL_GetKeyboardState(&n);
    assert(k != fk.keys && n == 512 && fk.keys[KEY_W] == 1); // SDL's own array is untouched
    for (int i = 0; i < n; i++)
        assert(!k[i]);
    assert(SDL_GetModState() == 0x1000); // Num Lock is not a key held
    assert(SDL_GetMouseState(&x, &y) == 0 && x == 111 && y == 222); // where the game last saw the pointer
    assert(SDL_GetRelativeMouseState(&x, &y) == 0 && !x && !y && !fk.rel_x); // read and dropped

    // what is held when the menu closes stays hidden until it is let go: B closes it
    fk.button[B_B] = 1;
    assert(!SDL_GetGamepadButton(&pad1, B_B) && !SDL_GetGamepadButton(&pad1, B_A));
    ov_pad(41), assert(!OV.open);
    fk.rel_x = 9;
    for (int i = 0; i < 3; i++) {
        assert(!SDL_GetGamepadButton(&pad1, B_B) && !SDL_GetGamepadButton(&pad1, B_A));
        assert(!SDL_GetJoystickButton(&joy, B_A) && !SDL_GetJoystickHat(&joy, 0));
        k = SDL_GetKeyboardState(&n);
        assert(k != fk.keys && !k[KEY_W]);
        assert(SDL_GetModState() == 0x1000);
        assert(SDL_GetMouseState(NULL, NULL) == 0);
    }
    assert(SDL_GetRelativeMouseState(&x, &y) == 0 && !x && !y); // the motion since the last read, dropped once
    fk.rel_x = 2, assert(SDL_GetRelativeMouseState(&x, &y) == 0 && x == 2);
    assert(SDL_GetGamepadButton(&pad2, B_B) == 1); // the latches are each controller's own
    assert(SDL_GetGamepadAxis(&pad1, 0) == 12345);  // sticks are not held back
    fk.keys[KEY_ESC] = 1; // a key pressed after the menu closed is seen beside the hidden one
    k = SDL_GetKeyboardState(NULL), assert(k[KEY_ESC] && !k[KEY_W]);
    memset(fk.button, 0, sizeof fk.button), memset(fk.keys, 0, sizeof fk.keys);
    fk.hat = 0, fk.mod = 0x1000, fk.mouse = 0;
    assert(!SDL_GetGamepadButton(&pad1, B_B) && !SDL_GetGamepadButton(&pad1, B_A));
    assert(!SDL_GetJoystickButton(&joy, B_A) && !SDL_GetJoystickHat(&joy, 0));
    assert(SDL_GetKeyboardState(NULL) == fk.keys && SDL_GetModState() == 0x1000 && !SDL_GetMouseState(NULL, NULL));
    assert(!SDL_GetRelativeMouseState(NULL, NULL));
    fk.button[B_B] = 1, fk.keys[KEY_W] = 1, fk.mod = 1, fk.mouse = 1, fk.hat = 1;
    assert(SDL_GetGamepadButton(&pad1, B_B) == 1 && SDL_GetKeyboardState(NULL)[KEY_W] && SDL_GetModState() == 1);
    assert(SDL_GetMouseState(NULL, NULL) == 1 && SDL_GetRelativeMouseState(NULL, NULL) == 1);
    assert(SDL_GetJoystickHat(&joy, 0) == 1);

    // SDL2's names (its table filled anew, as a different library's would be)
    fill_table();
    assert(hook_queries(dlopen(NULL, RTLD_LAZY), 0) == 8); // 4 of the controller, 4 of keyboard and mouse here
    assert(fake_table[FS2_BUTTON] != k_real[FS2_BUTTON] && fake_table[FS_BUTTON] == k_real[FS_BUTTON]);
    fk.button[B_A] = 1;
    assert(SDL_GameControllerGetButton(&pad1, B_A) == 1 && SDL_JoystickGetButton(&joy, B_A) == 1);
    assert(SDL_GameControllerGetAxis(&pad1, 0) == 12345);
    OV.open = 1;
    assert(!SDL_GameControllerGetButton(&pad1, B_A) && !SDL_JoystickGetButton(&joy, B_A));
    assert(!SDL_GameControllerGetAxis(&pad1, 0));
    assert(SDL_GameControllerGetSensorDataWithTimestamp(&pad1, 1, NULL, data, 3) == 1 && !data[1]);
    OV.open = 0;
}

// the game loses its input only to a menu that can be seen; and what else the filter keeps from it
static void events(int sdl3) {
    OV.sdl3 = sdl3, OV.old = game_filter, OV.open = 0, OV.key = 74;
    for (int how = 0; how < 3; how++) { // overlay not up, its pipeline missing, window too narrow
        OV.ok = how != 0, OV.hudok = how != 1, SW.w = how == 2 ? 800 : 2560;
        assert(key_event(0x300, 74, 0) && !OV.open);
        assert(down(PAD_START) && down(PAD_BACK) && !OV.open && up(PAD_START) && up(PAD_BACK));
        assert(key_event(0x300, KEY_W, 0));
    }
    OV.ok = OV.hudok = 1, SW.w = 2560;
    for (uint32_t t = 0x302; t <= 0x303; t++)
        assert(send(t, 0, 0, 0));
    for (uint32_t t = 0x656; t <= 0x659; t++)
        assert(send(t, 0, 0, 0));
    assert(key_event(0x300, KEY_W, 0));
    assert(!key_event(0x300, 74, 0) && OV.open);
    SW.w = 800, ov_pad_tick(), assert(!OV.open); // the window shrank with the menu up
    SW.w = 2560;
    assert(!key_event(0x300, 74, 0) && OV.open);
    // a held menu key repeats without closing it (SDL3's repeat flag is at byte 37)
    assert(!key_event(0x300, 74, 1) && OV.open);
    assert(!send(0x302, 0, 0, 0) && !send(0x303, 0, 0, 0));
    assert(!send(0x656, 0, 0, 0) && !send(0x657, 0, 0, 0) && send(0x658, 0, 0, 0) && !send(0x659, 0, 0, 0));
    assert(!key_event(0x300, KEY_W, 0));
    assert(!key_event(0x300, KEY_ESC, 0) && !OV.open);
    // still down once it closed: the repeats stay out of the game, the release reaches it
    assert(!key_event(0x300, KEY_ESC, 1) && !key_event(0x300, KEY_W, 1) && !key_event(0x300, 74, 1) && !OV.open);
    assert(key_event(0x301, KEY_ESC, 0));
    assert(key_event(0x300, KEY_ESC, 0) && key_event(0x300, KEY_ESC, 1));
}

int main(int argc, char **argv) {
    out = argc > 1 ? argv[1] : NULL;
    // no glyph is cut at the bottom of its cell: the descenders go 4 rows under the baseline, and "_" is all below it
    for (const char *c = "gjpqy"; *c; c++)
        assert(ink_bottom(*c) - ink_bottom('x') >= 4);
    assert(ink_bottom('_') > ink_bottom('x'));
    for (int g = 0; g < 95; g++) // nor at the top: the first row is spare in every glyph
        for (int x = 0; x < FONT_W; x++)
            assert(!font_alpha[g][x]);
    g_refresh_max = 165;
    OV.pix = calloc(OV_PW * OV_PHMAX, 4);
    OV.hud = calloc((size_t)HUD_W * HUD_H * HUD_SLOTS, 4);
    frames();
    SW.w = 2560, SW.h = 1440;
    FG.mult = 4, FG.state = 1, FG.in.mult_ok = 3;
    g_want_mult = 3, g_fps_limit = 60;
    pace_set(1);
    snprintf(OV.status, sizeof OV.status, "game 71 fps, shown 141 fps, XeSS 1280x720 -> 1920x1080");

    // ---- keyboard ----
    press(HOME);
    assert(OV.open && OV.sel == XESS && OV.tab == 0);
    int ph = OV.ph;
    press(DOWN), assert(OV.sel == SHARP && !g_sharpness); // off by default
    press(LEFT), assert(!g_sharpness);
    int was = saves;
    press(RIGHT), assert(g_sharpness == 5 && saves > was);
    press(ENTER), assert(g_sharpness == 5);
    for (int i = 0; i < 25; i++)
        press(RIGHT);
    assert(g_sharpness == 100); // stops at the ends
    press(LEFT), assert(g_sharpness == 95);
    for (int i = 0; i < 25; i++)
        press(LEFT);
    assert(!g_sharpness);
    LV.sr = 0, draw(), assert(!OV.rc[SHARP].tx1); // "needs XeSS on": no slider, and nothing changes it
    was = saves;
    press(RIGHT), press(LEFT), press(ENTER), assert(!g_sharpness && saves == was);
    click(SHARP, 288), assert(!g_sharpness && saves == was && OV.drag < 0);
    LV.sr = 1, draw();
    press(DOWN), assert(OV.sel == FGEN);
    press(DOWN), assert(OV.sel == LOWLAT && !g_low_latency);
    int n = saves;
    press(RIGHT), assert(g_low_latency == 1 && saves > n && g_want_mult == 3);
    press(RIGHT), assert(g_low_latency == 1);
    press(LEFT), assert(!g_low_latency);
    press(ENTER), assert(g_low_latency);
    press(ENTER), assert(!g_low_latency);
    press(UP), press(RIGHT), assert(g_want_mult == 4);
    press(RIGHT), assert(g_want_mult == 4); // stops at the ends
    for (int i = 0; i < 5; i++)
        press(LEFT);
    assert(g_want_mult == 1);
    g_want_mult = 3;
    press(DOWN), press(DOWN), assert(OV.sel == FPS);
    press(LEFT), assert(g_fps_limit == 59);
    press(RIGHT), assert(g_fps_limit == 60);
    press(DOWN), assert(OV.sel == PACE);
    press(RIGHT), press(RIGHT), assert(g_pace_mode == 2 && !g_pace_old);
    press(LEFT), press(LEFT), press(LEFT), assert(g_pace_mode == 0 && g_pace_old);
    press(ENTER), assert(g_pace_mode == 0);
    pace_set(1);
    press(DOWN), assert(OV.sel == VSYNC);
    n = saves;
    press(LEFT), assert(g_vsync == VS_GAME);
    for (int v = VS_ON; v < VS_N; v++)
        press(RIGHT), assert(g_vsync == v && saves > n);
    press(RIGHT), assert(g_vsync == VS_MAILBOX); // stops at the ends
    press(LEFT), assert(g_vsync == VS_RELAXED);
    press(ENTER), assert(g_vsync == VS_MAILBOX);
    press(ENTER), assert(g_vsync == VS_GAME); // goes round
    for (int v = 1; v <= VS_N; v++)
        press(ENTER), assert(g_vsync == v % VS_N);
    press(DOWN), assert(OV.sel == TABS); // wraps through the tab line
    press(LEFT), assert(OV.tab == 0);
    press(RIGHT), assert(OV.tab == 1 && OV.ph == ph);
    press(DOWN), assert(OV.sel == PERF);
    press(ENTER), assert(OV.perf == 1);
    press(LEFT), assert(OV.perf == 0);
    press(UP), press(UP), assert(OV.sel == E6);
    press(ENTER), assert(!(OV.el >> 6 & 1));
    press(ENTER), assert(OV.el == 0x7f);
    press(DOWN), press(RIGHT), press(RIGHT), assert(OV.tab == 2 && OV.ph == ph);
    press(DOWN), assert(OV.sel == UISC);
    press(DOWN), press(ENTER), assert(!g_hudcopy);
    press(ENTER), assert(g_hudcopy);
    press(DOWN), press(ENTER), assert(OV.rebind);
    press(ESC), assert(!OV.rebind && OV.key == 74 && OV.open);
    press(DOWN), press(ENTER), assert(OV.sel == PADKEY && OV.padbind);
    press(HOME), press(DOWN), press(ENTER), assert(OV.padbind && OV.open && OV.sel == PADKEY); // only Esc gets out
    press(ESC), assert(!OV.padbind && OV.open && OV.padkey == PAD_DEFAULT);
    press(RIGHT), press(LEFT), assert(!OV.padbind);
    click(PADKEY, 440), assert(OV.padbind);
    click(XESS, 100), click(TABS, 60), assert(LV.sr && OV.tab == 2 && OV.padbind);
    press(ESC);
    OV.sel = PADKEY;
    press(DOWN), assert(OV.sel == IHUD && !g_interp_hud);
    FG.hud = 1;
    n = saves, press(ENTER), assert(g_interp_hud == 1 && saves > n);
    press(LEFT), assert(!g_interp_hud);
    press(RIGHT), press(RIGHT), assert(g_interp_hud == 1);
    FG.hud = 0; // no HUD-less color: nothing to switch, and the saved value stays
    press(ENTER), press(LEFT), assert(g_interp_hud == 1);
    FG.hud = 1, press(ENTER), assert(!g_interp_hud);
    press(UP), press(UP), assert(OV.sel == KEY);
    press(UP), press(UP), press(UP), assert(OV.sel == TABS);
    press(UP), assert(OV.sel == RESET);
    n = LV.reset_n, press(ENTER), assert((int)LV.reset_n == n + 1);
    OV.tab = 0, press(UP), assert(OV.sel == VSYNC); // a selection left on another tab goes to the tab line first
    press(ESC), assert(!OV.open);
    press(HOME), assert(OV.open);

    // ---- mouse ----
    OV.sel = XESS, draw();
    for (int k = 0; k < 4; k++)
        cell(FGEN, k), assert(g_want_mult == k + 1 && OV.sel == FGEN);
    cell(FGEN, 2);
    click(FGEN, 60), assert(g_want_mult == 3); // on the name: only selects
    for (int k = 2; k >= 0; k--)
        cell(PACE, k), assert(g_pace_mode == k);
    cell(PACE, 1);
    for (int v = VS_N - 1; v >= 0; v--)
        cell(VSYNC, v), assert(g_vsync == v && OV.sel == VSYNC);
    cell(VSYNC, VS_OFF);
    ov_mouse(0x401, 1, OV_X + 40, OV_Y + OV.rc[VSYNC].y0 + 20); // on the name's line: only selects
    assert(g_vsync == VS_OFF && OV.sel == VSYNC);
    cell(VSYNC, VS_GAME);
    click(XESS, 100), assert(!LV.sr);
    draw(), assert(ov_us() == 1);
    n = g_want_mult, click(FGEN, 400), assert(g_want_mult == n); // unavailable: no cells to click
    click(XESS, 100), assert(LV.sr);
    click(LOWLAT, 400), assert(g_low_latency == 1 && g_want_mult == 3);
    click(LOWLAT, 60), assert(!g_low_latency);
    // Sharpness: live while dragged, saved on release
    n = saves;
    at(0x401, 1, SHARP, 240), assert(g_sharpness == 30 && saves == n && OV.sel == SHARP);
    at(0x400, 0, SHARP, 408), assert(g_sharpness == 100 && saves == n);
    at(0x400, 0, SHARP, 20), assert(g_sharpness == 0 && saves == n); // past the ends
    at(0x400, 0, SHARP, 460), assert(g_sharpness == 100);
    at(0x400, 0, FPS, 288), assert(g_sharpness == 50 && saves == n); // the pointer may leave the row
    at(0x402, 1, FPS, 288), assert(g_sharpness == 50 && saves == n + 1);
    at(0x400, 0, SHARP, 408), assert(g_sharpness == 50); // let go: moving does nothing
    n = saves;
    click(SHARP, 60), click(SHARP, 450), assert(g_sharpness == 50 && saves == n); // name and value only select
    at(0x401, 3, SHARP, 408), at(0x402, 3, SHARP, 408), assert(g_sharpness == 50); // the right button
    at(0x401, 1, SHARP, 168), assert(g_sharpness == 0);
    press(HOME), assert(!OV.open && saves == n);
    ov_release(), assert(saves == n + 1); // released after the menu closed (input_sdl.c)
    press(HOME), assert(OV.open);
    at(0x401, 1, FPS, 200);
    assert(g_fps_limit == 60); // applied only on release
    at(0x400, 0, FPS, 464), at(0x402, 1, FPS, 464);
    assert(g_fps_limit == 165);
    cell(TABS, 1), assert(OV.tab == 1);
    cell(TABS, 2), assert(OV.tab == 2);
    click(IHUD, 440), assert(g_interp_hud == 1);
    click(IHUD, 440), assert(!g_interp_hud);
    cell(TABS, 0), assert(OV.tab == 0 && OV.ph == ph);
    g_fps_limit = 60;

    // ---- the panel: the pointer's row, else the keyboard's; a key takes it back ----
    ov_mouse(0x400, 0, 0, 0); // off the menu
    OV.sel = XESS, draw();
    uint32_t *xess = panel_copy();
    OV.sel = PACE, draw();
    uint32_t *pace = panel_copy();
    at(0x400, 0, XESS, 40), assert(OV.hov == XESS && OV.sel == PACE);
    assert(same(xess));
    press(ENTER), assert(OV.hov == -1); // the pointer has not moved
    assert(same(pace));
    OV.hov = XESS, at(0x400, 0, FGEN, 700), assert(OV.hov == -1); // over the explanation: no row
    int before = g_want_mult;
    click(FGEN, 700), assert(g_want_mult == before && OV.sel == PACE);

    // ---- fits: one size in every state, on screen at every scale, with the HUD on either side ----
    OV.hh = 250;
    static const struct {
        int w, h, uis, scale;
    } k_fit[] = {{1280, 720, 2, 1},  {1280, 720, 0, 1},  {1600, 900, 2, 1},  {1920, 1080, 2, 2},
                 {1920, 1200, 2, 2}, {2560, 1440, 2, 2}, {2560, 1440, 4, 2}, {3840, 2160, 4, 4}};
    for (int i = 0; i < (int)(sizeof k_fit / sizeof *k_fit); i++)
        for (int hud = 0; hud < 2; hud++) {
            SW.w = k_fit[i].w, SW.h = k_fit[i].h, OV.uis = k_fit[i].uis, OV.perf = hud, draw();
            assert(OV.ph == ph && ov_us() == k_fit[i].scale); // the HUD never changes the scale
            assert(OV_X >= 0 && OV_X + OV_PW * ov_us() <= (int)SW.w && OV_Y + OV.ph * ov_us() <= (int)SW.h);
        }
    SW.w = 2560, SW.h = 1440, OV.uis = 0, OV.perf = 0;
    FG.state = -1, draw(), assert(OV.ph == ph);
    FG.state = 1;
    OV.tab = 0, draw(), assert(OV.rc[VSYNC].y1 <= 478); // the Main tab's last row ends above the footer
    for (int id = XESS; id <= TABS; id++) { // every row's explanation stays inside the panel
        OV.tab = id >= UISC && id < TABS ? 2 : id >= PERF && id < UISC ? 1 : 0;
        OV.sel = id, OV.hov = -1, draw();
    }
    OV.tab = 0, OV.sel = VSYNC, draw();
    uint32_t *now = panel_copy();
    vsync_waits = 1, draw(); // said only when the switch waits, and it fits too
    assert(!same(now));
    vsync_waits = 0, draw();
    now = panel_copy();
    vsync_na = 1u << VS_RELAXED, draw(); // another value cannot be had
    assert(!same(now));
    now = panel_copy();
    g_vsync = VS_RELAXED, draw(); // the one picked cannot: said differently
    assert(!same(now));
    for (vsync_waits = 0; vsync_waits < 2; vsync_waits++) // and every text fits, with every note it can carry
        for (vsync_na = 0; vsync_na < 1u << VS_N; vsync_na += 2)
            for (g_vsync = 0; g_vsync < VS_N; g_vsync++)
                draw();
    // a value that cannot be had can still be picked: its cell is not lit
    vsync_waits = 0, vsync_na = 1u << VS_RELAXED, g_vsync = VS_GAME;
    cell(VSYNC, VS_RELAXED), assert(g_vsync == VS_RELAXED);
    g_vsync = VS_GAME, vsync_na = 0;

    for (int mu = 1; mu <= 4; mu++) // the lag table, each multiplier's column lit
        g_want_mult = mu, OV.tab = 0, OV.sel = PACE, draw();
    g_want_mult = 3;

    // Interpolate Game HUD without HUD-less color: the row and the text say so
    OV.tab = 2, OV.sel = IHUD, draw();
    uint32_t *acts = panel_copy();
    FG.hud = 0, draw(), assert(!same(acts));
    FG.hud = 1;

    // ---- gamepad ----
    OV.uis = 0, OV.perf = 0;
    gamepad(0);
    gamepad(1);
    events(0);
    events(1);
    pad_options(0);
    pad_options(1);
    queries();
    OV.sdl3 = 0, OV.old = game_filter, OV.tab = 0, OV.sel = XESS;
    clk = 1000; // (the HUD's graph takes the frames of the last 4 s)
    g_fps_limit = 60;
    // ---- pictures ----
    ov_mouse(0x400, 0, 0, 0), OV.mouse = 0, OV.perf = 1;
    const int mult[2] = {1, 3};
    for (int m = 0; m < 2; m++) {
        char name[64];
        g_want_mult = mult[m], FG.in.mult_ok = mult[m];
#define SHOT(tab_, sel_, what)                                                                                         \
    (OV.tab = tab_, OV.sel = sel_, OV.hov = -1, snprintf(name, sizeof name, "%dx_%s", mult[m], what), shot(name))
        SHOT(0, PACE, "main_pacing");
        SHOT(0, VSYNC, "main_vsync");
        g_vsync = VS_MAILBOX, SHOT(0, VSYNC, "main_vsync_mailbox");
        vsync_na = 1u << VS_RELAXED, g_vsync = VS_OFF, SHOT(0, VSYNC, "main_vsync_no_relaxed");
        g_vsync = VS_RELAXED, SHOT(0, VSYNC, "main_vsync_unavailable");
        vsync_na = 0, vsync_waits = 1, SHOT(0, VSYNC, "main_vsync_waits");
        vsync_waits = 0, g_vsync = VS_GAME;
        SHOT(0, LOWLAT, "main_lowlatency");
        SHOT(0, FPS, "main_fpslock");
        SHOT(0, FGEN, "main_framegen");
        SHOT(0, XESS, "main_xess");
        SHOT(0, SHARP, "main_sharpness_off");
        g_sharpness = 30, SHOT(0, SHARP, "main_sharpness");
        g_sharpness = 0;
        SHOT(0, TABS, "main_tabs");
        SHOT(1, PERF, "hud");
        SHOT(1, E0 + 3, "hud_item");
        SHOT(2, HCOPY, "advanced");
    }
#undef SHOT
    g_want_mult = 3, FG.in.mult_ok = 3;
    if (out)
        hud_shots();
    toast();
    notice_shots();
    opaque_copy();
    scale_before_drawing();
    narrow_bar();
    screen_1080p();
    g_fps_limit = 0, OV.tab = 0, OV.sel = PACE, OV.hov = FGEN;
    shot("3x_main_mouse_over_framegen");
    OV.hov = -1, LV.sr = 0, OV.sel = FGEN, shot("xess_off");
    LV.sr = 1, OV.tab = 2, OV.sel = KEY, OV.rebind = 1, shot("advanced_key");
    OV.rebind = 0, OV.sel = PADKEY, shot("advanced_pad");
    OV.padbind = 1, shot("advanced_pad_capture");
    OV.padbind = 0, OV.sel = IHUD;
    g_interp_hud = 0, shot("advanced_interp_hud_off");
    g_interp_hud = 1, shot("advanced_interp_hud_on");
    FG.hud = 0, shot("advanced_interp_hud_no_effect");
    FG.hud = 1, g_interp_hud = 0;
    OV.sel = HWARN, shot("advanced_hud_warn");
    OV.open = 1, OV.mouse = 0, OV.hov = -1, OV.rebind = OV.padbind = 0;
    assert(!g_hud_warn);
    press(ENTER), assert(g_hud_warn == 1);
    press(LEFT), assert(!g_hud_warn);
    press(RIGHT), assert(g_hud_warn == 1);
    click(HWARN, 440), assert(!g_hud_warn);
    OV.tab = 1, OV.sel = TABS, shot("hud_tabs");
    // the bridge standing aside: the rows with nothing to act on show why, and no key or click changes them
    g_sr_off = "GPU/Mesa without XMX";
    LV.sr = 1, g_sharpness = 0, g_want_mult = 3, g_pace_mode = 1, g_interp_hud = 0, LV.reset_n = 0;
    OV.open = 1, OV.mouse = 0, OV.hov = -1, OV.rebind = OV.padbind = 0;
    int was_saves = saves;
    for (int t = 0; t < 3; t += 2) {
        OV.tab = t;
        int rows[2][7] = {{XESS, SHARP, FGEN, PACE, XESS, XESS, XESS}, {IHUD, HWARN, INV, AEXP, MVS, JIT, RESET}};
        for (int i = 0; i < 7; i++) {
            OV.sel = rows[t / 2][i], draw();
            assert(!OV.rc[OV.sel].steps && !OV.rc[OV.sel].tx1);
            press(RIGHT), press(LEFT), press(ENTER), click(OV.sel, 400);
        }
    }
    assert(LV.sr == 1 && !g_sharpness && g_want_mult == 3 && g_pace_mode == 1 && !g_interp_hud && LV.inv == -1 &&
           LV.autoexp == -1 && LV.mvs == 1 && LV.jit == 1 && !LV.reset_n && saves == was_saves);
    OV.tab = 0, OV.sel = XESS, shot("bridge_aside");
    OV.sel = VSYNC, draw(), press(RIGHT), assert(saves > was_saves); // the others still act
    g_sr_off = NULL;
    puts("menu: ok");
    return 0;
}
