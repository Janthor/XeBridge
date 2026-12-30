// T learned from two images, outside any game: the real hudmatch.c over made-up pairs, and over dumped frames when
// their folders are given. Built and run by test_hudmatch.py
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../src/layer/hudmatch.h"

// not assert(): abort() raises the desktop's crash notice
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #x);                                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

typedef struct {
    uint32_t w, h;
    uint32_t *scene, *fin;
} Pair;

static double ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// what the GPU copies out for one sample
static void take(const Pair *p, uint32_t sample, uint32_t *s) {
    for (int i = 0; i < HM_TILES; i++, s += HM_TILE) {
        uint32_t x, y;
        hm_tile(p->w, p->h, sample, i, &x, &y);
        CHECK(x >= HM_M && y >= HM_M && x + HM_N + HM_M <= p->w && y + HM_N + HM_M <= p->h);
        for (int j = 0; j < HM_N; j++)
            memcpy(s + j * HM_N, p->fin + (size_t)(y + j) * p->w + x, HM_N * 4);
        for (int j = 0; j < HM_SIDE; j++)
            memcpy(s + HM_N * HM_N + j * HM_SIDE, p->scene + (size_t)(y + j - HM_M) * p->w + x - HM_M, HM_SIDE * 4);
    }
}

// the pixels the pass would mark
static void mark(const Pair *p, const HmT *t, uint8_t *m) {
    for (int y = 0; y < (int)p->h; y++)
        for (int x = 0; x < (int)p->w; x++) {
            int sx = x - t->dx, sy = y - t->dy;
            uint32_t o, f = p->fin[(size_t)y * p->w + x];
            m[(size_t)y * p->w + x] = sx >= 0 && sy >= 0 && sx < (int)p->w && sy < (int)p->h &&
                                      hm_pixel(t, p->scene[(size_t)sy * p->w + sx], f, &o) &&
                                      !hm_sharpened(t, p->scene, p->w, sx, sy, p->w, p->h, f, o);
        }
}

// ---- made-up pairs ----
static uint32_t rnd(void) {
    static uint32_t s = 1;
    s ^= s << 13, s ^= s >> 17, s ^= s << 5;
    return s;
}
// textured colors: shapes of 16 pixels with finer detail on them, every level all over the screen
static void scene_make(uint32_t *img, int w, int h) {
    uint32_t big[3][64] = {{0}}, block[3] = {0};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (x % 16 == 0 && y % 16 == 0)
                for (int c = 0; c < 3; c++)
                    big[c][x / 16 % 64] = rnd() % 176;
            if (x % 3 == 0)
                for (int c = 0; c < 3; c++)
                    block[c] = rnd() % 80;
            uint32_t v = 0xff000000u;
            for (int c = 0; c < 3; c++)
                v |= (big[c][x / 16 % 64] + block[c]) << (8 * c);
            img[(size_t)y * w + x] = v;
        }
}
typedef struct {
    int perm[3], dx, dy, curve;
} Case;
static int curve(int on, int c, int v) {
    if (!on)
        return v;
    double g = c == 1 ? 1.3 : 1.18;
    return (int)(255 * pow(v / 255.0, g) + 0.5);
}
static uint8_t *g_ui; // where the made-up interface is
static void apply(const Pair *p, const Case *k) {
    int w = p->w, h = p->h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx = x - k->dx, sy = y - k->dy;
            sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
            sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
            uint32_t a = p->scene[(size_t)sy * w + sx], v = 0xff000000u;
            for (int c = 0; c < 3; c++)
                v |= (uint32_t)curve(k->curve, c, a >> (8 * k->perm[c]) & 255) << (8 * c);
            p->fin[(size_t)y * w + x] = v;
        }
    // interface over 5% of the screen: two bars and a corner of text-like noise
    memset(g_ui, 0, (size_t)w * h);
    const int r[3][4] = {{20, 20, w / 4, h / 12}, {w - w / 4 - 20, 20, w / 4, h / 12}, {20, h - 60, w / 10, h / 12}};
    for (int i = 0; i < 3; i++)
        for (int y = r[i][1]; y < r[i][1] + r[i][3]; y++)
            for (int x = r[i][0]; x < r[i][0] + r[i][2]; x++) {
                p->fin[(size_t)y * w + x] = 0xff000000u | (i == 2 ? rnd() & 0xffffff : 0x2030e0u + i * 0x40);
                g_ui[(size_t)y * w + x] = 1;
            }
}

