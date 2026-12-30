// fg_pace against an invented presenter and game, on an invented clock (no Vulkan): after a stall, Smooth must give
// the lag back, and without one it must stay as flat as before. Built and run by test_measures.py
#include "../src/layer/common.h"
#include <assert.h>
#include <math.h>

static double clk = 1000.0;
double now_ms(void) { return clk += 0.0005; } // moves by itself, so that the final spin ends
static int fake_usleep(unsigned us) {
    clk += us / 1000.0;
    return 0;
}
#define usleep fake_usleep
#include "../src/layer/pacing.c"
volatile double g_pts[TS_N];
volatile unsigned g_pn;

#define FRAMES 700
#define STALL_AT 400
#define XEFG 4.0 // ms from the game's present to its outputs, all together
#define PRES 0.1 // its present call
enum { NONE, PRESENTER, GAME }; // who stalls
typedef struct {
    double lag[FRAMES]; // from the game's present to the first output of the frame on screen
    double sd;          // of the intervals between outputs, before the stall
    double normal, worst; // mean lag before the stall, and the worst from 30 frames after it on
} Run;

static double copy_ms = 0.8; // the presenter's copy of an output, before the pacing

static uint32_t x = 2463534242u; // the jitter's state
static double rnd(void) {
    x ^= x << 13, x ^= x >> 17, x ^= x << 5;
    return (double)x / UINT32_MAX;
}

// held: how many frames the game may be ahead of what is shown (the pipeline's room; 6 to 8 frames of extra lag at
// 120 fps were seen in the latency app)
static Run run(int mode, double fps, int mu, int stall, double ms, double jitter) {
    static Run r;
    static double g[FRAMES + 1], a[FRAMES + 1], est[FRAMES + 1], shown[FRAMES];
    const double dt = 1000.0 / fps;
    const int held = 8;
    double last = 0, sum = 0, sum2 = 0;
    int n = 0;
    fg_pace(0, 0, 1, 0); // a new grid
    pace_set(mode);
    g[0] = clk, est[0] = dt, a[0] = g[0] + XEFG;
    for (int k = 0; k < FRAMES; k++) {
        // the game's next present: one frame later, or when there is room for it
        double t = g[k] + dt + jitter * (rnd() - rnd());
        if (stall == GAME && k + 1 == STALL_AT)
            t = g[k] + ms;
        if (k >= held && t < shown[k - held])
            t = shown[k - held];
        g[k + 1] = t;
        double d = t - g[k]; // as measure_game_interval
        est[k + 1] = d < 100.0 ? est[k] * 0.9 + d * 0.1 : est[k];
        a[k + 1] = t + XEFG + jitter * rnd();
        for (int i = 0; i < mu; i++) {
            if (clk < a[k])
                clk = a[k];
            if (stall == PRESENTER && k == STALL_AT && !i)
                clk += ms;
            clk += copy_ms;
            fg_pace(g[k], clk < g[k + 1] ? est[k] : est[k + 1], mu, i < mu - 1 || a[k + 1] <= clk);
            if (!i)
                shown[k] = clk, r.lag[k] = clk - g[k];
            if (k >= 200 && k < STALL_AT - 1)
                sum += clk - last, sum2 += (clk - last) * (clk - last), n++;
            last = clk;
            clk += PRES;
        }
    }
    r.sd = sqrt(fmax(sum2 / n - (sum / n) * (sum / n), 0));
    r.normal = r.worst = 0;
    for (int k = STALL_AT - 100; k < STALL_AT; k++)
        r.normal += r.lag[k] / 100;
    for (int k = STALL_AT + 30; k < STALL_AT + 200; k++)
        r.worst = fmax(r.worst, r.lag[k]);
    return r;
}

int main(void) {
    const double fps[] = {60, 70, 120};
    int bad = 0;
    for (int f = 0; f < 3; f++)
        for (int mu = 2; mu <= 4; mu++)
            for (int who = PRESENTER; who <= GAME; who++)
                for (double ms = 50; ms <= 100; ms += 49) { // 99: the game's interval leaves out 100 and up
                    const double balanced = run(1, fps[f], mu, who, ms, 0.3).normal;
                    Run r = run(2, fps[f], mu, who, ms, 0.3);
                    // back to normal: within 4 ms of before (the pacing leaves 2 ms alone), and inside Smooth's 8 ms
                    const int ok = r.worst < r.normal + 4 && r.worst < balanced + 8;
                    if (!ok || getenv("SHOW"))
                        printf("%s smooth %3.0f fps %dx, %s stall %3.0f ms: lag %5.1f before, up to %5.1f after 30 "
                               "frames (balanced %5.1f)\n",
                               ok ? "ok  " : "FAIL", fps[f], mu, who == GAME ? "game     " : "presenter", ms, r.normal,
                               r.worst, balanced);
                    bad += !ok;
                }
    // no stall: flat. The pacing without the catch-up gave at most 0.00, 0.02 and 0.04 ms here; the catch-up costs
    // nothing until the jitter passes what it leaves alone
    for (int f = 0; f < 3; f++)
        for (int mu = 2; mu <= 4; mu++) {
            const double jit[] = {0.0, 0.3, 1.0};
            const double max_sd[] = {0.03, 0.03, 0.15};
            // (a step under PACE_MIN_STEP is as flat as Balanced: checked against it below)
            for (int j = 0; j < 3 && 1000.0 / fps[f] / mu >= PACE_MIN_STEP; j++) {
                Run r = run(2, fps[f], mu, NONE, 0, jit[j]);
                const int ok = r.sd < max_sd[j];
                if (!ok || getenv("SHOW"))
                    printf("%s smooth %3.0f fps %dx, jitter %.1f ms: sd %.3f ms, lag %5.1f\n", ok ? "ok  " : "FAIL",
                           fps[f], mu, jit[j], r.sd, r.normal);
                bad += !ok;
            }
        }
    // a step under PACE_MIN_STEP: Smooth adds no lag over Balanced, also with a copy that nearly fills the step
    const struct {
        double fps;
        int mu;
    } short_step[] = {{120, 4}, {144, 3}, {240, 2}};
    for (int f = 0; f < 3; f++)
        for (double copy = 0.8; copy < 2; copy += 0.8)
            for (int who = NONE; who <= GAME; who++) {
                copy_ms = copy;
                const uint32_t seed = x; // both get the same jitter
                const Run balanced = run(1, short_step[f].fps, short_step[f].mu, who, 99, 0.3);
                x = seed;
                const Run r = run(2, short_step[f].fps, short_step[f].mu, who, 99, 0.3);
                const int ok = fabs(r.normal - balanced.normal) < 0.5 && r.worst < balanced.worst + 8;
                if (!ok || getenv("SHOW"))
                    printf("%s smooth %3.0f fps %dx, copy %.1f ms, stall %d: lag %5.1f, up to %5.1f (balanced %5.1f, "
                           "%5.1f)\n",
                           ok ? "ok  " : "FAIL", short_step[f].fps, short_step[f].mu, copy, who, r.normal, r.worst,
                           balanced.normal, balanced.worst);
                bad += !ok;
            }
    if (bad)
        printf("%d failed\n", bad);
    return !!bad;
}
