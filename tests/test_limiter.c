// The frame cap's split wait against an invented game, on an invented clock (no Vulkan). Built and run by
// test_measures.py
#include "../src/layer/common.h"
#include <assert.h>
#include <string.h>

static double clk = 1000.0;
double now_ms(void) { return clk += 0.001; } // moves by itself, so that the final spin ends
static int fake_usleep(unsigned us) {
    clk += us / 1000.0;
    return 0;
}
#define usleep fake_usleep
void LOG(const char *f, ...) { (void)f; }
int env_on(const char *n, int def) { (void)n; return def; }
int g_pace_old, g_pace_mode = 1;
#include "../src/layer/limiter.c"

static double ready; // when the GPU finishes the frame being presented
static int gpu(void *arg, double ms) {
    (void)arg;
    if (ready - clk > ms) {
        clk += ms;
        return 0;
    }
    if (ready > clk)
        clk = ready;
    return 1;
}

typedef struct {
    double lag;   // from the game getting control back (it reads its input there) to the hand-over at the slot
    double gap;   // since the hand-over before
    double after; // slept after the present
} Frame;
// one frame of a game that takes `cpu` ms to reach the present and whose GPU work is done `work` ms after it started
static Frame frame(double iv, double cpu, double work, LimitGpu g) {
    static double handed;
    double start = clk;
    ready = start + work;
    clk += cpu;
    limit_single(iv, g, NULL);
    Frame f = {clk - start, clk - handed, 0};
    handed = clk;
    if (ready > clk)
        f.lag = ready - start, f.gap = -1; // handed over before the GPU was done: late on screen
    f.after = limit_after();
    return f;
}
static Frame run(int n, double iv, double cpu, double work) {
    Frame f = {0};
    while (n--)
        f = frame(iv, cpu, work, gpu);
    return f;
}
#define NEAR(a, b, tol) assert(fabs((a) - (b)) < (tol))
#define NONE 0.01 // ms: nothing slept (the clock moves 0.001 a call)

