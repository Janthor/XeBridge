#include "common.h"
#include "pacing.h"
#include "frametime.h"
#include "fg.h"
#include "presenter.h"
#include "swapchain.h"
#include "overlay.h"
#include "config.h"
#include "device.h"
#include <errno.h>

// the presenter: every frame XeFG produced goes to a swapchain image, the game's own first
double g_pr_idle, g_pr_acq, g_pr_wait, g_pr_n, g_t_rec, g_t_sub, g_t_fen, g_t_pace, g_t_pres;
// The game's wait for frame `fd` is answered (vkWaitForPresentKHR); never taken back. Call with FG.mu held
static void frame_answered(uint64_t fd) {
    if (fd && fd <= FG.sent && FG.pids[(fd - 1) % 64] > FG.pid_done) {
        FG.pid_done = FG.pids[(fd - 1) % 64];
        pthread_cond_broadcast(&FG.cv);
    }
}
// frames up to `fd` count as shown. Call with FG.mu held
static void frames_shown(uint64_t fd) {
    if (fd > FG.shown_frames) {
        FG.shown_frames = fd;
        frame_answered(fd);
        pthread_cond_broadcast(&FG.cv);
    }
}
// One more output of frame `id` is out. A frame is shown once its `mult`th output is, or one of a later frame, or none
// has followed for a while (next_output): XeFG gives some frames a single output (the first two, and after a pause)
// shortcut: an output counted for the frame after its own (fg_out_cb) makes that one count one output early
static void count_shown(uint64_t id) {
    FG.shown++;
    pthread_mutex_lock(&FG.mu);
    if (id > FG.out_id) {
        FG.out_id = id;
        FG.out_n = 0;
    }
    if (id && id == FG.out_id)
        frames_shown(++FG.out_n >= (FG.in.mult_ok ? FG.in.mult_ok : 1) ? id : id - 1);
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
}
// The game waits for its frame to appear, so its wait is answered with the frame's first image, not its last: outputs
// are paced by the game's own interval, and each would wait for the other. An output can carry the frame after its own
// (fg_out_cb): when the frame before got fewer outputs than the multiplier, that many of this one's may be its
typedef struct {
    uint64_t id;      // the newest frame an output carried
    unsigned n, skip; // how many did, and how many of them may belong to the frame before
} First;
static void answer_first(First *f, uint64_t id, int presented) {
    pthread_mutex_lock(&FG.mu);
    if (id != f->id) {
        unsigned m = FG.in.mult_ok;
        f->skip = f->id && f->n < m ? m - f->n : 0;
        f->id = id;
        f->n = 0;
    }
    if (++f->n > f->skip && presented && !g_old_present_wait)
        frame_answered(id);
    pthread_mutex_unlock(&FG.mu);
}
// a presenter copy is done: its out slot is free again, and the output counts as shown
static void pr_done(Dev *D, int k, int *busy, const Out *pout) {
    double tw = now_ms();
    Span s;
    sp_begin(&s, SP_P_COPYDONE);
    D->WaitForFences(D->h, 1, &FG.rfence[k], VK_TRUE, 3000000000ull);
    sp_end(&s);
    g_pr_wait += now_ms() - tw;
    busy[k] = 0;
    FG.in.out_consumed = pout[k].seq;
    count_shown(pout[k].id);
}
// the copies in flight are done, oldest first
static void flush_copies(Dev *D, int *busy, const Out *pout, uint64_t nsub) {
    for (int j = 0; j < PR_RING; j++) {
        int k = (int)((nsub + j) % PR_RING);
        if (busy[k])
            pr_done(D, k, busy, pout);
    }
}
// takes a held game image whose work is done, if any. Call with FG.mu held
static int take_held_image(Dev *D, uint32_t *idx) {
    /* a held game image is only safe once the game's own work on it has finished (its frame and the copy for XeFG):
     * writing into it earlier lets that work land on top, and the raw game frame is what gets shown. Take one whose
     * work is done; none yet: acquire another image */
    for (int k = 0; k < FG.nheld; k++)
        if (D->GetFenceStatus(D->h, FG.fence[FG.heldslot[k]]) == VK_SUCCESS) {
            *idx = FG.held[k];
            memmove(FG.held + k, FG.held + k + 1, (FG.nheld - k - 1) * sizeof FG.held[0]);
            memmove(FG.heldslot + k, FG.heldslot + k + 1, (FG.nheld - k - 1) * sizeof FG.heldslot[0]);
            FG.nheld--;
            return 1;
        }
    return 0;
}

// longer than XeFG takes between two outputs of one frame
// shortcut: a fixed time; a game under 10 fps could have its last frame counted before all its outputs are out
#define QUIET_MS 50

