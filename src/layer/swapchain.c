#include "common.h"
#include "fg.h"
#include "swapchain.h"
#include "config.h"
#include "overlay.h"
#include "device.h"
#include "xell.h"
#include "presenter.h"
#include "frametime.h"
#include <dirent.h>
#include <errno.h>
#include <sys/resource.h>

pthread_mutex_t g_scpres =
    PTHREAD_MUTEX_INITIALIZER; /* the game thread and the presenter can both present on the one real swapchain (the
                                  game's own present when a frame has no frame-generation inputs): the WSI commits a
                                  Wayland surface in several steps, so two presents at once ended in a compositor
                                  protocol error ("no acquire point is set"). The acquires take it too (acquire()) */
struct GameSc SW;              /* the game's swapchain, as the performance monitor needs it */
pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER; // the game's queue is shared with the presenter thread
Map g_qfam = MAP_INIT;
volatile int g_test_out_of_date;
// ---- the record of who uses the game's swapchain ----
// To tell why an acquire failed; g_recmu serialises the record only, not the swapchain. It is a leaf lock (taken with
// or without g_qlock and g_scpres), never held across a driver call or a log write
#define EV_N 64
#define ACQ_N 8    // acquires in progress at once
#define DUMP_MAX 8 // failures logged in full per process
static const char *const who_name[] = {"game acquire",      "game acquire2",  "presenter acquire",
                                       "presenter present", "direct present", "hud present"};
typedef struct {
    double t;
    int tid, img; // img -1: not known
    VkResult r;
    uint8_t who, done;
} Ev;
typedef struct {
    VkSwapchainKHR sc;
    unsigned gen, nev, dumps;
    uint8_t owner[64]; // per image: 0 nobody, else the acquirer's `who` + 1
    int presenting;    // the image being presented, -1 none (g_scpres lets only one present run)
    struct {
        int busy;
        uint64_t seen; // the images presented while this acquire ran
    } acq[ACQ_N];
    Ev ev[EV_N];
    unsigned long acquires, two_owners, overlaps, same_image, errors, errors_overlapped;
} Rec;
static pthread_mutex_t g_recmu = PTHREAD_MUTEX_INITIALIZER;
static Rec R = {.presenting = -1};

static void ev_add(int who, int done, int img, VkResult r) { // g_recmu held
    static _Thread_local int tid;
    if (!tid)
        tid = (int)gettid();
    R.ev[R.nev++ % EV_N] = (Ev){now_ms(), tid, img, r, (uint8_t)who, (uint8_t)done};
}

// a new swapchain starts with no owners; VK_NULL_HANDLE: none is followed
static void rec_follow(VkSwapchainKHR sc) {
    pthread_mutex_lock(&g_recmu);
    R.sc = sc;
    R.gen++;
    memset(R.owner, 0, sizeof R.owner);
    pthread_mutex_unlock(&g_recmu);
}

static void rec_totals(const Rec *s) {
    LOG("swapchain use: %lu acquires, %lu images given to a second owner, %lu acquire/present overlaps (%lu on the same image), %lu acquire errors (%lu overlapped by a present)",
        s->acquires, s->two_owners, s->overlaps, s->same_image, s->errors, s->errors_overlapped);
}

void sw_report(void) {
    static double last;
    double t = now_ms();
    if (t - last < 5000)
        return;
    last = t;
    pthread_mutex_lock(&g_recmu);
    Rec s = R;
    pthread_mutex_unlock(&g_recmu);
    rec_totals(&s);
}

