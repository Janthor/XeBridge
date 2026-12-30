#include "common.h"
#include "xess.h"
#include "track.h"
#include "frametime.h"
#include "fg.h"
#include "presenter.h"
#include "config.h"
#include "device.h"
#include "swapchain.h"
#include "hudpass.h"

// ---- frame generation ----
// XeSS-FG (Intel's D3D12 library, run in the Wine runtime) gets the frame's depth, motion vectors, HUD-less color and
// final image through host memory both sides map; every frame it makes comes back the same way and the presenter thread
// shows it. The game's own present is swallowed: its swapchain image is copied out and later reused as one of the shown
// frames.
struct FgState FG = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};
uint64_t g_fg_pid_last; /* the last present id the frame-generation path handled: later ones were presented by the game
                           directly */

// ---- lost captures: counts only, nothing here changes what is shown ----
// one bucket per multiplier in use; 0 holds the frames right after it changes
static struct {
    atomic_ulong captured, used, over_before, over_during, gave_up, empty_over, empty_gave, empty_none;
    atomic_ulong waited, wait_us, wait_max_us, timeouts, unwaited, slot_us;
    atomic_ulong slot_waited;            // captures that found no input set free
    atomic_ulong in_depth[FG_SLOTS + 2]; // captures by the input sets needed, theirs included
} g_cnt[5];
static atomic_int g_bucket;
// losses not yet matched to a present that found no entry: with the game recording ahead, that present comes later
static atomic_int g_owed_over, g_owed_gave;
// shortcut: at most 4 owed (more frames than a game records ahead), so a frame recorded and never presented cannot
// take the blame for every later menu frame; needs a real frame number if captures and presents ever get one
static void owe(atomic_int *owed) {
    if (*owed < 4)
        ++*owed;
}
// "1:n 2:n ..." for depths 1..top; returns the deepest one seen
static int depths(char *s, size_t n, const unsigned long *v, int top) {
    int max = 0, at = 0;
    for (int d = 1; d <= top; d++) {
        at += snprintf(s + at, n - at, " %d:%lu", d, v[d]);
        if (v[d])
            max = d;
    }
    return max;
}
static void count_report(void) {
    static double next;
    static unsigned long last;
    if (now_ms() < next)
        return;
    next = now_ms() + 2000;
    unsigned long all = 0;
    for (int b = 0; b < 5; b++)
        all += g_cnt[b].captured + g_cnt[b].used + g_cnt[b].gave_up + g_cnt[b].empty_over + g_cnt[b].empty_gave +
               g_cnt[b].empty_none;
    if (all == last)
        return;
    last = all;
    static const char *const name[5] = {"switch", "1x", "2x", "3x", "4x"};
    for (int b = 0; b < 5; b++)
        if (g_cnt[b].captured || g_cnt[b].used || g_cnt[b].gave_up || g_cnt[b].empty_over || g_cnt[b].empty_gave ||
            g_cnt[b].empty_none)
            LOG("fg captures %s: %lu captured, %lu used, %lu overwritten before the present, %lu during it, %lu gave "
                "up; presents with no entry: %lu after an overwrite, %lu after a give-up, %lu with no capture",
                name[b], g_cnt[b].captured, g_cnt[b].used, g_cnt[b].over_before, g_cnt[b].over_during, g_cnt[b].gave_up,
                g_cnt[b].empty_over, g_cnt[b].empty_gave, g_cnt[b].empty_none);
    for (int b = 0; b < 5; b++) {
        double n = g_cnt[b].captured ? (double)g_cnt[b].captured : 1.0;
        if (g_cnt[b].captured)
            LOG("fg waits %s: %lu waited for a present, %.3f ms per capture, %.1f ms at most, %lu timed out, %lu did "
                "not wait; slot %.3f ms per capture, %lu waited for a slot",
                name[b], g_cnt[b].waited, g_cnt[b].wait_us / 1000.0 / n, g_cnt[b].wait_max_us / 1000.0,
                g_cnt[b].timeouts, g_cnt[b].unwaited, g_cnt[b].slot_us / 1000.0 / n, g_cnt[b].slot_waited);
    }
    for (int b = 0; b < 5; b++) {
        unsigned long in[FG_SLOTS + 2], out[FG_OUTS + 1];
        for (int d = 0; d < FG_SLOTS + 2; d++)
            in[d] = g_cnt[b].in_depth[d];
        for (int d = 0; d <= FG_OUTS; d++)
            out[d] = FG.in.out_depth[b][d];
        char si[96], so[192];
        int mi = depths(si, sizeof si, in, FG_SLOTS + 1), mo = depths(so, sizeof so, out, FG_OUTS);
        if (mi || mo)
            LOG("vram: in flight %s: input sets max %d (%d exist), captures by depth%s; output buffers max %d (%d "
                "exist), outputs by depth%s",
                name[b], mi, FG_SLOTS, si, mo, FG_OUTS, so);
    }
}
// once per game present, on its thread; `takes`: it found an entry
void fg_count_present(const VkPresentInfoKHR *pi, int takes) {
    static int mode, settling;
    count_report(); // first: the totals still come out after frame generation turns off
    if (FG.state != 1 || !FG.run)
        return;
    int m = fg_bypass() ? 1 : (int)mu_now();
    if (m != mode) {
        mode = m;
        settling = 30;
        g_owed_over = g_owed_gave = 0;
    }
    int b = settling ? 0 : m;
    if (settling)
        settling--;
    g_bucket = b;
    if (takes)
        g_cnt[b].used++;
    else if (m > 1 && pi->swapchainCount == 1 && pi->pSwapchains[0] == FG.sc) {
        if (g_owed_over) {
            g_owed_over--;
            g_cnt[b].empty_over++;
        } else if (g_owed_gave) {
            g_owed_gave--;
            g_cnt[b].empty_gave++;
        } else
            g_cnt[b].empty_none++;
    }
}

