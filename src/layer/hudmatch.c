#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "hudmatch.h"

#define POINTS (HM_TILES * (HM_N / 2) * (HM_N / 2)) // the search looks at every second pixel of a tile, on both axes
#define NOFF (2 * HM_M + 1)
#define FIT 0.85  // of the points, per channel: less is not a per-pixel T
#define BAD 0.08  // of a sample off the current T: look for another
#define TAKE 0.15 // of a sample off it: too much of it is not scene to learn curves from
#define SEEN 4    // samples of a level before its value is believed
// a fade (to black, to white) agrees with T at the far ends of the range: agreement there is no evidence
#define EDGE (4 * HM_TOL)
#define CHECKED (HM_TILES * HM_N * HM_N / 100) // pixels of evidence: less, and the sample cannot be checked
#define AGE 64    // samples between halvings of the counts, so that old ones stop weighing

struct HudMatch {
    HmT t;
    int flt, levels; // of the scene
    int fails, added, misses;
    int good, bad; // samples of a scene in a row T explained, or did not
    uint32_t scene[POINTS], fin[POINTS]; // the search's, at one offset
    uint32_t *hist, *fresh;              // [(channel * levels + scene level) * 256 + final level]
    // a T that held (hm_held) is kept while the one that replaced it has not: the screen may only be fading
    int proven; // t held once
    HmT old;    // valid: kept, with its counts in kept
    uint32_t *kept;
};

static size_t bins(const HudMatch *m) { return (size_t)3 * m->levels * 256; }
HudMatch *hm_new(int flt) {
    HudMatch *m = calloc(1, sizeof *m);
    if (!m)
        return NULL;
    m->flt = flt;
    m->levels = flt ? HM_LEVELS : 256;
    m->hist = calloc(bins(m), sizeof *m->hist);
    m->fresh = calloc(bins(m), sizeof *m->fresh);
    m->kept = calloc(bins(m), sizeof *m->kept);
    if (!m->hist || !m->fresh || !m->kept)
        hm_free(m), m = NULL;
    return m;
}
void hm_free(HudMatch *m) {
    if (!m)
        return;
    free(m->hist);
    free(m->fresh);
    free(m->kept);
    free(m);
}
const HmT *hm_get(const HudMatch *m) { return &m->t; }
int hm_missed(const HudMatch *m) { return !m->t.valid && m->misses >= HM_MISSES; }
int hm_held(const HudMatch *m) { return m->good >= HM_HELD; }
int hm_lost(const HudMatch *m) { return m->bad >= HM_HELD; }

int hm_watch(HmWatch *w, double dt, int net) {
    *(net ? &w->net : &w->composed) += dt;
    if (w->net >= HM_BROKEN && w->net > w->composed)
        w->broken = 1; // (stays until T proves itself: the line must not come and go)
    return w->broken;
}

const char *hm_why(const char *na, int missed, int broken, int lost, int found, int every) {
    if (found && !every)
        return NULL;
    return na ? na : (found ? lost : broken) ? "the HUD match is not stable" : missed ? "" : NULL;
}

const char *hm_say(HmSay *s, double ms, const char *why) {
    if (why) {
        s->why = why;
        s->last = ms;
        if (!s->since)
            s->since = ms;
        if (!s->on && ms - s->since >= HM_SAY_MS)
            s->on = 1, s->n++;
    } else if (!s->on || ms - s->last >= HM_SAY_MS) {
        s->on = 0;
        s->since = 0;
    }
    return s->on ? s->why : NULL;
}

void hm_tile(uint32_t w, uint32_t h, uint32_t sample, int i, uint32_t *x, uint32_t *y) {
    // a 12x8 grid of cells, each tile moving inside its own from sample to sample: in time they cover the screen
    double fx = fmod(sample * 0.6180339887 + i * 0.3819660113, 1.0),
           fy = fmod(sample * 0.7548776662 + i * 0.5698402910, 1.0);
    *x = HM_M + (uint32_t)((i % 12 + fx) * (w - HM_SIDE) / 12);
    *y = HM_M + (uint32_t)((i / 12 + fy) * (h - HM_SIDE) / (HM_TILES / 12));
}