static void made_up(void) {
    const Case cases[] = {
        {{2, 1, 0}, 0, 0, 0},  {{0, 1, 2}, -4, -3, 0}, {{0, 1, 2}, 0, 0, 1},
        {{2, 1, 0}, -4, -3, 1}, {{0, 1, 2}, 0, 0, 0},  {{1, 2, 0}, 7, -8, 1},
    };
    Pair p = {640, 360};
    size_t n = (size_t)p.w * p.h;
    p.scene = malloc(n * 4);
    p.fin = malloc(n * 4);
    g_ui = malloc(n);
    uint8_t *m = malloc(n);
    uint32_t *s = malloc(HM_WORDS * 4);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        const Case *k = &cases[i];
        scene_make(p.scene, p.w, p.h);
        apply(&p, k);
        HudMatch *h = hm_new(0);
        double t0 = ms();
        take(&p, 0, s);
        CHECK(hm_sample(h, s));
        double found = ms() - t0;
        for (int q = 1; q < 6; q++) {
            take(&p, q, s);
            CHECK(!hm_sample(h, s)); // the same T: not replaced
        }
        const HmT *t = hm_get(h);
        CHECK(t->valid && t->dx == k->dx && t->dy == k->dy && !memcmp(t->perm, k->perm, sizeof t->perm));
        for (int c = 0; c < 3; c++)
            for (int l = 0; l < 256; l++)
                if (t->lut[l] >> (24 + c) & 1)
                    CHECK(abs((int)(t->lut[l] >> (8 * c) & 255) - curve(k->curve, c, l)) <= 1);
        mark(&p, t, m);
        size_t ui = 0, hit = 0, wrong = 0;
        for (size_t q = 0; q < n; q++) {
            ui += g_ui[q];
            hit += g_ui[q] && m[q];
            wrong += !g_ui[q] && m[q];
        }
        printf("case %zu (perm %d%d%d, offset %+d,%+d, curve %d): found in %.0f ms, interface %.1f%% marked of it %.1f%%, "
               "scene marked %.3f%%\n",
               i, k->perm[0], k->perm[1], k->perm[2], k->dx, k->dy, k->curve, found, 100.0 * ui / n, 100.0 * hit / ui,
               100.0 * wrong / (n - ui));
        CHECK(100.0 * ui / n > 4.5 && hit > ui * 95 / 100 && wrong <= (n - ui) / 1000);

        // the game changes its last pass: T is replaced within two samples
        Case other = *k;
        other.curve = !other.curve;
        other.dx = k->dx ? 0 : 2;
        apply(&p, &other);
        take(&p, 6, s);
        int r = hm_sample(h, s);
        take(&p, 7, s);
        r |= hm_sample(h, s);
        CHECK(r && t->dx == other.dx);
        hm_free(h);
    }

    HudMatch *h = hm_new(0);
    scene_make(p.scene, p.w, p.h);
    scene_make(p.fin, p.w, p.h); // unrelated
    take(&p, 0, s);
    CHECK(!hm_sample(h, s) && !hm_get(h)->valid);
    for (size_t q = 0; q < n; q++) // black
        p.scene[q] = p.fin[q] = 0xff000000u;
    take(&p, 0, s);
    CHECK(!hm_sample(h, s) && !hm_get(h)->valid);
    for (int y = 0; y < (int)p.h; y++) // smooth: any offset fits
        for (int x = 0; x < (int)p.w; x++)
            p.scene[y * p.w + x] = p.fin[y * p.w + x] = 0xff000000u | (x * 255 / p.w) * 0x010101u;
    take(&p, 0, s);
    CHECK(!hm_sample(h, s) && !hm_get(h)->valid);
    // a frame that has nothing to do with the scene leaves a T already found alone
    scene_make(p.scene, p.w, p.h);
    apply(&p, &cases[3]);
    take(&p, 0, s);
    CHECK(hm_sample(h, s));
    HmT was = *hm_get(h);
    scene_make(p.fin, p.w, p.h);
    for (int q = 1; q < 5; q++) {
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
    }
    CHECK(!memcmp(&was, hm_get(h), sizeof was));
    hm_free(h);
    printf("unrelated, black and smooth pairs refused; an unrelated frame leaves T alone\n");
    free(p.scene), free(p.fin), free(g_ui), free(m), free(s);
}

