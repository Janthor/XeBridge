#pragma once
#include "common.h"

#define TS_N 256 /* timestamp rings (the HUD's) */

extern volatile double g_gts[TS_N], g_sts[TS_N], g_pts[TS_N];
extern volatile unsigned g_gn, g_sn, g_pn;
extern FILE *g_tr;
extern double tr_ov;
extern double st_thr, st_cap;
extern unsigned st_n;
extern double st_t0;

// the report's streams: the first three are intervals between marks, the latencies are values
enum { FT_GAME, FT_PRESENTED, FT_CLOCK, FT_LAT_IN, FT_LAT_PACED, FT_WAIT_IN, FT_WAIT_AFTER, FT_XELL, FT_STREAMS };
void ft_game(double in); // a game present that went out, at its entry into the layer
// an image was presented now (returns that time). in, paced: the source frame's present entry, and the same after the
// frame cap and XeLL; 0 when not known
double ft_presented(double in, double paced);
void ft_clock(double t); // the pacing clock's tick; 0: an output went out off the clock
// a capped game present: what it waited at entry (with all of frame_start) and after its work
void ft_cap_wait(double in, double after);
void ft_xell_sleep(double ms); // a game present under frame generation: what it spent in xellSleep
unsigned ft_count(int stream);
void ft_origin(uint64_t id, double in, double paced); // frame `id` goes to XeFG
void ft_origin_of(uint64_t id, double *in, double *paced);
void pace_report(void);

// ---- the stall recorder ----
// XESSB_STALLS=<absolute folder>, off without it. Every stretch of over 5 ms inside the layer (a wait for one of its
// locks, a driver call, a wait, work) stays in a ring in memory; when the game's presents stall (over 50 ms and twice
// their median) the stretches around it go to <folder>/layer.txt, which tests/stalls.py reads. The names, in this order,
// are in frametime.c and tests/stalls.py
enum {
    SP_NONE, SP_SUBMIT, SP_ACQUIRE, SP_FENCE, SP_SEMAPHORE, SP_IDLE, SP_PRESENT, SP_HUD, SP_CAP, SP_AFTER, SP_HELD,
    SP_RECORD, SP_CAPSUBMIT, SP_XEFG, SP_DRAIN, SP_REMAKE, SP_SWAPCHAIN, SP_WAITPRESENT, SP_WAITFRAME, SP_P_OUTPUT,
    SP_P_ACQUIRE, SP_P_COPYDONE, SP_P_RECORD, SP_P_SUBMIT, SP_P_COPY, SP_P_PACE, SP_P_PRESENT, SP_N
};
typedef struct {
    int kind;               // SP_NONE: not recorded
    double t0, cpu0;        // when it began, and the thread's CPU time then (ms)
    double lock, between;   // of it: waiting for a lock of the layer; in neither that nor the driver
} Span;
// test only (live control test_stall): every 2 s one stretch of kind SP_x sleeps 80 ms, SP_x at its start (its driver
// call or work) and 100 + SP_x while it waits for its lock
extern volatile int g_test_stall;
extern volatile int g_stall_rec; // live control stall_rec: 0 pauses a recorder that is on, to measure what it costs
int rec_on(void);
void sp_begin(Span *s, int kind);
// g_qlock and g_scpres are taken and given back through these alone: while the recorder is on, a wait of over 5 ms for one
// is kept with the thread that held it most of that time, the point in the code (at) and how often it was taken meanwhile
void lk_lock(pthread_mutex_t *m, const char *lock, const char *at);
void lk_unlock(pthread_mutex_t *m);
#define LOCK(m) lk_lock(&(m), #m, __func__)
void sp_lock_at(Span *s, pthread_mutex_t *m, const char *lock, const char *at); // lk_lock, the wait counted in s
#define sp_lock(s, m) sp_lock_at(s, m, #m, __func__)
void sp_sleep(Span *s, long ns);           // nanosleep, counted as `between`
void sp_end(Span *s);                      // with no lock held
// the game's present, at its entry (t) and as it returns; no lock held: a finished stall is written here
void rec_frame(double t, int mult);
void rec_frame_done(void);
