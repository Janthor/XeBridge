#pragma once
#include <stddef.h>
#include <stdint.h>

// ---- T, the game's last pass after the upscaler, learned by comparing the two images. CPU only ----
// final(x, y)[c] = curve[c][scene(x - dx, y - dy)[perm[c]]], the final image's channels being the bytes as they sit in
// memory (the same for RGBA8 and BGRA8). The scene's level is its byte, or, for a float scene, the exponent and 6 bits
// of mantissa of its value; its words are then packed as B10G11R11
#define HM_N 32 // side of a tile of the final image
#define HM_M 8  // the largest offset searched: the scene's tile has this margin around the final's
#define HM_SIDE (HM_N + 2 * HM_M)
#define HM_TILES 96
#define HM_TILE (HM_N * HM_N + HM_SIDE * HM_SIDE) // words: the final's tile, then the scene's
#define HM_WORDS (HM_TILES * HM_TILE)             // one sample
#define HM_TOL 3                                  // levels: more than this from T(scene) is interface
#define HM_SLOTS 2                                // frames that can be on the GPU: FG_SLOTS
#define HM_LEVELS 2048                            // of a float scene's curve; an 8-bit one uses the first 256
#define HM_SHARP 16 // float: 1/this of the contrast around a pixel is tolerated
#define HM_MISSES 10                              // samples with a scene in them and no T: about 15 s of searching
#define HM_HELD 10                                // samples of a scene in a row T explains, or not: separated, or lost
#define HM_SAY_MS 3000.0                          // a state is told after this long of it, and over after this long without
#define HM_BROKEN 15.0                            // s with the safety net up, and more than composed

typedef struct {
    int valid, perm[3], dx, dy, flt; // flt: the scene is float
    uint32_t lut[HM_LEVELS];        // byte c: curve[c][level]; bit 24 + c: that level was seen
} HmT;

typedef struct HudMatch HudMatch;
HudMatch *hm_new(int flt); // flt: the scene's words are float ones
void hm_free(HudMatch *m);
// where tile i of sample number `sample` starts in the final image (w and h at least HM_SIDE)
void hm_tile(uint32_t w, uint32_t h, uint32_t sample, int i, uint32_t *x, uint32_t *y);
// takes one sample of HM_WORDS words; 1: T was found or replaced, or the one that had held is back
int hm_sample(HudMatch *m, const uint32_t *s);
const HmT *hm_get(const HudMatch *m);
// 1: no T after HM_MISSES samples that could have taught one (a flat or smooth image, black, loading: not counted)
int hm_missed(const HudMatch *m);
// 1: T explained the last HM_HELD samples of a scene (about 2 s): the HUD is separated. A wrong T does not get there: the
// samples that differ replace it after two
int hm_held(const HudMatch *m);
// 1: T explained none of the last HM_HELD samples of a scene
int hm_lost(const HudMatch *m);

// ---- what the user is told ----
typedef struct {
    double composed, net; // s
    int broken;           // the net was up most of the time: stays
} HmWatch;
// dt more seconds, with the safety net up or not; 1: T does not hold in this game
int hm_watch(HmWatch *w, double dt, int net);
// NULL: nothing to say. Otherwise the game's HUD is interpolated although nobody asked for that: the reason, "" none
// to give. na: why it cannot apply here. found: the HUD was separated once in this launch, so it is only told when the
// user asked for every loss (every), and then from lost
const char *hm_why(const char *na, int missed, int broken, int lost, int found, int every);

// what is said of a state that comes and goes: an episode begins after HM_SAY_MS of it and ends after HM_SAY_MS without,
// so one that flickers is one episode
typedef struct {
    const char *why;    // the state's last reason
    double since, last; // ms: the state began, and was last seen
    int on;             // in an episode
    unsigned n;         // episodes begun
} HmSay;
// why: the state now, NULL none. The episode's reason, NULL outside one
const char *hm_say(HmSay *s, double ms, const char *why);

