#include "common.h"
#include "xess.h"
#include "pacing.h"
#include "frametime.h"
#include "limiter.h"
#include "xell.h"
#include "fg.h"
#include "presenter.h"
#include "swapchain.h"
#include "present.h"
#include "config.h"
#include "overlay.h"
#include "hudpass.h"
#include "device.h"
#include "input_sdl.h"

// The frame cap's look at the GPU: a fence behind all the work the present queue has so far, which is the game's frame.
// Waits up to ms for it; 1: done. 0 too when the frame before is still on the GPU
typedef struct {
    Dev *D;
    VkQueue q;
} Gpu;
static int gpu_wait(void *arg, double ms) {
    const Gpu *g = arg;
    Dev *D = g->D;
    if (!D->cap_fence) {
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        if (D->CreateFence(D->h, &fi, NULL, &D->cap_fence))
            return 0;
    }
    if (D->GetFenceStatus(D->h, D->cap_fence) != VK_SUCCESS)
        return 0;
    D->ResetFences(D->h, 1, &D->cap_fence);
    LOCK(g_qlock);
    VkResult r = D->QueueSubmit(g->q, 0, NULL, D->cap_fence);
    lk_unlock(&g_qlock);
    return !r && D->WaitForFences(D->h, 1, &D->cap_fence, VK_TRUE, (uint64_t)(ms * 1e6)) == VK_SUCCESS;
}

// The low latency wait's fences, one after each present, in turn: a deep queue may still hold the ones before
static unsigned g_ll_marks;
static int ll_mark(void *arg) {
    const Gpu *g = arg;
    Dev *D = g->D;
    VkFence *f = &D->ll_fence[g_ll_marks % 4];
    if (!*f) {
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        if (D->CreateFence(D->h, &fi, NULL, f))
            return 0;
    }
    if (D->GetFenceStatus(D->h, *f) != VK_SUCCESS)
        return 0;
    LOCK(g_qlock); // (the submit hooks ask ll_last's status under it)
    D->ResetFences(D->h, 1, f);
    VkResult r = D->QueueSubmit(g->q, 0, NULL, *f);
    D->ll_last = r ? VK_NULL_HANDLE : *f;
    D->ll_q = g->q;
    D->ll_sub = 0;
    lk_unlock(&g_qlock);
    g_ll_marks += !r;
    return !r;
}
static int ll_fence_wait(void *arg, int back, double ms) {
    Dev *D = ((const Gpu *)arg)->D;
    return D->WaitForFences(D->h, 1, &D->ll_fence[(g_ll_marks - 1 - back) % 4], VK_TRUE, (uint64_t)(ms * 1e6)) ==
           VK_SUCCESS;
}
static const LimitFences LL_FENCES = {ll_mark, ll_fence_wait};

static int fg_runs(void) { return FG.state == 1 && FG.run && !fg_bypass(); }

// what the trace line of one game present is measured from
typedef struct {
    double in, paced, cap, thr; // entry, after the frame cap; st_cap and st_thr at entry
    double held, captured;      // what a frame sent to XeFG waited for held images and for its capture
    uint32_t frame;             // XeLL's number for it, 0: none
    double slept;               // XeLL's sleep, after the present's work
} Entry;

// Where rhythm and latency meet frame generation, once per game present. The order matters: the multiplier, XeLL's
// settings, the frame cap, XeLL's sleep
static void frame_start(Dev *D, VkQueue q, Entry *e) {
    env_load();
    Gpu g = {D, q};
    LimitGpu gpu = D->on ? gpu_wait : NULL;
    if (fg_runs()) {
        int switched = fg_apply_mult();
        xell_config(1, switched); // on: XeFG makes no frames without it. Every multiplier change sends it again
        if (g_fps_limit > 0 && mu_now() > 0)
            limit_multi(1000.0 * mu_now() / g_fps_limit, mu_now(), gpu, &g); // one game frame per `mult` shown
        // the sleep this frame is owed, unless low latency had it at the end of the present before
        if (e->frame)
            e->slept = xell_next(e->frame - 1, 0);
    } else if (g_fps_limit > 0)
        limit_single(1000.0 / g_fps_limit, gpu, &g);
}

static void trace_open(void) {
    if (!g_tr && getenv("XESSB_TRACE")) {
        static int once;
        if (!once++)
            g_tr = fopen(getenv("XESSB_TRACE"), "w");
    }
}