// asked of the physical device only: the game's device is made as before. 0: the driver reports no budget
static int vram(Dev *D, VkPhysicalDeviceMemoryProperties2 *m, VkPhysicalDeviceMemoryBudgetPropertiesEXT *b) {
    Inst *I = D->inst;
    if (!I)
        return 0;
    PFN_vkEnumerateDeviceExtensionProperties en =
        (PFN_vkEnumerateDeviceExtensionProperties)I->gipa(I->h, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties2 gm =
        (PFN_vkGetPhysicalDeviceMemoryProperties2)I->gipa(I->h, "vkGetPhysicalDeviceMemoryProperties2");
    if (!gm)
        gm = (PFN_vkGetPhysicalDeviceMemoryProperties2)I->gipa(I->h, "vkGetPhysicalDeviceMemoryProperties2KHR");
    uint32_t n = 0;
    int has = 0;
    if (en && gm && !en(D->phys, NULL, &n, NULL) && n) {
        VkExtensionProperties *ep = calloc(n, sizeof *ep);
        en(D->phys, NULL, &n, ep);
        for (uint32_t i = 0; i < n; i++)
            if (!strcmp(ep[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
                has = 1;
        free(ep);
    }
    if (!has)
        return 0;
    *b = (VkPhysicalDeviceMemoryBudgetPropertiesEXT){
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    *m = (VkPhysicalDeviceMemoryProperties2){VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, b};
    gm(D->phys, m);
    return 1;
}
uint64_t sw_vram_mib(Dev *D) {
    VkPhysicalDeviceMemoryProperties2 m;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b;
    uint64_t used = 0;
    if (vram(D, &m, &b))
        for (uint32_t i = 0; i < m.memoryProperties.memoryHeapCount; i++)
            if (m.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                used += b.heapUsage[i];
    return used >> 20;
}
static void log_vram(Dev *D) {
    VkPhysicalDeviceMemoryProperties2 m;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b;
    if (!vram(D, &m, &b)) {
        LOG("swapchain use: VRAM: the driver reports no budget");
        return;
    }
    for (uint32_t i = 0; i < m.memoryProperties.memoryHeapCount; i++)
        if (m.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            LOG("swapchain use: VRAM heap %u: this process uses %llu MiB of a %llu MiB budget (heap %llu MiB)", i,
                (unsigned long long)(b.heapUsage[i] >> 20), (unsigned long long)(b.heapBudget[i] >> 20),
                (unsigned long long)(m.memoryProperties.memoryHeaps[i].size >> 20));
}

static void log_fds(void) {
    struct rlimit l = {0};
    getrlimit(RLIMIT_NOFILE, &l);
    DIR *d = opendir("/proc/self/fd");
    if (!d) {
        LOG("swapchain use: file descriptors: cannot list them (%s), limit %lu", strerror(errno),
            (unsigned long)l.rlim_cur);
        return;
    }
    int n = -3; // ".", ".." and the listing's own descriptor
    while (readdir(d))
        n++;
    closedir(d);
    LOG("swapchain use: file descriptors: %d open, limit %lu", n, (unsigned long)l.rlim_cur);
}

// a failed acquire, as it was when it failed
typedef struct {
    Rec s;
    int who, img, owner;
    VkResult r;
    uint64_t seen;
} Fail;

static void rec_dump(Dev *D, const Fail *f) {
    const Rec *s = &f->s;
    int img = f->img;
    double t = now_ms();
    LOG("swapchain use: acquire failed #%lu: %s returned %d, image %d; images presented during it: mask 0x%llx (%s); owner of the image before it: %s",
        s->errors, who_name[f->who], f->r, img, (unsigned long long)f->seen,
        img < 0              ? "image not known"
        : f->seen >> img & 1 ? "the same image among them"
                             : "not the same image",
        f->owner ? who_name[f->owner - 1] : "none");
    rec_totals(s);
    log_vram(D);
    log_fds();
    for (int i = 0; i < 64; i++)
        if (s->owner[i])
            LOG("swapchain use: image %d is owned (%s)", i, who_name[s->owner[i] - 1]);
    for (unsigned i = s->nev > EV_N ? s->nev - EV_N : 0; i < s->nev; i++) {
        const Ev *e = &s->ev[i % EV_N];
        if (e->done)
            LOG("swapchain use: event %9.3f ms tid %d %s done, image %d, result %d", e->t - t, e->tid, who_name[e->who],
                e->img, e->r);
        else
            LOG("swapchain use: event %9.3f ms tid %d %s start, image %d", e->t - t, e->tid, who_name[e->who], e->img);
    }
}

typedef struct {
    int slot; // -1: not recorded
    unsigned gen;
} Acq;

// again: another try of an acquire already counted
static Acq acq_begin(int who, VkSwapchainKHR sc, int again) {
    Acq a = {-1, 0};
    pthread_mutex_lock(&g_recmu);
    for (int i = 0; i < ACQ_N && sc && sc == R.sc && a.slot < 0; i++)
        if (!R.acq[i].busy) {
            a = (Acq){i, R.gen};
            R.acq[i].busy = 1;
            R.acq[i].seen = 0;
            if (R.presenting >= 0) {
                R.acq[i].seen = 1ull << R.presenting;
                R.overlaps++;
            }
            if (!again) {
                R.acquires++;
                ev_add(who, 0, -1, VK_SUCCESS);
            }
        }
    pthread_mutex_unlock(&g_recmu);
    return a;
}

// idx: what the driver wrote, ~0 if it wrote nothing; again: no image yet, another try follows. 1: fail has a failure
// to log
static int acq_end(Acq a, int who, VkResult r, uint32_t idx, int again, Fail *fail) {
    if (a.slot < 0)
        return 0;
    int img = idx < 64 ? (int)idx : -1, owner = 0;
    pthread_mutex_lock(&g_recmu);
    uint64_t seen = R.acq[a.slot].seen;
    R.acq[a.slot].busy = 0;
    if (again) {
        pthread_mutex_unlock(&g_recmu);
        return 0;
    }
    ev_add(who, 1, img, r);
    if (img >= 0 && seen >> img & 1)
        R.same_image++;
    if (img >= 0 && a.gen == R.gen) {
        owner = R.owner[img];
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            // shortcut: vkReleaseSwapchainImagesEXT is not followed; hook it if a game releases images and keeps the
            // swapchain
            if (owner)
                R.two_owners++;
            R.owner[img] = (uint8_t)(who + 1);
        }
    }
    int dump = 0;
    if (r < 0) {
        R.errors++;
        if (seen)
            R.errors_overlapped++;
        // (OUT_OF_DATE is how a swapchain normally ends)
        dump = r != VK_ERROR_OUT_OF_DATE_KHR && R.dumps < DUMP_MAX && getenv("XESSB_LOG");
        if (dump) {
            R.dumps++;
            *fail = (Fail){R, who, img, owner, r, seen};
        }
    }
    pthread_mutex_unlock(&g_recmu);
    return dump;
}

// who is waiting for an image, the game [0] and the presenter [1]; under g_scpres
static struct {
    VkSwapchainKHR sc;
    double since;
} g_waiting[2];

// Vulkan wants one thread at a time on a swapchain: the game and the presenter acquiring together got the same image,
// and then VK_ERROR_OUT_OF_DEVICE_MEMORY. On the game's device an acquire therefore runs under g_scpres, as the
// presents do, and never waits there (the present that frees an image needs the lock): it asks with no timeout and
// sleeps unlocked between tries. Of two waits on a swapchain the older one asks first: left to chance, the game lost
// most images to the presenter in FIFO. run: the wait also ends when this drops to 0. The driver writes the index into
// a variable of ours so the record knows whether it wrote at all; the caller's variable gets exactly that
static VkResult acquire(Dev *D, int who, const VkAcquireNextImageInfoKHR *ai, const volatile int *run, uint32_t *idx) {
    int lock = D == g_the_dev && !env_on("XESSB_TEST_NO_ACQUIRE_LOCK", 0);
    double since = now_ms(), end = since + ai->timeout / 1e6;
    int pr = who == SW_PRESENTER_ACQUIRE;
    VkAcquireNextImageInfoKHR a = *ai;
    if (lock)
        a.timeout = 0;
    Span s;
    sp_begin(&s, D != g_the_dev ? SP_NONE : pr ? SP_P_ACQUIRE : SP_ACQUIRE);
    for (int again = 0;;) {
        uint32_t i = ~0u;
        if (lock)
            sp_lock(&s, &g_scpres);
        Acq t = acq_begin(who, a.swapchain, again);
        VkResult r;
        if (lock && ai->timeout && g_waiting[!pr].sc == a.swapchain && g_waiting[!pr].since < since)
            r = VK_NOT_READY;
        else if (who == SW_GAME_ACQUIRE2)
            r = D->AcquireNextImage2KHR(D->h, &a, &i);
        else
            r = D->AcquireNextImageKHR(D->h, a.swapchain, a.timeout, a.semaphore, a.fence, &i);
        again = lock && ai->timeout && (r == VK_NOT_READY || r == VK_TIMEOUT);
        if (again && (now_ms() >= end || (run && !*run))) {
            again = 0;
            r = VK_TIMEOUT;
        }
        Fail f;
        int dump = acq_end(t, who, r, i, again, &f);
        if (lock) {
            g_waiting[pr].sc = again ? a.swapchain : VK_NULL_HANDLE;
            g_waiting[pr].since = since;
            lk_unlock(&g_scpres);
        }
        if (!again) {
            if (i != ~0u)
                *idx = i;
            sp_end(&s);
            if (dump)
                rec_dump(D, &f);
            return r;
        }
        sp_sleep(&s, 250000);
    }
}

VkResult sw_acquire(Dev *D, int who, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence,
                    const volatile int *run, uint32_t *idx) {
    VkAcquireNextImageInfoKHR ai = {VK_STRUCTURE_TYPE_ACQUIRE_NEXT_IMAGE_INFO_KHR, NULL, sc, timeout, sem, fence, 1};
    return acquire(D, who, &ai, run, idx);
}

// Test only (live control test_out_of_date): each new value fails the game's next acquire once, as an out-of-date
// swapchain does, so that the game replaces it. At the acquire because a failed one takes no image and signals nothing,
// while a failed present still waits on the game's semaphores
static int test_out_of_date(const Dev *D) {
    static int seen;
    int v = g_test_out_of_date;
    if (v == seen || D != g_the_dev)
        return 0;
    seen = v;
    LOG("test: the game's acquire returns VK_ERROR_OUT_OF_DATE_KHR (test_out_of_date=%d)", v);
    return 1;
}

VKAPI_ATTR VkResult VKAPI_CALL xb_AcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem,
                                                      VkFence fence, uint32_t *idx) {
    Dev *D = dev_of(d);
    if (test_out_of_date(D))
        return VK_ERROR_OUT_OF_DATE_KHR;
    return sw_acquire(D, SW_GAME_ACQUIRE, sc, timeout, sem, fence, NULL, idx);
}

VKAPI_ATTR VkResult VKAPI_CALL xb_AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *ai, uint32_t *idx) {
    Dev *D = dev_of(d);
    if (test_out_of_date(D))
        return VK_ERROR_OUT_OF_DATE_KHR;
    return acquire(D, SW_GAME_ACQUIRE2, ai, NULL, idx);
}

// ---- V-Sync ----
// The menu's V-Sync: Game keeps the game's present mode, each other value forces one. With
// VK_KHR/EXT_swapchain_maintenance1 the swapchain is declared with all of those the driver can switch between and each
// present says which, so the change needs no new swapchain
static const VkPresentModeKHR k_forced[VS_N] = {[VS_ON] = VK_PRESENT_MODE_FIFO_KHR,
                                                [VS_OFF] = VK_PRESENT_MODE_IMMEDIATE_KHR,
                                                [VS_RELAXED] = VK_PRESENT_MODE_FIFO_RELAXED_KHR,
                                                [VS_MAILBOX] = VK_PRESENT_MODE_MAILBOX_KHR};
#define PM_N 16
static struct {
    VkSwapchainKHR sc;      // the game's last one
    VkPresentModeKHR game;  // what the game asks for: at creation, then with each present
    VkPresentModeKHR given; // what the driver was last told
    unsigned has;           // which forced modes can be had here, a bit per VkPresentModeKHR
    VkPresentModeKHR list[PM_N];
    uint32_t n; // the modes the swapchain was declared with; 0: a change waits for the next one
    int seen;   // the menu's value last checked against `has`
} PM;
static unsigned pm_bit(VkPresentModeKHR m) { return (unsigned)m <= VK_PRESENT_MODE_FIFO_RELAXED_KHR ? 1u << m : 0; }
static int pm_in(const VkPresentModeKHR *l, uint32_t n, VkPresentModeKHR m) {
    for (uint32_t i = 0; i < n; i++)
        if (l[i] == m)
            return 1;
    return 0;
}
static void pm_add(VkPresentModeKHR *l, uint32_t *n, VkPresentModeKHR m) {
    if (*n < PM_N && !pm_in(l, *n, m))
        l[(*n)++] = m;
}
static VkPresentModeKHR pm_for(VkPresentModeKHR game, unsigned has) {
    int v = g_vsync;
    return v != VS_GAME && (has & pm_bit(k_forced[v])) ? k_forced[v] : game;
}
int sw_vsync_has(int v) { return v == VS_GAME || !PM.sc || (PM.has & pm_bit(k_forced[v])); }
int sw_vsync_waits(void) {
    if (!PM.sc || !PM.has)
        return 0;
    VkPresentModeKHR m = pm_for(PM.game, PM.has);
    return PM.n ? !pm_in(PM.list, PM.n, m) : m != PM.given;
}
// one line for each value picked that cannot be had here
static void pm_note(void) {
    int v = g_vsync;
    if (v == PM.seen)
        return;
    PM.seen = v;
    if (!sw_vsync_has(v))
        LOG("present mode: %d is not available here, the game's own stays", k_forced[v]);
}
// what a swapchain's or a present's chain may hold besides ours; 0: not known
static size_t link_size(VkStructureType t) {
    switch ((int)t) {
    case VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO:
        return sizeof(VkImageFormatListCreateInfo);
    case VK_STRUCTURE_TYPE_DEVICE_GROUP_SWAPCHAIN_CREATE_INFO_KHR:
        return sizeof(VkDeviceGroupSwapchainCreateInfoKHR);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_COUNTER_CREATE_INFO_EXT:
        return sizeof(VkSwapchainCounterCreateInfoEXT);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_KHR:
        return sizeof(VkSwapchainPresentScalingCreateInfoKHR);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV:
        return sizeof(VkSwapchainLatencyCreateInfoNV);
    case VK_STRUCTURE_TYPE_PRESENT_ID_KHR:
        return sizeof(VkPresentIdKHR);
    case VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR:
        return sizeof(VkPresentId2KHR);
    case VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR:
        return sizeof(VkPresentRegionsKHR);
    case VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR:
        return sizeof(VkDeviceGroupPresentInfoKHR);
    case VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE:
        return sizeof(VkPresentTimesInfoGOOGLE);
    case VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR:
        return sizeof(VkSwapchainPresentFenceInfoKHR);
    }
    return 0;
}
// *head with our struct in place of the game's of the same type (first, if it has none), without writing into the game's:
// the ones before it are copied into buf. 0: one of those is not known, so neither is its size; *head is then as it was
static int chain_with(const void **head, void *ours, uint64_t *buf, size_t cap) {
    VkBaseOutStructure *o = ours, *last = NULL;
    const VkBaseInStructure *g = *head, *p;
    while (g && g->sType != o->sType)
        g = g->pNext;
    if (!g) {
        o->pNext = (void *)*head;
        *head = o;
        return 1;
    }
    o->pNext = (void *)g->pNext;
    const void *first = o;
    size_t used = 0;
    for (p = *head; p != g; p = p->pNext) {
        size_t n = link_size(p->sType);
        if (!n || used + n > cap)
            return 0;
        VkBaseOutStructure *c = (void *)((char *)buf + used);
        memcpy(c, p, n);
        used += (n + 7) & ~(size_t)7;
        c->pNext = o;
        if (last)
            last->pNext = c;
        else
            first = c;
        last = c;
    }
    *head = first;
    return 1;
}
// the forced modes the surface has
static unsigned pm_surface(Dev *D, VkSurfaceKHR s) {
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR modes =
        (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)D->inst->gipa(D->inst->h,
                                                                     "vkGetPhysicalDeviceSurfacePresentModesKHR");
    VkPresentModeKHR m[PM_N];
    uint32_t n = PM_N;
    unsigned has = 0;
    if (modes && modes(D->phys, s, &n, m) >= 0)
        for (uint32_t i = 0; i < n; i++)
            has |= pm_bit(m[i]);
    return has;
}
// The modes a swapchain in `mode` can switch to (with, nw: optional), and *images raised to what `mode` needs. 0: the
// driver cannot say
static int pm_caps(Dev *D, VkSurfaceKHR s, VkPresentModeKHR mode, VkPresentModeKHR *with, uint32_t *nw,
                   uint32_t *images) {
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR caps =
        D->swm ? (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)D->inst->gipa(
                     D->inst->h, "vkGetPhysicalDeviceSurfaceCapabilities2KHR")
               : NULL;
    if (!caps)
        return 0;
    VkSurfacePresentModeKHR pm = {VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR, NULL, mode};
    VkPhysicalDeviceSurfaceInfo2KHR si = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &pm, s};
    VkSurfacePresentModeCompatibilityKHR comp = {VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR, NULL, PM_N,
                                                 with};
    VkSurfaceCapabilities2KHR c = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, with ? &comp : NULL};
    if (caps(D->phys, &si, &c))
        return 0;
    if (with)
        *nw = comp.presentModeCount;
    if (*images < c.surfaceCapabilities.minImageCount)
        *images = c.surfaceCapabilities.minImageCount;
    return 1;
}
// vkCreateSwapchainKHR with the menu's V-Sync applied. If the driver refuses that, the game's own request
static VkResult sc_create(Dev *D, VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a,
                          VkSwapchainKHR *o) {
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_SWAPCHAIN : SP_NONE);
    const VkSwapchainPresentModesCreateInfoKHR *list = NULL;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR)
            list = (const void *)p;
    VkPresentModeKHR game = ci->presentMode, all[PM_N], with[PM_N];
    uint32_t n = 0, nw = 0, images = ci->minImageCount;
    // a shared image is not a swapchain that V-Sync means anything to
    unsigned has = game == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR ||
                           game == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR
                       ? 0
                       : pm_surface(D, ci->surface);
    if (has && !pm_caps(D, ci->surface, game, with, &nw, &images))
        nw = 0;
    // declared: the game's mode and list, and each forced mode the driver can switch the game's to
    pm_add(all, &n, game);
    for (uint32_t i = 0; list && i < list->presentModeCount; i++)
        pm_add(all, &n, list->pPresentModes[i]);
    for (int v = VS_GAME + 1; v < VS_N; v++)
        if ((has & pm_bit(k_forced[v])) && pm_in(with, nw, k_forced[v]))
            pm_add(all, &n, k_forced[v]);
    if (list) { // the game switches modes itself: one that cannot be in its list cannot be forced
        unsigned in = 0;
        for (uint32_t i = 0; i < n; i++)
            in |= pm_bit(all[i]);
        has &= in;
    }
    VkPresentModeKHR want = pm_for(game, has);
    // a wanted mode that cannot be switched to is only had by making the swapchain in it
    int live = has && n > 1 && pm_in(all, n, want);
    for (uint32_t i = 0; live && i < n; i++)
        live = pm_caps(D, ci->surface, all[i], NULL, NULL, &images);
    VkSwapchainCreateInfoKHR c = *ci;
    VkSwapchainPresentModesCreateInfoKHR ours = {VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR, NULL, n,
                                                 all};
    uint64_t buf[64];
    if (live && !chain_with(&c.pNext, &ours, buf, sizeof buf))
        live = 0, has = 0; // the game's list stays as it is, and so does its mode
    if (live)
        c.minImageCount = images; // (the mode stays the game's: the list is what the driver accepts beside that one)
    else {
        c.presentMode = pm_for(game, has);
        if (c.presentMode != game) // (Mailbox takes more images than the others)
            pm_caps(D, ci->surface, c.presentMode, NULL, NULL, &c.minImageCount);
    }
    int changed = live || c.presentMode != game;
    VkResult r = changed ? D->CreateSwapchainKHR(d, &c, a, o) : VK_SUCCESS;
    if (!changed || r) {
        if (changed) {
            LOG("present mode: the swapchain was refused (%d), making the game's own", r);
            live = 0, has = 0;
        }
        c.presentMode = game;
        c.minImageCount = ci->minImageCount;
        r = D->CreateSwapchainKHR(d, ci, a, o);
    }
    if (!r && D == g_the_dev) {
        PM.sc = *o;
        PM.game = game;
        PM.given = c.presentMode;
        PM.has = has;
        PM.n = live ? n : 0;
        memcpy(PM.list, all, sizeof all[0] * PM.n);
        PM.seen = -1;
        LOG("present mode: the game asks %d, using %d (%u images at least, %s)", game,
            live ? pm_for(game, has) : c.presentMode, c.minImageCount,
            live ? "V-Sync switches with each present" : "V-Sync changes with the next swapchain");
        pm_note();
    }
    sp_end(&s);
    return r;
}
// the game's present may say which mode it wants from here on
void sw_game_present(const VkPresentInfoKHR *pi) {
    for (const VkBaseInStructure *p = pi->pNext; p; p = p->pNext) {
        const VkSwapchainPresentModeInfoKHR *m = (const void *)p;
        if (p->sType != VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR || env_on("XESSB_TEST_FIFO", 0))
            continue;
        for (uint32_t i = 0; i < pi->swapchainCount && i < m->swapchainCount; i++)
            if (pi->pSwapchains[i] == PM.sc)
                PM.game = m->pPresentModes[i];
    }
}