// ---- the safety net ----
// A GPU that runs `lag` frames behind: frames 0-4 before there is a T, frames 20-29 with over 15% marked. reuse: now
// and then a frame takes the slot of the one before (a capture was skipped)
static void net_run(int lag, int reuse) {
    const uint32_t all = 1000;
    HmNet n = {0};
    uint32_t counts[HM_SLOTS] = {0}, value[HM_SLOTS] = {0};
    int rec[HM_SLOTS] = {-1, -1}, ran = -1, slot = 0, was = 0, changes[8], nch = 0, on = 0, off = 0;
    for (int i = 0; i < 60; i++) {
        slot = reuse && i % 7 == 3 ? slot : (slot + 1) % HM_SLOTS;
        ran = i - 1 - lag > ran ? i - 1 - lag : ran;
        ran = rec[slot] > ran ? rec[slot] : ran; // (a slot is recorded over once its frame has run, and all before it)
        int done[HM_SLOTS], turned;
        for (int s = 0; s < HM_SLOTS; s++) {
            done[s] = rec[s] >= 0 && rec[s] <= ran;
            if (done[s])
                counts[s] = value[s];
        }
        int known = i >= 5, changed = hm_net_frame(&n, slot, done, counts, all, known, 0, &turned);
        CHECK(changed == (n.composed != was)); // every change of kind marks its frame, and only those
        was = n.composed;
        if (changed) {
            CHECK(nch < 8);
            changes[nch++] = i;
        }
        on += turned > 0, off += turned < 0;
        rec[slot] = i;
        value[slot] = i >= 20 && i < 30 ? 151 : 150; // just over 15%, and just not
        CHECK(known || !n.composed);
    }
    // in once, out with the net, in again; no more
    CHECK(nch == 3 && on == 1 && off == 1 && n.composed);
    if (!reuse) // the counts of frames 5, 20 and 29+8 arrive a frame plus the lag later
        CHECK(changes[0] == 6 + lag && changes[1] == 21 + lag && changes[2] == 38 + lag);
    else
        CHECK(changes[1] > 20 && changes[1] <= 22 + lag && changes[2] >= 38 && changes[2] <= 39 + lag);
}
static void net(void) {
    for (int lag = 0; lag < HM_SLOTS; lag++)
        for (int reuse = 0; reuse < 2; reuse++)
            net_run(lag, reuse);
    // forced (a test's switch) and a count that never comes (a failed submit) change kinds like any other
    HmNet n = {0};
    uint32_t counts[HM_SLOTS] = {0};
    const int done[HM_SLOTS] = {1, 1}, never[HM_SLOTS] = {0, 0};
    int turned, changes = 0;
    for (int i = 0; i < 40; i++)
        changes += hm_net_frame(&n, i % HM_SLOTS, done, counts, 1000, 1, i >> 3 & 1, &turned);
    CHECK(changes == 5 && n.composed);
    n = (HmNet){0};
    hm_net_frame(&n, 0, never, counts, 1000, 0, 0, &turned);
    for (int i = 0; i < 10; i++)
        CHECK(!hm_net_frame(&n, i % HM_SLOTS, never, counts, 1000, 1, 0, &turned) && !n.composed);
    printf("safety net: in over 15%%, out after 8 good frames, one marked frame per change of kind\n");
}

// ---- what the user is told ----
static void states(void) {
    Pair p = {640, 360};
    size_t n = (size_t)p.w * p.h;
    p.scene = malloc(n * 4);
    p.fin = malloc(n * 4);
    g_ui = malloc(n);
    uint32_t *s = malloc(HM_WORDS * 4);
    HudMatch *h = hm_new(0);
    // black, loading (flat with a logo's worth of detail), a smooth gradient: never counted, however long they last
    for (int kind = 0; kind < 3; kind++) {
        for (int y = 0; y < (int)p.h; y++)
            for (int x = 0; x < (int)p.w; x++)
                p.scene[y * p.w + x] = p.fin[y * p.w + x] =
                    0xff000000u | (kind == 2 ? (x * 255 / p.w) * 0x010101u
                                             : kind && x < 64 && y < 64 ? rnd() & 0xffffff : 0);
        for (int q = 0; q < 2 * HM_MISSES; q++) {
            take(&p, q, s);
            CHECK(!hm_sample(h, s));
        }
        CHECK(!hm_missed(h));
    }
    // a textured scene and a final image that has nothing to do with it: told after HM_MISSES samples
    scene_make(p.scene, p.w, p.h);
    scene_make(p.fin, p.w, p.h);
    for (int q = 0; q < HM_MISSES; q++) {
        CHECK(!hm_missed(h));
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
    }
    CHECK(hm_missed(h));
    // and no longer once T is found
    apply(&p, &(Case){{2, 1, 0}, 0, 0, 1});
    take(&p, 0, s);
    CHECK(hm_sample(h, s) && !hm_missed(h));
    // separated: HM_HELD samples of a scene in a row T explains
    for (int q = 1; q <= HM_HELD; q++) {
        CHECK(!hm_held(h) && !hm_lost(h));
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
    }
    CHECK(hm_held(h) && !hm_lost(h));
    hm_free(h);
    // a wrong T that lasts an instant never gets there; then lost, which flat samples neither add to nor end
    h = hm_new(0);
    take(&p, 0, s);
    CHECK(hm_sample(h, s));
    for (int q = 1; q < HM_HELD / 2; q++) {
        take(&p, q, s);
        hm_sample(h, s);
    }
    CHECK(!hm_held(h));
    Pair other = {p.w, p.h, p.scene, malloc(n * 4)};
    scene_make(other.fin, p.w, p.h);
    for (int q = 0; q < HM_HELD; q++) {
        CHECK(!hm_held(h) && !hm_lost(h));
        take(&other, q, s);
        CHECK(!hm_sample(h, s));
    }
    CHECK(hm_lost(h) && !hm_held(h));
    memset(s, 0, HM_WORDS * 4); // black
    for (int q = 0; q < 2 * HM_HELD; q++)
        hm_sample(h, s);
    CHECK(hm_lost(h) && !hm_held(h));
    for (int q = 1; q <= HM_HELD; q++) { // and back
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
        CHECK(!hm_lost(h) && hm_held(h) == (q == HM_HELD));
    }
    free(other.fin);
    hm_free(h);

    // the net: a game whose T never holds is told after HM_BROKEN s; half a second each way is not "most of the time"
    HmWatch w = {0};
    int t = 0;
    while (!hm_watch(&w, 0.1, 1))
        CHECK(++t < 200);
    CHECK(t >= (int)(HM_BROKEN * 10) - 1);
    CHECK(hm_watch(&w, 0.1, 0)); // stays
    w = (HmWatch){0};
    for (t = 0; t < 600; t++)
        CHECK(!hm_watch(&w, 0.1, t / 5 % 3 == 0));

    // each state, and there and back: (why it cannot apply, missed, broken, lost, found, every)
    const char *unstable = "the HUD match is not stable";
    CHECK(!hm_why(NULL, 0, 0, 0, 0, 0));                      // separated, or still searching
    CHECK(!strcmp(hm_why(NULL, 1, 0, 0, 0, 0), ""));          // not found
    CHECK(!strcmp(hm_why("size", 0, 0, 0, 0, 0), "size"));    // does not apply
    CHECK(!strcmp(hm_why(NULL, 0, 1, 0, 0, 0), unstable));    // the net most of the time
    CHECK(!hm_why("size", 1, 1, 1, 1, 0));                    // found once: nothing more, whatever happens
    CHECK(!hm_why(NULL, 0, 1, 0, 1, 1));                      // every loss: found and holding
    CHECK(!strcmp(hm_why(NULL, 0, 0, 1, 1, 1), unstable));    // found and lost
    CHECK(!strcmp(hm_why(NULL, 1, 0, 0, 1, 1), ""));          // made again and not found
    CHECK(!strcmp(hm_why("size", 0, 0, 0, 1, 1), "size"));    // no longer applies

    // told after HM_SAY_MS of a state, over after as long without it: one that comes and goes is one episode
    HmSay y = {0};
    const double e = HM_SAY_MS;
    for (int i = 0; i < 20; i++) // passing states, however many
        CHECK(!hm_say(&y, 1 + i * 1000.0, i & 1 ? NULL : "a"));
    CHECK(!hm_say(&y, 1e5, "a") && !hm_say(&y, 1e5 + e - 1, "a"));
    CHECK(hm_say(&y, 1e5 + e, "a") && y.n == 1);
    for (int i = 0; i < 40; i++)
        CHECK(hm_say(&y, 1e5 + e + i * 500.0, i & 1 ? "a" : NULL) && y.n == 1);
    CHECK(hm_say(&y, 2e5, "a") && !hm_say(&y, 2e5 + e, NULL));
    CHECK(!hm_say(&y, 3e5, "b") && !strcmp(hm_say(&y, 3e5 + e, "b"), "b") && y.n == 2);
    printf("states: flat, black, loading and smooth samples never count; not found after %d, the net after %.0f s; "
           "separated or lost after %d samples in a row; told after %.0f s, one episode while it comes and goes\n",
           HM_MISSES, HM_BROKEN, HM_HELD, HM_SAY_MS / 1000);
    free(p.scene), free(p.fin), free(g_ui), free(s);
}

