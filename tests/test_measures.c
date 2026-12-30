// The layer's report, latency origin and trace lines with invented numbers, outside any game (no Vulkan calls).
// Built and run by test_measures.py. The .c files are included for their real static functions; --gc-sections drops
// everything else of them
#include "../src/layer/frametime.c"
#include "../src/layer/fg.c"
#include "../src/layer/presenter.c"
#include "../src/layer/present.c"
#include <assert.h>

static double clk = 1000.0;
double now_ms(void) { return clk; }
static char rep[8][400];
static int nrep;
void LOG(const char *f, ...) {
    va_list a;
    va_start(a, f);
    assert(nrep < 8);
    vsnprintf(rep[nrep++], sizeof rep[0], f, a);
    va_end(a);
}

typedef struct {
    unsigned n, lost;
    double fps, mean, max, from, to;
} Rep;
// the report's line of an interval stream; n is 0 when there is none
static Rep line(const char *name) {
    Rep r = {0};
    char head[32];
    snprintf(head, sizeof head, "pacing %s: ", name);
    for (int i = 0; i < nrep; i++)
        if (!strncmp(rep[i], head, strlen(head))) {
            const char *s = rep[i];
            assert(sscanf(strstr(s, " n "), " n %u, %lf fps, mean %lf", &r.n, &r.fps, &r.mean) == 3);
            assert(sscanf(strstr(s, " max "), " max %lf", &r.max) == 1);
            assert(sscanf(strstr(s, "span "), "span %lf %lf, lost %u", &r.from, &r.to, &r.lost) >= 2);
        }
    return r;
}
static void report(void) {
    static double at = 1000.0;
    nrep = 0;
    at += 100000.0; // past the 5 s
    double keep = clk;
    clk = at;
    pace_report();
    clk = keep;
}
// n presents iv ms apart
static void presents(unsigned n, double iv) {
    for (unsigned i = 0; i < n; i++) {
        clk += iv;
        ft_presented(0, 0);
    }
}
#define NEAR(a, b) assert(fabs((a) - (b)) < 0.0051)

static void test_report(void) {
    Rep r;
    ft_presented(0, 0); // the first mark only starts the chain
    presents(100, 10.0);
    presents(1, 600.0);
    report(); // fewer than 256 frames, one stall over 500 ms
    r = line("presented");
    assert(r.n == 101 && !r.lost);
    NEAR(r.mean, 1600.0 / 101);
    NEAR(r.max, 600.0);
    NEAR(r.from, 1000.0);
    NEAR(r.to, 2600.0);

    report(); // nothing new: no line at all
    assert(nrep == 0);

    presents(2000, 4.0); // more than the HUD's ring and more than 1300
    presents(1, 37.0);
    report();
    r = line("presented");
    assert(r.n == 2001 && !r.lost);
    NEAR(r.mean, 8037.0 / 2001);
    NEAR(r.max, 37.0);
    NEAR(r.from, 2600.0); // no gap between reports: every interval is in exactly one
    NEAR(r.to, 10637.0);
    assert(strstr(rep[0], "spikes 1,"));

    presents(1, 700.0); // one frame only
    report();
    r = line("presented");
    assert(r.n == 1);
    NEAR(r.max, 700.0);

    presents(FT_CAP + 5, 1.0); // past the buffer: says what it lost
    report();
    r = line("presented");
    assert(r.n == FT_CAP && r.lost == 5);

    ft_clock(100.0);
    ft_clock(105.0);
    ft_clock(0); // an output off the clock: the 900 ms is not a pacing interval
    ft_clock(1005.0);
    ft_clock(1010.0);
    report();
    r = line("clock");
    assert(r.n == 2);
    NEAR(r.max, 5.0);
}

// ---- which frame an output came from ----
// the game presents frame id at `in` (present.c calls ft_origin), then the Wine side's waiter consumes its inputs
static void send(uint64_t id, double in) { ft_origin(id, in, in + 3); }
static uint64_t outseq;
static void outputs(uint64_t id, int n) {
    FG.in.in_consumed = id;
    while (n--) {
        fg_out_cb(0, ++outseq);
        Out o = FG.q[(FG.qt - 1) % 64];
        FG.qh = FG.qt;
        assert(o.seq == outseq && o.id == id);
        NEAR(o.in, 100.0 * id);
        NEAR(o.paced, 100.0 * id + 3);
    }
}

static void test_origin(void) {
    uint64_t id = 1;
    // XeFG gives one output for each of the first two frames, then `mult`; the game is ahead: frames 4 and 5 were
    // already presented when frame 3's outputs arrive
    for (int f = 1; f <= 5; f++)
        send(f, 100.0 * f);
    g_gts[0] = 500.0, g_gn = 1;
    outputs(1, 1);
    outputs(2, 1);
    outputs(3, 3);
    outputs(4, 3);
    outputs(5, 3);
    assert(FG.q[(FG.qt - 1) % 64].tg == 500.0); // pacing still gets the latest present
    for (id = 6; id <= 200; id++) {             // multiplier changes (3x, 2x, 4x), past the table's 64 ids
        send(id, 100.0 * id);
        outputs(id, id < 70 ? 2 : id < 140 ? 4 : 3);
    }
    // back from bypass: frames that never reached XeFG do not shift anything, and a frame may give no output at all
    send(id, 100.0 * id);
    send(id + 1, 100.0 * (id + 1));
    outputs(id + 1, 1);
    FG.in.in_consumed = 9999; // no origin known: no latency
    fg_out_cb(0, ++outseq);
    assert(FG.q[(FG.qt - 1) % 64].in == 0);
}

