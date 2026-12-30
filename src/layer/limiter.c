#include "common.h"
#include "pacing.h"
#include "limiter.h"

// frame cap, a plain sleep before the present. One present every iv ms: wait for the slot, then the next slot is iv
// later. A late frame is made up for by the next one (the mean stays on the limit); a stall longer than a slot resets
// the grid
static void slot_wait(double iv, double *next) {
    double t = now_ms();
    if (*next > t) {
        if (*next - t > 0.5)
            usleep((useconds_t)((*next - t - 0.3) * 1000));
        while (now_ms() < *next)
            ;
    }
    t = now_ms();
    *next = (*next > 0 && t - *next < iv) ? *next + iv : t + iv;
}

// ---- the split wait ----
// Waiting only at the present holds a finished frame until its slot, and the input it shows gets that much older. So
// most of the wait goes after the present (limit_after): the game reads its input later. The wait at the present stays
// and covers what is left, so the frames still go out on the grid.
#define LEADS 64      // frames remembered
#define LEADS_MIN 8   // none of the wait moves before this many are known
#define STALLS 2      // frames too long for the slot are left out while no more than this many are remembered
#define MARGIN_MS 1.5 // the frame is wanted this long before its slot
static struct {
    double iv;
    unsigned mult;
    int pace;           // with iv and mult, what the frames remembered are for: a change starts over
    double lead[LEADS]; // ms from the game getting control back to its frame being ready for the slot
    unsigned n;
    double back, until; // when the last present returned to the game (0: unknown); where limit_after sleeps to
    int armed;          // this present went through the split wait
} g_split;

volatile int g_old_cap_wait;
static int split_on(int has_gpu) {
    static int said = -1;
    int test = g_old_cap_wait;
    int on = has_gpu && !g_pace_old && !test;
    if (!on)
        g_split.n = 0, g_split.back = 0; // nothing remembered is good once the split comes back
    if (on != said) {
        said = on;
        LOG("frame cap wait: %s", on           ? "split around the present"
                                  : test       ? "at present entry (XESSB_TEST_OLD_CAP_WAIT)"
                                  : g_pace_old ? "at present entry (pace=0)"
                                               : "at present entry");
    }
    return on;
}

// The second longest of the frames remembered: a stall is one long frame and does not count, two long ones do.
// A frame longer than `fit` (the slot less the margin) is late with or without the wait, so while such frames are few
// they are stalls, however many; more are a game at or past the cap, and get no wait
static double lead_estimate(double fit) {
    unsigned n = g_split.n < LEADS ? g_split.n : LEADS, over = 0;
    for (unsigned i = 0; i < n; i++)
        over += g_split.lead[i] > fit;
    double top = 0, second = 0;
    for (unsigned i = 0; i < n; i++) {
        double v = g_split.lead[i];
        if (v > fit && over <= STALLS)
            continue;
        if (v > top)
            second = top, top = v;
        else if (v > second)
            second = v;
    }
    return second;
}

static void cap_wait(double iv, unsigned mult, double *next, LimitGpu gpu, void *arg) {
    if (iv != g_split.iv || mult != g_split.mult || g_pace_mode != g_split.pace) {
        g_split.iv = iv;
        g_split.mult = mult;
        g_split.pace = g_pace_mode;
        g_split.n = 0;
        g_split.back = 0;
    }
    double slot = *next, t = now_ms();
    int done = gpu(arg, slot > t + 0.3 ? slot - t - 0.3 : 0); // (never past the slot: slot_wait does the last bit)
    t = now_ms();
    int late = !done || (slot > 0 && t > slot);
    // not done: the frame took at least this long, and the next one, with nothing moved, shows how long
    if (g_split.back > 0)
        g_split.lead[g_split.n++ % LEADS] = t - g_split.back;
    g_split.back = 0;
    slot_wait(iv, next);
    // a late frame gets no wait moved after it: a game that cannot reach the cap never waits here
    g_split.until = late || g_split.n < LEADS_MIN ? 0 : *next - lead_estimate(iv - MARGIN_MS) - MARGIN_MS;
    g_split.armed = 1;
}

