// The swapchain lock outside any game: the real layer over a fake driver, a game thread and the real presenter thread.
// g_scpres covers the acquires as well as the presents (docs/decisoes.md). The driver counts two threads inside it and
// keeps unguarded state for ThreadSanitizer. It also counts every use of a swapchain that is being replaced or is gone:
// frame generation follows a replaced swapchain of the same size. Built and run by test_swapchain.py. swapchain.c is
// included for its record, device.c for its maps
#include "../src/layer/device.c"
#include "../src/layer/swapchain.c"
#include <assert.h>
#include "../src/layer/fg.h"
#include "../src/layer/xess.h"
#include "../src/layer/presenter.h"
#include "../src/layer/present.h"
#include "../src/layer/config.h"
#include "../src/layer/pacing.h"

#define NIMG 6
static pthread_mutex_t mm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mc = PTHREAD_COND_INITIALIZER;
static int state[NIMG], fq[64], fqh, fqt, onscreen = -1; // 0 free 1 acquired 2 queued/on screen
static atomic_int sc_users, sc_bad, q_users[2], q_bad, fifo, locked, vrun = 1, ext_calls, signals, gots;
static atomic_int fail_presenter; // a VkResult for the presenter's acquires
static atomic_int stale, fence_busy, wait_calls;
static _Atomic uintptr_t live; // the one swapchain the driver may be asked to use, 0 while one is created
static uint64_t out_seq;
static int sc_state, q_state[2];  // unguarded on purpose: ThreadSanitizer flags them if the layer lets two calls in
static double wait_since[2], wait_max[2];

