// Frame order outside any game: the real fg_capture, xb_QueuePresentKHR and fg_presenter over a fake device, in 9 cases.
// The capture waits for the present of the frame before it (docs/decisoes.md). Built and run by test_order.py.
// fg.c is included for its counters, device.c for its maps
#include "../src/layer/device.c"
#include "../src/layer/fg.c"
#include "../src/layer/swapchain.h"
#include "../src/layer/present.h"

static uint64_t noop() { return 0; }
static Consts k;
static xess_vk_execute_params_t p;
static char cmd[64];
static void *cmdp = cmd, *queue_key = &cmd;
static VkQueue q = (VkQueue)&queue_key;
static VkImage imgs[3];
static Dev D;
static struct { uint64_t id; uint32_t slot; int tag; } sent[64];
static int nsent, outputs = 1, submit_ms, submit_fail, mult_ms, fails;
static void (*in_submit)(void);

static void ms(int n) { usleep(n * 1000); }
static int capture(int tag) { // returns how long it took, ms
    k.jitter[0] = (float)tag;
    double t = now_ms();
    fg_capture(&D, (VkCommandBuffer)&cmdp, &p, 64, 64, 128, 128, VK_FORMAT_D32_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
               VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 0, 1, 1, &k);
    return (int)(now_ms() - t);
}
static VkResult submit(VkQueue a, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    if (!n || a != q || !s->pWaitDstStageMask)
        return VK_SUCCESS;
    if (in_submit) {
        void (*h)(void) = in_submit;
        in_submit = 0;
        h();
    }
    ms(submit_ms);
    return submit_fail ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}
void xessb_fg_frame(const struct FgFrame *f) {
    sent[nsent % 64].id = f->id, sent[nsent % 64].slot = f->slot, sent[nsent % 64].tag = (int)f->jitter[0];
    nsent++;
    if (outputs)
        FG.shown_frames = FG.sent;
}
void xessb_fg_mult(uint32_t m) { ms(mult_ms); FG.in.mult_ok = m; }

static void do_present(void) {
    uint32_t idx = 0;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, 0, 0, 0, 1, &FG.sc, &idx, 0};
    xb_QueuePresentKHR(q, &pi);
    FG.nheld = 0;
}
static int delay;
static void *present_th(void *a) { ms(delay); do_present(); return 0; }
static pthread_t present_later(int d) { // from another thread, `d` ms from now
    pthread_t t;
    delay = d;
    pthread_create(&t, 0, present_th, 0);
    return t;
}
static int present(void) { // another thread; how long it took
    double t = now_ms();
    pthread_join(present_later(0), 0);
    return (int)(now_ms() - t);
}
#define SUM(f) (g_cnt[0].f + g_cnt[1].f + g_cnt[2].f + g_cnt[3].f + g_cnt[4].f)
static unsigned long lost(void) { return SUM(over_before) + SUM(over_during); }
static void check(int ok, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("%s ", ok ? "ok  " : "FAIL");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
    fails += !ok;
}
static void reset(void) { // two clean rounds: wait on, nothing pending, nothing in flight
    outputs = 1;
    FG.pend.valid = 0;
    FG.shown_frames = FG.sent;
    for (int i = 0; i < 2; i++)
        capture(0), present();
}

static int cap_ms;
static volatile int cap_done;
static void *capture_th(void *a) { cap_ms = capture((int)(intptr_t)a); cap_done = 1; return 0; }
static pthread_t capture_async(int tag) {
    pthread_t t;
    cap_done = 0;
    pthread_create(&t, 0, capture_th, (void *)(intptr_t)tag);
    return t;
}
static pthread_t during_t;
static int returned_during;
static void during(void) { // case 5: a capture while the present is submitting, past the limit
    during_t = capture_async(52);
    ms(160);
    returned_during = cap_done;
}