// ---- the capture waits for the present of the frame before it ----
// There is one entry, and a game can record frame N+1 before it presents N (in FIFO, one frame in three): the capture
// waits for that present instead of writing over the entry. XESSB_TEST_OLD_FRAME_ORDER=1 goes back to writing over it,
// and to presents with no entry not waiting for the frames in flight (for A/B runs; live control too).
#define WAIT_MS 100.0
// under FG.mu: presents inside the layer, the thread of the last one, timeouts since capture and present last took
// turns, and captures in a row that found the entry free
static int g_presents, g_presented, g_late, g_clean;
static pthread_t g_present_thread;
volatile int g_old_frame_order;
int fg_order_fix(void) { return !g_old_frame_order; }
void fg_present_enter(void) {
    pthread_mutex_lock(&FG.mu);
    g_presents++;
    g_presented = 1;
    g_present_thread = pthread_self();
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
}
void fg_present_leave(void) {
    pthread_mutex_lock(&FG.mu);
    g_presents--;
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
}
// the present takes the entry; it stays taken, and no capture writes it, until fg_release
int fg_take(struct FgFrame *f) {
    pthread_mutex_lock(&FG.mu);
    int ok = FG.pend.valid != 0;
    if (ok) {
        *f = FG.pend.f;
        FG.pend.valid = 2;
    }
    pthread_mutex_unlock(&FG.mu);
    return ok;
}
void fg_release(void) {
    pthread_mutex_lock(&FG.mu);
    FG.pend.valid = 0;
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
}
static _Atomic int g_claiming; // captures waiting for the entry: the game is on its next frame
int fg_claiming(void) { return atomic_load(&g_claiming); }
// Frees the entry for a new capture and returns its frame id, or 0 to skip the capture. `left`: what remains of the
// limit, which runs only while no present is inside the layer (a multiplier change holds one for up to 300 ms).
static uint64_t claim_entry(double *left) {
    int b = g_bucket, waited = 0;
    atomic_fetch_add(&g_claiming, 1);
    pthread_mutex_lock(&FG.mu);
    // the present cannot come while its own thread waits here; after 3 timeouts it is not expected to either
    int skip = g_late >= 3 || (g_presented && pthread_equal(g_present_thread, pthread_self()));
    int dropped = 0;
    double t0 = now_ms();
    // not on FG.run: a swapchain replacement stops it for a moment, and the frame in the entry is still to be presented
    while (FG.pend.valid && FG.state == 1 && !fg_bypass()) {
        int counting = !g_presents;
        if (FG.pend.valid == 1 && (skip || (counting && *left <= 0))) { // no present is reading it: give it up
            FG.pend.valid = 0;
            dropped = 1;
            break;
        }
        double t = now_ms();
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long ns = ts.tv_nsec + (long)((counting && *left > 0 ? *left : WAIT_MS) * 1e6);
        ts.tv_sec += ns / 1000000000L;
        ts.tv_nsec = ns % 1000000000L;
        pthread_cond_timedwait(&FG.cv, &FG.mu, &ts);
        waited = 1;
        if (counting)
            *left -= now_ms() - t;
    }
    uint64_t id = FG.state == 1 && !fg_bypass() ? FG.sent + 1 : 0;
    if (waited) {
        unsigned long us = (unsigned long)((now_ms() - t0) * 1000.0);
        g_cnt[b].waited++;
        g_cnt[b].wait_us += us;
        if (us > g_cnt[b].wait_max_us)
            g_cnt[b].wait_max_us = us;
    }
    if (dropped) {
        g_clean = 0;
        g_cnt[b].over_before++;
        owe(&g_owed_over);
        if (skip)
            g_cnt[b].unwaited++;
        else {
            g_cnt[b].timeouts++;
            if (++g_late == 3)
                LOG("capture no longer waits for the present: 3 timeouts");
        }
    } else if (id && ++g_clean >= 2) {
        if (g_late >= 3)
            LOG("capture waits for the present again");
        g_late = 0;
    }
    pthread_mutex_unlock(&FG.mu);
    atomic_fetch_sub(&g_claiming, 1);
    return id;
}

/* frame generation set to 1x, or XeSS off (nothing to generate from): the game presents by itself, with the plain
 * limiter and the overlay, and the presenter idles */
