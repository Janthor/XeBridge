#include "common.h"
#include "xess.h"
#include "pacing.h"
#include "limiter.h"
#include "frametime.h"
#include "fg.h"
#include "swapchain.h"
#include "config.h"
#include "hud.h"
#include "overlay.h"
#include "hudpass.h"
#include "font.inc"

#define HUD_GH 64 /* a pacing graph's height (three labels fit along its axis) */
#define HUD_GX 58 /* ... and where its bars start (the labels are to the left) */
#define HUD_BARS 140
// scales: 0 is automatic (about one step per 720 lines of the screen), 1 to 4 are fixed
static int ov_auto(void) {
    int a = (int)SW.h / 720;
    return a < 1 ? 1 : a > 4 ? 4 : a;
}
int ov_ps(void) { return OV.pscl ? OV.pscl : ov_auto(); }
// "Upscaler: FSR3 -> XeSS" (the game's, then the one on screen), or just the game's with XeSS off
const char *ov_up(char *b, size_t n) {
    const char *in = g_up_in == 4 ? "FSR4" : g_up_in == 3 ? "FSR3" : g_up_in == 2 ? "FSR2" : g_up_in == 10 ? "DLSS" : NULL;
    if (!in)
        snprintf(b, n, "Upscaler: none seen yet");
    else if (LV.sr && !g_sr_off)
        snprintf(b, n, "Upscaler: %s -> XeSS", in);
    else
        snprintf(b, n, "Upscaler: %s", in);
    return b;
}
// ---- performance monitor: game and shown fps, 1% low, frame pacing graphs; drawn into a scratch RGBA (0xAABBGGRR) and
// alpha-blended by a compute shader ----
static uint32_t hud_px[HUD_W * HUD_H];
static int
    hud_sw = HUD_W,
    hud_sh = HUD_H; /* the picture being drawn: row stride and height (the top bar is wider and lower than the list) */