static void log_first_presents(const VkPresentInfoKHR *pi) {
    static int n;
    if (n++ < 2)
        LOG("QueuePresentKHR: state %d run %d pend %d sc %p/%p n %u", FG.state, FG.run, FG.pend.valid,
            (void *)(pi->swapchainCount ? pi->pSwapchains[0] : 0), (void *)FG.sc, pi->swapchainCount);
}

// ---- frame generation path ----

static int xefg_takes(const VkPresentInfoKHR *pi) {
    return FG.state == 1 && FG.run && FG.pend.valid && pi->swapchainCount == 1 && pi->pSwapchains[0] == FG.sc &&
           pi->pImageIndices[0] < FG.nimg;
}

static void claim_queue(VkQueue q) {
    if (!FG.queue) {
        FG.queue = q;
        FG.qfam = (uint32_t)((uintptr_t)map_get(&g_qfam, (uint64_t)q)) - 1;
    }
    // no queue of its own: the presenter shares the game's (set before the first frame reaches it)
    if (!FG.pq)
        FG.pq = FG.queue;
}

static void read_present_chain(const VkPresentInfoKHR *pi, uint64_t *pid, VkFence *pfence) {
    for (const VkBaseInStructure *b = pi->pNext; b; b = b->pNext) {
        if (b->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR) {
            const VkPresentIdKHR *p = (const void *)b;
            if (p->swapchainCount && p->pPresentIds)
                *pid = p->pPresentIds[0];
        } else if (b->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT) {
            const VkSwapchainPresentFenceInfoEXT *p = (const void *)b;
            if (p->swapchainCount && p->pFences)
                *pfence = p->pFences[0];
        }
    }
}

// the game must not run far ahead of what is shown: images it presented wait here
static void wait_held_room(void) {
    double t0 = now_ms();
    Span s;
    sp_begin(&s, SP_HELD);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 100000000;
    if (ts.tv_nsec >= 1000000000)
        ts.tv_sec++, ts.tv_nsec -= 1000000000;
    pthread_mutex_lock(&FG.mu);
    while (FG.run && FG.nheld >= 3 && pthread_cond_timedwait(&FG.cv, &FG.mu, &ts) == 0) {
    }
    pthread_mutex_unlock(&FG.mu);
    sp_end(&s);
    st_thr += now_ms() - t0;
}

// the game's image, ready to present, goes into XeFG's back buffer input. hud: with inputs in host memory, into the
// HUD-less color's too
static void record_back_copy(Dev *D, VkCommandBuffer c, VkImage img, uint32_t slot, int hud) {
    uint32_t bpp = 0;
    fg_dxgi((uint32_t)FG.fmt[FGB_BACK], &bpp);
    ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {
        0, FG.in.in_pitch[FGB_BACK] / bpp, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {FG.ow, FG.oh, 1}};
    if (FG.shared_in) {
        ibar(D, c, FG.ini[slot][FGB_BACK], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy ic = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {FG.ow, FG.oh, 1}};
        D->CmdCopyImage(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FG.ini[slot][FGB_BACK],
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        D->CmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FG.inb[slot][FGB_BACK], 1, &rg);
        if (hud) { // (the service kept the inputs in host memory: no pass there, XeFG is given the final image)
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_TRANSFER_WRITE_BIT}; // over fg_capture's copy
            D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL,
                                  0, NULL);
            D->CmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FG.inb[slot][FGB_HUDLESS], 1, &rg);
        }
    }
}

// compose: XeFG will take the frame's HUD-less color, and the pass makes it from XeSS' output as captured. *composed
// and *changed: as hp_record says
static VkCommandBuffer record_capture(Dev *D, uint32_t idx, uint32_t slot, int compose, int *composed, int *changed) {
    VkImage img = FG.imgs[idx];
    VkCommandBuffer c = FG.pcb[slot];
    D->ResetCommandBuffer(c, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    D->BeginCommandBuffer(c, &bi);
    ov_init(D, FG.qfam);
    if (ov_active() && !ov_inframe())
        ov_update();
    else if (ov_active())
        ov_blend(D, c, img, idx, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR); /* the overlay goes into the game's frame, in the same command
                                                      buffer: XeFG sees it as UI (the HUD-less color has none) */
    record_back_copy(D, c, img, slot, FG.hud && !g_old_hudless);
    // (with a float scene, hud[slot] is written by the pass alone, composing or not)
    if (FG.hud && FG.shared_in && (compose || hp_float(FG.xfmt)))
        *composed = hp_record(D, c, slot, FG.fence, compose, changed);
    D->EndCommandBuffer(c);
    return c;
}

static VkResult submit_capture(Dev *D, VkQueue q, const VkPresentInfoKHR *pi, VkCommandBuffer c, uint32_t slot) {
    VkPipelineStageFlags *ws = calloc(pi->waitSemaphoreCount + 1, sizeof *ws);
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; i++)
        ws[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, pi->waitSemaphoreCount, pi->pWaitSemaphores, ws, 1, &c, 0, NULL};
    D->ResetFences(D->h, 1, &FG.fence[slot]);
    Span s;
    sp_begin(&s, SP_CAPSUBMIT);
    sp_lock(&s, &g_qlock);
    VkResult r = D->QueueSubmit(q, 1, &si, FG.fence[slot]);
    lk_unlock(&g_qlock);
    sp_end(&s);
    free(ws);
    return r;
}