// ---- low latency without frame generation ----
// The game gets control back shortly before the GPU is through with all it has submitted: next to no queue builds up in
// front of the GPU, the input the game reads next is that much younger, and the GPU does not run dry. A fence goes in
// after each present. The one before shows when the GPU started on the new work; with the time the GPU takes a frame,
// that is when it will be through, and the game needs `lead` ms from getting control to its last submit
volatile int g_low_latency;
#define LL_MAX_MS 100    // never held longer than this for one fence
#define LL_N 16          // frames remembered
#define LL_MIN 4         // no hold on a guess before this many
#define LL_MARGIN_MS 1.0 // the submit is wanted this long before the GPU is through
static struct {
    double gpu[LL_N], lead[LL_N];
    unsigned ngpu, nlead;
    double start, done; // the last fence's work: when the GPU began it, when it was seen through (0: not known)
    double back;        // when the last present returned to the game
    int marked;         // the present before left a fence
} g_ll;

// the second of the last LL_N, the largest first with sign 1, the smallest with -1: one frame far off does not count
static double ll_second(const double *v, unsigned n, int sign) {
    double top = -1e18, second = -1e18;
    for (unsigned i = 0; i < n && i < LL_N; i++) {
        double x = sign * v[i];
        if (x > top)
            second = top, top = x;
        else if (x > second)
            second = x;
    }
    return sign * second;
}

double limit_low_latency(const LimitFences *f, void *arg, double sub, int busy) {
    double t = now_ms();
    if (!g_low_latency || !f) {
        memset(&g_ll, 0, sizeof g_ll);
        return 0;
    }
    if (!f->mark(arg)) {
        g_ll.marked = 0;
        return 0;
    }
    double start = 0;
    if (g_ll.marked && sub > 0) { // (nothing submitted since the last present: nothing new to wait for)
        double prev = g_ll.done;
        if (!prev) {
            if (f->wait(arg, 1, 0))
                prev = busy ? t : 0; // through between that submit and now, if the submit still found it pending
            else if (f->wait(arg, 1, LL_MAX_MS)) // the new work is queued behind it: waiting here starves nothing
                prev = now_ms();
        }
        // not seen: through by that submit at the latest. Left out, the short frames, the ones that came late, would
        // never count and the guess would stay long
        double by = prev ? prev : busy ? 0 : sub;
        if (by && g_ll.start)
            g_ll.gpu[g_ll.ngpu++ % LL_N] = by - g_ll.start;
        if (g_ll.back && sub > g_ll.back)
            g_ll.lead[g_ll.nlead++ % LL_N] = sub - g_ll.back;
        start = busy ? prev : sub;
    }
    double ms = 0, now = now_ms();
    if (start && g_ll.ngpu >= LL_MIN && g_ll.nlead >= LL_MIN)
        ms = start + ll_second(g_ll.gpu, g_ll.ngpu, -1) - ll_second(g_ll.lead, g_ll.nlead, 1) - LL_MARGIN_MS - now;
    ms = ms < 0 ? 0 : ms > LL_MAX_MS ? LL_MAX_MS : ms;
    // the frame cap's wait follows this one and ends at a fixed time: never past it
    if (g_split.armed && g_split.until > 0 && now + ms > g_split.until)
        ms = g_split.until > now ? g_split.until - now : 0;
    g_ll.done = f->wait(arg, 0, ms) ? now_ms() : 0;
    g_ll.start = start;
    g_ll.marked = 1;
    return now_ms() - t;
}

double limit_after(void) {
    double slept = 0;
    if (g_split.armed) {
        g_split.armed = 0;
        double t = now_ms(), ms = g_split.until - t;
        if (ms > 0)
            usleep((useconds_t)(ms * 1000));
        g_split.back = now_ms();
        slept = g_split.back - t;
    }
    g_ll.back = now_ms();
    return slept;
}

void limit_single(double iv, LimitGpu gpu, void *arg) {
    static double next;
    if (split_on(gpu != NULL))
        cap_wait(iv, 1, &next, gpu, arg);
    else if (g_pace_old) {
        double t = now_ms();
        if (next > t)
            usleep((useconds_t)((next - t) * 1000));
        t = now_ms();
        next = (next > 0 && t - next < iv) ? next + iv : t + iv;
    } else
        slot_wait(iv, &next);
}
void limit_multi(double iv, unsigned mult, LimitGpu gpu, void *arg) {
    static double next;
    if (split_on(gpu != NULL))
        cap_wait(iv, mult, &next, gpu, arg);
    else
        slot_wait(iv, &next);
}
