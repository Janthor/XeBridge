#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include <string.h>
#include "xess/xell/xell.h"
#include "xess/xell/xell_d3d12.h"
#include "fg.h"
#include "xell.h"
#include "pace.h"

static_assert(sizeof(XellFrameReport) == sizeof(xell_frame_report_t), "AutoPace.h's frame report");

extern "C" __declspec(dllimport) void xb_complete(void *);

static xell_context_handle_t g_xell;
// frames xellSleep returned for with the markers on: only they may be given markers
static volatile uint32_t g_slept[8];
// the sleep asked for and not answered yet
static void *volatile g_req;
static uint32_t g_frame, g_hold;
static HANDLE g_go;
static Pace g_pace;
#define FNP(n) static decltype(&::n) p_##n
FNP(xellD3D12CreateContext);
FNP(xellSetSleepMode);
FNP(xellSleep);
FNP(xellAddMarkerData);
FNP(xellSetLoggingCallback);
FNP(xellGetFramesReports);
#define LD(h, n)                                                                                                       \
    do {                                                                                                               \
        *(void **)&p_##n = (void *)GetProcAddress(h, #n);                                                              \
        if (!p_##n) {                                                                                                  \
            L("fg: missing " #n);                                                                                      \
            return 0;                                                                                                  \
        }                                                                                                              \
    } while (0)

int xell_load(HMODULE dll) {
    LD(dll, xellD3D12CreateContext);
    LD(dll, xellSetSleepMode);
    LD(dll, xellSleep);
    LD(dll, xellAddMarkerData);
    LD(dll, xellSetLoggingCallback);
    LD(dll, xellGetFramesReports);
    return 1;
}

static void xell_log(const char *m, xell_logging_level_t lv) {
    if (strncmp(m, "Sleep() called", 14)) // one a frame: it would be most of the log
        L("xell[%d]: %s", lv, m);
}
// XeLL's own record of the last frames, for the tests' log: times in ms from the frame's SIMULATION_START
static void xell_reports(uint32_t now) {
    static xell_frame_report_t r[64];
    if (p_xellGetFramesReports(g_xell, r))
        return;
    int n = 0, slow = 0, shown = 0;
    double sim = 0, from = 0, to = 0, p0 = 0, p1 = 0;
    for (int back = 1; back <= 64; back++) { // newest first, those that got as far as their present
        const xell_frame_report_t *x = nullptr;
        for (const xell_frame_report_t &c : r)
            if (c.m_frame_id == now - back && c.m_present_end_ts && c.m_sim_start_ts)
                x = &c;
        if (!x)
            continue;
        auto ms = [&](uint64_t t) { return t ? (double)(int64_t)(t - x->m_sim_start_ts) / 1e6 : -1.0; };
        n++;
        slow += ms(x->m_sim_end_ts) > 5;
        sim += ms(x->m_sim_end_ts);
        from += ms(x->m_render_submit_start_ts);
        to += ms(x->m_render_submit_end_ts);
        p0 += ms(x->m_present_start_ts);
        p1 += ms(x->m_present_end_ts);
        if (shown++ < 4)
            L("xell report %u: sim 0-%.2f submit %.2f-%.2f present %.2f-%.2f ms", x->m_frame_id, ms(x->m_sim_end_ts),
              ms(x->m_render_submit_start_ts), ms(x->m_render_submit_end_ts), ms(x->m_present_start_ts),
              ms(x->m_present_end_ts));
    }
    if (n)
        L("xell reports: mean of %d: sim 0-%.2f (%d over 5 ms) submit %.2f-%.2f present %.2f-%.2f ms", n, sim / n, slow,
          from / n, to / n, p0 / n, p1 / n);
}

// The low latency's wait. XeLL alone does not hold the game back here, this does. The arithmetic is xess-xmx's
// AutoPace.h, unchanged; the clock, the reports and the wait are those of its AutoPaceWait (XellHook.cpp) (MIT,
// xess_xmx/LICENSE). There it is hooked into xellSleep, here it follows our own call: no Intel DLL is changed
static void pace_wait(uint32_t frame) {
    static XellFrameReport r[64];
    static const auto delay = (LONG(NTAPI *)(BOOLEAN, PLARGE_INTEGER))(void *)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtDelayExecution");
    static double late = 1.0; // ms by which the wake-up has come late, lately
    static int said;
    LARGE_INTEGER hz, now, t;
    QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&now);
    const uint64_t ns = (uint64_t)(now.QuadPart / hz.QuadPart) * 1000000000ull +
                        (uint64_t)(now.QuadPart % hz.QuadPart) * 1000000000ull / (uint64_t)hz.QuadPart;
    g_pace.Gap(frame, ns);
    if (!g_pace.Start(ns, !g_fgoff, true, "the bridge's switch", L))
        return;
    memset(r, 0, sizeof r);
    if (p_xellGetFramesReports(g_xell, (xell_frame_report_t *)r))
        return;
    const double ms = g_pace.Wait(r, frame, L);
    if (ms < 0)
        return;
    if (ms > 0) {
        // NtDelayExecution in 100 ns units (Sleep takes whole ms); it stops short by the late wake-up seen recently, a
        // maximum that decays, and only that is spun
        const LONGLONG until = now.QuadPart + (LONGLONG)(ms * hz.QuadPart / 1000.0);
        const double slack = std::min(2.0, std::max(0.2, late + 0.2));
        if (ms > slack) {
            const double ask = ms - slack;
            QueryPerformanceCounter(&t);
            const LONGLONG from = t.QuadPart;
            LARGE_INTEGER rel;
            rel.QuadPart = -(LONGLONG)(ask * 10000.0);
            if (delay)
                delay(FALSE, &rel);
            else
                Sleep((DWORD)ask);
            QueryPerformanceCounter(&t);
            late = std::max((t.QuadPart - from) * 1000.0 / hz.QuadPart - ask, late * 0.98);
        }
        QueryPerformanceCounter(&t);
        const LONGLONG spin = t.QuadPart;
        while (t.QuadPart < until) {
            SwitchToThread();
            QueryPerformanceCounter(&t);
        }
        if (!said++)
            L("xell: low latency: the bridge's own wait, after xellSleep, is holding the game now (%.1f ms at frame %u)",
              ms, frame);
        g_pace.Slept((t.QuadPart - now.QuadPart) * 1000.0 / hz.QuadPart,
                     (t.QuadPart - spin) * 1000.0 / hz.QuadPart);
    }
    g_pace.Done(L);
}