__attribute__((noinline)) static void drv_enter(void) {
    if (atomic_fetch_add(&sc_users, 1))
        sc_bad++;
    sc_state++;
    usleep(20);
}
__attribute__((noinline)) static void drv_leave(void) {
    sc_state++;
    atomic_fetch_sub(&sc_users, 1);
}
static VkResult stub(void) { return VK_SUCCESS; }
// V-Sync: the modes the surface has and those the driver can switch between (a bit per VkPresentModeKHR), and what the
// driver was last given
static unsigned surf = 15, group = 15;
static int refuse_mailbox, creates, made_n, sent_mode = -1;
static VkPresentModeKHR made_mode, made_list[16];
static uint32_t made_images;
static VkResult m_create(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a,
                         VkSwapchainKHR *o) {
    static uintptr_t handle = 0x5c;
    creates++;
    made_mode = ci->presentMode;
    made_images = ci->minImageCount;
    made_n = 0;
    for (const VkBaseInStructure *x = ci->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR) {
            const VkSwapchainPresentModesCreateInfoKHR *l = (const void *)x;
            assert(!made_n); // one list only
            made_n = (int)l->presentModeCount;
            memcpy(made_list, l->pPresentModes, l->presentModeCount * sizeof *made_list);
        }
    if (refuse_mailbox && (made_n || made_mode == VK_PRESENT_MODE_MAILBOX_KHR))
        return VK_ERROR_INITIALIZATION_FAILED;
    live = 0;
    drv_enter(); // (the old one must be nobody else's while the driver creates the new one)
    usleep(500);
    pthread_mutex_lock(&mm);
    memset(state, 0, sizeof state);
    fqh = fqt = 0;
    onscreen = -1;
    pthread_mutex_unlock(&mm);
    drv_leave();
    *o = (VkSwapchainKHR)(handle += 0x10);
    live = handle;
    return VK_SUCCESS;
}
static void m_destroy(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    uintptr_t was = (uintptr_t)sc;
    atomic_compare_exchange_strong(&live, &was, 0);
}
static VkResult m_wait(VkDevice d, VkSwapchainKHR sc, uint64_t id, uint64_t timeout) {
    wait_calls++; // the driver never saw the ids the layer took: it would sit out the timeout
    return VK_TIMEOUT;
}
static VkResult m_fence(VkDevice d, VkFence f) { return fence_busy ? VK_NOT_READY : VK_SUCCESS; }
static VkResult m_images(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *im) {
    *n = NIMG;
    for (uint32_t i = 0; im && i < NIMG; i++)
        im[i] = (VkImage)(uintptr_t)(0x100 + i);
    return VK_SUCCESS;
}
static VkResult m_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore s, VkFence f, uint32_t *idx) {
    int pr = (uintptr_t)s >= 0x200; // the presenter's semaphores
    assert(!locked || !timeout);    // never waits in the driver with the lock
    stale += (uintptr_t)sc != live;
    drv_enter();
    VkResult r = VK_SUCCESS;
    int got = -1;
    pthread_mutex_lock(&mm);
    if (pr && fail_presenter)
        r = fail_presenter;
    else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = timeout > 100000000000ull ? 100000000000ull : timeout;
        ts.tv_sec += ns / 1000000000ull;
        ts.tv_nsec += ns % 1000000000ull;
        if (ts.tv_nsec >= 1000000000)
            ts.tv_sec++, ts.tv_nsec -= 1000000000;
        if (!wait_since[pr])
            wait_since[pr] = now_ms();
        for (;;) {
            for (int i = 0; i < NIMG && got < 0; i++)
                if (!state[i])
                    got = i;
            if (got >= 0)
                break;
            if (!timeout) {
                r = VK_NOT_READY;
                break;
            }
            if (pthread_cond_timedwait(&mc, &mm, &ts)) {
                r = VK_TIMEOUT;
                break;
            }
        }
        if (got >= 0) {
            state[got] = 1;
            *idx = (uint32_t)got;
            gots++;
            if (s)
                signals++;
            if (now_ms() - wait_since[pr] > wait_max[pr])
                wait_max[pr] = now_ms() - wait_since[pr];
            wait_since[pr] = 0;
        }
    }
    pthread_mutex_unlock(&mm);
    drv_leave();
    return r;
}
static VkResult m_acquire2(VkDevice d, const VkAcquireNextImageInfoKHR *ai, uint32_t *idx) {
    return m_acquire(d, ai->swapchain, ai->timeout, ai->semaphore, ai->fence, idx);
}
static int qi(VkQueue q);
__attribute__((noinline)) static void q_use(VkQueue q, int us) {
    int k = qi(q);
    if (atomic_fetch_add(&q_users[k], 1))
        q_bad++;
    q_state[k]++;
    usleep(us);
    q_state[k]++;
    atomic_fetch_sub(&q_users[k], 1);
}
static VkResult m_submit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    q_use(q, 10);
    return VK_SUCCESS;
}
static atomic_int npres;
static double pres_at[64];
static VkResult m_present(VkQueue q, const VkPresentInfoKHR *pi) {
    pres_at[npres % 64] = now_ms();
    npres++;
    int mode = -1;
    for (const VkBaseInStructure *x = pi->pNext; x; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR) {
            assert(mode < 0);
            mode = (int)((const VkSwapchainPresentModeInfoKHR *)x)->pPresentModes[0];
        }
    sent_mode = mode;
    stale += (uintptr_t)pi->pSwapchains[0] != live;
    drv_enter();
    q_use(q, 100);
    pthread_mutex_lock(&mm);
    int i = (int)pi->pImageIndices[0];
    assert(state[i] == 1 || sc_bad);
    if (fifo) {
        state[i] = 2;
        fq[fqt++ % 64] = i;
    } else
        state[i] = 0;
    pthread_cond_broadcast(&mc);
    pthread_mutex_unlock(&mm);
    drv_leave();
    return VK_SUCCESS;
}
static void *vblank(void *a) { // FIFO: the compositor releases an image when the next one replaces it
    while (vrun) {
        usleep(4000);
        pthread_mutex_lock(&mm);
        if (fqh != fqt) {
            if (onscreen >= 0)
                state[onscreen] = 0;
            onscreen = fq[fqh++ % 64];
            pthread_cond_broadcast(&mc);
        }
        pthread_mutex_unlock(&mm);
    }
    return NULL;
}
static VkResult m_ext(VkPhysicalDevice p, const char *l, uint32_t *n, VkExtensionProperties *e) {
    ext_calls++;
    *n = 0;
    return VK_SUCCESS;
}
static void m_mem2(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties2 *m) {}
static VkResult m_modes(VkPhysicalDevice p, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *m) {
    *n = 0;
    for (int k = 0; k < 4; k++)
        if (surf >> k & 1)
            m[(*n)++] = (VkPresentModeKHR)k;
    return VK_SUCCESS;
}
static VkResult m_caps(VkPhysicalDevice p, const VkPhysicalDeviceSurfaceInfo2KHR *si, VkSurfaceCapabilities2KHR *c) {
    VkPresentModeKHR asked = ((const VkSurfacePresentModeKHR *)si->pNext)->presentMode;
    c->surfaceCapabilities.minImageCount = asked == VK_PRESENT_MODE_MAILBOX_KHR ? 4 : 3; // as Wayland's
    VkSurfacePresentModeCompatibilityKHR *k = c->pNext;
    if (k) {
        k->presentModeCount = 0;
        k->pPresentModes[k->presentModeCount++] = asked;
        for (int m = 0; m < 4 && (unsigned)asked < 4 && group >> asked & 1; m++)
            if (m != (int)asked && (group & surf) >> m & 1)
                k->pPresentModes[k->presentModeCount++] = (VkPresentModeKHR)m;
    }
    return VK_SUCCESS;
}
static void *m_gipa(VkInstance i, const char *n) {
    if (!strcmp(n, "vkGetPhysicalDeviceSurfacePresentModesKHR"))
        return (void *)m_modes;
    if (!strcmp(n, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"))
        return (void *)m_caps;
    if (!strcmp(n, "vkEnumerateDeviceExtensionProperties"))
        return (void *)m_ext;
    if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties2"))
        return (void *)m_mem2;
    return NULL;
}
static int by_hand; // the case gives each frame's outputs itself
static void give(uint64_t id, int n) {
    pthread_mutex_lock(&FG.mu);
    for (int i = 0; i < n; i++) {
        while (FG.qt - FG.qh >= 64) // the ring is full: XeFG's side waits too
            pthread_cond_wait(&FG.cv, &FG.mu);
        FG.q[FG.qt++ % 64] = (Out){0, ++out_seq, 0, id};
        pthread_cond_broadcast(&FG.cv);
    }
    pthread_mutex_unlock(&FG.mu);
}
void xessb_fg_frame(const struct FgFrame *f) {
    pthread_mutex_lock(&FG.mu);
    uint64_t id = FG.sent; // counted before the frame is handed over
    pthread_mutex_unlock(&FG.mu);
    if (!by_hand)
        give(id, 3);
}
void xessb_fg_mult(uint32_t m) {}
void xessb_xell_cfg(void) {}
void xessb_xell_sleep(void) {}

static struct {
    void *key;
} vkdev = {&vkdev}, vkq = {&vkdev}, vkq2 = {&vkdev};
static Dev D;
static VkDevice dev;
static VkQueue q, q2;
static VkSwapchainKHR sc;
static int qi(VkQueue x) { return x == q2; }

static uint32_t game_acquire(void) {
    uint32_t i = 99;
    VkResult r = xb_AcquireNextImageKHR(dev, sc, UINT64_MAX, VK_NULL_HANDLE, VK_NULL_HANDLE, &i);
    assert(r == VK_SUCCESS && i < NIMG);
    return i;
}
static void game_present(uint32_t i) {
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &i, NULL};
    assert(xb_QueuePresentKHR(q, &pi) == VK_SUCCESS);
}
// a real present as the layer does it (present_direct), usable from any thread
static void direct_present(uint32_t i) {
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &i, NULL};
    pthread_mutex_lock(&g_qlock);
    pthread_mutex_lock(&g_scpres);
    sw_present(&D, SW_DIRECT_PRESENT, q, &pi);
    pthread_mutex_unlock(&g_scpres);
    pthread_mutex_unlock(&g_qlock);
}
// sc becomes the new one
static void create_sc(VkSwapchainKHR old, uint32_t width) {
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.imageExtent = (VkExtent2D){width, 200};
    ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    ci.minImageCount = 3;
    ci.oldSwapchain = old;
    assert(!xb_CreateSwapchainKHR(dev, &ci, NULL, &sc));
}
static void make_sc(void) {
    FG.state = 0;
    FG.sc = 0;
    create_sc(VK_NULL_HANDLE, 320);
}
static void fg_up(int own_queue) {
    FG.queue = q;
    FG.pq = own_queue ? q2 : q;
    FG.state = 1;
    FG.run = 1;
    FG.in.mult_ok = 3;
    g_want_mult = 3;
    FG.shown = FG.sent = FG.shown_frames = 0;
    FG.out_id = FG.out_n = 0;
    FG.nheld = 0;
    FG.qh = FG.qt = 0;
    FG.pend.valid = 0;
    memset(FG.pids, 0, sizeof FG.pids);
    FG.pid_done = FG.pid_first = g_fg_pid_last = 0;
    FG.fmt[FGB_BACK] = VK_FORMAT_B8G8R8A8_UNORM;
    for (int k = 0; k < 8; k++)
        FG.sacq[k] = (VkSemaphore)(uintptr_t)(0x200 + k);
    pthread_create(&FG.th, NULL, fg_presenter, NULL);
}
static double down(void) {
    double t = now_ms();
    xb_DestroySwapchainKHR(dev, sc, NULL);
    t = now_ms() - t;
    assert(!FG.th);
    return t;
}
static void frame(int k) {
    uint32_t i = game_acquire();
    xb_QueueSubmit(q, 0, NULL, VK_NULL_HANDLE);
    FG.pend.valid = k % 10 != 9; // some frames go out directly, while the presenter runs
    game_present(i);
}
static int drain_ms(double limit) {
    double t = now_ms();
    for (;;) {
        pthread_mutex_lock(&FG.mu);
        int ok = FG.shown_frames >= FG.sent;
        pthread_mutex_unlock(&FG.mu);
        if (ok)
            return 1;
        if (now_ms() - t > limit)
            return 0;
        usleep(500);
    }
}
static void stress(const char *name, int own_queue, int isfifo, int n) {
    fifo = isfifo;
    make_sc();
    wait_max[0] = wait_max[1] = 0;
    wait_since[0] = wait_since[1] = 0;
    int b = sc_bad, qb = q_bad;
    unsigned long two = R.two_owners, ov = R.overlaps, er = R.errors;
    fg_up(own_queue);
    pthread_t v;
    vrun = 1;
    pthread_create(&v, NULL, vblank, NULL);
    for (int k = 0; k < n; k++)
        frame(k);
    usleep(100000);
    double j = down();
    vrun = 0;
    pthread_join(v, NULL);
    fprintf(stderr, "RESULT %-22s concurrent swapchain %d, queue %d, two owners %lu, overlaps %lu, errors %lu; longest wait for an image: game %.1f ms, presenter %.1f ms; presenter exit %.1f ms\n",
            name, sc_bad - b, q_bad - qb, R.two_owners - two, R.overlaps - ov, R.errors - er, wait_max[0], wait_max[1], j);
    if (locked)
        assert(sc_bad == b && q_bad == qb && R.two_owners == two && R.overlaps == ov && R.errors == er);
}