int fg_wanted(void) {
    const char *e = getenv("XESSB_FG");
    int m = 2;
    if (e && *e) {
        if (!strcasecmp(e, "off") || !strcmp(e, "0") || !strcasecmp(e, "false"))
            m = 0;
        else
            m = atoi(e);
        if (m == 1)
            m = 0;
    }
    if (m > 4)
        m = 4;
    FG.mult = m;
    return m >= 2;
}
static uint32_t fg_wait_cb(uint64_t slot) {
    Dev *D = FG.D;
    VkFence f = FG.fence[slot % FG_SLOTS];
    return D->WaitForFences(D->h, 1, &f, VK_TRUE, 3000000000ull);
}
static void fg_out_cb(uint32_t slot, uint64_t seq) {
    // The Wine side's one waiter thread sets in_consumed and calls this, in the order XeFG's queue got the work: a
    // frame's inputs, then its outputs. So in_consumed is the frame this output came from, however many each one gives
    // shortcut: an output XeFG records after the next frame's inputs counts for that next frame; the trace's S lines
    // carry the id, so more outputs than the multiplier on one id shows it
    Out o = {slot, seq, g_gn ? g_gts[(g_gn - 1) % TS_N] : 0, FG.in.in_consumed};
    ft_origin_of(o.id, &o.in, &o.paced);
    pthread_mutex_lock(&FG.mu);
    if (FG.state == 2 && !FG.run)
        FG.in.out_consumed = seq; // of a frame from before a change: nothing will show it
    else if (FG.qt - FG.qh < 64) {
        FG.q[FG.qt++ % 64] = o;
        pthread_cond_broadcast(&FG.cv); // not signal: it could wake a waiting capture and not the presenter
    } else
        FG.in.out_consumed = seq;
    pthread_mutex_unlock(&FG.mu);
}
// ---- video memory by step: logs only ----
// The driver counts the whole process, both devices: each step logs what was added since the reading before it
static uint64_t g_vram, g_vram_from;      // the last reading; FG.sent when the frames after it started counting
static int g_vram_n;                      // readings taken since then
static void vram_step(const char *step) { // also cb_mem: the service calls it between its own steps
    uint64_t now = sw_vram_mib(FG.D);
    LOG("vram: %s: %llu -> %llu MiB (%+lld)", step, (unsigned long long)g_vram, (unsigned long long)now,
        (long long)(now - g_vram));
    g_vram = now;
}
// XeFG may take more on first use: two more readings, this many frames after it starts, resumes or changes multiplier
static void vram_watch(void) {
    g_vram_from = FG.sent;
    g_vram_n = 0;
}
static void vram_frame(uint64_t id) {
    static const unsigned after[] = {10, 300};
    if (g_vram_n >= 2 || id < g_vram_from + after[g_vram_n])
        return;
    char s[48];
    snprintf(s, sizeof s, "after %u frames at x%u", after[g_vram_n++], mu_now());
    vram_step(s);
}
// the memory behind what is imported from the service, freed when it is made again
static struct {
    VkDeviceMemory inb[FG_SLOTS][FGB_N], outb[FG_OUTS], outi[FG_OUTS], ini[FG_SLOTS][FGB_N], dstage;
} g_imp;
// *b and *m get whatever was made, also when it fails: fg_unimport frees it
static int fg_import(Dev *D, void *ptr, uint64_t size, VkBufferUsageFlags usage, VkBuffer *b, VkDeviceMemory *m) {
    VkExternalMemoryBufferCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ei, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer nb;
    if (D->CreateBuffer(D->h, &bi, NULL, &nb))
        return 0;
    *b = nb;
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkMemoryRequirements rq;
    D->GetBufferMemoryRequirements(D->h, nb, &rq);
    if (D->GetMemoryHostPointerProperties(D->h, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp))
        return 0;
    int t = dev_memtype(D, hp.memoryTypeBits & rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t < 0)
        return 0;
    VkImportMemoryHostPointerInfoEXT hi = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, NULL,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &hi, size, (uint32_t)t};
    VkDeviceMemory nm;
    if (D->AllocateMemory(D->h, &ai, NULL, &nm))
        return 0;
    *m = nm;
    return !D->BindBufferMemory(D->h, nb, nm, 0);
}
// a dma-buf texture XeFG's device made, as an image of the game's device. *fd becomes Vulkan's with the memory
static int fg_import_image(Dev *D, int *fd, uint64_t size, VkFormat fmt, uint32_t w, uint32_t h, VkImage *img,
                           VkDeviceMemory *m) {
    if (fmt == VK_FORMAT_R8G8B8A8_SRGB)
        fmt = VK_FORMAT_R8G8B8A8_UNORM;
    else if (fmt == VK_FORMAT_B8G8R8A8_SRGB)
        fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, NULL,
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            &ext,
                            0,
                            VK_IMAGE_TYPE_2D,
                            fmt,
                            {w, h, 1},
                            1,
                            1,
                            VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_SHARING_MODE_EXCLUSIVE,
                            0,
                            NULL,
                            VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage ni;
    if (D->CreateImage(D->h, &ic, NULL, &ni))
        return 0;
    *img = ni;
    VkMemoryRequirements rq;
    D->GetImageMemoryRequirements(D->h, ni, &rq);
    if (rq.size != size)
        LOG("dma-buf image needs %lu bytes, the shared texture has %lu", (unsigned long)rq.size, (unsigned long)size);
    int t = dev_memtype(D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0)
        return 0;
    VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, NULL, ni, VK_NULL_HANDLE};
    VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &ded,
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, *fd};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, rq.size, (uint32_t)t};
    VkDeviceMemory nm;
    if (D->AllocateMemory(D->h, &ai, NULL, &nm))
        return 0;
    *fd = -1;
    *m = nm;
    return !D->BindImageMemory(D->h, ni, nm, 0);
}
static int fg_devbuf(Dev *D, uint64_t size, VkBuffer *b, VkDeviceMemory *m) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             NULL,
                             0,
                             size,
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer nb;
    if (D->CreateBuffer(D->h, &bi, NULL, &nb))
        return 0;
    *b = nb;
    VkMemoryRequirements rq;
    D->GetBufferMemoryRequirements(D->h, nb, &rq);
    int t = dev_memtype(D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    VkDeviceMemory nm;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &nm))
        return 0;
    *m = nm;
    return !D->BindBufferMemory(D->h, nb, nm, 0);
}

// ---- making it again: a new size, format or render resolution ----
// what the service's textures and the buffers shared with it are made for. All uint32_t: compared with memcmp
typedef struct {
    uint32_t sw, sh, sfmt;   // the swapchain's
    uint32_t xw, xh, rw, rh; // XeSS' output and render size
    uint32_t df, mf, of;     // depth, motion vectors, HUD-less color (0: the output is not the swapchain's size)
} Cfg;
static struct {
    Cfg want, before, build, failed; // want: the swapchain's and the last capture's; under FG.mu
    int ok;                          // the imports are whole
    int have, presents;              // a capture since the swapchain's size changed; presents since the last change
    double changed, took;
    VkQueue q;
    pthread_t th;
    int building;    // th is to be joined
    int releasing;   // th frees frame generation's memory instead of making it for `build`
    int released;    // freed, or being freed: nothing is made until frame generation is asked for
    int freed;       // from th: making it failed, and what the service holds was freed
    int ask;         // the multiplier asked for, as last seen; 0: 1x, or XeSS off
    int built_ask;   // `ask` as th started
    double idle;     // since when `ask` is 0; 0: it is not
    double after;    // how long that was as the release started, s
    atomic_int done; // 0 building, 1 made, -1 failed
} RM;
static atomic_int g_reset; // the next capture makes XeFG drop its history