static void signal_present_fence(Dev *D, VkQueue q, VkFence pfence) {
    if (pfence) {
        Span s;
        sp_begin(&s, SP_CAPSUBMIT);
        sp_lock(&s, &g_qlock);
        D->QueueSubmit(q, 0, NULL, pfence);
        lk_unlock(&g_qlock);
        sp_end(&s);
    }
}

// the game's present interval, which pacing divides by the multiplier
static void measure_game_interval(void) {
    static double lt;
    double t = now_ms();
    g_gts[g_gn++ % TS_N] = t;
    if (lt > 0 && t - lt < 100.0)
        g_fg_dt = g_fg_dt > 0 ? g_fg_dt * 0.9 + (t - lt) * 0.1 : t - lt;
    lt = t;
}

static void count_sent(uint64_t pid) {
    pthread_mutex_lock(&FG.mu);
    FG.pids[FG.sent % 64] = pid;
    if (pid)
        g_fg_pid_last = pid;
    FG.sent++;
    if (!FG.pid_first)
        FG.pid_first = pid;
    pthread_mutex_unlock(&FG.mu);
}

static void hold_image(uint32_t idx, uint32_t slot) {
    pthread_mutex_lock(&FG.mu);
    if (FG.nheld < 32) {
        FG.heldslot[FG.nheld] = slot;
        FG.held[FG.nheld++] = idx;
    }
    pthread_mutex_unlock(&FG.mu);
}

static void log_presenter_stats(void) {
    LOG("presenter per output: idle %.1f ms, acquire %.1f ms, copy+present wait %.1f ms (n %.0f); record %.2f submit %.2f fence %.2f pace %.2f present %.2f",
        g_pr_idle / (g_pr_n ? g_pr_n : 1), g_pr_acq / (g_pr_n ? g_pr_n : 1), g_pr_wait / (g_pr_n ? g_pr_n : 1), g_pr_n,
        g_t_rec / (g_pr_n ? g_pr_n : 1), g_t_sub / (g_pr_n ? g_pr_n : 1), g_t_fen / (g_pr_n ? g_pr_n : 1),
        g_t_pace / (g_pr_n ? g_pr_n : 1), g_t_pres / (g_pr_n ? g_pr_n : 1));
    g_pr_idle = g_pr_acq = g_pr_wait = g_pr_n = g_t_rec = g_t_sub = g_t_fen = g_t_pace = g_t_pres = 0;
}

// once per game frame; logs every 2 s
static void fg_stats(void) {
    if (!st_t0)
        st_t0 = now_ms();
    static unsigned lg, lp; // the report's counts at the last line: they also have the presents that skipped XeFG
    st_n++;
    if (now_ms() - st_t0 > 2000) {
        unsigned g = ft_count(FT_GAME), p = ft_count(FT_PRESENTED);
        double s = (now_ms() - st_t0) / 1000.0;
        log_presenter_stats();
        LOG("fg stats: %.1f games frames/s, %.1f presented/s, throttle %.1f ms/frame, capture wait %.1f ms/frame, held %d",
            (g - lg) / s, (p - lp) / s, st_thr / st_n, st_cap / st_n, FG.nheld);
        lg = g;
        lp = p;
        st_t0 = now_ms();
        st_n = 0;
        st_thr = st_cap = 0;
    }
}

