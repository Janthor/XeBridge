// The low latency wait (src/pe/pace.h) against an invented game, on an invented clock: a 25 ms GPU, two frames in
// flight, 0.3 ms from a frame's start to its first submit. After a time without the wait the queue stands, and the
// latency must still come back to what the first switch on gave. Built and run by
// test_measures.py; --no-gap runs the wait without Gap(), and fails
#include "../src/pe/pace.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

static const double kGpu = 25, kCpu = 0.3;
static bool verbose;

static void Log(const char *f, ...) {
    if (!verbose)
        return;
    va_list ap;
    va_start(ap, f);
    vprintf(f, ap);
    va_end(ap);
    putchar('\n');
}

// Off: low latency off, frames are counted and slept for, but not paced. One: 1x, no frame is counted
enum Mode { ON, OFF, ONE };

struct Game {
    Pace pace;
    bool gap; // false: AutoPace.h alone
    double t = 1000, done[2] = {1000, 1000}; // ms; when the GPU finishes the newest frame and the one before
    uint32_t frame = 0;
    int paced = 0;
    std::vector<XellFrameReport> rep; // the newest frames that had markers
    std::vector<double> end;          // ... and when each was finished

    explicit Game(bool g) : gap(g) { pace.late = false; }

    static uint64_t ns(double ms) { return (uint64_t)(ms * 1e6); }

    double wait() {
        XellFrameReport r[64] = {};
        for (size_t i = 0; i < rep.size(); i++) {
            r[i] = rep[i];
            if (end[i] > t)
                r[i].prS = r[i].prE = 0; // still in flight
        }
        if (gap)
            pace.Gap(frame, ns(t));
        if (!pace.Start(ns(t), true, true, "test", Log))
            return 0;
        const double ms = pace.Wait(r, frame, Log);
        if (ms < 0)
            return 0;
        if (ms > 0)
            pace.Slept(ms, 0);
        pace.Done(Log);
        return ms;
    }

    // one frame; returns its latency (simulation start -> GPU done)
    double step(Mode m) {
        if (m != ONE)
            frame++;
        const double start = t + (m == ON ? wait() : 0);
        // one frame of the first switch on takes longer: the sample the term is learned from, as measured (4.6 ms)
        const double cpu = m == ON && ++paced == 150 ? 4.6 : kCpu;
        const double submit = std::max(start + cpu, done[1]); // the fence of two frames back
        const double fin = std::max(submit, done[0]) + kGpu;
        done[1] = done[0];
        done[0] = fin;
        t = submit + 0.5; // present returns
        if (m == ON) {
            XellFrameReport r = {};
            r.id = frame;
            r.simS = ns(start);
            r.rsS = ns(submit);
            r.prS = ns(fin) - 1000000;
            r.prE = ns(fin);
            if (rep.size() == 64) {
                rep.erase(rep.begin());
                end.erase(end.begin());
            }
            rep.push_back(r);
            end.push_back(fin);
        }
        return fin - start;
    }

    // the mean latency of the frames that waited over `s` seconds (a check's frames without the wait are left out)
    double run(Mode m, double s) {
        double sum = 0, until = t + s * 1000;
        int n = 0;
        while (t < until) {
            const double lat = step(m);
            if (m != ON || pace.waitRun > 0) {
                sum += lat;
                n++;
            }
        }
        return n ? sum / n : 1e9;
    }

    // the same, once 8 s have passed
    double settled() {
        run(ON, 8);
        return run(ON, 8);
    }

    void stand(double s) { // the game presents nothing (a pause, a loading screen)
        t += s * 1000;
    }
};

static int fails;

static void check(const char *what, double got, double most) {
    const bool ok = got <= most;
    printf("%s %-44s %5.1f ms (at most %.1f)\n", ok ? "ok  " : "FAIL", what, got, most);
    fails += !ok;
}

int main(int argc, char **argv) {
    bool gap = true;
    for (int i = 1; i < argc; i++) {
        verbose |= !strcmp(argv[i], "-v");
        gap &= strcmp(argv[i], "--no-gap") != 0; // the wait as it was: must fail
    }

    Game g(gap);
    const double off = g.run(OFF, 8);
    const double first = g.settled(); // learns the frame time first
    printf("     %-44s %5.1f ms\n", "low latency off", off);
    check("first switch on", first, off - 20);
    const double most = first + 2;

    g.run(OFF, 16);
    check("on again after 16 s off", g.settled(), most);
    g.run(OFF, 16);
    check("on again after another 16 s off", g.settled(), most);
    for (int i = 0; i < 4; i++)
        g.step(OFF);
    check("off for four frames", g.settled(), most);
    g.run(ONE, 16);
    check("back from 1x", g.settled(), most);
    g.stand(3);
    check("after a pause of 3 s", g.settled(), most);
    g.stand(30);
    check("after a pause of 30 s", g.settled(), most);

    Game h(gap);
    h.run(ON, 8);
    double worst = 0;
    for (int i = 0; i < 9; i++) // 72 s
        worst = std::max(worst, h.run(ON, 8));
    check("always on, the worst 8 s of 72", worst, most);
    printf("     %-44s %5d\n", "... checks of the wait by itself that kept it", h.pace.chk.kept);
    fails += h.pace.chk.kept < 2;

    printf(fails ? "FAIL (%d)\n" : "PASS\n", fails);
    return fails != 0;
}