// ---- the low latency wait against a GPU with a queue ----
// The game of the latency app: two frames in flight, the input is read, `cpu` ms go by, the frame is submitted and
// presented. The GPU takes the submits in turn
enum { OFF, FULL, PREDICT }; // as today without the switch, waiting for the GPU (the first test of it), the new wait
static struct {
    double free;   // when the GPU is through with all submitted
    double idle;   // ms it had nothing to do
    double fence[2]; // the low latency wait's last two: when they signal
    double sub;    // the last submit since the fence was placed (0: none), and whether the fence was pending then
    int busy;
    double done[2]; // the frames in flight
    unsigned n;
    uint32_t seed;
} G;
static double rnd(void) {
    G.seed ^= G.seed << 13, G.seed ^= G.seed >> 17, G.seed ^= G.seed << 5;
    return (double)G.seed / UINT32_MAX;
}
static void submit(double work) {
    G.busy = G.fence[0] > clk, G.sub = clk;
    if (clk > G.free)
        G.idle += G.free ? clk - G.free : 0, G.free = clk;
    G.free += work;
}
static int wait_until(double at, double ms) {
    if (at - clk > ms) {
        clk += ms;
        return 0;
    }
    if (at > clk)
        clk = at;
    return 1;
}
static int ll_mark(void *arg) {
    (void)arg;
    G.fence[1] = G.fence[0], G.fence[0] = G.free, G.sub = 0;
    return 1;
}
static int ll_wait(void *arg, int back, double ms) {
    (void)arg;
    return wait_until(G.fence[back], ms);
}
static const LimitFences FENCES = {ll_mark, ll_wait};
static int cap_gpu(void *arg, double ms) {
    (void)arg;
    return wait_until(G.free, ms);
}
static void restart(void) {
    memset(&G, 0, sizeof G), memset(&g_ll, 0, sizeof g_ll), memset(&g_split, 0, sizeof g_split);
    G.seed = 7;
}
typedef struct {
    double lag, idle; // ms from the input being read to the frame done (or handed over), and of GPU without work
} Step;
// one frame: `cpu` and `work` ms (each 2 % either way), under a cap of `iv` ms (0: none)
static Step step(int mode, double cpu, double work, double iv) {
    cpu *= 0.98 + 0.04 * rnd(), work *= 0.98 + 0.04 * rnd();
    double *done = &G.done[G.n++ % 2], idle = G.idle;
    if (*done > clk)
        clk = *done;
    double got = clk;
    clk += cpu;
    submit(work);
    *done = G.free;
    if (iv > 0)
        limit_single(iv, cap_gpu, NULL);
    Step f = {(clk > G.free ? clk : G.free) - got, G.idle - idle};
    g_low_latency = mode == PREDICT;
    limit_low_latency(&FENCES, NULL, G.sub, G.busy);
    if (mode == FULL)
        wait_until(G.free, 1e9);
    limit_after();
    return f;
}
typedef struct {
    double lag, fps;
    int late, run; // frames the GPU waited for (over 0.3 ms), and the most in a row
} Sum;
// `n` frames after `warm` unmeasured ones; `lo`..`hi` ms of GPU work, anew each frame
static Sum play(int mode, int warm, int n, double cpu, double lo, double hi, double iv) {
    Sum s = {0};
    double t0 = 0;
    int row = 0;
    for (int i = -warm; i < n; i++) {
        if (i == 0)
            t0 = clk;
        Step f = step(mode, cpu, lo + (hi - lo) * rnd(), iv);
        if (i < 0)
            continue;
        s.lag += f.lag / n;
        row = f.idle > 0.3 ? row + 1 : 0;
        s.late += row > 0;
        s.run = row > s.run ? row : s.run;
    }
    s.fps = 1000.0 * n / (clk - t0);
    return s;
}
static int g_table; // print what is measured
static void low_latency(void) {
    static const struct {
        const char *name;
        double cpu, lo, hi, iv;
    } C[] = {{"GPU 25 ms", 0.2, 25, 25, 0},
             {"GPU 10 ms", 0.2, 10, 10, 0},
             {"CPU 20 ms", 20, 4.3, 4.3, 0},
             {"GPU 5-15 ms", 1.6, 5, 15, 0},
             {"cap 60, GPU 8 ms", 2, 8, 8, 1000.0 / 60},
             {"cap 60, GPU 5-12 ms", 2, 5, 12, 1000.0 / 60},
             {"cap 60, GPU 15 ms", 2, 15, 15, 1000.0 / 60},
             {"cap 60, GPU 25 ms", 2.4, 25, 25, 1000.0 / 60}};
    if (g_table)
        printf("%-22s %14s %14s %14s   late, in a row\n", "lag ms / fps", "off", "full wait", "predicting");
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        Sum s[3];
        for (int m = OFF; m <= PREDICT; m++) {
            restart();
            s[m] = play(m, 200, 3000, C[i].cpu, C[i].lo, C[i].hi, C[i].iv);
        }
        if (g_table)
            printf("%-22s %7.1f /%5.1f %7.1f /%5.1f %7.1f /%5.1f   %d, %d\n", C[i].name, s[0].lag, s[0].fps, s[1].lag,
                   s[1].fps, s[2].lag, s[2].fps, s[2].late, s[2].run);
        const Sum off = s[OFF], p = s[PREDICT];
        if (C[i].iv > 0) { // never worse than the cap alone
            assert(p.lag < off.lag + 0.3 && p.fps > 0.995 * off.fps);
        } else if (C[i].cpu > C[i].hi) { // bound by the CPU: next to no wait
            assert(p.lag < off.lag + 0.5 && p.fps > 0.99 * off.fps);
        } else {
            assert(p.fps > 0.97 * off.fps && p.run <= 3);
            if (C[i].lo == C[i].hi) // half of what waiting for the GPU gains, at the least
                assert(off.lag - p.lag > (off.lag - s[FULL].lag) / 2);
        }
    }

    // one frame far off the rest: how much the guess loses, and for how many frames
    static const struct {
        const char *name;
        double cpu, work; // of the odd one
    } S[] = {{"GPU stall 200 ms", 2.4, 200}, {"CPU stall 200 ms", 200, 25}, {"pause of 3 s", 3000, 25}};
    for (int i = 0; i < 3; i++) {
        restart();
        double usual = play(PREDICT, 200, 200, 2.4, 25, 25, 0).lag;
        step(PREDICT, S[i].cpu, S[i].work, 0);
        int back = 0, late = 0;
        for (int k = 1; k <= 400; k++) {
            Step f = step(PREDICT, 2.4, 25, 0);
            late += f.idle > 0.3;
            if (f.lag > usual + 2)
                back = k;
        }
        if (g_table)
            printf("%-22s back to within 2 ms of its lag after %d frames, %d late\n", S[i].name, back, late);
        assert(back <= 40 && late <= 3);
    }

    // the first frames, and the load changing for good
    static const struct {
        const char *name;
        double from, to;
    } L[] = {{"start, GPU 25 ms", 0, 25}, {"load 25 to 10 ms", 25, 10}, {"load 10 to 25 ms", 10, 25}};
    for (int i = 0; i < 3; i++) {
        restart();
        if (L[i].from)
            play(PREDICT, 0, 400, 2.4, L[i].from, L[i].from, 0);
        int there = 0, late = 0;
        for (int k = 1; k <= 400; k++) {
            Step f = step(PREDICT, 2.4, L[i].to, 0);
            late += f.idle > 0.3;
            if (f.lag > L[i].to + 2.4 + 3)
                there = k;
        }
        if (g_table)
            printf("%-22s within 3 ms of the ceiling after %d frames, %d late\n", L[i].name, there, late);
        assert(there <= 60 && late <= 3);
    }

    // switched off it asks nothing of the GPU
    restart();
    play(FULL, 0, 10, 2, 10, 10, 0);
    assert(g_ll.marked == 0 && G.fence[0] == 0);
}