// ---- a float scene ----
// a B10G11R11 code's value, and the word of three codes (blue has one bit of mantissa less)
static double value_of(uint32_t c) { return c >> 6 ? ldexp(1 + (c & 63) / 64.0, (int)(c >> 6) - 15) : ldexp(c, -20); }
static uint32_t word_of(const uint32_t *c) { return c[0] | c[1] << 11 | (c[2] >> 1) << 22; }
static double srgb(double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1 / 2.4) - 0.055; }
// Longshot's kind of last pass: squared, then sRGB
static int last_pass(uint32_t code) {
    double v = value_of(code);
    return (int)(255 * srgb(v > 1 ? 1 : v * v) + 0.5);
}
static void float_made_up(void) {
    Pair p = {640, 360};
    size_t n = (size_t)p.w * p.h;
    p.scene = malloc(n * 4);
    p.fin = malloc(n * 4);
    g_ui = calloc(n, 1);
    uint8_t *m = malloc(n);
    uint32_t *s = malloc(HM_WORDS * 4), *sharp = malloc(n * 4);
    // shapes of 16 pixels with finer detail on them, from a few values between black and white, so that each is learned
    uint32_t pal[48], block[3] = {0}, fine[3] = {0}, big[3][64] = {{0}};
    for (int i = 0; i < 48; i++)
        pal[i] = (10 << 6) + i * ((15 << 6) - (10 << 6)) / 47 / 2 * 2;
    for (int y = 0; y < (int)p.h; y++)
        for (int x = 0; x < (int)p.w; x++) {
            if (x % 16 == 0 && y % 16 == 0)
                for (int c = 0; c < 3; c++)
                    big[c][x / 16] = rnd() % 36;
            if (x % 3 == 0)
                for (int c = 0; c < 3; c++)
                    fine[c] = rnd() % 12;
            for (int c = 0; c < 3; c++)
                block[c] = pal[big[c][x / 16] + fine[c]];
            p.scene[(size_t)y * p.w + x] = word_of(block);
            uint32_t v = 0xff000000u;
            for (int c = 0; c < 3; c++)
                v |= (uint32_t)last_pass(block[c]) << (8 * c);
            p.fin[(size_t)y * p.w + x] = v;
        }
    // the game's own sharpening after its upscaler: a cross of five, over the last pass' values
    memcpy(sharp, p.fin, n * 4);
    for (int y = 1; y < (int)p.h - 1; y++)
        for (int x = 1; x < (int)p.w - 1; x++) {
            size_t q = (size_t)y * p.w + x;
            uint32_t v = 0xff000000u;
            for (int c = 0; c < 3; c++) {
                int at = p.fin[q] >> (8 * c) & 255, around = 0;
                const size_t k[4] = {q - 1, q + 1, q - p.w, q + p.w};
                for (int i = 0; i < 4; i++)
                    around += p.fin[k[i]] >> (8 * c) & 255;
                int o = (int)floor(at + 0.015 * (4 * at - around) + 0.5); // at most 0.06 of the contrast
                v |= (uint32_t)(o < 0 ? 0 : o > 255 ? 255 : o) << (8 * c);
            }
            sharp[q] = v;
        }
    memcpy(p.fin, sharp, n * 4);
    for (int y = 20; y < 50; y++) // interface: a solid bar, over about 4%
        for (int x = 20; x < 20 + (int)p.w / 2; x++)
            p.fin[(size_t)y * p.w + x] = 0xff2030e0u, g_ui[(size_t)y * p.w + x] = 1;
    HudMatch *h = hm_new(1);
    take(&p, 0, s);
    CHECK(hm_sample(h, s));
    for (int q = 1; q < 6; q++) {
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
    }
    const HmT *t = hm_get(h);
    CHECK(t->flt && !t->dx && !t->dy && t->perm[0] == 0 && t->perm[2] == 2);
    for (int i = 0; i < 48; i++)
        for (int c = 0; c < 3; c++) {
            uint32_t code = c == 2 ? pal[i] & ~1u : pal[i];
            if (t->lut[code] >> (24 + c) & 1)
                CHECK(abs((int)(t->lut[code] >> (8 * c) & 255) - last_pass(code)) <= 6); // (sharpening pulls the extremes)
        }
    mark(&p, t, m);
    size_t ui = 0, hit = 0, wrong = 0, strict = 0;
    for (size_t q = 0; q < n; q++) {
        uint32_t o;
        ui += g_ui[q];
        hit += g_ui[q] && m[q];
        wrong += !g_ui[q] && m[q];
        strict += !g_ui[q] && hm_pixel(t, p.scene[q], p.fin[q], &o);
    }
    printf("float, sharpened: interface %.1f%% marked of it %.1f%%, scene marked %.3f%% (%.2f%% without the tolerance)\n",
           100.0 * ui / n, 100.0 * hit / ui, 100.0 * wrong / (n - ui), 100.0 * strict / (n - ui));
    CHECK(hit > ui * 97 / 100 && wrong <= (n - ui) / 500 && strict > (n - ui) / 200);
    hm_free(h);
    free(p.scene), free(p.fin), free(g_ui), free(m), free(s), free(sharp);
}