// the game's frame goes to XeFG and its image is held for the presenter instead of being presented
static VkResult present_to_xefg(Dev *D, VkQueue q, const VkPresentInfoKHR *pi, Entry *e, struct FgFrame *f) {
    uint32_t idx = pi->pImageIndices[0], slot = f->slot;
    uint64_t pid = 0;
    VkFence pfence = VK_NULL_HANDLE;
    read_present_chain(pi, &pid, &pfence);
    wait_held_room();
    Span s;
    sp_begin(&s, SP_RECORD);
    int interp = g_interp_hud, composed = 0, changed = 0; // read once: the pass and XeFG's composition go together
    // a test's: XeSS' output as it is, composed all the same (8 bits per channel only)
    int old = FG.hud && !interp && g_old_hudless && !hp_float(FG.xfmt);
    int compose = FG.hud && !interp && !old;
    VkCommandBuffer c = record_capture(D, idx, slot, compose, &composed, &changed);
    sp_end(&s);
    VkResult r = submit_capture(D, q, pi, c, slot);
    if (r != VK_SUCCESS) {
        fg_release();
        return r;
    }
    signal_present_fence(D, q, pfence);
    if (!fg_order_fix())
        *f = FG.pend.f; // as before: whatever was captured last
    measure_game_interval();
    ft_game(e->in);
    ft_origin(f->id, e->in, e->paced); // before XeFG can give an output of it
    count_sent(pid);
    fg_release(); // only now: the next capture takes its id from the count
    hold_image(idx, slot);
    void (*fr)(const struct FgFrame *) = (void (*)(const struct FgFrame *))dlsym(X.h, "xessb_fg_frame");
    if (!e->frame) // frame generation was not running at this present's entry
        e->frame = xell_enter();
    f->present_id = e->frame;
    // XeFG's UI composition only with the composed image: otherwise the game's HUD is interpolated with the scene. It
    // also must not interpolate between HUD-less colors of two kinds (it half erases the interface): the frame where
    // one follows the other goes without it. The pass says when (composed or the final image); the third kind is XeSS'
    // output as it is (the menu's Interpolate Game HUD)
    static int composing; // the frame before
    f->interp_hud = !(composed || old) || changed || compose != composing;
    composing = compose;
    sp_begin(&s, SP_XEFG);
    fr(f);
    sp_end(&s);
    fg_stats();
    e->held = st_thr - e->thr;
    e->captured = st_cap - e->cap;
    if (pi->pResults)
        pi->pResults[0] = VK_SUCCESS;
    return VK_SUCCESS;
}

// ---- bypass path ----

/* this present goes out as it came (bypass, or no capture: menus, loading): let every output in flight be shown
 * first, so the frames stay in order. Once per frame sent: a frame XeFG gives no output for never counts as shown */
static void drain_shown(Dev *D) {
    static uint64_t drained; /* FG.sent at the last wait */
    if (!D->on || FG.state != 1 || !FG.run || FG.sent == drained || (!fg_order_fix() && !fg_bypass()))
        return;
    drained = FG.sent;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 300 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&FG.mu);
    while (FG.run && FG.shown_frames < FG.sent)
        if (pthread_cond_timedwait(&FG.cv, &FG.mu, &ts))
            break;
    pthread_mutex_unlock(&FG.mu);
}

// no frame generation: the game's present is the real one
static int bypass_takes(Dev *D, const VkPresentInfoKHR *pi) {
    return D->on && (FG.state != 1 || (fg_bypass() && !FG.pend.valid)) && pi->swapchainCount == 1 &&
           pi->pSwapchains[0] == SW.sc && pi->pImageIndices[0] < SW.n;
}

// returns what hud_present did: 0x7fffffff means it did not present
static VkResult present_with_hud(Dev *D, VkQueue q, const VkPresentInfoKHR *pi) {
    uint32_t qfam = (uint32_t)((uintptr_t)map_get(&g_qfam, (uint64_t)q)) - 1;
    ov_init(D, qfam);
    double t = now_ms();
    g_gts[g_gn++ % TS_N] = t;
    g_sts[g_sn++ % TS_N] = t;
    return hud_present(D, q, pi);
}

// ---- direct path ----

static void log_direct_present(const VkPresentInfoKHR *pi) {
    if (FG.state == 1 && FG.run && pi->swapchainCount == 1 && pi->pSwapchains[0] == FG.sc) {
        static int n;
        if (n % 50 == 49)
            LOG("direct presents so far: %d", n + 1);
        if (n++ < 20)
            LOG("game present on the real swapchain while frame generation runs (pend %d)", FG.pend.valid);
    }
}

static VkResult present_direct(Dev *D, VkQueue q, const VkPresentInfoKHR *pi) {
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_PRESENT : SP_NONE);
    const char *at = D == g_the_dev ? "present_direct" : "present_direct/wine";
    sp_lock_at(&s, &g_qlock, "g_qlock", at);
    sp_lock_at(&s, &g_scpres, "g_scpres", at);
    VkResult r = sw_present(D, SW_DIRECT_PRESENT, q, pi);
    lk_unlock(&g_scpres);
    lk_unlock(&g_qlock);
    sp_end(&s);
    return r;
}