static Cfg cfg_of(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, VkFormat df, VkFormat mf, VkFormat of) {
    return (Cfg){FG.sw, FG.sh, FG.sfmt, ow, oh, rw, rh, df, mf, ow == FG.sw && oh == FG.sh ? of : 0};
}
static Cfg cfg_made(void) {
    return (Cfg){FG.ow, FG.oh, FG.fmt[FGB_BACK],  FG.xw,          FG.xh,
                 FG.rw, FG.rh, FG.fmt[FGB_DEPTH], FG.fmt[FGB_MV], FG.xfmt};
}
// NULL, or why frame generation cannot be made for this
static const char *cfg_why(const Cfg *c) {
    static char m[64];
    const uint32_t f[FGB_N] = {c->df, c->mf, c->sfmt, c->sfmt};
    uint32_t bpp;
    for (int k = 0; k < FGB_N; k++)
        if (!fg_dxgi(f[k], &bpp)) {
            snprintf(m, sizeof m, "VkFormat %u not supported", f[k]);
            return m;
        }
    if (c->df != VK_FORMAT_D32_SFLOAT && c->df != VK_FORMAT_R32_SFLOAT && c->df != VK_FORMAT_D32_SFLOAT_S8_UINT)
        return "depth is not 32-bit float";
    return NULL;
}
// the multiplier asked for, as fg_apply_mult reads it: g_want_mult 0 means nothing chosen (XESSB_FG, or 2)
static int mult_asked(void) {
    int m = g_want_mult ? g_want_mult : FG.mult;
    return m < 1 || m > 4 ? 2 : m;
}
// FG and the request to the service, for this configuration
static void cfg_use(const Cfg *c, int inv) {
    FG.xfmt = c->of;
    // without the pass XeFG gets no HUD-less color at all: XeSS' output as it is differs from the final image nearly
    // everywhere, and every generated frame came out a copy of the game's
    FG.hud = hp_can(FG.D, FG.qfam, c->sw, c->sh, c->xw == c->sw && c->xh == c->sh, c->of, c->sfmt);
    FG.xw = c->xw;
    FG.xh = c->xh;
    FG.rw = c->rw;
    FG.rh = c->rh;
    FG.ow = c->sw;
    FG.oh = c->sh;
    if (c->xw != c->sw || c->xh != c->sh)
        LOG("frame generation: XeSS output %ux%u is not the swapchain's %ux%u: no HUD-less color", c->xw, c->xh, c->sw,
            c->sh);
    const VkFormat f[FGB_N] = {c->df, c->mf, c->sfmt, c->sfmt};
    memcpy(FG.fmt, f, sizeof f);
    struct FgInit *in = &FG.in;
    in->render_w = c->rw;
    in->render_h = c->rh;
    in->out_w = c->sw;
    in->out_h = c->sh;
    in->mult = (uint32_t)mult_asked();
    in->flags = (inv ? 1u : 0u) | (FG.hud ? 0u : 2u);
    for (int k = 0; k < FGB_N; k++)
        in->fmt[k] = (uint32_t)f[k];
    in->result = -1;
    in->out_shared = in->in_shared = 0;
    memset(in->out_fd, 0xff, sizeof in->out_fd);
    memset(in->in_fd, 0xff, sizeof in->in_fd);
}
// the descriptors the service made that no image took: an open one keeps its texture alive
static void close_fds(struct FgInit *in) {
    int *fd = &in->out_fd[0];
    for (int i = 0; i < FG_OUTS; i++, fd++)
        if (*fd >= 0)
            close(*fd), *fd = -1;
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++)
            if (in->in_fd[s][k] >= 0)
                close(in->in_fd[s][k]), in->in_fd[s][k] = -1;
}
// nothing on the GPU or in a thread of ours may be using them
static void fg_unimport(Dev *D) {
    PFN_vkDestroyBuffer db = (PFN_vkDestroyBuffer)D->gdpa(D->h, "vkDestroyBuffer");
    PFN_vkDestroyImage di = (PFN_vkDestroyImage)D->gdpa(D->h, "vkDestroyImage");
    PFN_vkFreeMemory fm = (PFN_vkFreeMemory)D->gdpa(D->h, "vkFreeMemory");
    hp_free(D); // first: it has views of the images below
#define BUF(b, m) (db(D->h, b, NULL), fm(D->h, m, NULL), b = VK_NULL_HANDLE, m = VK_NULL_HANDLE)
#define IMG(i, m) (di(D->h, i, NULL), fm(D->h, m, NULL), i = VK_NULL_HANDLE, m = VK_NULL_HANDLE)
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++) {
            BUF(FG.inb[s][k], g_imp.inb[s][k]);
            IMG(FG.ini[s][k], g_imp.ini[s][k]);
        }
    for (int s = 0; s < FG_OUTS; s++) {
        BUF(FG.outb[s], g_imp.outb[s]);
        IMG(FG.outi[s], g_imp.outi[s]);
    }
    BUF(FG.dstage, g_imp.dstage);
#undef BUF
#undef IMG
    RM.ok = 0;
}
// the service's buffers and textures, into the game's device: NULL, or why not
static const char *fg_import_all(Dev *D) {
    struct FgInit *in = &FG.in;
    const VkBufferUsageFlags u = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const char *buffers = "importing the shared buffers failed";
    uint64_t dmabufs = 0;
    int textures = 0;
    // host buffers only for what has no dma-buf; nothing for the HUD-less color when XeFG gets none
    for (int s = 0; !in->in_shared && s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++)
            if ((k != FGB_HUDLESS || FG.hud) &&
                !fg_import(D, in->in_ptr[s][k], in->in_size[k], u, &FG.inb[s][k], &g_imp.inb[s][k]))
                return buffers;
    FG.shared_out = in->out_shared;
    for (int s = 0; s < FG_OUTS; s++) {
        if (FG.shared_out) {
            if (!fg_import_image(D, &in->out_fd[s], (uint64_t)in->out_fd_size[s], FG.fmt[FGB_BACK], FG.ow, FG.oh,
                                 &FG.outi[s], &g_imp.outi[s]))
                return "importing the shared textures failed";
            dmabufs += (uint64_t)in->out_fd_size[s];
            textures++;
        } else if (!fg_import(D, in->out_ptr[s], in->out_size, u, &FG.outb[s], &g_imp.outb[s]))
            return buffers;
    }
    if (FG.shared_out)
        LOG("generated frames come over the GPU (dma-buf), not through host memory");
    FG.shared_in = in->in_shared;
    if (FG.shared_in) {
        VkFormat vf[FGB_N] = {VK_FORMAT_R32_SFLOAT, FG.fmt[FGB_MV], FG.fmt[FGB_HUDLESS], FG.fmt[FGB_BACK]};
        uint32_t dw[FGB_N] = {FG.rw, FG.rw, FG.ow, FG.ow}, dh[FGB_N] = {FG.rh, FG.rh, FG.oh, FG.oh};
        const char *inputs = "importing the shared input textures failed";
        for (int sl = 0; sl < FG_SLOTS; sl++)
            for (int k = 0; k < FGB_N; k++) {
                if (k == FGB_HUDLESS && !FG.hud)
                    continue;
                if (!fg_import_image(D, &in->in_fd[sl][k], (uint64_t)in->in_fd_size[sl][k], vf[k], dw[k], dh[k],
                                     &FG.ini[sl][k], &g_imp.ini[sl][k]))
                    return inputs;
                dmabufs += (uint64_t)in->in_fd_size[sl][k];
                textures++;
            }
        if (!fg_devbuf(D, (uint64_t)FG.rw * FG.rh * 4, &FG.dstage, &g_imp.dstage))
            return inputs;
        LOG("frame inputs go over the GPU as well");
        if (FG.hud) {
            VkImage hud[FG_SLOTS], back[FG_SLOTS];
            for (int sl = 0; sl < FG_SLOTS; sl++)
                hud[sl] = FG.ini[sl][FGB_HUDLESS], back[sl] = FG.ini[sl][FGB_BACK];
            VkFormat f = vf[FGB_HUDLESS]; // as fg_import_image made them
            f = f == VK_FORMAT_R8G8B8A8_SRGB   ? VK_FORMAT_R8G8B8A8_UNORM
                : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM
                                               : f;
            hp_make(D, f, FG.xfmt, FG.ow, FG.oh, hud, back);
        }
    }
    LOG("vram: imported into the game's device: %llu bytes of dma-bufs in %d textures; created there: %llu bytes "
        "(depth staging)",
        (unsigned long long)dmabufs, textures, (unsigned long long)(FG.shared_in ? (uint64_t)FG.rw * FG.rh * 4 : 0));
    vram_step("import into the game's device");
    RM.ok = 1;
    return NULL;
}