// ---- samples T cannot check ----
// codes, exponent by exponent: 1/64 to 1/4 (final 1 to 71), 1/64 to 3/128 (1 and 2: as good as black), 1/2 to 1 (137
// to 255)
#define MID 9 << 6, 13 << 6
#define DARK 9 << 6, 9 << 6 | 32
#define BRIGHT 14 << 6, 15 << 6
typedef struct {
    int lo, hi;
} Range;
// every `every`th row of pixels takes its codes from a, the others red and green from b and blue from c; final: the
// last pass over it, times dim / 100
static void paint(const Pair *p, Range a, Range b, Range c, int every, int dim) {
    for (size_t q = 0; q < (size_t)p->w * p->h; q++) {
        uint32_t code[3], v = 0xff000000u;
        for (int k = 0; k < 3; k++) {
            Range r = q / p->w % every == 0 ? a : k < 2 ? b : c;
            code[k] = (r.lo + rnd() % ((r.hi - r.lo) / 2) * 2); // (even: blue has a bit less)
            v |= (uint32_t)(last_pass(code[k]) * dim / 100) << (8 * k);
        }
        p->scene[q] = word_of(code);
        p->fin[q] = v;
    }
}
static void flat(const Pair *p, uint32_t color) {
    for (size_t q = 0; q < (size_t)p->w * p->h; q++)
        p->fin[q] = color;
}
static int seen(const HmT *t, int c, Range r) {
    int n = 0;
    for (int l = r.lo; l < r.hi; l += 2)
        n += t->lut[l] >> (24 + c) & 1;
    return n;
}
// the levels seen that are more than 8 from the last pass'
static int wrong_levels(const HmT *t) {
    int n = 0;
    for (int l = 0; l < HM_LEVELS; l++)
        for (int c = 0; c < 3; c++)
            n += t->lut[l] >> (24 + c) & 1 && abs((int)(t->lut[l] >> (8 * c) & 255) - last_pass(l)) > 8;
    return n;
}
// a learner that knows the MID levels
static HudMatch *mid_learner(Pair *p, uint32_t *s) {
    HudMatch *h = hm_new(1);
    paint(p, (Range){MID}, (Range){MID}, (Range){MID}, 1, 100);
    take(p, 0, s);
    CHECK(hm_sample(h, s) && !wrong_levels(hm_get(h)) && !seen(hm_get(h), 2, (Range){BRIGHT}));
    return h;
}
static void unchecked(void) {
    Pair p = {640, 360};
    size_t n = (size_t)p.w * p.h;
    p.scene = malloc(n * 4);
    p.fin = malloc(n * 4);
    uint32_t *s = malloc(HM_WORDS * 4);
    const Range mid = {MID}, dark = {DARK}, bright = {BRIGHT};

    // a flat screen over a bright scene: black as in a change of place, white, grey. No pixel has all three levels
    // known; then none has any; then a dark part of the scene agrees with a black screen
    const uint32_t colors[] = {0xff000000u, 0xffffffffu, 0xff808080u};
    for (int kind = 0; kind < 3; kind++)
        for (int i = 0; i < 3; i++) {
            if (kind == 2 && i)
                continue;
            HudMatch *h = mid_learner(&p, s);
            const HmT was = *hm_get(h);
            paint(&p, kind == 2 ? dark : bright, kind == 0 ? mid : bright, bright, kind == 2 ? 3 : 1, 100);
            flat(&p, colors[i]);
            for (int q = 1; q < 5; q++) {
                take(&p, q, s);
                CHECK(!hm_sample(h, s));
            }
            CHECK(!memcmp(&was, hm_get(h), sizeof was));
            hm_free(h);
        }

    // black over a scene that is mostly dark: nearly all of what T knows agrees, and still it is not taught
    HudMatch *h = mid_learner(&p, s);
    const HmT was = *hm_get(h);
    paint(&p, bright, dark, dark, 8, 100);
    const uint32_t known[3] = {12 << 6, 12 << 6, 12 << 6};
    for (size_t q = 0; q < n; q++)
        if (q / p.w % 20 == 1)
            p.scene[q] = word_of(known);
    flat(&p, 0xff000000u);
    take(&p, 1, s);
    CHECK(!hm_sample(h, s) && !memcmp(&was, hm_get(h), sizeof was));

    // half darkened, almost all of it levels not seen: nothing learned from it, and T is not replaced by one of the
    // darkened image after the black screen before it
    paint(&p, mid, bright, bright, 8, 100);
    flat(&p, 0xff000000u);
    take(&p, 2, s); // (one: two samples off T start a search)
    CHECK(!hm_sample(h, s));
    paint(&p, mid, bright, bright, 8, 50);
    take(&p, 4, s);
    CHECK(!hm_sample(h, s) && !memcmp(&was, hm_get(h), sizeof was));

    // the good scene with those levels, a tenth of it known ones: learned from the first sample
    paint(&p, mid, bright, bright, 10, 100);
    take(&p, 5, s);
    hm_sample(h, s);
    for (int c = 0; c < 3; c++)
        CHECK(seen(hm_get(h), c, bright) == 32);
    CHECK(!wrong_levels(hm_get(h)));
    hm_free(h);

    // what cannot be checked is not held against T either, nor for it: a scene of unseen levels with a textured final
    // that is nothing like them
    h = mid_learner(&p, s);
    for (int q = 1; q <= 2 * HM_HELD; q++) {
        paint(&p, bright, bright, bright, 1, 100);
        for (size_t i = 0; i < n; i++)
            p.fin[i] = 0xff000000u | (rnd() & 0xffffff);
        take(&p, q, s);
        CHECK(!hm_sample(h, s));
    }
    CHECK(!hm_held(h) && !hm_lost(h) && !seen(hm_get(h), 2, bright));
    hm_free(h);

    // a T found on a darkened image is replaced by the good samples after it
    h = hm_new(1);
    paint(&p, mid, bright, bright, 2, 60);
    take(&p, 0, s);
    CHECK(hm_sample(h, s) && wrong_levels(hm_get(h)));
    paint(&p, mid, bright, bright, 2, 100);
    take(&p, 1, s);
    int r = hm_sample(h, s);
    take(&p, 2, s);
    CHECK((r | hm_sample(h, s)) && !wrong_levels(hm_get(h)));
    hm_free(h);
    printf("unchecked: flat and half darkened screens teach nothing and judge nothing; new levels are learned from the "
           "first good sample; a wrong T is replaced\n");
    free(p.scene), free(p.fin), free(s);
}