// ---- waiting with every image taken ----
static uint32_t all_busy(void) {
    fifo = 0;
    make_sc();
    for (int k = 0; k < NIMG; k++)
        game_acquire();
    return 0;
}
typedef struct {
    int presenter;
    uint64_t timeout;
    VkResult r;
    uint32_t i;
    double ms;
    atomic_int done;
} W;
static volatile int wrun = 1;
static void *waiter(void *a) {
    W *w = a;
    double t = now_ms();
    w->i = 99;
    if (w->presenter)
        do
            w->r = sw_acquire(&D, SW_PRESENTER_ACQUIRE, sc, 1000000000ull, (VkSemaphore)0x200, VK_NULL_HANDLE, &wrun,
                              &w->i);
        while (w->r == VK_TIMEOUT && wrun);
    else
        w->r = xb_AcquireNextImageKHR(dev, sc, w->timeout, (VkSemaphore)1, VK_NULL_HANDLE, &w->i);
    w->ms = now_ms() - t;
    w->done = 1;
    return NULL;
}
static void two_seconds(void) {
    all_busy();
    W g = {0, UINT64_MAX}, p = {1};
    pthread_t a, b;
    pthread_create(&a, NULL, waiter, &g);
    pthread_create(&b, NULL, waiter, &p);
    usleep(2000000);
    assert(!g.done && !p.done);
    double t = now_ms();
    direct_present(2);
    double lockwait = now_ms() - t;
    usleep(100000);
    assert(g.done + p.done == 1);
    direct_present(4);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    assert(!g.r && !p.r && g.i != p.i && (g.i == 2 || g.i == 4) && (p.i == 2 || p.i == 4));
    fprintf(stderr, "RESULT all images busy 2 s: game waited %.0f ms, presenter %.0f ms; a present meanwhile took %.2f ms\n",
            g.ms, p.ms, lockwait);
}
static void deadlines(void) {
    all_busy();
    int s0 = signals;
    for (int two = 0; two < 2; two++) {
        uint64_t to[3] = {0, 1, 50000000};
        VkResult want[3] = {VK_NOT_READY, VK_TIMEOUT, VK_TIMEOUT};
        for (int k = 0; k < 3; k++) {
            uint32_t i = 99;
            VkAcquireNextImageInfoKHR ai = {VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, NULL, sc, to[k], (VkSemaphore)1};
            double t = now_ms();
            VkResult r = two ? xb_AcquireNextImage2KHR(dev, &ai, &i)
                             : xb_AcquireNextImageKHR(dev, sc, to[k], (VkSemaphore)1, VK_NULL_HANDLE, &i);
            t = now_ms() - t;
            // unlocked, the fake driver itself says TIMEOUT for 1 ns
            assert(r == want[k] && i == 99 && t >= to[k] / 1e6 - 0.2 && t < to[k] / 1e6 + 20);
            fprintf(stderr, "RESULT acquire%s timeout %llu ns: %d after %.2f ms\n", two ? "2" : "", (unsigned long long)to[k], r, t);
        }
    }
    assert(signals == s0); // no semaphore without an image
    uint64_t to[2] = {UINT64_MAX, 500000000};
    for (int k = 0; k < 2; k++) {
        W g = {0, to[k]};
        pthread_t a;
        pthread_create(&a, NULL, waiter, &g);
        usleep(100000);
        assert(!g.done);
        direct_present((uint32_t)k);
        pthread_join(a, NULL);
        assert(!g.r && g.i == (uint32_t)k && g.ms < 130);
        fprintf(stderr, "RESULT acquire timeout %llu ns, image freed at 100 ms: %d after %.1f ms\n", (unsigned long long)to[k], g.r, g.ms);
    }
    assert(signals == s0 + 2);
}
static void exit_while_busy(int own_queue) {
    all_busy();
    fg_up(own_queue);
    xessb_fg_frame(NULL);
    usleep(1500000); // past one of the presenter's 1 s rounds
    uint64_t shown = FG.shown;
    double j = down();
    assert(FG.shown == shown);
    fprintf(stderr, "RESULT presenter exit, every image taken, %s queue: %.2f ms\n", own_queue ? "own" : "shared", j);
    if (locked)
        assert(j < 50);
}
static void lost_outputs(void) {
    fifo = 0;
    make_sc();
    fg_up(0);
    uint64_t consumed = 0;
    int e0 = ext_calls;
    unsigned long err = R.errors;
    int codes[4] = {VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_OUT_OF_DEVICE_MEMORY, 0};
    for (int k = 0; k < 40; k++) {
        fail_presenter = codes[k / 10];
        if (k == 0) {
            unsetenv("XESSB_LOG");
        }
        if (k == 1)
            assert(ext_calls == e0 && !R.dumps), setenv("XESSB_LOG", "1", 1); // log off: no VRAM, no descriptors
        unsigned long before = R.errors, dumps = R.dumps;
        frame(k % 9);
        assert(drain_ms(100)); // shown_frames reaches sent, lost outputs included
        assert(FG.in.out_consumed >= consumed);
        consumed = FG.in.out_consumed;
        if (codes[k / 10] == VK_ERROR_OUT_OF_DATE_KHR)
            assert(R.errors > before && R.dumps == dumps); // counted, not dumped
    }
    usleep(100000);
    assert(FG.shown == 40 * 3);
    assert(R.errors - err >= 40 && R.dumps == DUMP_MAX && ext_calls == e0 + DUMP_MAX);
    // leaving for 1x right after losses does not sit out its deadline
    fail_presenter = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    frame(0);
    g_want_mult = 1;
    double t = now_ms();
    frame(0);
    t = now_ms() - t;
    assert(t < 100);
    fprintf(stderr, "RESULT lost outputs: %lu errors, %u dumps, shown %llu of 120+3, switch to 1x took %.1f ms\n", R.errors - err,
            R.dumps, (unsigned long long)FG.shown, t);
    fail_presenter = 0;
    g_want_mult = 3;
    down();
}