static uint32_t scene_at(const uint32_t *tile, int x, int y, int dx, int dy) {
    return tile[HM_N * HM_N + (y - dy + HM_M) * HM_SIDE + (x - dx + HM_M)];
}

// for each final channel and each scene channel, the points one curve (a value per scene level) explains at this offset
static void fit(HudMatch *m, const uint32_t *s, int dx, int dy, int inl[3][3]) {
    uint32_t *scene = m->scene, *fin = m->fin;
    int p = 0;
    for (int i = 0; i < HM_TILES; i++) {
        const uint32_t *tile = s + (size_t)i * HM_TILE;
        for (int y = 0; y < HM_N; y += 2)
            for (int x = 0; x < HM_N; x += 2, p++) {
                scene[p] = scene_at(tile, x, y, dx, dy);
                fin[p] = tile[y * HM_N + x];
            }
    }
    const int flt = m->flt, levels = m->levels; // (locals: read once, not once a point)
    for (int from = 0; from < 3; from++) {
        // (padded: rows a multiple of 4096 bytes apart take each other's cache lines, and the search was twice as slow)
        float mean[3][HM_LEVELS + 32], sum[3][HM_LEVELS + 32];
        int n[3][HM_LEVELS + 32];
        for (int pass = 0; pass < 3; pass++) { // the mean; the mean without what is far from it; the count of the near
            for (int c = 0; c < 3; c++) {
                memset(sum[c], 0, levels * sizeof **sum);
                memset(n[c], 0, levels * sizeof **n);
            }
            for (p = 0; p < POINTS; p++) {
                int l = hm_level(flt, scene[p], from);
                for (int c = 0; c < 3; c++) {
                    float v = fin[p] >> (8 * c) & 255;
                    if (pass && fabsf(v - mean[c][l]) > (pass == 1 ? 12 : HM_TOL))
                        continue;
                    sum[c][l] += v;
                    n[c][l]++;
                }
            }
            if (pass < 2)
                for (int c = 0; c < 3; c++)
                    for (int l = 0; l < levels; l++)
                        if (n[c][l])
                            mean[c][l] = sum[c][l] / n[c][l];
        }
        for (int c = 0; c < 3; c++) {
            inl[c][from] = 0;
            for (int l = 0; l < levels; l++)
                inl[c][from] += n[c][l];
        }
    }
}

// a flat image, or a scene with a handful of levels, fits any T: it teaches nothing
static int telling(const uint32_t *s, int flt, const int *perm) {
    for (int c = 0; c < 3; c++) {
        int fin[256] = {0}, scene[HM_LEVELS] = {0}, levels = 0, most = 0;
        for (int i = 0; i < HM_TILES; i++) {
            const uint32_t *tile = s + (size_t)i * HM_TILE;
            for (int k = 0; k < HM_N * HM_N; k++) {
                fin[tile[k] >> (8 * c) & 255]++;
                scene[hm_level(flt, scene_at(tile, k % HM_N, k / HM_N, 0, 0), perm[c])]++;
            }
        }
        for (int l = 0, run = 0; l < 256; l++) { // the most one constant explains
            run += fin[l] - (l > 2 * HM_TOL ? fin[l - 2 * HM_TOL - 1] : 0);
            most = run > most ? run : most;
        }
        for (int l = 0; l < HM_LEVELS; l++)
            levels += scene[l] > 0;
        if (levels < 24 || most > HM_TILES * HM_N * HM_N * 6 / 10)
            return 0;
    }
    return 1;
}