void ibar(Dev *D, VkCommandBuffer c, VkImage img, VkImageAspectFlags asp, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              NULL,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              from,
                              to,
                              VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED,
                              img,
                              {asp, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                          NULL, 1, &b);
}

void fg_off(const char *why) {
    if (FG.state >= 0)
        LOG("frame generation off: %s", why);
    pthread_mutex_lock(&FG.mu);
    FG.state = -1;
    pthread_cond_broadcast(&FG.cv); // a waiting capture: no present will take the entry now
    pthread_mutex_unlock(&FG.mu);
}
// Stops the presenter and waits for the captures still on the GPU, so that nothing of the layer's uses the swapchain
// from here on, and drops the present ids it handled there. Frame generation stays as it was: the counts and the outputs
// not presented yet are the next presenter's. So is the capture waiting for its present: it is of the game's textures,
// and a game that records ahead (Lantern) presents that frame on the new swapchain. keep_held: the swapchain stays, and
// the images held for outputs are still the presenter's to use
static void fg_stop(int keep_held) {
    FG.retired = now_ms();
    pthread_mutex_lock(&FG.mu);
    FG.run = 0;
    FG.gen++; // whoever waits for a present on it leaves, even if the next presenter is up before it runs again
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
    if (FG.th) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;
        if (pthread_timedjoin_np(FG.th, NULL, &ts)) {
            fg_off("the presenter did not stop");
            return;
        }
        FG.th = 0;
        if (FG.D->WaitForFences(FG.D->h, FG_SLOTS, FG.fence, VK_TRUE, 1000000000ull))
            fg_off("a capture did not finish on the GPU");
    }
    pthread_mutex_lock(&FG.mu);
    if (g_fg_pid_last || FG.old_sc != FG.sc) // (stopped twice with nothing in between: the first ids still hold)
        FG.old_pid_last = g_fg_pid_last;
    FG.old_sc = FG.sc;
    if (!keep_held)
        FG.nheld = 0;
    // present ids belong to the swapchain: a new one may count from 1 again
    memset(FG.pids, 0, sizeof FG.pids);
    FG.pid_done = FG.pid_first = g_fg_pid_last = 0;
    pthread_mutex_unlock(&FG.mu);
}
// The game is replacing or destroying the swapchain
void fg_retire(void) { fg_stop(0); }
// outputs for frames from before a change: nothing will show them. FG.mu held, no presenter
static void drop_outputs(void) {
    if (FG.qh != FG.qt)
        FG.in.out_consumed = FG.q[(FG.qt - 1) % 64].seq;
    FG.qh = FG.qt;
    FG.shown_frames = FG.out_id = FG.sent;
    FG.out_n = 0;
}
// What the service has no longer fits what the game does: the game presents by itself (state 2) until it is made again.
// FG.sw, sh and sfmt are the swapchain's present ones
void fg_stale(const char *why) {
    pthread_mutex_lock(&FG.mu);
    int first = FG.state == 1;
    if (first) {
        FG.state = 2;
        FG.pend.valid = 0;
        RM.before = cfg_made();
        RM.took = 0;
    }
    if (FG.state == 2) {
        RM.want.sw = FG.sw, RM.want.sh = FG.sh, RM.want.sfmt = FG.sfmt;
        RM.have = 0;
        RM.changed = now_ms();
        RM.presents = 0;
        if (!FG.run)
            drop_outputs();
    }
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
    if (first)
        LOG("frame generation paused at %.3f ms: %s", now_ms(), why);
}
// a capture while paused: what it has to be made for
static void fg_want(const Cfg *c) {
    pthread_mutex_lock(&FG.mu);
    if (memcmp(&RM.want, c, sizeof *c)) {
        RM.want = *c;
        RM.changed = now_ms();
        RM.presents = 0;
    }
    RM.have = 1;
    pthread_mutex_unlock(&FG.mu);
}
// ---- freeing its memory: XeFG's swap chain made tiny, nothing of the layer's or the service's left ----
#define RELEASE_MS 15000 // at 1x or with XeSS off without a break
// the smallest size tried that XeFG takes (docs/planos/2026-12-25-soltar-memoria-em-1x.md); nothing is generated at it
#define RELEASE_W 32
#define RELEASE_H 18
// the rest of the request stays as it was made
static void ask_release(struct FgInit *in) {
    in->out_w = RELEASE_W;
    in->out_h = RELEASE_H;
    in->flags |= FG_SHRINK;
    in->result = -1;
}
// The building thread: the game presents by itself meanwhile, and nothing of the layer's presents or captures
static const char *remake(Dev *D) {
    static char m[64];
    static int (*resize)(struct FgInit *);
    const Cfg c = RM.build;
    const char *why = RM.releasing ? NULL : cfg_why(&c);
    if (why)
        return why;
    if (!resize)
        resize = (int (*)(struct FgInit *))dlsym(X.h, "xessb_fg_resize");
    if (!resize)
        return "libxess.so cannot make frame generation again";
    // the captures the game recorded before the change have run: they write into what is about to go
    D->ResetFences(D->h, 1, &FG.rfence[0]);
    LOCK(g_qlock);
    VkResult v = D->QueueSubmit(RM.q, 0, NULL, FG.rfence[0]);
    lk_unlock(&g_qlock);
    if (v || D->WaitForFences(D->h, 1, &FG.rfence[0], VK_TRUE, 1000000000ull))
        return "the GPU did not finish the frames before the change";
    g_vram = sw_vram_mib(D);
    fg_unimport(D); // first: the service frees the other side of the same memory
    vram_step("imports freed");
    if (RM.releasing)
        ask_release(&FG.in);
    else
        cfg_use(&c, (int)(FG.in.flags & 1));
    int r = resize(&FG.in);
    if (r || FG.in.result) {
        snprintf(m, sizeof m, "XeFG resize failed (%d, %d)", r, FG.in.result);
        why = m;
    } else if (!RM.releasing)
        why = fg_import_all(D);
    close_fds(&FG.in);
    if (why) {
        fg_unimport(D);
        if (!RM.releasing) { // the card is full, most likely: the game gets back what the service and XeFG hold
            ask_release(&FG.in);
            resize(&FG.in);
            RM.freed = 1;
        }
    }
    return why;
}
static void *remake_thread(void *arg) {
    double t0 = now_ms();
    const char *why = remake(arg);
    RM.took = now_ms() - t0;
    if (RM.releasing) // (the tests find each release in the trace's clock by this line)
        LOG("frame generation %s at %.3f ms, %.1f ms to free and resize, after %.1f s at 1x or with XeSS off: VRAM "
            "%llu MiB in use%s%s",
            why ? "release failed" : "released", now_ms(), RM.took, RM.after, (unsigned long long)sw_vram_mib(arg),
            why ? ": " : "", why ? why : "");
    else if (why)
        LOG("frame generation off: %s (swapchain %ux%u, render %ux%u; the next change, or asking for it again, tries "
            "again)",
            why, RM.build.sw, RM.build.sh, RM.build.rw, RM.build.rh);
    atomic_store(&RM.done, why ? -1 : 1);
    return NULL;
}
// 0: still building after `s` seconds
static int remake_join(int s) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += s;
    if (pthread_timedjoin_np(RM.th, NULL, &ts))
        return 0;
    RM.building = 0;
    // (asked for something else while it was failing: that is a new try)
    if (!RM.releasing && atomic_load(&RM.done) < 0 && RM.built_ask == RM.ask)
        RM.failed = RM.build;
    else
        memset(&RM.failed, 0, sizeof RM.failed);
    RM.released |= RM.freed;
    return 1;
}
static void remake_start(Dev *D, VkQueue q, const Cfg *c, int releasing) {
    RM.build = *c;
    RM.releasing = RM.released = releasing;
    RM.freed = 0;
    RM.built_ask = RM.ask;
    RM.after = releasing ? (now_ms() - RM.idle) / 1000.0 : 0;
    RM.q = q;
    atomic_store(&RM.done, 0);
    RM.building = !pthread_create(&RM.th, NULL, remake_thread, D);
}
// the game is destroying its swapchain, the device maybe next
void fg_remake_wait(void) {
    if (RM.building && !remake_join(5))
        LOG("frame generation is still being made again after 5 s");
}
static void fg_resume(Dev *D) {
    pthread_mutex_lock(&FG.mu);
    drop_outputs();
    FG.pend.valid = 0;
    atomic_store(&g_reset, 1);
    FG.run = 1;
    pthread_create(&FG.th, NULL, fg_presenter, NULL);
    FG.state = 1;
    RM.released = 0;
    vram_watch();
    const Cfg a = RM.before, b = cfg_made();
    double changed = RM.changed, t = now_ms(); // (the trace's clock: the tests find each remake in it by this line)
    pthread_cond_broadcast(&FG.cv);
    pthread_mutex_unlock(&FG.mu);
    LOG("frame generation back at %.3f ms, %.1f ms after the last change, %.1f ms to make it: swapchain %ux%u -> %ux%u, XeSS output %ux%u -> %ux%u, render %ux%u -> %ux%u, VRAM %llu MiB in use",
        t, t - changed, RM.took, a.sw, a.sh, b.sw, b.sh, a.xw, a.xh, b.xw, b.xh, a.rw, a.rh, b.rw, b.rh,
        (unsigned long long)sw_vram_mib(D));
}
// without a change for this long before it is made again (a dragged border changes the size every frame), and this many
// presents of the game since: the frames recorded before the change are through
#define SETTLE_MS 250
#define SETTLE_PRESENTS 4
// Once per game present, on its thread. Nothing here waits for the work of making it again
void fg_remake(Dev *D, VkQueue q) {
    if (FG.state <= 0 || D != FG.D)
        return;
    // at 1x or with XeSS off nothing is asked of it, and after a while of that its memory is freed
    const int ask = LV.sr && mult_asked() >= 2 ? mult_asked() : 0;
    const double now = now_ms();
    if (ask != RM.ask) {
        if (ask && RM.released)
            LOG("frame generation asked again at %.3f ms", now); // (the trace's clock, as the lines around it)
        RM.ask = ask;
        memset(&RM.failed, 0, sizeof RM.failed); // asked again: what failed is tried again
    }
    if (ask)
        RM.idle = 0;
    else if (!RM.idle)
        RM.idle = now;
    const double wait = g_test_fg_release_ms ? g_test_fg_release_ms : RELEASE_MS;
    const int release = !ask && (RM.released || now - RM.idle >= wait);
    if (release && !RM.released && FG.state == 1)
        fg_stale("released after a while at 1x or with XeSS off");
    if (FG.state != 2)
        return;
    if (FG.th) { // the change came with the swapchain as it was: what XeFG still owes is shown first
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&FG.mu);
        while (FG.shown_frames < FG.sent)
            if (pthread_cond_timedwait(&FG.cv, &FG.mu, &ts))
                break;
        pthread_mutex_unlock(&FG.mu);
        fg_stop(1);
        pthread_mutex_lock(&FG.mu);
        if (!FG.run)
            drop_outputs();
        pthread_mutex_unlock(&FG.mu);
    }
    if (RM.building && (!atomic_load(&RM.done) || !remake_join(1)))
        return;
    pthread_mutex_lock(&FG.mu);
    // a release has no change to settle, only the frames recorded before it
    int quiet = ++RM.presents >= SETTLE_PRESENTS && (release || now_ms() - RM.changed >= SETTLE_MS);
    const Cfg want = RM.want, made = cfg_made();
    int have = RM.have;
    pthread_mutex_unlock(&FG.mu);
    if (!quiet || !FG.sc || FG.state != 2)
        return;
    if (release) { // once: until it is asked for, a new size, format or render resolution is only noted
        if (!RM.released)
            remake_start(D, q, &made, 1);
        return;
    }
    if (RM.ok && !memcmp(&want, &made, sizeof want))
        fg_resume(D);
    else if (have && memcmp(&want, &RM.failed, sizeof want))
        remake_start(D, q, &want, 0);
}
static int fg_start(Dev *D, const Cfg *c, int inv) {
    double t0 = now_ms();
    if (!FG.sc || FG.sc_n != 1) {
        fg_off("no single swapchain");
        return 0;
    }
    const char *why = cfg_why(c);
    if (why) { // not started: a size or format that will do may still come
        if (memcmp(c, &RM.failed, sizeof *c))
            LOG("frame generation off: %s", why);
        RM.failed = *c;
        return 0;
    }
    FG.D = D;
    struct FgInit *in = &FG.in;
    memset(in, 0, sizeof *in);
    cfg_use(c, inv);
    in->cb_wait = (void *)fg_wait_cb;
    in->cb_out = (void *)fg_out_cb;
    in->cb_mem = (void *)vram_step;
    int (*init)(struct FgInit *) = (int (*)(struct FgInit *))dlsym(X.h, "xessb_fg_init");
    if (!init) {
        fg_off("libxess.so has no frame generation");
        return 0;
    }
    g_vram = sw_vram_mib(D);
    vram_watch();
    int r = init(in);
    if (r || in->result) {
        char m[64];
        close_fds(in);
        snprintf(m, sizeof m, "XeFG init failed (%d, %d)", r, in->result);
        fg_off(m);
        return 0;
    }
    why = fg_import_all(D);
    close_fds(in);
    if (why) {
        fg_unimport(D);
        fg_off(why);
        return 0;
    }
    RM.want = *c;
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
    for (int s = 0; s < FG_SLOTS; s++)
        D->CreateFence(D->h, &fi, NULL, &FG.fence[s]);
    for (int s = 0; s < PR_RING; s++)
        D->CreateFence(D->h, &fi, NULL, &FG.rfence[s]);
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (int i = 0; i < 8; i++) {
        D->CreateSemaphore(D->h, &si, NULL, &FG.sacq[i]);
        D->CreateSemaphore(D->h, &si, NULL, &FG.srel[i]);
    }
    FG.pq = VK_NULL_HANDLE;
    if (g_pfam != ~0u)
        D->GetDeviceQueue(D->h, g_pfam, 0, &FG.pq);
    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, FG.qfam};
    if (D->CreateCommandPool(D->h, &pci, NULL, &FG.pool)) {
        fg_off("command pool");
        return 0;
    }
    VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, FG.pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, FG_SLOTS};
    D->AllocateCommandBuffers(D->h, &ca, FG.pcb);
    cb_key_fix(D->h, ca.commandBufferCount, FG.pcb);
    ca.commandBufferCount = PR_RING;
    FG.ppool = FG.pool;
    if (FG.pq) {
        pci.queueFamilyIndex = g_pfam;
        if (D->CreateCommandPool(D->h, &pci, NULL, &FG.ppool)) {
            FG.pq = VK_NULL_HANDLE;
            FG.ppool = FG.pool;
        }
    }
    ca.commandPool = FG.ppool;
    D->AllocateCommandBuffers(D->h, &ca, FG.rcb);
    cb_key_fix(D->h, ca.commandBufferCount, FG.rcb);
    if (!FG.pq)
        FG.pq = FG.queue;
    else
        LOG("presenter on its own queue (family %u)", g_pfam);
    FG.run = 1;
    pthread_create(&FG.th, NULL, fg_presenter, NULL);
    FG.state = 1;
    LOG("frame generation on: x%u, render %ux%u -> %ux%u, made in %.1f ms", in->mult_ok, FG.rw, FG.rh, FG.ow, FG.oh,
        now_ms() - t0);
    // the game's presents go on while it is made, and may have replaced the swapchain
    if (c->sw != FG.sw || c->sh != FG.sh || c->sfmt != FG.sfmt)
        fg_stale("the swapchain changed while it was being made");
    return FG.state == 1;
}