// ---- XeFG gives some frames fewer outputs than the multiplier ----
static void *give_later(void *a) {
    usleep(20000); // as XeFG spaces a frame's outputs
    give(((uint64_t *)a)[0], (int)((uint64_t *)a)[1]);
    return NULL;
}
static void game_present_id(uint32_t i, uint64_t id);
static VkSwapchainKHR replace_sc(int destroy_first);
// frame k gets `n` outputs, the last n - 1 of them 20 ms after the first
static pthread_t outputs(uint64_t *a) {
    pthread_t t;
    give(a[0], 1);
    usleep(10000);
    a[1]--;
    pthread_create(&t, NULL, give_later, a);
    return t;
}
static void short_frames(int mult) {
    fifo = 0;
    make_sc();
    fg_up(0);
    by_hand = 1;
    FG.in.mult_ok = g_want_mult = mult;
    uint64_t total = 0;
    double slowest = 0;
    for (uint64_t k = 1; k <= 6; k++) {
        int n = k <= 2 || k == 5 ? 1 : mult; // the first two, and one after a pause
        game_present_id(game_acquire(), k);
        uint64_t a[2] = {k, (uint64_t)n};
        pthread_t t = outputs(a);
        total += n;
        if (n > 1)
            assert(FG.shown_frames < k); // its first output alone does not show it
        double t0 = now_ms();
        if (k & 1) { // a present with no capture right behind it: it goes out after every output of frame k
            FG.pend.valid = 0;
            game_present(game_acquire());
            assert(FG.shown == total && FG.shown_frames == k);
        }
        assert(xb_WaitForPresentKHR(dev, sc, k, 1000000000) == VK_SUCCESS && drain_ms(150) && FG.shown == total);
        slowest = now_ms() - t0 > slowest ? now_ms() - t0 : slowest;
        pthread_join(t, NULL);
    }
    // two short frames back to back: the second one's output is what shows the first
    game_present_id(game_acquire(), 7);
    give(7, 1);
    game_present_id(game_acquire(), 8);
    give(8, 1);
    total += 2;
    // a multiplier change right behind a short frame does not sit out its 300 ms
    int other = mult == 4 ? 2 : mult + 1;
    g_want_mult = other;
    double t0 = now_ms();
    game_present_id(game_acquire(), 9);
    double sw = now_ms() - t0;
    assert(FG.in.mult_ok == (uint32_t)other && FG.shown == total && FG.shown_frames == 8);
    uint64_t a[2] = {9, (uint64_t)other};
    pthread_t t = outputs(a);
    total += other;
    assert(FG.shown_frames == 8);
    assert(xb_WaitForPresentKHR(dev, sc, 9, 1000000000) == VK_SUCCESS);
    pthread_join(t, NULL);
    assert(drain_ms(150) && FG.shown == total && FG.in.out_consumed == out_seq);
    fprintf(stderr, "RESULT short frames, x%d then x%d: longest wait behind a frame %.0f ms, multiplier change %.0f ms\n", mult,
            other, slowest, sw);
    assert(slowest < 150 && sw < 150);
    by_hand = 0;
    g_want_mult = 3;
    down();
}