// XeLL's sleep has a thread of its own: the calls queued behind it (XeSS, XeFG, markers) come from other game threads
static DWORD WINAPI sleeper(void *) {
    const int test = GetEnvironmentVariableA("XESSB_TEST_XELL_LOG", nullptr, 0) != 0;
    LARGE_INTEGER hz, a, b;
    QueryPerformanceFrequency(&hz);
    double sum = 0, top = 0;
    unsigned n = 0;
    for (;;) {
        WaitForSingleObject(g_go, INFINITE);
        const uint32_t frame = g_frame, hold = g_hold;
        QueryPerformanceCounter(&a);
        xell_result_t xr = p_xellSleep(g_xell, frame);
        if (hold) // before SIMULATION_START: the game has not started the frame yet
            pace_wait(frame);
        QueryPerformanceCounter(&b);
        if (hold) {
            g_slept[frame % 8] = frame;
            p_xellAddMarkerData(g_xell, frame, XELL_SIMULATION_START);
        }
        if (test) {
            double ms = 1000.0 * (b.QuadPart - a.QuadPart) / hz.QuadPart;
            sum += ms;
            top = ms > top ? ms : top;
            if (xr && n == 0)
                L("xell: xellSleep %d", xr);
            if (++n == 256) {
                L("xell: %u sleeps up to frame %u, mean %.3f ms, max %.3f", n, frame, sum / n, top);
                xell_reports(frame);
                sum = top = 0;
                n = 0;
            }
        }
        void *r = g_req;
        g_req = nullptr;
        xb_complete(r);
    }
}
xell_context_handle_t xell_create(ID3D12Device *dev) {
    xell_result_t xr = p_xellD3D12CreateContext(dev, &g_xell);
    xell_sleep_params_t sp = {};
    sp.bLowLatencyMode = 1;
    if (xr)
        return nullptr;
    if (GetEnvironmentVariableA("XESSB_TEST_XELL_LOG", nullptr, 0))
        p_xellSetLoggingCallback(g_xell, XELL_LOGGING_LEVEL_DEBUG, xell_log);
    p_xellSetSleepMode(g_xell, &sp);
    // AutoPace.h here is newer than the igdext64.dll the bridge was measured with, which has no inside-Present term
    g_pace.late = false;
    g_go = CreateSemaphoreA(nullptr, 0, 1, nullptr);
    CreateThread(nullptr, 0, sleeper, nullptr, 0, nullptr);
    return g_xell;
}
// low latency mode and the frame cap (minimum interval between game frames, 0 = no cap)
extern "C" void xell_cfg(uint32_t lowlat, uint32_t interval_us) {
    if (!g_xell || !p_xellSetSleepMode)
        return;
    xell_sleep_params_t sp = {};
    sp.bLowLatencyMode = lowlat ? 1 : 0;
    sp.minimumIntervalUs = interval_us;
    p_xellSetSleepMode(g_xell, &sp);
    L("xell: low latency %u, minimum interval %u us", lowlat, interval_us);
}
// answers `req` when XeLL lets the game start this frame; hold: the frame gets its markers, the first one now
extern "C" void xell_frame(uint32_t frame, uint32_t hold, void *req) {
    if (!g_go) {
        xb_complete(req);
        return;
    }
    g_req = req; // the only one: the native side asks for no sleep while one is out
    g_frame = frame;
    g_hold = hold;
    ReleaseSemaphore(g_go, 1, nullptr);
}
extern "C" void xell_mark(uint32_t frame, uint32_t marker) {
    if (g_xell && frame && g_slept[frame % 8] == frame)
        p_xellAddMarkerData(g_xell, frame, (xell_latency_marker_type_t)marker);
}
