#include "common.h"
#include "pacing.h"
#include "frametime.h"

#define PACE_WIN 4     // game frames that must all have had the lateness to spare
#define PACE_KEEP 2.0  // ms of lateness left alone: taking back the jitter too would cost flatness
#define PACE_DRAIN 0.4 // of a game frame: the most taken back in one
// ms: under this step between outputs, Smooth's first output does not wait. The presenter has no room to go faster than
// the outputs come, so the wait is never given back: at 4x on 120 fps it cost 23 to 46 ms and FPS
#define PACE_MIN_STEP 2.5
int g_pace_old, g_pace_mode = 1;
double g_pace_slack;
void pace_set(int m) {
    if (m < 0 || m > 2)
        m = 1;
    g_pace_mode = m;
    g_pace_old = m == 0;
    g_pace_slack = m == 2 ? 8.0 : 0.0;
} /* XESSB_PACE: old = the earlier limiter and presenter pacing; fast (default); smooth = the first output of a frame
     may wait up to 8 ms for a flat graph (costs that much lag) */
volatile double g_fg_dt; /* g_fg_dt: smoothed ms between the game's presents */
/* pace: XeFG hands over a frame's outputs together, and a Mailbox swapchain would show only the last of them; spread
 * them over the game's frame time */
void fg_pace_old(double dt, uint32_t mult) {
    static double last;
    uint32_t mu = mult ? mult : 1;
    double now = now_ms();
    static int np = -1;
    if (np < 0)
        np = getenv("XESSB_NOPACE") != NULL;
    if (!np && mu > 1 && dt > 0 && dt < 100.0) {
        double at =
            last +
            0.85 * dt / mu; /* (a little under the game's own pace, so pacing never becomes what slows the game) */
        if (at > now + 0.05) {
            struct timespec ts = {0, (long)((at - now) * 1e6)};
            nanosleep(&ts, NULL);
            now = at;
        }
    }
    last = now;
}
// Output pacing for frame generation. XeFG hands over the outputs of one game frame in a burst. The first output of a
// burst goes out at once or after a short wait (a long wait would only add input lag), the others follow on a grid of
// (game interval / multiplier), so the shown frames are evenly spaced when the game's own pace is.
void fg_pace(double tg, double dt, uint32_t mult, int behind) {
    static double nextt, last_tg, late[PACE_WIN], trim;
    static unsigned frames;
    static int waiting; // behind, at the call before this one
    uint32_t mu = mult ? mult : 1;
    double now = now_ms();
    static int np = -1;
    if (np < 0)
        np = getenv("XESSB_NOPACE") != NULL;
    if (np || mu < 2 || !(dt > 0 && dt < 100.0)) {
        nextt = 0;
        return;
    }
    int first = tg != last_tg;
    last_tg = tg;
    // Smooth: an output waits for any slot under its slack away, so a grid that a stall pushed late would stay late for
    // good (the grid moves at the game's own pace). Lateness that each of the last frames had to spare is taken back, a
    // bit every frame. A first output that was already waiting when the one before went out is late by a step or more:
    // it counts as a whole frame
    if (first && g_pace_slack > 0) {
        late[frames++ % PACE_WIN] = waiting ? dt : nextt - now;
        double spare = late[0];
        for (int i = 1; i < PACE_WIN; i++)
            spare = late[i] < spare ? late[i] : spare;
        spare -= PACE_KEEP;
        trim = spare < 0 ? 0 : spare < dt * PACE_DRAIN ? spare : dt * PACE_DRAIN;
    }
    waiting = behind;
    double step = (dt - (g_pace_slack > 0 ? trim : 0)) / mu;
    // the first output waits only for a nearby slot (small jitter in when XeFG finishes); a bigger gap is an early
    // frame, and waiting for it would be lag
    double slack = !first ? 1e9 : dt / mu < PACE_MIN_STEP ? 0 : g_pace_slack;
    if (nextt > now && nextt - now <= slack) {
        if (nextt - now > 0.5)
            usleep((useconds_t)((nextt - now - 0.3) * 1000));
        while (now_ms() < nextt)
            ;
    }
    now = now_ms();
    g_pts[g_pn++ % TS_N] = now;
    nextt = now + step;
}