static void test_cap_wait(void) {
    report(); // (drop what is left)
    ft_cap_wait(2, 20);
    ft_cap_wait(4, 22);
    report();
    assert(nrep == 2 && strstr(rep[0], "cap wait at present entry: n 2, mean 3.00 ms"));
    assert(strstr(rep[1], "cap wait after present: n 2, mean 21.00 ms"));
}

static void test_latency(void) {
    report(); // (drop what is left)
    clk = 50000.0;
    ft_presented(clk - 20, clk - 12);
    clk += 5;
    ft_presented(clk - 30, clk - 22);
    ft_presented(0, 0); // unknown origin: an image, but no latency
    report();
    int seen = 0;
    for (int i = 0; i < nrep; i++) {
        if (strstr(rep[i], "(from present entry): n 2, mean 25.00 ms") && strstr(rep[i], "max 30.00"))
            seen |= 1;
        if (strstr(rep[i], "(after cap and XeLL): n 2, mean 17.00 ms") && strstr(rep[i], "max 22.00"))
            seen |= 2;
    }
    assert(seen == 3);
}

// the low latency wait's fences, with a GPU that is through at `signals`
pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER; // (swapchain.c's)
static double signals;
static int submits;
static VkFence waited;
static VkResult VKAPI_CALL fence_wait(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    (void)d, (void)n, (void)all;
    waited = *f;
    double end = clk + ns / 1e6;
    if (signals > end) {
        clk = end;
        return VK_TIMEOUT;
    }
    if (signals > clk)
        clk = signals;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fence_status(VkDevice d, VkFence f) {
    (void)d, (void)f;
    return signals > clk ? VK_NOT_READY : VK_SUCCESS;
}
static VkResult VKAPI_CALL fence_reset(VkDevice d, uint32_t n, const VkFence *f) {
    (void)d, (void)n, (void)f;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fence_submit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    (void)q, (void)n, (void)s, (void)f;
    signals = clk + 3; // behind what the queue has
    submits++;
    return VK_SUCCESS;
}
static void test_ll_fences(void) {
    static Dev D = {.WaitForFences = fence_wait, .GetFenceStatus = fence_status, .ResetFences = fence_reset,
                    .QueueSubmit = fence_submit, .ll_fence = {(VkFence)1, (VkFence)2, (VkFence)3, (VkFence)4}};
    Gpu g = {&D, NULL};
    clk = 70000.0;
    signals = clk - 1;
    D.ll_sub = 5;
    assert(ll_mark(&g) == 1 && submits == 1 && D.ll_last == (VkFence)1 && !D.ll_sub);
    assert(ll_mark(&g) == 0 && submits == 1 && D.ll_last == (VkFence)1); // the next one is still pending
    assert(ll_fence_wait(&g, 0, 1) == 0 && ll_fence_wait(&g, 0, 100) == 1 && waited == (VkFence)1);
    assert(ll_mark(&g) == 1 && D.ll_last == (VkFence)2);
    ll_fence_wait(&g, 1, 0);
    assert(waited == (VkFence)1); // the one before
}

// what a report of `n` samples per stream costs the game's present (real clock)
static void cost(int n) {
    for (int k = 0; k < FT_STREAMS; k++)
        for (int i = 0; i < n; i++)
            push(k, i, (i * 7919 % 1000) / 100.0);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    report();
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("report of %d x %d samples: %.2f ms\n", FT_STREAMS, n,
           (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
}

// a run through the real trace writers (bypass, direct and the presenter's), for pacetrace.py to check: DIR/log, DIR/trace
static void write_run(const char *dir) {
    char p[600];
    report(); // (drop what is left, so the next report starts where the trace does)
    ft_clock(0);
    snprintf(p, sizeof p, "%s/trace", dir);
    assert((g_tr = fopen(p, "w")));
    snprintf(p, sizeof p, "%s/log", dir);
    FILE *log = fopen(p, "w");
    assert(log);
    clk = 900000.0;
    g_s[FT_GAME].last = g_s[FT_PRESENTED].last = 0;
    for (int period = 0; period < 2; period++) {
        for (int i = 0; i < 500; i++) {
            Entry e = {clk, clk + 1};
            clk += 2;
            if (i % 100 == 0) { // bypass or direct: a game present and an image
                double shown = measure_own(&e);
                clk += 4; // the cap's wait after the present
                trace_present(&e, 4, shown, i == 0);
                clk -= 4;
            } else {
                ft_game(e.in);
                clk += 4;
                trace_present(&e, 4, 0, 0);
                clk -= 4;
                for (int k = 0; k < 3; k++) {
                    Out o = {0, 0, 0, (uint64_t)(period * 500 + i), e.in, e.paced};
                    measure_presented(&o);
                    clk += 1;
                }
            }
            clk += i == 250 ? 600 : 5;
        }
        report();
        for (int i = 0; i < nrep; i++)
            fprintf(log, "xessb: %s\n", rep[i]);
    }
    fclose(log);
    fclose(g_tr);
    g_tr = NULL;
}

int main(int argc, char **argv) {
    setenv("XESSB_LOG", "1", 1);
    test_report();
    test_origin();
    test_latency();
    test_cap_wait();
    test_ll_fences();
    cost(1100); // 5 s at about 210 presented a second
    cost(FT_CAP);
    if (argc > 1)
        write_run(argv[1]);
    puts("OK");
    return 0;
}