// ---- a T that had held ----
// one sample of the MID scene, its final times dim / 100; 1: T was found, replaced or brought back
static int give(HudMatch *h, const Pair *p, uint32_t *s, int dim) {
    static uint32_t q = 100;
    paint(p, (Range){MID}, (Range){MID}, (Range){MID}, 1, dim);
    take(p, q++, s);
    return hm_sample(h, s);
}
static void fades(void) {
    Pair p = {640, 360};
    p.scene = malloc((size_t)p.w * p.h * 4);
    p.fin = malloc((size_t)p.w * p.h * 4);
    uint32_t *s = malloc(HM_WORDS * 4);
    HudMatch *h = mid_learner(&p, s);
    for (int q = 0; q < HM_HELD; q++)
        CHECK(!give(h, &p, s, 100));
    const HmT held = *hm_get(h);
    // a fade out, black, and on in: T is one of the darkened image, then of a darker one, and at the first sample of
    // the screen as it was the one that held is back
    CHECK(!give(h, &p, s, 60) && give(h, &p, s, 60));
    flat(&p, 0xff000000u);
    take(&p, 1, s);
    CHECK(!hm_sample(h, s));
    CHECK(!give(h, &p, s, 45) && give(h, &p, s, 45));
    CHECK(give(h, &p, s, 100) && !memcmp(&held, hm_get(h), sizeof held));
    CHECK(!give(h, &p, s, 100) && !wrong_levels(hm_get(h)));
    // a change that stays (the game's brightness) takes two samples, as ever, and once it has held so does its undoing
    CHECK(!give(h, &p, s, 130) && give(h, &p, s, 130));
    for (int q = 0; q < HM_HELD; q++)
        CHECK(!give(h, &p, s, 130));
    CHECK(!give(h, &p, s, 100) && give(h, &p, s, 100) && !wrong_levels(hm_get(h)));
    hm_free(h);
    // a T that never held (found while the screen was darkened) is not kept: nothing brings it back
    h = hm_new(1);
    CHECK(give(h, &p, s, 60));
    CHECK(!give(h, &p, s, 100) && give(h, &p, s, 100) && !wrong_levels(hm_get(h)));
    CHECK(!give(h, &p, s, 60));
    hm_free(h);
    printf("fades: a T that held is back at the first sample it explains; a change that stays replaces it in two\n");
    free(p.scene), free(p.fin), free(s);
}