// channel order and offset: 1 found, -1 nothing explains a sample with a scene in it, 0 the sample cannot tell
static int search(HudMatch *m, const uint32_t *s, HmT *t) {
    static const int P[6][3] = {{0, 1, 2}, {2, 1, 0}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}};
    int score[NOFF][NOFF], best = -1, bx = 0, by = 0, bp = 0, chan[3] = {0};
    for (int dy = -HM_M; dy <= HM_M; dy++)
        for (int dx = -HM_M; dx <= HM_M; dx++) {
            int inl[3][3], top = -1, tp = 0;
            fit(m, s, dx, dy, inl);
            for (int k = 0; k < 6; k++) {
                int v = inl[0][P[k][0]] + inl[1][P[k][1]] + inl[2][P[k][2]];
                if (v > top)
                    top = v, tp = k;
            }
            score[dy + HM_M][dx + HM_M] = top;
            if (top > best || (top == best && abs(dx) + abs(dy) < abs(bx) + abs(by))) {
                best = top, bx = dx, by = dy, bp = tp;
                for (int c = 0; c < 3; c++)
                    chan[c] = inl[c][P[tp][c]];
            }
        }
    for (int c = 0; c < 3; c++)
        if (chan[c] < POINTS * FIT)
            return telling(s, m->flt, P[0]) ? -1 : 0;
    // smooth content fits its neighbours as well: the offset would be a guess
    for (int y = 0; y < NOFF; y++)
        for (int x = 0; x < NOFF; x++)
            if ((x != bx + HM_M || y != by + HM_M) && score[y][x] > best - POINTS * 3 / 100)
                return 0;
    if (!telling(s, m->flt, P[bp]))
        return 0;
    memcpy(t->perm, P[bp], sizeof t->perm);
    t->dx = bx;
    t->dy = by;
    t->flt = m->flt;
    return 1;
}

static void add(const HudMatch *m, uint32_t *hist, const HmT *t, const uint32_t *s) {
    for (int i = 0; i < HM_TILES; i++) {
        const uint32_t *tile = s + (size_t)i * HM_TILE;
        for (int y = 0; y < HM_N; y++)
            for (int x = 0; x < HM_N; x++) {
                uint32_t a = scene_at(tile, x, y, t->dx, t->dy), b = tile[y * HM_N + x];
                for (int c = 0; c < 3; c++)
                    hist[(size_t)(c * m->levels + hm_level(m->flt, a, t->perm[c])) * 256 + (b >> (8 * c) & 255)]++;
            }
    }
}

// each level's median: the interface on top of some of its pixels does not pull it
static void build(const HudMatch *m, const uint32_t *hist, HmT *t) {
    for (int l = 0; l < m->levels; l++) {
        t->lut[l] = 0;
        for (int c = 0; c < 3; c++) {
            const uint32_t *n = hist + (size_t)(c * m->levels + l) * 256;
            uint64_t all = 0, run = 0;
            for (int v = 0; v < 256; v++)
                all += n[v];
            if (all < SEEN)
                continue;
            int v = 0;
            while ((run += n[v]) * 2 < all)
                v++;
            t->lut[l] |= (uint32_t)v << (8 * c) | 1u << (24 + c);
        }
    }
    t->valid = 1;
}

typedef struct {
    double off; // the share of the pixels with a level T knows that are off it
    int checked; // there is evidence to judge T by: a sample without it says nothing
    int holds;   // and it speaks for T: the sample can teach
} Check;

// A pixel is judged by whichever of its channels has a known level: waiting for all three would pass a black screen
// over a bright scene, whose levels are only partly seen
static Check check(const HmT *t, const uint32_t *s) {
    long off = 0, known = 0, sure = 0;
    for (int i = 0; i < HM_TILES; i++) {
        const uint32_t *tile = s + (size_t)i * HM_TILE;
        for (int y = 0; y < HM_N; y++)
            for (int x = 0; x < HM_N; x++) {
                uint32_t a = scene_at(tile, x, y, t->dx, t->dy), f = tile[y * HM_N + x];
                uint32_t want = f; // T(scene), and final itself where T does not know
                int seen = 0, differs = 0, middle = 0;
                for (int c = 0; c < 3; c++) {
                    uint32_t e = t->lut[hm_level(t->flt, a, t->perm[c])];
                    if (!(e >> (24 + c) & 1))
                        continue;
                    int v = e >> (8 * c) & 255, d = v - (int)(f >> (8 * c) & 255);
                    want = (want & ~(255u << (8 * c))) | (uint32_t)v << (8 * c);
                    seen = 1;
                    differs |= d > HM_TOL || d < -HM_TOL;
                    middle |= v > EDGE && v < 255 - EDGE;
                }
                known += seen;
                if (!differs)
                    sure += middle;
                else
                    off += !hm_sharpened(t, tile + HM_N * HM_N, HM_SIDE, x - t->dx + HM_M, y - t->dy + HM_M, HM_SIDE,
                                         HM_SIDE, f, want);
            }
    }
    // shortcut: a fade of a tenth or so still agrees on the dim levels and can teach the bright ones it has that T has
    // not seen. Judge by level neighbourhoods if that is ever seen
    Check r = {known ? (double)off / known : 0, off + sure >= CHECKED, 0};
    r.holds = r.checked && off <= TAKE * (off + sure);
    return r;
}