// an image stops having an owner when its real present starts
VkResult sw_present(Dev *D, int who, VkQueue q, const VkPresentInfoKHR *pi) {
    int img = -1;
    pthread_mutex_lock(&g_recmu);
    for (uint32_t i = 0; i < pi->swapchainCount; i++)
        if (R.sc && pi->pSwapchains[i] == R.sc && pi->pImageIndices[i] < 64)
            img = (int)pi->pImageIndices[i];
    if (img >= 0) {
        R.owner[img] = 0;
        R.presenting = img;
        for (int i = 0; i < ACQ_N; i++)
            if (R.acq[i].busy) {
                R.acq[i].seen |= 1ull << img;
                R.overlaps++;
            }
        ev_add(who, 0, img, VK_SUCCESS);
    }
    pthread_mutex_unlock(&g_recmu);
    VkPresentModeKHR mode;
    VkSwapchainPresentModeInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR, NULL, 1, &mode};
    VkPresentInfoKHR p2;
    uint64_t buf[64];
    // shortcut: a present of more than one swapchain keeps the modes the game gave it
    if (pi->swapchainCount == 1 && pi->pSwapchains[0] == PM.sc) {
        pm_note();
        if (PM.n) {
            mode = pm_for(PM.game, PM.has);
            if (!pm_in(PM.list, PM.n, mode))
                mode = PM.given; // that one waits for the next swapchain
            p2 = *pi;
            if (chain_with(&p2.pNext, &info, buf, sizeof buf)) {
                pi = &p2;
                if (mode != PM.given)
                    LOG("present mode: the game asks %d, using %d", PM.game, mode);
                PM.given = mode;
            }
        }
    }
    VkResult r = D->QueuePresentKHR(q, pi);
    if (img >= 0) {
        pthread_mutex_lock(&g_recmu);
        R.presenting = -1;
        ev_add(who, 1, img, r);
        pthread_mutex_unlock(&g_recmu);
    }
    return r;
}