// at the accumulate pass (command buffer `c`, after XeSS): copy the frame's depth, motion vectors and HUD-less color
// out
void fg_capture(Dev *D, VkCommandBuffer c, xess_vk_execute_params_t *p, uint32_t rw, uint32_t rh, uint32_t ow,
                uint32_t oh, VkFormat df, VkFormat mf, VkFormat of, VkImageLayout ld, VkImageLayout lm, int inv,
                float msx, float msy, const Consts *k) {
    if (!D->fg || FG.state < 0 || fg_bypass() || (FG.state > 0 && D != FG.D))
        return;
    const Cfg cfg = cfg_of(rw, rh, ow, oh, df, mf, of);
    if (FG.state == 0) {
        // not made at 1x or with XeSS off: XeFG takes most of its memory just by existing
        if (mult_asked() < 2 || !LV.sr) {
            FG.ready = 1;
            return;
        }
        if (!fg_start(D, &cfg, inv))
            return;
    }
    if (FG.state == 1 && (rw != FG.rw || rh != FG.rh || ow != FG.xw || oh != FG.xh || (FG.xfmt && of != FG.xfmt) ||
                          df != FG.fmt[FGB_DEPTH] || mf != FG.fmt[FGB_MV]))
        fg_stale("the render size or a format changed");
    if (FG.state != 1) {
        if (FG.state == 2)
            fg_want(&cfg);
        return;
    }
    ImgI *di = map_get(&g_imgs, (uint64_t)p->depthTexture.image),
         *mi = map_get(&g_imgs, (uint64_t)p->velocityTexture.image),
         *oi = map_get(&g_imgs, (uint64_t)p->outputTexture.image);
    if (!di || !mi || !oi || !di->src || !mi->src || (FG.hud && !oi->src)) {
        fg_off("an input image cannot be copied (no transfer usage)");
        return;
    }
    double left = WAIT_MS; // one limit for the wait for the present and the one for a slot
    uint64_t id = fg_order_fix() ? claim_entry(&left) : FG.sent + 1;
    if (!id)
        return;
    uint64_t depth = id - FG.in.in_consumed; // before any wait: more than FG_SLOTS had to wait
    g_cnt[g_bucket].in_depth[depth > FG_SLOTS ? FG_SLOTS + 1 : depth]++;
    if (depth > FG_SLOTS)
        g_cnt[g_bucket].slot_waited++;
    double tc = now_ms();
    while (FG.in.in_consumed + FG_SLOTS < id && now_ms() - tc < left)
        usleep(500);
    double slot_ms = now_ms() - tc;
    st_cap += slot_ms;
    g_cnt[g_bucket].slot_us += (unsigned long)(slot_ms * 1000.0);
    if (FG.in.in_consumed + FG_SLOTS < id) {
        g_cnt[g_bucket].gave_up++;
        owe(&g_owed_gave);
        return;
    }
    vram_frame(id);
    uint32_t slot = (uint32_t)(id % FG_SLOTS), bpp = 0;
    struct {
        const xess_vk_image_view_info *v;
        VkImageLayout from, to;
        uint32_t w, h, kind;
        VkFormat f;
        VkImageAspectFlags asp;
    } cp[3] = {{&p->depthTexture, ld, ld, rw, rh, FGB_DEPTH, df, VK_IMAGE_ASPECT_DEPTH_BIT | 0},
               {&p->velocityTexture, lm, lm, rw, rh, FGB_MV, mf, VK_IMAGE_ASPECT_COLOR_BIT},
               {&p->outputTexture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, FG.ow, FG.oh, FGB_HUDLESS, of,
                VK_IMAGE_ASPECT_COLOR_BIT}};
    if (df == VK_FORMAT_R32_SFLOAT)
        cp[0].asp = VK_IMAGE_ASPECT_COLOR_BIT;
    g_xcmd = c; // (our own barriers and copies are not the game's)
    for (int i = 0; i < (FG.hud ? 3 : 2); i++) {
        // a float scene is captured into the pass' own image; without one, XeFG is given the final image
        VkImage own = cp[i].kind == FGB_HUDLESS && FG.shared_in ? hp_scene(slot) : VK_NULL_HANDLE;
        if (cp[i].kind == FGB_HUDLESS && !own && hp_float(of))
            continue;
        fg_dxgi((uint32_t)cp[i].f, &bpp);
        const VkImageSubresourceRange *r = &cp[i].v->subresourceRange;
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                  NULL,
                                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                  VK_ACCESS_TRANSFER_READ_BIT,
                                  cp[i].from,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                  VK_QUEUE_FAMILY_IGNORED,
                                  VK_QUEUE_FAMILY_IGNORED,
                                  cp[i].v->image,
                                  {cp[i].asp, r->baseMipLevel, 1, r->baseArrayLayer, 1}};
        D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                              NULL, 1, &b);
        if (FG.shared_in) {
            VkImage dst = own ? own : FG.ini[slot][cp[i].kind];
            ibar(D, c, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            if (cp[i].kind ==
                FGB_DEPTH) { // depth cannot be copied to a color image directly: through a device-local buffer
                VkBufferImageCopy to = {
                    0, 0, 0, {cp[i].asp, r->baseMipLevel, r->baseArrayLayer, 1}, {0, 0, 0}, {cp[i].w, cp[i].h, 1}};
                D->CmdCopyImageToBuffer(c, cp[i].v->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FG.dstage, 1, &to);
                VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_ACCESS_TRANSFER_READ_BIT};
                D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                                      NULL, 0, NULL);
                VkBufferImageCopy from = {
                    0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {cp[i].w, cp[i].h, 1}};
                D->CmdCopyBufferToImage(c, FG.dstage, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &from);
            } else {
                VkImageCopy ic = {{cp[i].asp, r->baseMipLevel, r->baseArrayLayer, 1},
                                  {0, 0, 0},
                                  {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                  {0, 0, 0},
                                  {cp[i].w, cp[i].h, 1}};
                D->CmdCopyImage(c, cp[i].v->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
            }
        } else {
            VkBufferImageCopy rg = {0,         FG.in.in_pitch[cp[i].kind] / bpp,
                                    0,         {cp[i].asp, r->baseMipLevel, r->baseArrayLayer, 1},
                                    {0, 0, 0}, {cp[i].w, cp[i].h, 1}};
            D->CmdCopyImageToBuffer(c, cp[i].v->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, FG.inb[slot][cp[i].kind],
                                    1, &rg);
        }
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = cp[i].to;
        D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                              NULL, 1, &b);
    }
    g_xcmd = NULL;
    struct FgFrame frame, *f = &frame;
    memset(f, 0, sizeof *f);
    f->id = id;
    f->slot = slot;
    f->wait_value = slot;
    f->jitter[0] = k->jitter[0];
    f->jitter[1] = k->jitter[1];
    f->mvscale[0] = msx;
    f->mvscale[1] = msy;
    f->dt_ms = k->dtime > 0 ? k->dtime * 1000.0f : 16.6f;
    f->reset = p->resetHistory || atomic_exchange(&g_reset, 0);
    float a = k->d2v[0], bb = k->d2v[1], n = 0.1f, fr = 1000.0f;
    int inf = 0;
    if (!inv) {
        if (fabsf(a - 1.0f) < 1e-3f) {
            n = -bb;
            inf = 1;
        } else if (a > 1.0f) {
            n = -bb / a;
            fr = a * n / (a - 1.0f);
        }
    } else {
        if (fabsf(a) < 1e-3f) {
            n = bb;
            inf = 1;
        } else if (a < 0.0f) {
            fr = -bb / a;
            n = a * fr / (a - 1.0f);
        }
    }
    f->nearp = n;
    f->farp = fr;
    f->infinite = (uint32_t)inf;
    float th = k->tan_half_fov > 0 ? k->tan_half_fov : 0.0f, asp = rh ? (float)rw / rh : 1.0f;
    f->fovy = th > 0 ? 2.0f * atanf(th / asp) : 1.0f; // FSR keeps the horizontal half-FOV tangent
    int b = g_bucket;
    g_cnt[b].captured++;
    pthread_mutex_lock(&FG.mu);
    int was = FG.pend.valid;
    FG.pend.f = frame;
    FG.pend.valid = 1;
    pthread_mutex_unlock(&FG.mu);
    if (was) { // the entry there never gets a present of its own
        if (was == 2)
            g_cnt[b].over_during++;
        else
            g_cnt[b].over_before++;
        owe(&g_owed_over);
    }
}