// ---- the game's present wait is answered with the frame's first image ----
typedef struct {
    uint64_t id;
    VkResult r;
    double at;
    int presents; // real presents made when it returned
    atomic_int done;
} PW;
static void *present_wait(void *a) {
    PW *w = a;
    w->r = xb_WaitForPresentKHR(dev, sc, w->id, 1000000000);
    w->at = now_ms();
    w->presents = npres;
    w->done = 1;
    return NULL;
}
static pthread_t wait_for(PW *w, uint64_t id) {
    pthread_t t;
    *w = (PW){id};
    pthread_create(&t, NULL, present_wait, w);
    return t;
}
#define DT 60.0 // the game's interval, which paces the outputs
// frame k, presented and waited for; returns the real presents made before its outputs
static int waited_frame(PW *w, pthread_t *t, uint64_t k) {
    game_present_id(game_acquire(), k);
    g_fg_dt = DT;
    int base = npres;
    *t = wait_for(w, k);
    return base;
}
// frame k gets n outputs at once, the wait already pending; returns how many of them were out when it returned
static int answered_after(uint64_t k, int n, double *late) {
    PW w;
    pthread_t t;
    int base = waited_frame(&w, &t, k);
    usleep(20000);
    assert(!w.done && npres == base); // nothing of it is out: no answer
    give(k, n);
    pthread_join(t, NULL);
    assert(w.r == VK_SUCCESS && w.presents > base && drain_ms(500) && npres == base + n);
    if (late)
        *late = w.at - pres_at[base % 64];
    return w.presents - base;
}
static void present_waits(int mult) {
    fifo = 0;
    make_sc();
    fg_up(0);
    by_hand = 1;
    FG.in.mult_ok = g_want_mult = mult;
    double step = DT / mult, ms[2];
    uint64_t k = 0;
    for (int old = 0; old < 2; old++) { // the test switch: the last image, as before
        g_old_present_wait = old;
        for (int j = 0; j < 3; j++) {
            int at = answered_after(++k, mult, &ms[old]);
            assert(old ? at == mult : at == 1);
        }
        assert(old ? ms[old] > (mult - 1) * step - 3 : ms[old] < step / 2);
    }
    g_old_present_wait = 0;
    double one;
    assert(answered_after(++k, 1, &one) == 1 && one < step / 2); // XeFG gave it a single output
    // the frame behind a short one may have that one's late outputs under its id: not answered on those
    int at = answered_after(++k, mult, NULL);
    assert(at == mult);
    assert(answered_after(++k, mult, NULL) == 1);
    assert(answered_after(++k, mult - 1, NULL) == 1);
    assert(answered_after(++k, mult + 1, NULL) == 2); // the first one is frame k - 1's
    assert(answered_after(++k, mult, NULL) == 1);

    // an output lost at the acquire is not an image: the answer waits for one that is presented
    PW w;
    pthread_t t;
    fence_busy = 1; // (no held game image: every output has to acquire)
    int base = waited_frame(&w, &t, ++k);
    fail_presenter = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    give(k, 1);
    usleep(30000);
    assert(!w.done && npres == base);
    fail_presenter = 0;
    give(k, mult - 1);
    pthread_join(t, NULL);
    assert(w.r == VK_SUCCESS && w.presents > base && drain_ms(500));
    // every one of them lost: the count of shown frames still answers
    base = waited_frame(&w, &t, ++k);
    fail_presenter = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    give(k, mult);
    pthread_join(t, NULL);
    assert(w.r == VK_SUCCESS && npres == base && drain_ms(500));
    fail_presenter = 0;
    fence_busy = 0;
    // no output at all: the wait times out, and the next frame's first image answers it
    game_present_id(game_acquire(), ++k);
    assert(xb_WaitForPresentKHR(dev, sc, k, 100000000) == VK_TIMEOUT);
    int lost = (int)k;
    base = waited_frame(&w, &t, ++k);
    pthread_t t2;
    PW w2;
    t2 = wait_for(&w2, lost);
    give(k, mult);
    pthread_join(t, NULL);
    pthread_join(t2, NULL);
    assert(!w.r && !w2.r && w2.presents > base && drain_ms(500));

    // a multiplier change behind a pending wait: the wait returns at the first image, the change after the last
    assert(answered_after(++k, mult, NULL) >= 1);
    base = waited_frame(&w, &t, ++k);
    give(k, mult);
    int other = mult == 4 ? 2 : mult + 1;
    g_want_mult = other;
    game_present_id(game_acquire(), ++k);
    pthread_join(t, NULL);
    assert(FG.in.mult_ok == (uint32_t)other && w.r == VK_SUCCESS && w.presents == base + 1 && npres == base + mult);
    give(k, other);
    assert(drain_ms(500));

    // the swapchain replaced, then destroyed, with a wait pending: it leaves at once
    for (int destroy = 0; destroy < 2; destroy++) {
        base = waited_frame(&w, &t, destroy ? 1 : ++k);
        usleep(20000);
        assert(!w.done);
        double t0 = now_ms();
        if (destroy)
            xb_DestroySwapchainKHR(dev, sc, NULL);
        else
            xb_DestroySwapchainKHR(dev, replace_sc(0), NULL);
        pthread_join(t, NULL);
        assert(w.r == VK_SUCCESS && w.at - t0 < 100);
    }
    fprintf(stderr, "RESULT present wait x%d, %.0f ms between outputs: answered %.1f ms after the first image (old key %.1f ms)\n",
            mult, step, ms[0], ms[1]);
    assert(!FG.th);
    by_hand = 0;
    g_want_mult = 3;
}

// ---- the game replaces its swapchain while frame generation runs ----
static void game_present_id(uint32_t i, uint64_t id) {
    VkPresentIdKHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR, NULL, 1, &id};
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &pid, 0, NULL, 1, &sc, &i, NULL};
    FG.pend.valid = 1;
    assert(xb_QueuePresentKHR(q, &pi) == VK_SUCCESS);
}
// the two ways a game replaces a swapchain; returns the one it had. With destroy_first 0 that one is still to destroy
static VkSwapchainKHR replace_sc(int destroy_first) {
    VkSwapchainKHR old = sc;
    if (destroy_first) {
        xb_DestroySwapchainKHR(dev, old, NULL);
        assert(FG.state == 1 && !FG.sc && !FG.th);
    }
    create_sc(destroy_first ? VK_NULL_HANDLE : old, 320);
    assert(FG.state == 1 && FG.run && FG.th && FG.sc == sc && sc != old && !FG.nheld);
    return old;
}
static void replaced(const char *name, int own_queue, int isfifo, int destroy_first) {
    fifo = isfifo;
    make_sc();
    fg_up(own_queue);
    pthread_t v;
    vrun = 1;
    pthread_create(&v, NULL, vblank, NULL);
    int b = sc_bad, qb = q_bad, st = stale;
    unsigned long two = R.two_owners, ov = R.overlaps, er = R.errors;
    uint64_t frames = 0;
    double longest = 0;
    for (int r = 0; r < 20; r++) {
        for (int k = 1; k <= 1 + r % 4; k++, frames++) // ids from 1 again on every swapchain
            game_present_id(game_acquire(), k);
        double t = now_ms(); // with outputs still on their way to the old one
        VkSwapchainKHR old = replace_sc(destroy_first);
        longest = now_ms() - t > longest ? now_ms() - t : longest;
        if (!destroy_first) {
            xb_DestroySwapchainKHR(dev, old, NULL);
            assert(FG.state == 1 && FG.run && FG.th && FG.sc == sc); // the old one's end leaves the new one alone
        }
    }
    assert(drain_ms(500));
    usleep(50000);
    down();
    vrun = 0;
    pthread_join(v, NULL);
    fprintf(stderr, "RESULT replaced, %-34s 20 times, uses of an old swapchain %d; %llu frames, %llu outputs shown; longest replacement %.1f ms\n",
            name, stale - st, (unsigned long long)frames, (unsigned long long)FG.shown, longest);
    assert(stale == st && sc_bad == b && q_bad == qb && R.two_owners == two && R.overlaps == ov && R.errors == er);
    assert(FG.sent == frames && FG.shown == 3 * frames); // no output lost
    assert(FG.in.out_consumed == out_seq);
}