// ---- dumped frames ----
static uint32_t *load(const char *dir, int id, const char *what, uint32_t w, uint32_t h, uint32_t pitch) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%d_%s.raw", dir, id, what);
    FILE *f = fopen(path, "rb");
    CHECK(f);
    uint32_t *img = malloc((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++) {
        CHECK(!fseek(f, (long)y * pitch, SEEK_SET) && fread(img + (size_t)y * w, 4, w, f) == w);
    }
    fclose(f);
    return img;
}

// T taken from every pixel of one frame, with the offset and order found: what it marks is the interface
static void oracle(const Pair *p, const HmT *t, HmT *o) {
    static uint32_t n[3][256][256];
    memset(n, 0, sizeof n);
    for (int y = 0; y < (int)p->h; y++)
        for (int x = 0; x < (int)p->w; x++) {
            int sx = x - t->dx, sy = y - t->dy;
            if (sx < 0 || sy < 0 || sx >= (int)p->w || sy >= (int)p->h)
                continue;
            for (int c = 0; c < 3; c++)
                n[c][p->scene[(size_t)sy * p->w + sx] >> (8 * t->perm[c]) & 255]
                 [p->fin[(size_t)y * p->w + x] >> (8 * c) & 255]++;
        }
    *o = *t;
    for (int l = 0; l < 256; l++) {
        o->lut[l] = 0;
        for (int c = 0; c < 3; c++) {
            uint64_t all = 0, run = 0;
            for (int v = 0; v < 256; v++)
                all += n[c][l][v];
            if (!all)
                continue;
            int v = 0;
            while ((run += n[c][l][v]) * 2 < all)
                v++;
            o->lut[l] |= (uint32_t)v << (8 * c) | 1u << (24 + c);
        }
    }
}