static void swap_counts(HudMatch *m) {
    uint32_t *h = m->hist;
    m->hist = m->kept;
    m->kept = h;
}

int hm_sample(HudMatch *m, const uint32_t *s) {
    HmT n = {0};
    if (!m->t.valid) {
        int r = search(m, s, &n);
        if (r <= 0) {
            if (r < 0 && m->misses < HM_MISSES)
                m->misses++;
            return 0;
        }
        memset(m->hist, 0, bins(m) * sizeof *m->hist);
        add(m, m->hist, &n, s);
        build(m, m->hist, &n);
        m->t = n;
        m->added = 1;
        m->good = m->bad = 0;
        return 1;
    }
    const Check now = check(&m->t, s);
    if (!now.checked) // (a scene with no level in common with T waits for one that has)
        return 0;
    double bad = now.off;
    const int tells = telling(s, m->flt, m->t.perm);
    if (tells && m->old.valid) { // back at the first sample the kept one explains clearly better
        const Check was = check(&m->old, s);
        if (was.holds && was.off <= BAD && was.off < bad / 2) {
            swap_counts(m);
            m->t = m->old;
            m->old.valid = 0;
            m->proven = 1;
            m->fails = m->good = m->bad = 0;
            return 1;
        }
    }
    if (tells) { // (flat, black, loading: neither)
        int *run = bad <= TAKE ? &m->good : &m->bad;
        *(bad <= TAKE ? &m->bad : &m->good) = 0;
        *run += *run < HM_HELD;
        if (m->good >= HM_HELD)
            m->proven = 1, m->old.valid = 0;
    }
    if (bad <= BAD)
        m->fails = 0;
    // (a black screen between two places must not count: the fade out of it would then replace T with a darkened one)
    else if (tells && ++m->fails >= 2) {
        m->fails = 0; // (a search takes a while: one for two bad samples)
        if (search(m, s, &n) > 0) {
            memset(m->fresh, 0, bins(m) * sizeof *m->fresh);
            add(m, m->fresh, &n, s);
            build(m, m->fresh, &n);
            // replaced only by one far better: a large menu leaves T as it is, and so does this
            if (check(&n, s).off < bad / 2) {
                if (m->proven) { // (a second replacement in a fade leaves the one kept)
                    swap_counts(m);
                    m->old = m->t;
                    m->proven = 0;
                }
                memcpy(m->hist, m->fresh, bins(m) * sizeof *m->hist);
                m->t = n;
                m->added = 1;
                m->good = m->bad = 0;
                return 1;
            }
        }
    }
    if (now.holds) {
        if (++m->added % AGE == 0)
            for (size_t i = 0; i < bins(m); i++)
                m->hist[i] = (m->hist[i] + 1) / 2;
        add(m, m->hist, &m->t, s);
        build(m, m->hist, &m->t);
    }
    return 0;
}

int hm_net_frame(HmNet *n, int slot, const int done[HM_SLOTS], const volatile uint32_t counts[HM_SLOTS], uint32_t all,
                 int known, int forced, int *turned) {
    *turned = 0;
    for (;;) { // the counts that are there, oldest first
        int s = -1;
        for (int i = 0; i < HM_SLOTS; i++)
            if (n->at[i] && (s < 0 || n->at[i] < n->at[s]))
                s = i;
        if (s < 0 || !done[s])
            break;
        uint32_t marked = n->last = counts[s];
        n->at[s] = 0;
        n->waiting = 0;
        if ((uint64_t)marked * 100 > (uint64_t)all * 15) {
            if (!n->net)
                *turned = 1, n->marked = marked;
            n->net = 1;
            n->good = 0;
        } else if (n->net && ++n->good >= 8) {
            n->net = 0;
            *turned = -1, n->marked = marked;
        }
    }
    if (!known)
        n->waiting = 1;
    n->at[slot] = known ? ++n->frame : 0;
    int was = n->composed;
    n->composed = known && !n->waiting && !n->net && !forced;
    return n->composed != was;
}