typedef struct {
    VkSwapchainKHR sc;
    uint64_t id, timeout;
    VkResult r;
    double ms;
    atomic_int done;
} Wp;
static void *present_waiter(void *a) {
    Wp *w = a;
    double t = now_ms();
    w->r = xb_WaitForPresentKHR(dev, w->sc, w->id, w->timeout);
    w->ms = now_ms() - t;
    w->done = 1;
    return NULL;
}
// every image taken: the presenter sits in its acquire, and a game thread waits for the frame it cannot show
static void replaced_while_blocked(int own_queue, int destroy_first) {
    fifo = 0;
    make_sc();
    fg_up(own_queue);
    fence_busy = 1; // (no held image is free to show an output either)
    uint32_t first = game_acquire();
    for (int k = 1; k < NIMG; k++)
        game_acquire();
    game_present_id(first, 7);
    Wp w = {sc, 7, 1500000000};
    pthread_t a;
    pthread_create(&a, NULL, present_waiter, &w);
    usleep(100000);
    assert(!w.done && !FG.shown);
    int st = stale, calls = wait_calls;
    double t = now_ms();
    VkSwapchainKHR old = replace_sc(destroy_first);
    t = now_ms() - t;
    pthread_join(a, NULL);
    assert(w.r == VK_SUCCESS && w.ms < 600);
    usleep(50000);
    assert(drain_ms(500) && FG.shown == 3); // the outputs waited for the new one
    assert(stale == st);
    if (!destroy_first) { // the old one can still be asked about what the layer took from it
        assert(xb_WaitForPresentKHR(dev, old, 7, UINT64_MAX) == VK_SUCCESS && wait_calls == calls);
        xb_DestroySwapchainKHR(dev, old, NULL);
    }
    // the new one counts from 1: what the old one showed must not answer for it
    first = game_acquire();
    for (int k = 1; k < NIMG; k++)
        game_acquire();
    game_present_id(first, 1);
    assert(xb_WaitForPresentKHR(dev, sc, 1, 50000000) == VK_TIMEOUT);
    direct_present((first + 1) % NIMG); // an image for the presenter
    assert(xb_WaitForPresentKHR(dev, sc, 1, 1000000000) == VK_SUCCESS && wait_calls == calls);
    fence_busy = 0;
    assert(drain_ms(500));
    down();
    assert(stale == st);
    fprintf(stderr, "RESULT replaced while the presenter waited for an image, %s queue, %s: %.1f ms; the pending WaitForPresent returned after %.1f ms\n",
            own_queue ? "own" : "shared", destroy_first ? "destroyed first" : "as oldSwapchain", t, w.ms - 100);
}
// another size pauses frame generation until it is made again (test_remake.c); a second swapchain still turns it off
static void replaced_otherwise(int how) {
    static const char *const what[] = {"another size, as oldSwapchain", "another size, destroyed first",
                                       "a second swapchain"};
    fifo = 0;
    make_sc();
    fg_up(0);
    game_present_id(game_acquire(), 1);
    assert(drain_ms(500));
    usleep(50000); // (idle presenter: the fake driver has one set of images for every swapchain)
    VkSwapchainKHR old = sc;
    int st = stale;
    if (how == 1)
        xb_DestroySwapchainKHR(dev, old, NULL);
    create_sc(how ? VK_NULL_HANDLE : old, how == 2 ? 320 : 640);
    assert(FG.state == (how == 2 ? -1 : 2) && !FG.run);
    if (how == 0)
        assert(!FG.th && stale == st); // the presenter is gone before the driver sees the new one
    if (how != 1)
        xb_DestroySwapchainKHR(dev, old, NULL);
    assert(!FG.th);
    xb_DestroySwapchainKHR(dev, sc, NULL);
    fprintf(stderr, "RESULT replaced, %s: frame generation %s\n", what[how], how == 2 ? "off" : "paused");
}
// test_out_of_date, through the live control it is set with
static void forced_out_of_date(void) {
    make_sc();
    char p[300];
    snprintf(p, sizeof p, "%s/xessb", getenv("XDG_RUNTIME_DIR"));
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/xessb/ctl.%d", getenv("XDG_RUNTIME_DIR"), (int)getpid());
    for (int v = 1; v <= 2; v++) {
        usleep(300000); // (the control is read every 250 ms)
        FILE *f = fopen(p, "w");
        fprintf(f, "test_out_of_date=%d\n", v);
        fclose(f);
        live_poll();
        int g = gots, s = signals;
        uint32_t i = 99;
        VkAcquireNextImageInfoKHR ai = {VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, NULL, sc, 0, (VkSemaphore)1};
        VkResult r = v == 2 ? xb_AcquireNextImage2KHR(dev, &ai, &i)
                            : xb_AcquireNextImageKHR(dev, sc, 0, (VkSemaphore)1, VK_NULL_HANDLE, &i);
        assert(r == VK_ERROR_OUT_OF_DATE_KHR && i == 99 && gots == g && signals == s); // nothing taken or signalled
        usleep(300000);
        live_poll(); // the same value again: no second failure
        game_acquire();
    }
    unlink(p);
    xb_DestroySwapchainKHR(dev, sc, NULL);
    fprintf(stderr, "RESULT test_out_of_date: one failed acquire per new value\n");
}

// ---- the menu's V-Sync ----
enum { IMM = VK_PRESENT_MODE_IMMEDIATE_KHR, MBOX = VK_PRESENT_MODE_MAILBOX_KHR, FIFO_ = VK_PRESENT_MODE_FIFO_KHR,
       RELAXED = VK_PRESENT_MODE_FIFO_RELAXED_KHR };
