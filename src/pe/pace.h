// pace.h - what the bridge adds to AutoPace.h (xess-xmx's, kept as it is). The package ran that wait on every
// xellSleep; here it is left out while low latency is off, at 1x and while the game stands.
// Nothing of Windows in it: tests/test_pace.cpp builds it too.
#pragma once
#include "xess_xmx/shim/src/dll/AutoPace.h"

struct Pace : AutoPace {
    uint32_t last = 0; // the frame of the call before

    // In every call, before Start. After a gap a queue stands, and the first waited frames have it in simulation ->
    // submit. AutoPace.h would take that for CPU time, and never unlearns it where the real one is under its floor
    // (kCpuFloorMs). So count from 0 again, as after a check's window: the CPU time learned before the gap is used
    // until the reports are all of waited frames
    void Gap(uint32_t frame, uint64_t now) {
        if (frame != last + 1 || now - lastNs > 100000000) // (1x counts no frames: only the time shows it)
            waitRun = queued = 0;
        last = frame;
    }
};
