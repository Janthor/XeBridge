#include "common.h"
#include "xess.h"
#include "fg.h"
#include "xell.h"

void xell_config(int on, int resend) {
    static void (*cf)(uint32_t, uint32_t);
    static int lastcfg = -2;
    if (!cf)
        cf = (void (*)(uint32_t, uint32_t))dlsym(X.h, "xessb_xell_cfg");
    uint32_t iv = 0; /* (XeLL's own cap is not used: it waits for the next slot after a late frame and lands 10-20%
                        under the limit; the layer's slot limiter does that) */
    int cfg = (int)(iv << 1 | (on != 0));
    if (cf && (cfg != lastcfg || resend)) {
        lastcfg = cfg;
        cf(on != 0, iv);
    }
}
// ---- frames ----
// XeLL wants one number per frame, always going up, in its sleep, its markers and XeFG's present. Every present takes
// the next one, whether XeFG gets it or not. Its sleep comes before it goes on; with low latency the sleep and the
// markers of the one after come at its end.
// The markers are read off the calls the layer sees: approximate in a game with more than one thread.
// SIMULATION_START and the PRESENT pair are sent on the Wine side
enum { SIMULATION_END = 1, RENDERSUBMIT_START = 2, RENDERSUBMIT_END = 3 }; // xell_latency_marker_type_t

static uint32_t g_held;         // the last number slept for with the markers on
static _Atomic uint32_t g_open; // the same, until the game's first submit after the sleep

// for the tests' log, every 256 sleeps: where the game's submits land, and whether its next frame was already being
// recorded when the present came in
static _Atomic int g_in_present, g_in_sleep;
static _Atomic unsigned g_submits, g_early, g_asleep;
static unsigned g_entered, g_recording;

static void xell_count(void) {
    static int test = -1;
    if (test < 0)
        test = env_on("XESSB_TEST_XELL_LOG", 0);
    if (++g_entered < 256)
        return;
    double n = g_entered;
    unsigned all = atomic_exchange(&g_submits, 0), early = atomic_exchange(&g_early, 0),
             asleep = atomic_exchange(&g_asleep, 0);
    if (test)
        LOG("xell count: %u sleeps, game submits a present %.2f (%.2f in the present before the sleep, %.2f during "
            "it), next frame's capture waiting at the present's entry %u",
            g_entered, all / n, early / n, asleep / n, g_recording);
    g_entered = g_recording = 0;
}

static void send_marker(uint32_t frame, uint32_t marker) {
    static void (*mk)(uint32_t, uint32_t);
    if (!mk)
        mk = (void (*)(uint32_t, uint32_t))dlsym(X.h, "xessb_xell_mark");
    if (mk)
        mk(frame, marker);
}

static void open_submit(void) {
    uint32_t n = atomic_exchange(&g_open, 0);
    if (n) {
        send_marker(n, SIMULATION_END);
        send_marker(n, RENDERSUBMIT_START);
    }
}

void xell_submit(void) {
    atomic_fetch_add(&g_submits, 1);
    if (atomic_load(&g_in_sleep))
        atomic_fetch_add(&g_asleep, 1);
    else if (atomic_load(&g_in_present))
        atomic_fetch_add(&g_early, 1);
    if (atomic_load(&g_open))
        open_submit();
}

uint32_t xell_enter(void) {
    static uint32_t frame;
    uint32_t n = ++frame;
    atomic_store(&g_in_present, 1);
    g_recording += fg_claiming() > 0;
    if (n == g_held) {
        open_submit(); // a frame with no submit of its own
        send_marker(n, RENDERSUBMIT_END);
    }
    return n;
}

double xell_next(uint32_t frame, int hold) {
    static void (*sl)(uint32_t, uint32_t);
    if (!sl)
        sl = (void (*)(uint32_t, uint32_t))dlsym(X.h, "xessb_xell_frame");
    static uint32_t slept; // the last number slept for: one sleep a number
    uint32_t next = frame + 1;
    double ms = 0;
    if (next <= slept)
        return 0;
    slept = next;
    if (sl) {
        atomic_store(&g_in_sleep, 1);
        double t = now_ms();
        sl(next, hold);
        ms = now_ms() - t;
        atomic_store(&g_in_sleep, 0);
        if (hold) { // markers only now: none may come before the sleep returns
            g_held = next;
            atomic_store(&g_open, next);
        }
    }
    atomic_store(&g_in_present, 0);
    xell_count();
    return ms;
}