static void asks(VkPresentModeKHR mode, const void *chain) {
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, chain};
    ci.imageExtent = (VkExtent2D){320, 200};
    ci.imageFormat = VK_FORMAT_B8G8R8A8_UNORM;
    ci.minImageCount = 3;
    ci.presentMode = mode;
    assert(!xb_CreateSwapchainKHR(dev, &ci, NULL, &sc));
    assert(ci.presentMode == mode && ci.minImageCount == 3 && ci.pNext == chain); // the game's struct is its own
}
// one present of the game with this chain: the mode the driver is told, -1 for none
static int shows(const void *chain) {
    uint32_t i = game_acquire();
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, chain, 0, NULL, 1, &sc, &i, NULL};
    sent_mode = -2;
    assert(xb_QueuePresentKHR(q, &pi) == VK_SUCCESS && sent_mode != -2 && pi.pNext == chain);
    return sent_mode;
}
// what each of the menu's values forces; Game forces nothing
static const int k_val[VS_N] = {-1, FIFO_, IMM, RELAXED, MBOX};
static int target(int asked, int v) { return v && surf >> k_val[v] & 1 ? k_val[v] : asked; }
static int listed(int m) {
    for (int i = 0; i < made_n; i++)
        if ((int)made_list[i] == m)
            return 1;
    return 0;
}
// every mode asked x every value x surfaces with and without each mode x all, some or no modes compatible, or no
// extension; then every value in turn with the game open
static void vsync_matrix(void) {
    static const unsigned k_group[] = {15, 0, 1u << FIFO_ | 1u << MBOX, 1u << IMM | 1u << MBOX};
    int cases = 0;
    for (int c = 0; c < 5; c++) // the last: no extension
        for (surf = 0; surf < 16; surf++)
            for (int asked = 0; asked < 4; asked++) {
                if (!(surf >> asked & 1)) // (a game can only ask for a mode the surface has)
                    continue;
                D.swm = c < 4;
                group = c < 4 ? k_group[c] : 15;
                unsigned can = c < 4 && group >> asked & 1 ? group & surf : 0; // what `asked` switches to
                for (int v = 0; v < VS_N; v++, cases++) {
                    g_vsync = v;
                    asks((VkPresentModeKHR)asked, NULL);
                    int t = target(asked, v), count = 1, images = 3;
                    for (int m = 0; m < 4; m++)
                        count += m != asked && can >> m & 1;
                    int live = count > 1 && (t == asked || can >> t & 1);
                    if (live ? (asked == MBOX || can >> MBOX & 1) : D.swm && t == MBOX && t != asked)
                        images = 4;
                    assert((int)made_mode == (live ? asked : t));
                    assert(made_n == (live ? count : 0) && (int)made_images == images);
                    for (int m = 0; live && m < 4; m++)
                        assert(listed(m) == (m == asked || (can >> m & 1)));
                    assert(!sw_vsync_waits());
                    int sent = live ? t : -1;
                    assert(shows(NULL) == sent);
                    int before = creates;
                    for (int w = 0; w < VS_N; w++) { // with the game open
                        g_vsync = w;
                        int t2 = target(asked, w), in = live && listed(t2);
                        assert(sw_vsync_has(w) == (!w || surf >> k_val[w] & 1));
                        assert(sw_vsync_waits() == (live ? !in : t2 != (int)made_mode));
                        sent = !live ? -1 : in ? t2 : sent; // one not listed leaves the mode as it was
                        assert(shows(NULL) == sent && creates == before);
                    }
                    xb_DestroySwapchainKHR(dev, sc, NULL);
                    assert(!sw_vsync_waits() && sw_vsync_has(VS_RELAXED));
                }
            }
    surf = group = 15, D.swm = 1;
    fprintf(stderr, "RESULT V-Sync: %d cases of mode asked, value, surface modes and compatibility, each then "
                    "switched through the 5 values\n", cases);
}
// the saved file, old and new (HOME is test_swapchain.py's empty directory)
static void vsync_config(void) {
    static const struct {
        const char *file;
        int value;
    } k[] = {{"perf=1\n", VS_GAME},          {"vsync_off=0\n", VS_GAME},          {"vsync_off=1\n", VS_MAILBOX},
             {"vsync=2\n", VS_OFF},          {"vsync_off=1\nvsync=0\n", VS_GAME}, {"vsync=4\n", VS_MAILBOX},
             {"vsync=9\n", VS_GAME}};
    char p[300];
    snprintf(p, sizeof p, "%s/.config", getenv("HOME"));
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/.config/xessb", getenv("HOME"));
    mkdir(p, 0700);
    snprintf(p, sizeof p, "%s/.config/xessb/config", getenv("HOME"));
    for (int i = 0; i < (int)(sizeof k / sizeof *k); i++) {
        FILE *f = fopen(p, "w");
        fputs(k[i].file, f);
        fclose(f);
        g_vsync = VS_GAME;
        ov_load();
        assert(g_vsync == k[i].value);
    }
    g_vsync = VS_MAILBOX;
    ov_save(); // to this program's own file, not to the one all games had
    snprintf(p, sizeof p, "%s/.config/xessb/test_swapchain.conf", getenv("HOME"));
    char text[2048];
    FILE *f = fopen(p, "r");
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    assert(strstr(text, "vsync=4\n") && !strstr(text, "vsync_off"));
    unlink(p);
    snprintf(p, sizeof p, "%s/.config/xessb/config", getenv("HOME"));
    unlink(p);
    g_vsync = VS_GAME;
    fprintf(stderr, "RESULT V-Sync: vsync_off=1 loads as Mailbox, vsync_off=0 or no key as Game, only vsync saved\n");
}
static void vsync(void) {
    fifo = 0;
    FG.state = 0, FG.sc = 0, FG.run = 0, D.fg = 0;
    vsync_config();
    vsync_matrix();

    g_vsync = VS_MAILBOX;
    // the game's own list and mode per present, with another struct before each
    VkPresentModeKHR its[] = {FIFO_, IMM};
    VkSwapchainPresentModesCreateInfoKHR list = {VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR, NULL, 2,
                                                 its};
    VkImageFormatListCreateInfo formats = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, &list};
    VkImageFormatListCreateInfo formats0 = formats;
    VkSwapchainPresentModesCreateInfoKHR list0 = list;
    asks(FIFO_, &formats);
    assert(made_mode == FIFO_ && made_n == 4 && listed(IMM) && listed(RELAXED) && listed(MBOX));
    assert(!memcmp(&formats, &formats0, sizeof formats) && !memcmp(&list, &list0, sizeof list));
    VkPresentModeKHR now;
    VkSwapchainPresentModeInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR, NULL, 1, &now};
    uint64_t id = 1;
    VkPresentIdKHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR, &info, 1, &id};
    VkPresentIdKHR pid0 = pid;
    g_vsync = VS_GAME;
    now = IMM;
    assert(shows(&pid) == IMM);
    assert(shows(NULL) == IMM); // no word from the game: its last one holds
    g_vsync = VS_MAILBOX;
    now = FIFO_;
    assert(shows(&pid) == MBOX && !memcmp(&pid, &pid0, sizeof pid) && info.pPresentModes == &now && now == FIFO_);
    g_vsync = VS_GAME;
    assert(shows(&pid) == FIFO_ && shows(&info) == FIFO_);
    xb_DestroySwapchainKHR(dev, sc, NULL);
    // with a list of its own, a mode that cannot be added to it is not forced: the game's switching stays valid
    g_vsync = VS_MAILBOX;
    group = 1u << FIFO_ | 1u << IMM;
    asks(FIFO_, &list);
    assert(made_mode == FIFO_ && made_n == 2 && !sw_vsync_has(VS_MAILBOX) && sw_vsync_has(VS_OFF));
    assert(!sw_vsync_waits() && shows(NULL) == FIFO_);
    xb_DestroySwapchainKHR(dev, sc, NULL);
    group = 15;
    // FIFO latest ready, a mode the menu does not offer, is replaced like any other
    asks(VK_PRESENT_MODE_FIFO_LATEST_READY_KHR, NULL);
    assert(made_mode == MBOX && !made_n); // (the fake driver switches nothing from it)
    xb_DestroySwapchainKHR(dev, sc, NULL);
    // a shared image is left alone
    asks(VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR, NULL);
    assert(made_mode == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR && !made_n && !sw_vsync_has(VS_ON));
    xb_DestroySwapchainKHR(dev, sc, NULL);
    // a driver that refuses: the game's own, and the menu says the values cannot be had
    refuse_mailbox = 1;
    int before = creates;
    asks(FIFO_, NULL);
    assert(made_mode == FIFO_ && !made_n && made_images == 3 && creates == before + 2 && shows(NULL) == -1);
    assert(!sw_vsync_has(VS_MAILBOX) && !sw_vsync_waits());
    refuse_mailbox = 0;
    xb_DestroySwapchainKHR(dev, sc, NULL);
    // XESSB_TEST_FIFO: a game that asks for FIFO, the option acting after it
    setenv("XESSB_TEST_FIFO", "1", 1);
    now = IMM;
    asks(IMM, NULL);
    assert(made_mode == FIFO_ && shows(&info) == MBOX);
    g_vsync = VS_GAME;
    assert(shows(&info) == FIFO_);
    unsetenv("XESSB_TEST_FIFO");
    xb_DestroySwapchainKHR(dev, sc, NULL);
    fprintf(stderr, "RESULT V-Sync: the game's own list, latest ready, shared, a refused swapchain and "
                    "XESSB_TEST_FIFO\n");

    // the presenter's presents carry it too, and follow a live switch, whatever the game asked
    for (int asked = 0; asked < 4; asked++) {
        D.fg = 1, FG.state = 0, g_vsync = VS_GAME;
        asks((VkPresentModeKHR)asked, NULL);
        assert((int)made_images == 6); // (3 asked and 3 of frame generation's: no mode needs more)
        fg_up(0);
        for (int v = 0; v < VS_N; v++) {
            g_vsync = v;
            sent_mode = -2;
            uint32_t i = game_acquire();
            xb_QueueSubmit(q, 0, NULL, VK_NULL_HANDLE);
            FG.pend.valid = 1;
            VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 0, NULL, 1, &sc, &i, NULL};
            assert(xb_QueuePresentKHR(q, &pi) == VK_SUCCESS && drain_ms(1000));
            assert(sent_mode == target(asked, v));
        }
        g_vsync = VS_MAILBOX;
        fg_stale("a test"); // paused: the game presents by itself
        assert(shows(NULL) == MBOX && FG.state == 2);
        down();
    }
    g_vsync = VS_GAME, D.swm = 0;
    fprintf(stderr, "RESULT V-Sync: the presenter's presents follow the switch, and the game's while paused\n");
}

