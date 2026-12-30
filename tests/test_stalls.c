// The stall recorder outside any game: the real layer over test_swapchain.c's fake driver, a game thread of 4 ms frames
// and the real presenter, with a delay planted (test_stall) in one stretch after another. Each is announced in the
// recorder's actions.log and on stdout; `tests/stalls.py prove` builds it, samples it and judges the lines.
#define main swapchain_main
#include "test_swapchain.c"
#undef main
#include "../src/layer/frametime.h"
#include <sys/prctl.h>

static int frames, hungry; // hungry: the game's work needs the processor, as an engine's does
static void game_work(void) {
    if (!hungry) {
        usleep(4000);
        return;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
    do
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
    while ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6 < 4);
}
static void one(int direct_every) {
    uint32_t i = game_acquire();
    xb_QueueSubmit(q, 0, NULL, VK_NULL_HANDLE);
    VkFence f = VK_NULL_HANDLE;
    xb_WaitForFences(dev, 1, &f, VK_TRUE, 0);
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    xb_WaitSemaphores(dev, &wi, 0);
    xb_QueueWaitIdle(q);
    game_work();
    FG.pend.valid = direct_every && ++frames % direct_every;
    game_present(i);
}
static void run_for(double ms, int direct_every) {
    for (double end = now_ms() + ms; now_ms() < end;)
        one(direct_every);
}
static void say(int v) {
    char p[400];
    snprintf(p, sizeof p, "%s/actions.log", getenv("XESSB_STALLS"));
    FILE *f = fopen(p, "a");
    struct timespec w;
    clock_gettime(CLOCK_REALTIME, &w);
    fprintf(f, "%.3f %.3f plant %d\n", now_ms(), w.tv_sec + w.tv_nsec / 1e9, v);
    fclose(f);
    printf("PLANT %d\n", v);
    fflush(stdout);
}
static VkResult m_sems(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t t) { return VK_SUCCESS; }

// g_qlock taken by a thread the game then waits for, in no stretch of its own: once for 80 ms, and in holds too short to
// be kept, one after another for 80 ms
static void *hold_once(void *a) {
    prctl(PR_SET_NAME, "holder");
    LOCK(g_qlock);
    usleep(80000);
    lk_unlock(&g_qlock);
    usleep(700000); // (stays for the watcher to read its name, as a game's threads do)
    return NULL;
}
static void *hold_often(void *a) {
    prctl(PR_SET_NAME, "looper");
    for (double end = now_ms() + 80; now_ms() < end;) {
        LOCK(g_qlock);
        usleep(1000);
        lk_unlock(&g_qlock);
    }
    usleep(700000);
    return NULL;
}
static void taken_from_the_game(int v, void *(*taker)(void *)) {
    run_for(300, 10);
    say(v);
    pthread_t t;
    pthread_create(&t, NULL, taker, NULL);
    usleep(2000); // it has the lock
    run_for(600, 10);
    pthread_join(t, NULL);
}

int main(void) {
    setup();
    D.WaitForFences = (PFN_vkWaitForFences)stub;
    D.WaitSemaphores = m_sems;
    D.QueueWaitIdle = (PFN_vkQueueWaitIdle)stub;
    fifo = 0;
    make_sc();
    fg_up(0);
    run_for(1500, 10); // the median needs intervals, the sampler the threads
    // at 3x, one frame in ten straight to the screen (no capture: the drain and the direct present)
    static const int k_fg[] = {SP_SUBMIT,  100 + SP_SUBMIT,  SP_ACQUIRE, 100 + SP_ACQUIRE, SP_FENCE,
                               SP_SEMAPHORE, SP_IDLE,        100 + SP_IDLE, SP_PRESENT,    100 + SP_PRESENT,
                               SP_CAP,     SP_AFTER,         SP_HELD,    SP_RECORD,        SP_CAPSUBMIT,
                               100 + SP_CAPSUBMIT, SP_XEFG,  SP_DRAIN,   SP_REMAKE,        SP_P_OUTPUT,
                               SP_P_ACQUIRE, 100 + SP_P_ACQUIRE, SP_P_COPYDONE, SP_P_RECORD, SP_P_SUBMIT,
                               100 + SP_P_SUBMIT, SP_P_COPY, SP_P_PACE,  SP_P_PRESENT,     100 + SP_P_PRESENT};
    for (int i = 0; i < (int)(sizeof k_fg / sizeof *k_fg); i++) {
        say(k_fg[i]);
        g_test_stall = k_fg[i];
        run_for(600, 10);
        g_test_stall = 0;
    }
    // what the game calls now and then
    for (int k = 0; k < 3; k++) {
        int v = k == 0 ? SP_WAITPRESENT : k == 1 ? SP_WAITFRAME : SP_SWAPCHAIN;
        run_for(300, 10);
        say(v);
        g_test_stall = v;
        if (k == 0)
            xb_WaitForPresentKHR(dev, VK_NULL_HANDLE, 1, 0);
        else if (k == 1) { // an id the layer holds for the presenter, already shown
            FG.pid_first = g_fg_pid_last = FG.pid_done = 1;
            xb_WaitForPresentKHR(dev, sc, 1, 0);
            FG.pid_first = 0;
        } else
            create_sc(sc, 320);
        run_for(600, 10);
        g_test_stall = 0;
    }
    taken_from_the_game(97, hold_once);
    taken_from_the_game(98, hold_often);
    // frame generation at 1x: the game's present goes through the HUD's path
    g_want_mult = 1;
    run_for(600, 1);
    say(SP_HUD);
    g_test_stall = SP_HUD;
    run_for(600, 1);
    g_test_stall = 0;
    hungry = 1;
    run_for(1000, 1);
    printf("BURN\n");
    fflush(stdout);
    run_for(2000, 1);
    down();
    printf("DONE\n");
    return 0;
}
