#pragma once
#include "common.h"

// frame cap: call once per game frame with the interval wanted between game frames (ms). The two have their own grid.
// With `gpu` the wait is split around the present: limit_after takes most of it and this call covers what is left
typedef int (*LimitGpu)(void *arg, double ms);         // waits up to ms for the GPU to finish the frame; 1: it did
void limit_single(double iv, LimitGpu gpu, void *arg); // each game frame is shown once; g_pace_old: the earlier waiting
void limit_multi(double iv, unsigned mult, LimitGpu gpu, void *arg); // each game frame becomes `mult` shown ones
// test switch: all of the wait at the present, as before the split (XESSB_TEST_OLD_CAP_WAIT, or live control)
extern volatile int g_old_cap_wait;
double limit_after(void); // right before the present returns to the game, no lock held; returns the ms it slept
// the `low_latency` setting; here, its wait without frame generation
extern volatile int g_low_latency;
typedef struct {
    int (*mark)(void *arg); // puts a new fence after all that is submitted; 1: it did
    int (*wait)(void *arg, int back, double ms); // the last one (back 0) or the one before (1): 1 if it signals within ms
} LimitFences;
// after a present without frame generation, before limit_after, no lock held: holds the game until shortly before the
// GPU is through (does nothing with the switch off); returns the ms it waited. `sub`, `busy`: when the last submit
// since the present before came (0: none), and whether that present's fence was still pending then. limit_after sleeps
// to a time, so the two do not add up
double limit_low_latency(const LimitFences *f, void *arg, double sub, int busy);