// the fake device, also for test_remake.c
static void setup(void) {
    void **p = (void **)&D.DestroyDevice;
    for (; (char *)p < (char *)&D.fg; p++)
        *p = (void *)stub;
    for (p = (void **)&D.CreateSwapchainKHR; (char *)p < (char *)&D.sr_state; p++)
        *p = (void *)stub;
    D.CreateSwapchainKHR = m_create;
    D.DestroySwapchainKHR = m_destroy;
    D.WaitForPresentKHR = m_wait;
    D.GetFenceStatus = m_fence;
    D.GetSwapchainImagesKHR = m_images;
    D.AcquireNextImageKHR = m_acquire;
    D.AcquireNextImage2KHR = m_acquire2;
    D.QueuePresentKHR = m_present;
    D.QueueSubmit = m_submit;
    static Inst I = {.gipa = (PFN_vkGetInstanceProcAddr)m_gipa};
    D.inst = &I;
    D.h = dev = (VkDevice)&vkdev;
    D.on = D.fg = 1;
    D.intel = 1;
    q = (VkQueue)&vkq;
    q2 = (VkQueue)&vkq2;
    map_put(&g_dev, (uint64_t)(uintptr_t)&vkdev, &D);
    g_the_dev = &D;
    FG.D = &D;
    LV.sr = 1;
    X.h = dlopen(NULL, RTLD_NOW);
    locked = !env_on("XESSB_TEST_NO_ACQUIRE_LOCK", 0);

}

int main(void) {
    setup();
    stress("shared queue", 0, 0, 1500);
    stress("own queue", 1, 0, 1500);
    stress("shared queue, FIFO", 0, 1, 250);
    stress("own queue, FIFO", 1, 1, 250);
    if (locked) { // (unlocked, waiting in the driver is today's behaviour, not under test)
        two_seconds();
        deadlines();
        exit_while_busy(0);
        exit_while_busy(1);
        lost_outputs();
        for (int first = 0; first < 2; first++) {
            const char *way = first ? "destroyed first" : "as oldSwapchain";
            for (int c = 0; c < 4; c++) {
                char name[64];
                snprintf(name, sizeof name, "%s, %s queue%s", way, c & 1 ? "own" : "shared", c & 2 ? ", FIFO" : "");
                replaced(name, c & 1, c >> 1, first);
            }
            replaced_while_blocked(0, first);
            replaced_while_blocked(1, first);
        }
        for (int mult = 2; mult <= 4; mult++)
            short_frames(mult);
        for (int mult = 2; mult <= 4; mult++)
            present_waits(mult);
        for (int how = 0; how < 3; how++)
            replaced_otherwise(how);
        forced_out_of_date();
        vsync();
    }
    fprintf(stderr, "ALL OK\n");
    return 0;
}