// waits for XeFG's next output; 0 when the presenter has to stop
static int next_output(Dev *D, int *busy, const Out *pout, uint64_t nsub, Out *o, int *hold, uint32_t *idx) {
    pthread_mutex_lock(&FG.mu);
    double ti = now_ms();
    if (FG.run && FG.qh == FG.qt) {
        pthread_mutex_unlock(&FG.mu);
        flush_copies(D, busy, pout, nsub);
        pthread_mutex_lock(&FG.mu);
    } /* nothing waiting: let the copies in flight count as done */
    struct timespec quiet;
    clock_gettime(CLOCK_REALTIME, &quiet);
    quiet.tv_nsec += QUIET_MS * 1000000L;
    if (quiet.tv_nsec >= 1000000000L) {
        quiet.tv_sec++;
        quiet.tv_nsec -= 1000000000L;
    }
    while (FG.run && FG.qh == FG.qt) {
        if (FG.shown_frames >= FG.out_id)
            pthread_cond_wait(&FG.cv, &FG.mu);
        else if (pthread_cond_timedwait(&FG.cv, &FG.mu, &quiet) == ETIMEDOUT && FG.qh == FG.qt)
            frames_shown(FG.out_id); // the last frame gave fewer outputs than the multiplier
    }
    g_pr_idle += now_ms() - ti;
    if (!FG.run) {
        pthread_mutex_unlock(&FG.mu);
        return 0;
    }
    *o = FG.q[FG.qh++ % 64];
    *hold = take_held_image(D, idx);
    pthread_mutex_unlock(&FG.mu);
    return 1;
}