// ---- the safety net: which image XeFG is given, decided from the counts of frames the GPU has already finished ----
// The final image while more than 15% of the screen was marked, and until 8 good frames after. A change between it and
// the composed one is a frame XeFG must be told about: it cannot interpolate across the two
typedef struct {
    int net, good, waiting;       // waiting: T is new and no frame has counted with it: the final image meanwhile
    int composed;                 // what the last frame was given
    uint64_t frame, at[HM_SLOTS]; // at: the frame whose count a slot holds, 0 none
    uint32_t marked;              // of the count that last turned the net on or off
    uint32_t last;                // of the newest count read
} HmNet;
// One frame about to be recorded into `slot`. done[s]: what slot s last got has run, so counts[s] can be read. known:
// there is a T, and this frame counts with it. Sets n->composed and returns 1 when it differs from the frame before.
// *turned: 1 the net went on, -1 off
int hm_net_frame(HmNet *n, int slot, const int done[HM_SLOTS], const volatile uint32_t counts[HM_SLOTS], uint32_t all,
                 int known, int forced, int *turned);

static inline uint32_t hm_level(int flt, uint32_t scene, int c) {
    if (!flt)
        return scene >> (8 * c) & 255;
    return c == 2 ? scene >> 22 << 1 : scene >> (11 * c) & (HM_LEVELS - 1);
}

// one pixel, as hud.comp judges it: 1 when it is interface. *t_scene gets T(scene) with final's fourth byte. A level
// not seen yet is never interface
static inline int hm_pixel(const HmT *t, uint32_t scene, uint32_t final, uint32_t *t_scene) {
    uint32_t v = final & 0xff000000u;
    int off = 0, known = 1;
    for (int c = 0; c < 3; c++) {
        uint32_t e = t->lut[hm_level(t->flt, scene, t->perm[c])], o = e >> (8 * c) & 255;
        int d = (int)o - (int)(final >> (8 * c) & 255);
        known &= (int)(e >> (24 + c) & 1);
        off |= d > HM_TOL || d < -HM_TOL;
        v |= o << (8 * c);
    }
    *t_scene = v;
    return known && off;
}

// A float scene's last pass may be followed by the game's own sharpening, which no curve explains: it moves a pixel by a
// part of the contrast around it. 1: that explains how far final is from t_scene, hm_pixel's T(scene), and the pixel is
// not interface. The contrast is of T(scene) in the 3x3 around (x, y) of the w x h scene, whose rows are stride words
// apart: the interface's own contrast must not excuse it
static inline int hm_sharpened(const HmT *t, const uint32_t *scene, size_t stride, int x, int y, int w, int h,
                               uint32_t final, uint32_t t_scene) {
    if (!t->flt)
        return 0;
    int lo[3] = {255, 255, 255}, hi[3] = {0}, range = 0, off = 0;
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) {
            int nx = x + i < 0 ? 0 : x + i >= w ? w - 1 : x + i, ny = y + j < 0 ? 0 : y + j >= h ? h - 1 : y + j;
            uint32_t a = scene[(size_t)ny * stride + nx];
            for (int c = 0; c < 3; c++) {
                uint32_t e = t->lut[hm_level(1, a, t->perm[c])];
                int o = e >> (8 * c) & 255;
                if (!(e >> (24 + c) & 1))
                    continue;
                lo[c] = o < lo[c] ? o : lo[c];
                hi[c] = o > hi[c] ? o : hi[c];
            }
        }
    for (int c = 0; c < 3; c++) {
        int d = (int)(t_scene >> (8 * c) & 255) - (int)(final >> (8 * c) & 255);
        off = d > off ? d : -d > off ? -d : off;
        range = hi[c] - lo[c] > range ? hi[c] - lo[c] : range;
    }
    return off * HM_SHARP <= HM_TOL * HM_SHARP + range;
}