static void sw_note(Dev *D, VkDevice d, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR *ci) {
    free(SW.imgs);
    SW.imgs = NULL;
    SW.sc = sc;
    SW.w = ci->imageExtent.width;
    SW.h = ci->imageExtent.height;
    SW.fmt = ci->imageFormat;
    SW.n = 0;
    D->GetSwapchainImagesKHR(d, sc, &SW.n, NULL);
    SW.imgs = calloc(SW.n, sizeof *SW.imgs);
    D->GetSwapchainImagesKHR(d, sc, &SW.n, SW.imgs);
    if (D == g_the_dev)
        rec_follow(sc);
    ov_sc_changed();
}
// a swapchain without frame generation: the same, plus color attachment usage so the overlay can be drawn into the
// images
static VkResult sw_create(Dev *D, VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a,
                          VkSwapchainKHR *o) {
    VkSwapchainCreateInfoKHR c2 = *ci;
    c2.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkResult r = sc_create(D, d, &c2, a, o);
    if (r)
        r = sc_create(D, d, ci, a, o);
    if (!r)
        sw_note(D, d, *o, ci);
    return r;
}
// the part of a swapchain change the game waits in the layer for, logged so that the tests can tell it from the game's own
static void let_go(int destroyed) {
    double t = now_ms();
    Span s;
    sp_begin(&s, SP_SWAPCHAIN);
    if (destroyed) // the device may go next: a build still running is over first
        fg_remake_wait();
    fg_retire();
    sp_end(&s);
    LOG("frame generation let go of the swapchain at %.3f ms, in %.1f ms", now_ms(), now_ms() - t);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci,
                                                     const VkAllocationCallbacks *a, VkSwapchainKHR *o) {
    Dev *D = dev_of(d);
    VkSwapchainCreateInfoKHR fifo;
    if (env_on("XESSB_TEST_FIFO", 0)) { // (test only, as XESSB_TEST_NO_EXTRA_IMAGES: to provoke a failing acquire)
        fifo = *ci;
        fifo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci = &fifo;
    }
    LOG("CreateSwapchainKHR: fg %d state %d old %p sc %p present mode %d", D->fg, FG.state, (void *)ci->oldSwapchain,
        (void *)FG.sc, ci->presentMode);
    env_load(); // (in this order, as at the first present: the file wins over XESSB_FPS_LIMIT)
    ov_config();
    if (!D->fg)
        return sw_create(D, d, ci, a, o);
    int replaces = FG.sc && ci->oldSwapchain == FG.sc;
    if (replaces)
        let_go(0); // before the driver sees the call: from then on the old one is the game's alone
    if (FG.state < 0)
        return sw_create(D, d, ci, a, o);
    // the successor of frame generation's swapchain: replacing it, or the first one after it was destroyed
    int next = replaces || (!FG.sc && !ci->oldSwapchain);
    if (!next || (FG.state > 0 && D != FG.D)) {
        fg_off(next ? "swapchain recreated on another device" : "swapchain recreated after frame generation started");
        FG.run = 0;
        pthread_cond_broadcast(&FG.cv);
        return sw_create(D, d, ci, a, o);
    }
    VkSwapchainCreateInfoKHR c2 = *ci;
    c2.imageUsage |=
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (!env_on("XESSB_TEST_NO_EXTRA_IMAGES", 0))
        c2.minImageCount += 3; /* (color attachment: the overlay is drawn into the images) */
    VkResult r = sc_create(D, d, &c2, a, o);
    if (r) {
        c2.minImageCount = ci->minImageCount;
        r = sc_create(D, d, &c2, a, o);
    }
    if (r) {
        fg_off("the swapchain cannot be a transfer source");
        return sw_create(D, d, ci, a, o);
    }
    sw_note(D, d, *o, ci);
    FG.sc = *o;
    if (FG.old_sc == *o) // (a destroyed swapchain's handle, used again)
        FG.old_sc = VK_NULL_HANDLE;
    FG.sc_n = 1;
    free(FG.imgs);
    // the same size and format: XeFG does not need to know
    int same = ci->imageExtent.width == FG.sw && ci->imageExtent.height == FG.sh && ci->imageFormat == FG.sfmt;
    FG.sfmt = ci->imageFormat;
    FG.sw = ci->imageExtent.width;
    FG.sh = ci->imageExtent.height;
    FG.D = D;
    uint32_t n = 0;
    D->GetSwapchainImagesKHR(d, *o, &n, NULL);
    FG.imgs = calloc(n, sizeof *FG.imgs);
    FG.nimg = n;
    D->GetSwapchainImagesKHR(d, *o, &n, FG.imgs);
    LOG("swapchain %ux%u format %d, %u images (frame generation x%d wanted)", FG.sw, FG.sh, FG.sfmt, n, FG.mult);
    if (!same)
        fg_stale("the swapchain's size or format changed");
    if (FG.state == 1) {
        FG.run = 1;
        if (!FG.th) // (up already if it was made while the game had no swapchain)
            pthread_create(&FG.th, NULL, fg_presenter, NULL);
        double t = now_ms(); // (the trace's clock: the tests find each replacement in it by this line)
        LOG("frame generation follows the new swapchain at %.3f ms, %.1f ms after it left the old one", t,
            t - FG.retired);
    }
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL xb_DestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    Dev *D = dev_of(d);
    if (sc && sc == FG.sc) { // (frame generation stays on: the game may create the next one now)
        let_go(1);
        FG.sc = VK_NULL_HANDLE;
    }
    if (sc == FG.old_sc)
        FG.old_sc = VK_NULL_HANDLE;
    if (D == g_the_dev && sc == SW.sc)
        rec_follow(VK_NULL_HANDLE);
    if (sc == PM.sc)
        PM.sc = VK_NULL_HANDLE;
    D->DestroySwapchainKHR(d, sc, a);
}
VKAPI_ATTR void VKAPI_CALL xb_GetDeviceQueue(VkDevice d, uint32_t fam, uint32_t i, VkQueue *q) {
    LOG("GetDeviceQueue hook");
    Dev *D = dev_of(d);
    D->GetDeviceQueue(d, fam, i, q);
    if (*q)
        map_put(&g_qfam, (uint64_t)*q, (void *)(uintptr_t)(fam + 1));
}
VKAPI_ATTR void VKAPI_CALL xb_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *qi, VkQueue *q) {
    Dev *D = dev_of(d);
    D->GetDeviceQueue2(d, qi, q);
    if (*q)
        map_put(&g_qfam, (uint64_t)*q, (void *)(uintptr_t)(qi->queueFamilyIndex + 1));
}
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitForPresentKHR(VkDevice d, VkSwapchainKHR sc, uint64_t id, uint64_t timeout) {
    Dev *D = dev_of(d);
    unsigned gen = FG.gen;
    // ids the layer took from a replaced swapchain: the driver never saw them and would sit out the timeout
    if (sc && sc == FG.old_sc && id <= FG.old_pid_last)
        return VK_SUCCESS;
    Span s;
    if (sc != FG.sc || FG.state < 1 || id < FG.pid_first || !FG.pid_first || id > g_fg_pid_last) {
        sp_begin(&s, D == g_the_dev ? SP_WAITPRESENT : SP_NONE);
        VkResult r = D->WaitForPresentKHR(d, sc, id, timeout);
        sp_end(&s);
        return r;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = timeout > 2000000000ull ? 2000000000ull : timeout;
    ts.tv_sec += ns / 1000000000ull;
    ts.tv_nsec += ns % 1000000000ull;
    if (ts.tv_nsec >= 1000000000)
        ts.tv_sec++, ts.tv_nsec -= 1000000000;
    VkResult r = VK_SUCCESS;
    sp_begin(&s, D == g_the_dev ? SP_WAITFRAME : SP_NONE);
    pthread_mutex_lock(&FG.mu);
    while (FG.pid_done < id && FG.run && FG.gen == gen)
        if (pthread_cond_timedwait(&FG.cv, &FG.mu, &ts)) {
            r = VK_TIMEOUT;
            break;
        }
    pthread_mutex_unlock(&FG.mu);
    sp_end(&s);
    return r;
}
// For the low latency wait (present.c), g_qlock held: is the GPU still on what had been submitted by the last present?
static void ll_look(Dev *D, VkQueue q, uint32_t n) {
    if (n && D->ll_last && q == D->ll_q) {
        D->ll_busy = D->GetFenceStatus(D->h, D->ll_last) == VK_NOT_READY;
        D->ll_sub = now_ms();
    }
}
// (a device without frame generation that is not the game's, as Wine's own, is hooked too: no lock for it)
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    Dev *D = dev_of(q);
    if (!D->fg && D != g_the_dev)
        return D->QueueSubmit(q, n, s, f);
    if (n && D == g_the_dev)
        xell_submit();
    Span sp;
    sp_begin(&sp, D == g_the_dev ? SP_SUBMIT : SP_NONE);
    sp_lock_at(&sp, &g_qlock, "g_qlock", D == g_the_dev ? "xb_QueueSubmit" : "xb_QueueSubmit/wine");
    ll_look(D, q, n);
    VkResult r = D->QueueSubmit(q, n, s, f);
    lk_unlock(&g_qlock);
    sp_end(&sp);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f) {
    {
        static int c;
        if (c++ < 2)
            LOG("QueueSubmit2 hook");
    }
    Dev *D = dev_of(q);
    if (!D->fg && D != g_the_dev)
        return D->QueueSubmit2(q, n, s, f);
    if (n && D == g_the_dev)
        xell_submit();
    Span sp;
    sp_begin(&sp, D == g_the_dev ? SP_SUBMIT : SP_NONE);
    sp_lock_at(&sp, &g_qlock, "g_qlock", D == g_the_dev ? "xb_QueueSubmit2" : "xb_QueueSubmit2/wine");
    ll_look(D, q, n);
    VkResult r = D->QueueSubmit2(q, n, s, f);
    lk_unlock(&g_qlock);
    sp_end(&sp);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueWaitIdle(VkQueue q) {
    Dev *D = dev_of(q);
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_IDLE : SP_NONE);
    if (D->fg) // (without it, hooked only for the stall recorder: no lock then)
        sp_lock_at(&s, &g_qlock, "g_qlock", D == g_the_dev ? "xb_QueueWaitIdle" : "xb_QueueWaitIdle/wine");
    VkResult r = D->QueueWaitIdle(q);
    if (D->fg)
        lk_unlock(&g_qlock);
    sp_end(&s);
    return r;
}
// ---- the game's waits, hooked only while the stall recorder is on ----
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all,
                                                uint64_t timeout) {
    Dev *D = dev_of(d);
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_FENCE : SP_NONE);
    VkResult r = D->WaitForFences(d, n, f, all, timeout);
    sp_end(&s);
    return r;
}
static VkResult wait_semaphores(Dev *D, PFN_vkWaitSemaphores next, VkDevice d, const VkSemaphoreWaitInfo *wi,
                                uint64_t timeout) {
    Span s;
    sp_begin(&s, D == g_the_dev ? SP_SEMAPHORE : SP_NONE);
    VkResult r = next(d, wi, timeout);
    sp_end(&s);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout) {
    Dev *D = dev_of(d);
    return wait_semaphores(D, D->WaitSemaphores, d, wi, timeout);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitSemaphoresKHR(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout) {
    Dev *D = dev_of(d);
    return wait_semaphores(D, D->WaitSemaphoresKHR, d, wi, timeout);
}