// Brings XeFG to the multiplier asked for, between two game frames; 1 when it sent one. The presenter counts shown
// frames with it, so it only changes with nothing in flight.
int fg_apply_mult(void) {
    static void (*set)(uint32_t);
    if (!set)
        set = (void (*)(uint32_t))dlsym(X.h, "xessb_fg_mult");
    // the last request sent, not what came back: XeFG may accept less, and asking again every frame does not change
    // that. 0 until the first send, which has to happen: ControlLib starts at 4x (XESS_FG env)
    static int asked;
    if (!g_want_mult)
        g_want_mult = asked ? asked : FG.mult; // the request, so that a save never writes XeFG's limit
    if (g_want_mult < 1 || g_want_mult > 4)
        g_want_mult = 2;
    if (g_want_mult == asked)
        return 0;
    asked = g_want_mult;
    vram_watch();
    // let everything in flight be shown first, so the present-id accounting stays exact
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
    FG.in.mult_ok = (uint32_t)asked;
    pthread_mutex_unlock(&FG.mu);
    if (set)
        set((uint32_t)asked); // leaves in mult_ok what XeFG accepted
    return 1;
}
// the multiplier in use, which can be below the one asked for
unsigned mu_now(void) {
    unsigned m = FG.in.mult_ok;
    return m < 1 ? 1 : m > 4 ? 4 : m;
}
int fg_bypass(void) {
    int w = g_want_mult ? g_want_mult : (int)FG.in.mult_ok;
    return FG.state == 1 && (w < 2 || !LV.sr);
}