#define CLEAR 40
// where the game's HUD is, in the final image's pixels (--mask)
static int g_mask[8][4], g_masks;
static int masked(int x, int y) {
    for (int i = 0; i < g_masks; i++)
        if (x >= g_mask[i][0] && y >= g_mask[i][1] && x < g_mask[i][0] + g_mask[i][2] && y < g_mask[i][1] + g_mask[i][3])
            return 1;
    return 0;
}
static int g_keep, g_over; // g_over: frames of float scenes past the limit
static void dumped(const char *dir) {
    char path[1024], line[512];
    snprintf(path, sizeof path, "%s/meta.txt", dir);
    FILE *f = fopen(path, "r");
    CHECK(f);
    Pair p[16];
    int id[16], n = 0, flt = 0;
    while (n < 16 && fgets(line, sizeof line, f)) {
        int w, h, hf, hp, bf, bp;
        const char *rest = strstr(line, "width="); // (hudless-probe's dumps have two more fields before it)
        if (sscanf(line, "id=%d", &id[n]) != 1 || !rest ||
            sscanf(rest, "width=%d height=%d hudless_format=%d hudless_pitch=%d back_format=%d back_pitch=%d", &w, &h,
                   &hf, &hp, &bf, &bp) != 6)
            continue;
        flt = hf == 122; // B10G11R11
        p[n] = (Pair){w, h, load(dir, id[n], "hudless", w, h, hp), load(dir, id[n], "back", w, h, bp)};
        n++;
    }
    fclose(f);
    CHECK(n);
    printf("== %s: %d frames %ux%u\n", dir, n, p[0].w, p[0].h);
    // --keep: one learner over the folders from there on, as a game that goes from scene to scene
    static HudMatch *kept;
    HudMatch *m = g_keep && kept ? kept : hm_new(flt);
    uint32_t *s = malloc(HM_WORDS * 4);
    size_t px = (size_t)p[0].w * p[0].h;
    uint8_t *got = malloc(px), *ref = malloc(px);
    // one sample a frame, then around again as the tiles move: what the table has after 1, after all frames, and later
    for (int q = 0; q < 60; q++) {
        take(&p[q % n], q, s);
        double t0 = ms();
        int changed = hm_sample(m, s);
        const HmT *t = hm_get(m);
        if (changed) // (a float scene's levels: 1/8, 1/4, 1/2 and 3/4)
            printf("sample %d: T found in %.0f ms: channels %d%d%d, offset %+d,%+d, %u %u %u %u\n", q, ms() - t0,
                   t->perm[0], t->perm[1], t->perm[2], t->dx, t->dy, t->lut[flt ? 768 : 32] & 255,
                   t->lut[flt ? 832 : 64] & 255, t->lut[flt ? 896 : 128] & 255, t->lut[flt ? 928 : 192] & 255);
        if (q != 0 && q != n - 1 && q != 59)
            continue;
        if (!t->valid) { // too dark or too plain to start from
            printf("after %2d sample(s): no T from this scene alone\n", q + 1);
            continue;
        }
        if (flt) { // no oracle: the mask says where the interface is
            // b: the curve alone (HM_TOL, no tolerance for contrast). clear: of the mask's pixels more than CLEAR levels
            // off the curve, which only the interface is, how many are marked
            printf("after %2d sample(s), by frame: %% of the screen marked outside the mask / %% of the mask marked / by b "
                   "alone / %% of its clear interface marked:",
                   q + 1);
            for (int k = 0; k < n; k++) {
                mark(&p[k], t, got);
                size_t out = 0, in = 0, area = 0, b = 0, clear = 0, hit = 0;
                for (int y = 0; y < (int)p[k].h; y++)
                    for (int x = 0; x < (int)p[k].w; x++) {
                        size_t i = (size_t)y * p[k].w + x;
                        int inside = masked(x, y), is = got[i];
                        area += inside;
                        in += inside && is;
                        out += !inside && is;
                        if (!inside)
                            continue;
                        int sx = x - t->dx, sy = y - t->dy;
                        uint32_t o, f = p[k].fin[i];
                        if (sx < 0 || sy < 0 || sx >= (int)p[k].w || sy >= (int)p[k].h ||
                            !hm_pixel(t, p[k].scene[(size_t)sy * p[k].w + sx], f, &o))
                            continue;
                        b++;
                        int far = 0;
                        for (int c = 0; c < 3; c++)
                            far |= abs((int)(o >> (8 * c) & 255) - (int)(f >> (8 * c) & 255)) > CLEAR;
                        clear += far;
                        hit += far && is;
                    }
                printf(" %.3f/%.2f/%.2f/%.1f", 100.0 * out / px, area ? 100.0 * in / area : 0,
                       area ? 100.0 * b / area : 0, clear ? 100.0 * hit / clear : 0);
                if (q == 59 && out * 500 > px) // the limit: 0.2%
                    g_over++;
            }
            printf("\n");
            continue;
        }
        printf("after %2d sample(s), by frame, %% of the screen marked / of it outside the interface:", q + 1);
        for (int k = 0; k < n; k++) {
            HmT o;
            oracle(&p[k], t, &o);
            mark(&p[k], t, got);
            mark(&p[k], &o, ref);
            size_t all = 0, out = 0;
            for (size_t i = 0; i < px; i++)
                all += got[i], out += got[i] && !ref[i];
            printf(" %.3f/%.3f", 100.0 * all / px, 100.0 * out / px);
        }
        printf("\n");
    }
    for (int k = 0; k < n; k++)
        free(p[k].scene), free(p[k].fin);
    if (g_keep)
        kept = m;
    else
        hm_free(m);
    free(s), free(got), free(ref);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    made_up();
    net();
    states();
    float_made_up();
    unchecked();
    fades();
    for (int i = 1; i < argc; i++) {
        int *r = g_mask[g_masks];
        if (!strncmp(argv[i], "--mask=", 7)) {
            CHECK(g_masks < 8 && sscanf(argv[i] + 7, "%d,%d,%d,%d", r, r + 1, r + 2, r + 3) == 4);
            g_masks++;
        } else if (!strcmp(argv[i], "--no-mask"))
            g_masks = 0;
        else if (!strcmp(argv[i], "--keep"))
            g_keep = 1;
        else
            dumped(argv[i]);
    }
    CHECK(!g_over);
    printf("ALL OK\n");
    return 0;
}