int main(void) {
    void **a = (void **)&D.DestroyDevice, **b = (void **)(&D.UpdateTpl + 1);
    while (a < b) *a++ = (void *)noop;
    for (a = (void **)&D.CreateSwapchainKHR, b = (void **)(&D.GetMemoryHostPointerProperties + 1); a < b;)
        *a++ = (void *)noop;
    D.QueueSubmit = submit;
    D.on = D.fg = 1;
    map_put(&g_dev, (uint64_t)(uintptr_t)key(q), &D);
    static ImgI di = {.src = 1}, mi = {.src = 1}, oi = {.src = 1};
    p.depthTexture.image = (VkImage)1; p.velocityTexture.image = (VkImage)2; p.outputTexture.image = (VkImage)3;
    map_put(&g_imgs, 1, &di); map_put(&g_imgs, 2, &mi); map_put(&g_imgs, 3, &oi);
    FG.D = &D; FG.state = 1; FG.run = 1; FG.sc = (VkSwapchainKHR)7; FG.nimg = 3; FG.imgs = imgs;
    FG.queue = FG.pq = q; FG.rw = FG.rh = 64; FG.xw = FG.xh = FG.ow = FG.oh = 128;
    FG.fmt[FGB_DEPTH] = VK_FORMAT_D32_SFLOAT; FG.fmt[FGB_MV] = VK_FORMAT_R16G16_SFLOAT;
    FG.fmt[FGB_BACK] = VK_FORMAT_R8G8B8A8_UNORM;
    for (int i = 0; i < FGB_N; i++) FG.in.in_pitch[i] = 1024;
    FG.in.in_consumed = 1u << 30; FG.mult = 3; FG.in.mult_ok = 3; g_want_mult = 3; LV.sr = 1;
    X.h = dlopen(NULL, RTLD_NOW);
    for (int i = 0; i < 32; i++) capture(0), present();

    // 1
    reset();
    int n = nsent; unsigned long l = lost(), to = SUM(timeouts);
    capture(11);
    pthread_t t = present_later(30);
    int w = capture(12);
    pthread_join(t, 0);
    present();
    check(nsent == n + 2 && sent[n % 64].tag == 11 && sent[(n + 1) % 64].tag == 12 &&
              sent[(n + 1) % 64].id == sent[n % 64].id + 1 && sent[(n + 1) % 64].slot != sent[n % 64].slot &&
              lost() == l && SUM(timeouts) == to,
          "1 pending N, present on another thread: sent %d, tags %d %d, ids %lu %lu, slots %u %u, capture waited %d ms, lost %lu",
          nsent - n, sent[n % 64].tag, sent[(n + 1) % 64].tag, sent[n % 64].id, sent[(n + 1) % 64].id,
          sent[n % 64].slot, sent[(n + 1) % 64].slot, w, lost() - l);

    // 2
    reset();
    do_present();
    capture(21);
    w = capture(22);
    check(w < 20 && SUM(timeouts) == to, "2 capture on the present's thread: second capture took %d ms", w);
    do_present();

    // 3
    reset();
    n = nsent; to = SUM(timeouts); l = lost();
    capture(31); // never presented
    w = capture(32);
    present();
    int w2 = capture(33);
    present();
    check(SUM(timeouts) == to + 1 && nsent == n + 2 && sent[n % 64].tag == 32 && sent[(n + 1) % 64].tag == 33 &&
              sent[(n + 1) % 64].id == sent[n % 64].id + 1 && w >= 95 && w2 < 20,
          "3 frame never presented: waited %d ms, timeouts %lu, next tags %d %d, ids %lu %lu, next capture %d ms", w,
          SUM(timeouts) - to, sent[n % 64].tag, sent[(n + 1) % 64].tag, sent[n % 64].id, sent[(n + 1) % 64].id, w2);

    // 4
    reset();
    to = SUM(timeouts);
    capture(40);
    int a1 = capture(41), a2 = capture(42), a3 = capture(43), a4 = capture(44);
    int off = g_late >= 3;
    present(); capture(45); present(); capture(46);
    int back = g_late == 0;
    t = present_later(30);
    w = capture(47);
    pthread_join(t, 0);
    present();
    check(SUM(timeouts) == to + 3 && a1 >= 95 && a3 >= 95 && a4 < 20 && off && back && w >= 25,
          "4 three timeouts: captures %d %d %d %d ms, timeouts %lu, off %d; after alternating: on %d, waits %d ms", a1,
          a2, a3, a4, SUM(timeouts) - to, off, back, w);

    // 5
    reset();
    n = nsent; to = SUM(timeouts); l = lost();
    capture(51);
    in_submit = during;
    present();
    pthread_join(during_t, 0);
    present();
    check(!returned_during && nsent == n + 2 && sent[n % 64].tag == 51 && sent[(n + 1) % 64].tag == 52 &&
              lost() == l && SUM(timeouts) == to,
          "5 capture during a present: returned before release %d, waited %d ms, sent %d, tags %d %d, lost %lu",
          returned_during, cap_ms, nsent - n, sent[n % 64].tag, sent[(n + 1) % 64].tag, lost() - l);

    // 6
    reset();
    to = SUM(timeouts); l = lost();
    capture(61);
    mult_ms = 300; g_want_mult = 4;
    t = present_later(0);
    ms(20);
    w = capture(62);
    pthread_join(t, 0);
    mult_ms = 0;
    present();
    check(SUM(timeouts) == to && lost() == l && w >= 250,
          "6 present held 300 ms by a multiplier change: capture waited %d ms, timeouts %lu, lost %lu", w,
          SUM(timeouts) - to, lost() - l);
    g_want_mult = 3;
    reset();

    // 7: submit failure
    reset();
    to = SUM(timeouts);
    capture(71);
    submit_fail = 1; submit_ms = 30;
    t = present_later(0);
    ms(10);
    w = capture(72);
    pthread_join(t, 0);
    submit_fail = submit_ms = 0;
    check(SUM(timeouts) == to && w < 60 && FG.pend.valid == 1 && FG.pend.f.jitter[0] == 72,
          "7a submit fails: capture woke after %d ms, entry %d holds tag %d", w, FG.pend.valid, (int)FG.pend.f.jitter[0]);
    // 7: frame generation off (no present will come)
    reset();
    capture(73);
    t = capture_async(74);
    ms(20);
    fg_off("test");
    pthread_join(t, 0);
    check(cap_ms < 60, "7b frame generation off: capture woke after %d ms", cap_ms);
    FG.state = 1;
    // 7: end of run, as xb_DestroySwapchainKHR does it
    reset();
    capture(75);
    fg_present_enter(); // held: only the shutdown can end this wait
    t = capture_async(76);
    ms(20);
    VkSwapchainKHR sc = FG.sc;
    xb_DestroySwapchainKHR((VkDevice)q, sc, 0);
    ms(40);
    int woke = cap_done;
    fg_present_leave();
    pthread_join(t, 0); // no present came for the entry: it goes on at the limit
    check(!woke && cap_ms < 250, "7c swapchain destroyed: the capture waited on for the frame's present, %d ms", cap_ms);
    FG.state = 1; FG.run = 1; FG.sc = sc;

    // 8
    reset();
    capture(81);
    fg_present_enter(); // the capture waits for as long as this present is inside
    t = capture_async(82);
    ms(20);
    pthread_t pr;
    FG.qh = FG.qt = 0;
    pthread_create(&pr, 0, fg_presenter, 0);
    ms(20);
    fg_out_cb(0, 1);
    ms(50);
    int popped = (int)FG.qh;
    int cap_waiting = !cap_done;
    check(popped == 1, "8 presenter and capture both waiting: an output woke the presenter %d (capture still waiting %d)",
          popped == 1, cap_waiting);
    fg_present_leave();
    pthread_join(t, 0);
    FG.run = 0;
    pthread_mutex_lock(&FG.mu); pthread_cond_broadcast(&FG.cv); pthread_mutex_unlock(&FG.mu);
    pthread_join(pr, 0);
    FG.run = 1;

    // 9
    reset();
    outputs = 0;
    capture(91);
    present(); // sent, and its outputs never come
    int e1 = present(), e2 = present(), e3 = present();
    capture(92);
    present();
    int e4 = present(), e5 = present();
    check(e1 >= 290 && e2 < 50 && e3 < 50 && e4 >= 290 && e5 < 50,
          "9 presents with no capture, an output missing: %d %d %d ms, after one more frame %d %d ms", e1, e2, e3, e4, e5);
    // 10: the game records ahead (frame 102 waits for 101's present) and replaces the swapchain in between, as Lantern
    FG.shown_frames = FG.sent;
    reset();
    n = nsent; to = SUM(timeouts); l = lost();
    fg_present_enter(); // (presents come from this thread: a joined one's id can be the next capture thread's)
    fg_present_leave();
    capture(101);
    t = capture_async(102);
    ms(20);
    fg_retire();
    ms(20);
    int gave_up = cap_done;
    FG.run = 1; // the new one, as xb_CreateSwapchainKHR leaves it
    present();
    pthread_join(t, 0);
    present();
    check(!gave_up && nsent == n + 2 && sent[n % 64].tag == 101 && sent[(n + 1) % 64].tag == 102 && lost() == l &&
              SUM(timeouts) == to,
          "10 swapchain replaced with a capture waiting: gave up %d, sent %d, tags %d %d, lost %lu", gave_up, nsent - n,
          sent[n % 64].tag, sent[(n + 1) % 64].tag, lost() - l);
    // and a device that is not the one frame generation runs on takes nothing
    Dev other = D;
    fg_capture(&other, (VkCommandBuffer)&cmdp, &p, 64, 64, 128, 128, VK_FORMAT_D32_SFLOAT, VK_FORMAT_R16G16_SFLOAT,
               VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 0, 1, 1, &k);
    check(!FG.pend.valid, "10 capture on another device: entry %d", FG.pend.valid);

    printf("%d failed\n", fails);
    return !!fails;
}