// a present that went out as the game's own (bypass or direct): a game frame and a presented image at once. Returns
// when it was presented
static double measure_own(const Entry *e) {
    ft_clock(0);
    ft_game(e->in);
    return ft_presented(e->in, e->paced);
}

// The trace of a present, written as it returns: `after`, the frame cap's wait after the present, is part of it.
// shown: when the game's own image was presented; 0: it went to XeFG. direct: it skipped XeFG while frame generation
// was on
static void trace_present(const Entry *e, double after, double shown, int direct) {
    if (!g_tr)
        return;
    const char *d = direct ? " D" : "";
    fprintf(g_tr, "G %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f%s\n", e->in, e->paced - e->in, e->held, e->captured, tr_ov,
            now_ms() - e->in, after, e->slept, d);
    if (shown > 0)
        fprintf(g_tr, "S %.3f 0%s\n", shown, d);
    static unsigned trn;
    if ((++trn & 31) == 0)
        fflush(g_tr);
}

static VkResult queue_present(VkQueue q, const VkPresentInfoKHR *pi) {
    Entry e = {now_ms(), 0, st_cap, st_thr, 0, 0};
    tr_ov = 0;
    trace_open();
    Dev *D = dev_of(q);
    if (D == g_the_dev)
        rec_frame(e.in, fg_runs() ? (int)mu_now() : 1);
    live_poll();
    ov_pad_tick();
    sw_game_present(pi);
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_REMAKE : SP_NONE);
    fg_remake(D, q);
    sp_end(&s);
    // XeFG needs XeLL on. Low latency adds the markers and moves the sleep to the end of the present: that is what the
    // package's wait hangs on. Read once: one present, one answer
    int hold = fg_runs() && g_low_latency;
    if (fg_runs())
        e.frame = xell_enter(); // before any wait: the game is done with this frame
    sp_begin(&s, D == g_the_dev ? SP_CAP : SP_NONE);
    frame_start(D, q, &e);
    sp_end(&s);
    e.paced = now_ms();
    pace_report();
    sw_report();
    log_first_presents(pi);
    struct FgFrame f;
    int takes = xefg_takes(pi);
    if (takes)
        claim_queue(q);
    takes = takes && q == FG.queue && fg_take(&f);
    fg_count_present(pi, takes);
    VkResult r = (VkResult)0x7fffffff;
    double shown = 0;
    int direct = 0;
    if (takes)
        r = present_to_xefg(D, q, pi, &e, &f);
    else {
        sp_begin(&s, D == g_the_dev ? SP_DRAIN : SP_NONE);
        drain_shown(D);
        sp_end(&s);
        if (bypass_takes(D, pi)) {
            sp_begin(&s, D == g_the_dev ? SP_HUD : SP_NONE);
            r = present_with_hud(D, q, pi);
            sp_end(&s);
        }
        if (r == (VkResult)0x7fffffff) {
            direct = FG.state == 1 && FG.run && !fg_bypass();
            log_direct_present(pi);
            r = present_direct(D, q, pi);
        }
        if (r >= 0)
            shown = measure_own(&e);
    }
    double after = 0; // the work is done, the capture's entry is free and no lock is held
    sp_begin(&s, D == g_the_dev ? SP_AFTER : SP_NONE);
    // without frame generation only: next to XeFG Intel takes no latency reducer but its own
    if (!takes && r >= 0 && D == g_the_dev && D->on && !fg_runs()) {
        Gpu g = {D, q};
        LOCK(g_qlock);
        double sub = D->ll_sub;
        int busy = D->ll_busy;
        lk_unlock(&g_qlock);
        after = limit_low_latency(&LL_FENCES, &g, sub, busy);
    }
    after += limit_after();
    if (g_fps_limit > 0)
        ft_cap_wait(e.paced - e.in, after);
    if (e.frame && fg_runs()) {
        if (hold) // last: from here the game goes back to read its input
            e.slept += xell_next(e.frame, 1);
        ft_xell_sleep(e.slept);
    }
    sp_end(&s);
    if (r >= 0)
        trace_present(&e, after, shown, direct);
    if (D == g_the_dev)
        rec_frame_done();
    return r;
}

// the layer's present, told apart from the game's time outside it: a capture's wait only times out there (the frame
// cap's wait after the present is inside: a capture waiting for the next present must not time out on it)
VKAPI_ATTR VkResult VKAPI_CALL xb_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR *pi) {
    fg_present_enter();
    VkResult r = queue_present(q, pi);
    fg_present_leave();
    return r;
}