static void hud_text(int x, int y, const char *s, uint32_t rgb) {
    for (int pass = 0; pass < 2; pass++)
        for (const char *q = s, *e = s; *q; q++) {
            (void)e;
            int cx = x + (int)(q - s) * FONT_W, c = (unsigned char)*q;
            if (c < 32 || c > 126)
                continue;
            const unsigned char *g = font_alpha[c - 32];
            for (int o = pass ? 4 : 0; o < (pass ? 5 : 9); o++) {
                int ox = pass ? 0 : o % 3 - 1, oy = pass ? 0 : o / 3 - 1;
                if (!pass && !ox && !oy)
                    continue; /* black border: the glyph at the 8 neighbours first, then white on top */
                for (int j = 0; j < FONT_H; j++)
                    for (int i = 0; i < FONT_W; i++) {
                        unsigned a = g[j * FONT_W + i];
                        if (!a)
                            continue;
                        int px = cx + i + ox, py = y + j + oy;
                        if (px < 0 || py < 0 || px >= hud_sw || py >= hud_sh)
                            continue;
                        uint32_t d = hud_px[py * hud_sw + px], col = pass ? rgb : 0, r = 0xff000000u;
                        unsigned da = d >> 24, na = a > da ? a : da;
                        for (int sh = 0; sh < 24; sh += 8)
                            r |= (((col >> sh & 255) * a + (d >> sh & 255) * (255 - a)) / 255) << sh;
                        hud_px[py * hud_sw + px] = (r & 0x00ffffffu) | (na << 24);
                    }
            }
        }
}
static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
// the last intervals (ms, oldest first) of a timestamp ring; returns how many
static int hud_iv(volatile double *ts, volatile unsigned *np, double *iv, int max) {
    unsigned n = *np, m = n < TS_N ? n : TS_N;
    int k = 0;
    double now = now_ms();
    for (unsigned j = 1; j < m && k < max; j++) {
        double a = ts[(n - m + j) % TS_N], b = ts[(n - m + j - 1) % TS_N];
        if (now - a < 4000 && a > b)
            iv[k++] = a - b;
    }
    return k;
}
#define GRAPH_GREEN 0xff95d40cu
#define GRAPH_YELLOW 0xff56d7feu
#define GRAPH_RED 0xff5b54e5u
#define GRAPH_BG 0xff2d0c06u /* Intel Graphics Software's graph background */
// Green, yellow and red in OKLCH around the accent's chroma, their lightness far apart (.77, .89, .64) so that they
// differ for red-green colour blind eyes too: by how far a frame is from the median
static uint32_t graph_col(double v, double med) {
    double d = v > med ? v / med : med / v;
    return d < 1.25 ? GRAPH_GREEN : d < 1.6 ? GRAPH_YELLOW : GRAPH_RED;
}
// the plot's own opaque background: the colours keep their contrast over any scene
static void graph_back(int x, int y, int w, int h) {
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            hud_px[yy * hud_sw + xx] = GRAPH_BG;
}
// a frame pacing graph: the y axis is in ms, the top is the window's largest interval, the middle its mean and the
// bottom its smallest (two linear halves)
static void hud_graph(int x, int y, const double *iv, int k) {
    const int h = HUD_GH;
    int n = k < HUD_BARS ? k : HUD_BARS;
    if (n < 2)
        return;
    const double *w = iv + k - n;
    double mn = w[0], mx = w[0], sum = 0, s[HUD_BARS];
    for (int i = 0; i < n; i++) {
        if (w[i] < mn)
            mn = w[i];
        if (w[i] > mx)
            mx = w[i];
        sum += w[i];
        s[i] = w[i];
    }
    double mean = sum / n;
    qsort(s, n, sizeof *s, cmp_d);
    double med = s[n / 2];
    if (med < 0.5)
        med = 0.5;
    graph_back(x, y, HUD_BARS * 2, h);
    for (int i = 0; i < n; i++) {
        double v = w[i], f = mx - mn < 1e-6 ? 0.5
                             : v <= mean    ? (mean - mn < 1e-9 ? 0.5 : 0.5 * (v - mn) / (mean - mn))
                                            : (mx - mean < 1e-9 ? 0.5 : 0.5 + 0.5 * (v - mean) / (mx - mean));
        int bh = (int)(f * h + 0.5);
        if (bh < 1)
            bh = 1;
        if (bh > h)
            bh = h;
        uint32_t col = graph_col(v, med);
        for (int yy = 0; yy < bh; yy++)
            for (int xx = 0; xx < 2; xx++)
                hud_px[(y + h - 1 - yy) * HUD_W + x + (HUD_BARS - n + i) * 2 + xx] = col;
    }
    const uint32_t L = 0xa0ffffffu;
    const int ys[3] = {y, y + h / 2, y + h - 1};
    const double vs[3] = {mx, mean, mn};
    char t[16];
    for (int m = 0; m < 3; m++) {
        for (int xx = -3; xx < HUD_BARS * 2; xx++)
            if (x + xx >= 0)
                hud_px[ys[m] * HUD_W + x + xx] = L; /* the marker, and a line along the graph */
        snprintf(t, sizeof t, "%.1f", vs[m]);
        int ty = m == 0 ? y : m == 1 ? y + h / 2 - FONT_H / 2 : y + h - FONT_H;
        hud_text(x - 4 - (int)strlen(t) * FONT_W, ty, t, 0xffffffffu);
    }
    for (int yy = 0; yy < h; yy++)
        hud_px[(y + yy) * HUD_W + x - 1] = L; /* the axis */
}
const char *const k_pace[3] = {"Legacy", "Balanced", "Smooth"}; // by the value of g_pace_mode
void hud_info(char *a, size_t na, char *b,
              size_t nb) { /* the XeFG line (the real state, also in bypass) and the LowLat / cap / pacing line */
    int fg = FG.state == 1 && !fg_bypass();
    if (fg)
        snprintf(a, na, "XeFG %ux", mu_now());
    else
        snprintf(a, na, "%s", (FG.state > 0 || (FG.state == 0 && FG.ready)) && !LV.sr ? "XeSS off" : "XeFG off");
    char c[16];
    if (g_fps_limit > 0)
        snprintf(c, sizeof c, "%.0f", g_fps_limit);
    else
        snprintf(c, sizeof c, "off");
    snprintf(b, nb, "LowLat %s cap %s pace %s", g_low_latency ? "on" : "off", c, // (33 columns fit the list)
             fg                              ? k_pace[g_pace_mode]
             : g_fps_limit > 0 && g_pace_old ? k_pace[0]
                                             : "off");
}
// where the HUD's w x h pixels (already scaled) go: the anchor's corner or edge middle, 8 px from the screen's edge,
// never outside it
void hud_origin(int w, int h, int *x, int *y) {
    int c = OV.hpos % 3, r = OV.hpos / 3 % 2, m = 8, sw = (int)SW.w, sh = (int)SW.h;
    *x = c == 0 ? m : c == 1 ? (sw - w) / 2 : sw - w - m;
    *y = r ? sh - h - m : m;
    if (*x + w > sw)
        *x = sw - w;
    if (*y + h > sh)
        *y = sh - h;
    if (*x < 0)
        *x = 0;
    if (*y < 0)
        *y = 0;
}
#define HUD_BARW 1536
// the bar is drawn in the list's picture, and one slot of the opaque copy holds either at its scale
_Static_assert(HUD_BARW * (FONT_H + 6) <= HUD_W * HUD_H, "the top bar has to fit in the list's picture");
// a compact frametime strip for the top bar: one 2 px column per frame, height 0..2x the median, coloured by distance
// from the median like the list's graphs
#define BAR_GN 60
static void bar_graph(int x, int h, const double *iv, int k) {
    int n = k < BAR_GN ? k : BAR_GN;
    if (n < 2)
        return;
    const double *w = iv + k - n;
    double s[BAR_GN];
    memcpy(s, w, n * sizeof *s);
    qsort(s, n, sizeof *s, cmp_d);
    double med = s[n / 2];
    if (med < 0.5)
        med = 0.5;
    graph_back(x, 3, BAR_GN * 2, h);
    for (int i = 0; i < n; i++) {
        double v = w[i], f = v / (2 * med);
        int bh = (int)(f * h + 0.5);
        if (bh < 1)
            bh = 1;
        if (bh > h)
            bh = h;
        uint32_t col = graph_col(v, med);
        for (int yy = 0; yy < bh; yy++)
            for (int xx = 0; xx < 2; xx++)
                hud_px[(3 + h - 1 - yy) * hud_sw + x + (BAR_GN - n + i) * 2 + xx] = col;
    }
}
// the top bar: one line, the same fields as the list, as many as are enabled (graphs are list-only). Full width at the
// centre anchors, a compact strip at the corners. Returns the height.
static int hud_bar(unsigned el, double gfps, double gms, double sfps, double sms, double low, const double *gi, int gk,
                   const double *si, int sk) {
    struct {
        char t[40];
        uint32_t c;
    } f[8];
    int n = 0;
    const uint32_t W = 0xffffffffu, A = OV_ACCENT;
    char u[64];
    if (el & 1) {
        snprintf(f[n].t, sizeof f[n].t, "%s", ov_up(u, sizeof u));
        f[n++].c = A;
    }
    if (el >> 1 & 1) {
        snprintf(f[n].t, sizeof f[n].t, "Game %.0f fps %.1f ms", gfps, gms);
        f[n++].c = W;
    }
    if (el >> 2 & 1) {
        snprintf(f[n].t, sizeof f[n].t, "Shown %.0f fps %.1f ms", sfps, sms);
        f[n++].c = W;
    }
    if (el >> 3 & 1) {
        char b2[40];
        hud_info(f[n].t, sizeof f[n].t, b2, sizeof b2);
        f[n++].c = A;
        snprintf(f[n].t, sizeof f[n].t, "%s", b2);
        f[n++].c = A;
    }
    if (el >> 4 & 1) {
        snprintf(f[n].t, sizeof f[n].t, "1%% low %.0f", low);
        f[n++].c = A;
    }
    int ps = ov_ps(), lim = (int)SW.w / ps;
    if (lim > HUD_BARW)
        lim = HUD_BARW;
    int gr = (el >> 5 & 1) && sk > 1   ? 1
             : (el >> 6 & 1) && gk > 1 ? 2
                                       : 0; /* the strip shows the shown frames if that graph is on, else the game's */
    int tw = 12;
    for (int i = 0; i < n; i++)
        tw += (int)strlen(f[i].t) * FONT_W + (i ? 3 * FONT_W : 0); /* (" | " between items, none before the first) */
    if (gr)
        tw += (n ? 3 * FONT_W : 0) + BAR_GN * 2;
    int bw = OV.hpos % 3 == 1 ? lim : tw < lim ? tw : lim, bh = FONT_H + 6;
    hud_sw = bw;
    hud_sh = bh;
    OV.hw = bw;
    for (int i = 0; i < bw * bh; i++)
        hud_px[i] = 0xa0140e0eu;
    int x = 6;
    for (int i = 0; i < n; i++) {
        if (i) {
            hud_text(x, 3, " | ", 0xff909090u);
            x += 3 * FONT_W;
        }
        hud_text(x, 3, f[i].t, f[i].c);
        x += (int)strlen(f[i].t) * FONT_W;
    }
    if (gr) {
        if (n) {
            hud_text(x, 3, " | ", 0xff909090u);
            x += 3 * FONT_W;
        }
        if (x > bw - 6 - BAR_GN * 2) // a line longer than the screen: the graph stays, over the end of the text
            x = bw - 6 - BAR_GN * 2;
        if (gr == 1)
            bar_graph(x, FONT_H, si, sk);
        else
            bar_graph(x, FONT_H, gi, gk);
    }
    return bh;
}
// ---- the notice that the game's HUD is being interpolated: once per launch (or at every loss), in the HUD's place ----
#define NOTE_MS 3000.0
const char *hud_note(void) {
    static double until;
    static unsigned seen;
    static int told;
    const char *why = hp_notice();
    unsigned n = hp_notices();
    double t = now_ms();
    if (why && n != seen) {
        if (!told || g_hud_warn)
            until = t + NOTE_MS;
        seen = n;
        told = 1;
    }
    return why && t < until ? why : NULL;
}
static int note_draw(const char *why) { // returns the height
    const int lh = FONT_H + 1, h = 8 + (*why ? 4 : 3) * lh;
    for (int i = 0; i < HUD_W * h; i++)
        hud_px[i] = 0xa0140e0eu;
    hud_text(8, 4, "XeBridge", OV_ACCENT);
    hud_text(8, 4 + lh, "Game HUD not found: it is", GRAPH_YELLOW);
    hud_text(8, 4 + 2 * lh, "interpolated with the scene", GRAPH_YELLOW);
    if (*why)
        hud_text(8, 4 + 3 * lh, why, 0xffffffffu);
    return h;
}
void hud_draw(void) {
    const int lh = FONT_H + 1, gh = FONT_H + 2 + HUD_GH + 6;
    unsigned el = OV.el;
    int hh = 4 + ((el & 1) ? lh + 2 : 0) + ((el >> 1 & 1) ? lh : 0) + ((el >> 2 & 1) ? lh : 0) +
             ((el >> 3 & 1) ? 2 * lh : 0) + ((el >> 4 & 1) ? lh : 0) + ((el >> 5 & 1) ? gh : 0) +
             ((el >> 6 & 1) ? gh : 0);
    if (!(el & 0x7f))
        hh = 0;
    if (hh > HUD_H)
        hh = HUD_H;
    for (int i = 0; i < HUD_W * HUD_H; i++)
        hud_px[i] = i < HUD_W * hh ? 0xa0140e0eu : 0u; /* dark, ~63% opaque */
    double gi[TS_N], si[TS_N];
    int gk = hud_iv(g_gts, &g_gn, gi, TS_N), sk = hud_iv(g_sts, &g_sn, si, TS_N);
    double gfps = 0, sfps = 0, gms = 0, sms = 0;
    {
        double acc = 0;
        int n = 0;
        for (int i = gk - 1; i >= 0 && acc < 500; i--) {
            acc += gi[i];
            n++;
        }
        if (n) {
            gms = acc / n;
            gfps = 1000.0 / gms;
        }
    }
    {
        double acc = 0;
        int n = 0;
        for (int i = sk - 1; i >= 0 && acc < 500; i--) {
            acc += si[i];
            n++;
        }
        if (n) {
            sms = acc / n;
            sfps = 1000.0 / sms;
        }
    }
    double low = 0;
    if (sk > 8) {
        double t[TS_N];
        memcpy(t, si, sk * sizeof *t);
        qsort(t, sk, sizeof *t, cmp_d);
        int ix = (int)(sk * 0.99);
        if (ix >= sk)
            ix = sk - 1;
        low = 1000.0 / t[ix];
    }
    hud_sw = HUD_W;
    hud_sh = HUD_H;
    OV.hw = HUD_W;
    if (OV.note) {
        hh = note_draw(OV.note);
        goto pub;
    }
    if (OV.hfmt == 1 && (el & 0x7f)) {
        hh = hud_bar(el, gfps, gms, sfps, sms, low, gi, gk, si, sk);
        goto pub;
    }
    char l[64];
    int y = 4;
    const uint32_t W = 0xffffffffu, A = OV_ACCENT;
    if (el & 1) {
        hud_text(8, y, ov_up(l, sizeof l), A);
        y += lh + 2;
    }
    if (el >> 1 & 1) {
        snprintf(l, sizeof l, "Game  %6.1f fps %5.1f ms", gfps, gms);
        hud_text(8, y, l, W);
        y += lh;
    }
    if (el >> 2 & 1) {
        snprintf(l, sizeof l, "Shown %6.1f fps %5.1f ms", sfps, sms);
        hud_text(8, y, l, W);
        y += lh;
    }
    if (el >> 3 & 1) {
        char l2[64];
        hud_info(l, sizeof l, l2, sizeof l2);
        hud_text(8, y, l, A);
        y += lh;
        hud_text(8, y, l2, A);
        y += lh;
    }
    if (el >> 4 & 1) {
        snprintf(l, sizeof l, "1%% low %.0f fps", low);
        hud_text(8, y, l, A);
        y += lh;
    }
    if (el >> 5 & 1) {
        hud_text(8, y, "Frame pacing: shown", W);
        y += FONT_H + 2;
        hud_graph(HUD_GX, y, si, sk);
        y += HUD_GH + 6;
    }
    if (el >> 6 & 1) {
        hud_text(8, y, "Frame pacing: game", W);
        y += FONT_H + 2;
        hud_graph(HUD_GX, y, gi, gk);
    }
pub:
    /* a ring of slots: the GPU may still be reading the last picture while the next one is written */
    static unsigned hs;
    unsigned nx = (hs + 1) % HUD_SLOTS;
    memcpy(OV.hud + (size_t)nx * HUD_W * HUD_H, hud_px, sizeof hud_px);
    if (OV.hobp) { /* the copy path: the same picture, opaque (text is already blended into the panel's colour), scaled
                      in whole steps, in the swapchain's byte order */
        // the scale the buffer was made for: the menu can change ov_ps() in between, from the game's event thread
        int ps = OV.hps, hw = OV.hw, w = hw * ps, h = hh * ps;
        uint32_t *o = OV.hobp + nx * (OV.hslotb / 4);
        for (int y = 0; y < h; y++) {
            const uint32_t *srow = hud_px + (y / ps) * hw;
            uint32_t *orow = o + (size_t)y * w;
            for (int x = 0; x < w; x++) {
                uint32_t v = srow[x / ps];
                if (FG.sfmt == 44 || FG.sfmt == 50)
                    v = (v & 0xff00ff00u) | (v >> 16 & 255) | (v & 255) << 16;
                orow[x] = v | 0xff000000u;
            }
        }
        OV.hobw[nx] = w;
        OV.hobh[nx] = h;
    }
    OV.hh = hh;
    OV.hslot = hs = nx;
}
double ov_rate(volatile double *ts, volatile unsigned *np) { /* presents per second over the last half second */
    double iv[TS_N];
    int k = hud_iv(ts, np, iv, TS_N), n = 0;
    double acc = 0;
    for (int i = k - 1; i >= 0 && acc < 500; i--) {
        acc += iv[i];
        n++;
    }
    return n ? 1000.0 * n / acc : 0;
}