// 0: no image for this output
static int acquire_image(Dev *D, const Out *o, VkSemaphore as, uint32_t *idx) {
    VkResult r;
    double ta = now_ms();
    do {
        r = sw_acquire(D, SW_PRESENTER_ACQUIRE, FG.sc, 1000000000ull, as, VK_NULL_HANDLE, &FG.run, idx);
        if ((r == VK_TIMEOUT || r == VK_NOT_READY) && FG.run)
            LOG("presenter: acquire timed out (seq %lu, held %d, presented %lu, sent %lu, images %u)",
                (unsigned long)o->seq, FG.nheld, (unsigned long)FG.shown, (unsigned long)FG.sent, FG.nimg);
    } while ((r == VK_TIMEOUT || r == VK_NOT_READY) && FG.run);
    g_pr_acq += now_ms() - ta;
    if (r < 0 && r != VK_ERROR_OUT_OF_DATE_KHR)
        LOG("presenter: acquire %d", r);
    // an image the driver gave is used even when stopping: its semaphore is already on its way to being signalled
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

// An output without an image is consumed. While running it also counts as shown, or whatever waits for shown_frames to
// reach sent runs into its timeout. The copies in flight are older: they are counted first
static void drop_output(Dev *D, int *busy, const Out *pout, uint64_t nsub, const Out *o, First *first) {
    if (!FG.run) { // stopping: the output stays queued, for the next swapchain's presenter
        pthread_mutex_lock(&FG.mu);
        FG.qh--;
        pthread_mutex_unlock(&FG.mu);
        return;
    }
    flush_copies(D, busy, pout, nsub);
    FG.in.out_consumed = o->seq;
    answer_first(first, o->id, 0);
    count_shown(o->id);
}

// XeFG's output into the swapchain image
static void record_out_copy(Dev *D, VkCommandBuffer c, VkImage img, uint32_t slot) {
    uint32_t bpp = 0;
    fg_dxgi((uint32_t)FG.fmt[FGB_BACK], &bpp);
    VkBufferImageCopy rg = {0,         FG.in.out_pitch / bpp, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            {0, 0, 0}, {FG.ow, FG.oh, 1}};
    if (FG.shared_out) {
        ibar(D, c, FG.outi[slot], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImageCopy ic = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {FG.ow, FG.oh, 1}};
        D->CmdCopyImage(c, FG.outi[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else
        D->CmdCopyBufferToImage(c, FG.outb[slot], img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
}

static VkCommandBuffer record_output(Dev *D, int rk, uint32_t idx, uint32_t slot) {
    VkCommandBuffer c = FG.rcb[rk];
    D->ResetCommandBuffer(c, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    D->BeginCommandBuffer(c, &bi);
    VkImage img = FG.imgs[idx];
    ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    record_out_copy(D, c, img, slot);
    ov_hud_copy(D, c, img); /* the performance HUD, opaque, on the same copy-engine queue: no blend, no other
                               queue, nothing for XeFG to see */
    ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    D->EndCommandBuffer(c);
    return c;
}

// as: the acquire's semaphore, or none for a held game image
static VkResult submit_copy(Dev *D, int rk, VkCommandBuffer c, VkSemaphore as, VkSemaphore rs) {
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, as ? 1u : 0u, &as, &ws, 1, &c, 1, &rs};
    D->ResetFences(D->h, 1, &FG.rfence[rk]);
    int shq = FG.pq == FG.queue;
    Span s;
    sp_begin(&s, SP_P_SUBMIT);
    if (shq)
        sp_lock(&s, &g_qlock);
    VkResult r = D->QueueSubmit(FG.pq, 1, &si, FG.rfence[rk]);
    if (shq)
        lk_unlock(&g_qlock);
    sp_end(&s);
    return r;
}

// every mode waits for the copy before presenting: presenting while it is still running showed frames without the HUD,
// and once ended in a compositor protocol error (no acquire point)
static void wait_copy_and_slot(Dev *D, int rk, VkResult r, double tg, double submitted) {
    // the copy's duration varies with the GPU's load: wait for it, then hold until the clock's slot, so the present
    // itself lands on the grid
    Span s;
    sp_begin(&s, SP_P_COPY);
    if (!r)
        D->WaitForFences(D->h, 1, &FG.rfence[rk], VK_TRUE, 3000000000ull);
    sp_end(&s);
    ov_copy_done();
    double tr3 = now_ms();
    g_t_fen += tr3 - submitted;
    sp_begin(&s, SP_P_PACE);
    if (!g_pace_old)
        fg_pace(tg, g_fg_dt, FG.in.mult_ok, FG.qh != FG.qt); // unlocked: a stale value only delays the catch-up
    sp_end(&s);
    g_t_pace += now_ms() - tr3;
}

// r: what the copy's submit returned; nothing is presented if it failed
static VkResult present_output(Dev *D, VkResult r, VkSemaphore rs, uint32_t idx) {
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &rs, 1, &FG.sc, &idx, NULL};
    double tr4 = now_ms();
    Span s;
    sp_begin(&s, SP_P_PRESENT);
    if (FG.pq == FG.queue)
        sp_lock(&s, &g_qlock);
    sp_lock(&s, &g_scpres);
    VkResult pr = r ? r : sw_present(D, SW_PRESENTER_PRESENT, FG.pq, &pi);
    lk_unlock(&g_scpres); /* (always from the presenter's own queue: presenting from the game's or the
                                        compute queue costs frames) */
    if (FG.pq == FG.queue)
        lk_unlock(&g_qlock);
    sp_end(&s);
    g_t_pres += now_ms() - tr4;
    return pr;
}

// only for a present that went out
static void measure_presented(const Out *o) {
    double tn = ft_presented(o->in, o->paced);
    if (g_tr)
        fprintf(g_tr, "S %.3f %lu\n", tn, (unsigned long)o->id);
    g_sts[g_sn++ % TS_N] = tn;
}

static void log_output(VkResult pr, int *logged, uint64_t *nout) {
    if (pr && !(*logged)++)
        LOG("presenter: submit/present %d", pr);
    if (pr >= 0 && (++*nout <= 3 || *nout % 600 == 0))
        LOG("presenter: %lu frames presented (%u held game images)", (unsigned long)*nout, (unsigned)FG.nheld);
}

void *fg_presenter(void *arg) {
    (void)arg;
    Dev *D = FG.D;
    uint64_t nout = 0, nsub = 0;
    int logged = 0, busy[PR_RING] = {0};
    Out pout[PR_RING] = {0};
    First first = {0};
    while (FG.run) {
        Out o;
        int hold = 0;
        uint32_t idx = 0;
        Span s;
        sp_begin(&s, SP_P_OUTPUT);
        if (!next_output(D, busy, pout, nsub, &o, &hold, &idx))
            break;
        sp_end(&s);
        VkSemaphore as = VK_NULL_HANDLE, rs = FG.srel[FG.nsem % 8];
        if (!hold) {
            as = FG.sacq[FG.nsem % 8];
            if (!acquire_image(D, &o, as, &idx)) {
                drop_output(D, busy, pout, nsub, &o, &first);
                continue;
            }
        }
        FG.nsem++;
        int rk = (int)(nsub % PR_RING);
        if (busy[rk])
            pr_done(D, rk, busy, pout);
        double tr0 = now_ms();
        sp_begin(&s, SP_P_RECORD);
        VkCommandBuffer c = record_output(D, rk, idx, o.slot);
        sp_end(&s);
        if (g_pace_old)
            fg_pace_old(g_fg_dt, FG.in.mult_ok);
        double tr1 = now_ms();
        g_t_rec += tr1 - tr0;
        VkResult r = submit_copy(D, rk, c, as, rs);
        double tr2 = now_ms();
        g_t_sub += tr2 - tr1;
        unsigned pn = g_pn; // only this thread ticks the pacing clock
        wait_copy_and_slot(D, rk, r, o.tg, tr2);
        VkResult pr = present_output(D, r, rs, idx);
        answer_first(&first, o.id, pr >= 0); // here: the copy is only counted one or two outputs later
        busy[rk] = 1;
        pout[rk] = o;
        nsub++;
        g_pr_n++;
        if (pr >= 0)
            measure_presented(&o);
        ft_clock(g_pn != pn ? g_pts[(g_pn - 1) % TS_N] : 0);
        log_output(pr, &logged, &nout);
    }
    flush_copies(D, busy, pout, nsub); // the next presenter starts with nothing in flight, and the counts exact
    return NULL;
}