int main(int argc, char **argv) {
    (void)argv;
    Frame f;
    // regular frames: most of the wait moves after the present, the hand-overs stay on the grid
    f = run(100, 30, 2, 10);
    NEAR(f.gap, 30, 0.05);
    NEAR(f.lag, 10 + MARGIN_MS, 0.1);
    NEAR(f.after, 30 - 10 - MARGIN_MS, 0.1);

    // one slow frame within the slot's reach, then a stall: neither moves the estimate
    f = frame(30, 2, 25, gpu);
    assert(f.after < NONE); // late: nothing moved after it
    f = run(20, 30, 2, 10);
    NEAR(f.lag, 10 + MARGIN_MS, 0.1);
    f = run(100, 30, 2, 10);
    frame(30, 200, 200, gpu);
    f = run(3, 30, 2, 10);
    NEAR(f.gap, 30, 0.05);
    NEAR(f.lag, 10 + MARGIN_MS, 0.1);

    // the load goes up for good: a few late frames, then on the grid again with the new estimate
    run(100, 30, 2, 10);
    int late = 0;
    for (int i = 0; i < 40; i++)
        late += frame(30, 2, 20, gpu).gap < 0;
    assert(late >= 1 && late <= 3);
    f = run(20, 30, 2, 20);
    NEAR(f.gap, 30, 0.05);
    NEAR(f.lag, 20 + MARGIN_MS, 0.1);

    // a load that changes every frame (5 to 15 ms): once known, no frame is late
    uint32_t x = 7;
    run(100, 30, 2, 10);
    for (int i = 0; i < 2000; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        f = frame(30, 2, 5 + 10.0 * x / UINT32_MAX, gpu);
        if (i >= LEADS)
            NEAR(f.gap, 30, 0.05);
    }

    // a game that cannot reach the cap never waits after the present, and keeps its own rate
    for (int i = 0; i < 100; i++) {
        f = frame(30, 2, 40, gpu);
        if (i)
            assert(f.after < NONE);
    }
    for (int i = 0; i < 100; i++)
        f = frame(30, 40, 40, gpu); // the same, bound by the CPU
    assert(f.after < NONE);
    NEAR(f.gap, 40, 0.05);

    // stalls longer than the slot would be late with any wait: two of them leave it where it was
    run(100, 30, 2, 10);
    static const double stall[STALLS] = {58, 71};
    for (int i = 0; i < STALLS; i++) {
        frame(30, stall[i], stall[i], gpu);
        run(2, 30, 2, 10); // the grid finds its place again
        for (int k = 0; k < 8; k++)
            NEAR(frame(30, 2, 10, gpu).after, 30 - 10 - MARGIN_MS, 0.2);
    }
    // long ones that fit the slot count from the second on: the short wait is what keeps their slot
    run(100, 30, 2, 10);
    frame(30, 26, 26, gpu);
    run(5, 30, 2, 10);
    frame(30, 26, 26, gpu);
    f = run(5, 30, 2, 10);
    NEAR(f.after, 30 - 26 - MARGIN_MS, 0.2);
    // a heavy frame that comes back: it is late no more often than with the second longest of all
    static const int every[] = {8, 12, 16, 32};
    for (int e = 0; e < 4; e++) {
        run(100, 30, 2, 10);
        int missed = 0;
        for (int i = 0; i < 1920; i++)
            missed += frame(30, 2, i % every[e] ? 10 : 20, gpu).gap < 0;
        assert(missed <= 16);
    }
    // frames too long for the slot that are not few are the load: no wait
    for (int i = 0; i < 200; i++) {
        f = frame(30, i % 8 ? 2 : 40, i % 8 ? 10 : 40, gpu);
        if (i >= LEADS)
            assert(f.after < NONE);
    }
    // a game at the edge of the cap (25 to 35 ms) gets next to no wait
    x = 7;
    run(100, 30, 2, 10);
    double waited = 0;
    for (int i = 0; i < 2000; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        waited += frame(30, 2, 25 + 10.0 * x / UINT32_MAX, gpu).after;
    }
    assert(waited < 25);

    // from 5 to 15 ms, for good and then changing every frame: followed with the late frames of the second longest
    run(100, 30, 2, 5);
    int missed = 0;
    for (int i = 0; i < 60; i++)
        missed += frame(30, 2, 15, gpu).gap < 0;
    assert(missed <= 2);
    x = 7;
    run(100, 30, 2, 10);
    missed = 0;
    for (int i = 0; i < 2000; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        missed += frame(30, 2, 5 + 10.0 * x / UINT32_MAX, gpu).gap < 0;
    }
    assert(missed <= 2);

    // a new cap starts over
    run(100, 30, 2, 10);
    for (int i = 0; i < LEADS_MIN; i++)
        assert(frame(20, 2, 10, gpu).after < NONE);
    f = run(20, 20, 2, 10);
    NEAR(f.gap, 20, 0.05);
    NEAR(f.lag, 10 + MARGIN_MS, 0.1);
    // and so does a new pacing mode
    g_pace_mode = 2;
    assert(frame(20, 2, 10, gpu).after < NONE);

    // without the GPU, and with pace=0, the whole wait is at the present
    f = run(20, 30, 2, 10);
    assert(f.after > 0);
    for (int i = 0; i < 20; i++)
        f = frame(30, 2, 10, NULL);
    assert(f.after < NONE);
    NEAR(f.lag, 30, 0.05);
    g_pace_old = 1, g_pace_mode = 0;
    for (int i = 0; i < 20; i++)
        f = frame(30, 2, 10, gpu);
    assert(f.after < NONE);
    NEAR(f.gap, 30, 0.05);
    g_pace_old = 0, g_pace_mode = 1;
    for (int i = 0; i < LEADS_MIN; i++) // back from pace=0: starts over
        assert(frame(30, 2, 10, gpu).after < NONE);

    // the grid with `mult` behaves the same, and switching to it starts over
    for (int i = 0; i < 50; i++) {
        double start = clk;
        ready = start + 10;
        clk += 2;
        limit_multi(30, 3, gpu, NULL);
        double after = limit_after();
        assert(i >= LEADS_MIN + 1 ? after > 18 : i >= LEADS_MIN || after < NONE);
    }
    g_table = argc > 1;
    low_latency();

    puts("test_limiter: OK");
    return 0;
}
