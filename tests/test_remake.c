// Frame generation made again after a new size, format or render resolution, outside any game: the real fg_capture,
// swapchain hooks, present and presenter over test_swapchain.c's fake driver and a fake XeFG service that hands out
// descriptors, with every buffer, image and memory counted. Built and run by test_remake.py. Only what the layer shows
// from outside is judged, so that it also builds against a layer without the remake and fails there
#define main swapchain_main
#define xessb_fg_frame swapchain_fg_frame
#include "test_swapchain.c"
#undef main
#undef xessb_fg_frame
#include <dirent.h>
#include <fcntl.h>
#include "../src/layer/hudmatch.h"
#include "../src/layer/hudpass.h"
#include "../src/layer/xess.h"

// ---- the game's device: handles that can be told apart, and counted ----
#define NOBJ 20000
static char obj[NOBJ];
static atomic_int nobj = 1, nlive, bad_free, presents;
static uint64_t make_obj(void) {
    int n = nobj++;
    assert(n < NOBJ);
    obj[n] = 1;
    nlive++;
    return (uint64_t)n;
}
static void drop_obj(uint64_t h) {
    if (!h)
        return;
    if (h >= NOBJ || !obj[h])
        bad_free++;
    else
        obj[h] = 0, nlive--;
}
static VkResult o_buffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a, VkBuffer *b) {
    *b = (VkBuffer)make_obj();
    return VK_SUCCESS;
}
static VkResult o_image(VkDevice d, const VkImageCreateInfo *i, const VkAllocationCallbacks *a, VkImage *b) {
    *b = (VkImage)make_obj();
    return VK_SUCCESS;
}
static VkResult o_memory(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    for (const VkBaseInStructure *n = i->pNext; n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR)
            assert(!close(((const VkImportMemoryFdInfoKHR *)(const void *)n)->fd)); // Vulkan's from here
    *m = (VkDeviceMemory)make_obj();
    return VK_SUCCESS;
}
static int fail_alloc; // the card is full: nothing more is allocated
static VkResult o_alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    return fail_alloc ? VK_ERROR_OUT_OF_DEVICE_MEMORY : o_memory(d, i, a, m);
}
static void o_destroy_device(VkDevice d, const VkAllocationCallbacks *a) {}
static void o_free_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { drop_obj((uint64_t)b); }
static void o_free_image(VkDevice d, VkImage b, const VkAllocationCallbacks *a) { drop_obj((uint64_t)b); }
static void o_free_memory(VkDevice d, VkDeviceMemory b, const VkAllocationCallbacks *a) { drop_obj((uint64_t)b); }
// what the HUD-less pass (hudpass.c) asks on top: a compute queue, a pipeline, views of the images and mapped memory
static VkResult o_view(VkDevice d, const VkImageViewCreateInfo *i, const VkAllocationCallbacks *a, VkImageView *v) {
    *v = (VkImageView)make_obj();
    return VK_SUCCESS;
}
static void o_free_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { drop_obj((uint64_t)v); }
static VkResult o_pipeline(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo *i,
                           const VkAllocationCallbacks *a, VkPipeline *p) {
    *p = (VkPipeline)(uintptr_t)1;
    return VK_SUCCESS;
}
static VkResult o_map(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) {
    static uint32_t store[2][HM_WORDS]; // the pass maps its counts, then its samples
    static int n;
    *p = store[n++ % 2];
    return VK_SUCCESS;
}
static void o_families(VkPhysicalDevice p, uint32_t *n, VkQueueFamilyProperties *q) {
    *n = 1;
    q[0] = (VkQueueFamilyProperties){.queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, .queueCount = 1};
}
#define HP_OBJECTS (2 * FG_SLOTS + 8) // the pass: views of the slots' images, four buffers and their memory
static PFN_vkVoidFunction o_gdpa(VkDevice d, const char *n) {
    if (!strcmp(n, "vkDestroyImageView"))
        return (PFN_vkVoidFunction)o_free_view;
    if (!strcmp(n, "vkDestroyBuffer"))
        return (PFN_vkVoidFunction)o_free_buffer;
    if (!strcmp(n, "vkDestroyImage"))
        return (PFN_vkVoidFunction)o_free_image;
    if (!strcmp(n, "vkFreeMemory"))
        return (PFN_vkVoidFunction)o_free_memory;
    return NULL;
}
static void o_buffer_needs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) { *r = (VkMemoryRequirements){0, 1, 1}; }
static void o_image_needs(VkDevice d, VkImage b, VkMemoryRequirements *r) { *r = (VkMemoryRequirements){0, 1, 1}; }
static VkResult o_host(VkDevice d, VkExternalMemoryHandleTypeFlagBits t, const void *p, VkMemoryHostPointerPropertiesEXT *o) {
    assert(p); // a buffer the service did not make is not imported
    o->memoryTypeBits = 1;
    return VK_SUCCESS;
}
static void o_memtypes(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m) {
    memset(m, 0, sizeof *m);
    m->memoryTypeCount = 1;
    m->memoryTypes[0].propertyFlags = 0xf;
}
static void *o_gipa(VkInstance i, const char *n) {
    if (!strcmp(n, "vkGetPhysicalDeviceMemoryProperties"))
        return (void *)o_memtypes;
    if (!strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties"))
        return (void *)o_families;
    return m_gipa(i, n);
}
static VkResult o_semaphore(VkDevice d, const VkSemaphoreCreateInfo *i, const VkAllocationCallbacks *a, VkSemaphore *s) {
    static uintptr_t n = 0x200;
    *s = (VkSemaphore)n++;
    return VK_SUCCESS;
}
static VkResult o_commands(VkDevice d, const VkCommandBufferAllocateInfo *i, VkCommandBuffer *c) {
    static void *store[64][2];
    static int n;
    for (uint32_t k = 0; k < i->commandBufferCount; k++)
        c[k] = (VkCommandBuffer)store[n++ % 64];
    return VK_SUCCESS;
}
static VkResult o_present(VkQueue x, const VkPresentInfoKHR *pi) {
    presents++;
    return m_present(x, pi);
}

// ---- the service ----
static atomic_int inits, resizes, fail_resize, live_at_resize, resize_ms = 200;
static struct FgInit asked;
static atomic_int in_service; // a resize or a release is being made
static atomic_int releases, fail_release; // the resizes that only free (FG_SHRINK) are counted apart
static struct FgInit freed_as;
static uint64_t seq;
static void (*in_init)(void); // what the game does while the service makes frame generation
// how the service shares, as XESSB_SHARE has it: 2 all as dma-bufs, 1 the outputs only ('o'), 0 none
static int share = 2;
static void serve(struct FgInit *in) {
    asked = *in;
    memset(in->in_ptr, 0, sizeof in->in_ptr);
    memset(in->out_ptr, 0, sizeof in->out_ptr);
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++) {
            if (k == FGB_HUDLESS && (in->flags & 2))
                continue;
            if (share == 2)
                in->in_fd[s][k] = open("/dev/null", O_RDONLY);
            else
                in->in_ptr[s][k] = (void *)0x10000;
        }
    for (int k = 0; k < FGB_N; k++)
        in->in_size[k] = 65536, in->in_pitch[k] = 4096;
    for (int s = 0; s < FG_OUTS; s++)
        if (share)
            in->out_fd[s] = open("/dev/null", O_RDONLY);
        else
            in->out_ptr[s] = (void *)0x10000;
    in->out_pitch = 4096;
    in->out_shared = share > 0;
    in->in_shared = share == 2;
    in->mult_ok = in->mult;
    in->result = 0;
}
int xessb_fg_init(struct FgInit *in) {
    inits++;
    serve(in);
    if (in_init) {
        void (*f)(void) = in_init;
        in_init = NULL;
        f();
    }
    return 0;
}
int xessb_fg_resize(struct FgInit *in) {
    live_at_resize = nlive; // the layer's side of the old resources: gone before the service frees its own
    in_service = 1;
    usleep(resize_ms * 1000);
    in_service = 0;
    if (in->flags & FG_SHRINK) { // XeFG's swap chain only: nothing is made or shared
        freed_as = *in;
        releases++;
        in->result = fail_release ? -11 : 0;
        return 0;
    }
    resizes++;
    if (fail_resize) {
        asked = *in;
        in->result = -11;
        return 0;
    }
    serve(in);
    return 0;
}
void xessb_fg_frame(const struct FgFrame *f) { // XeFG: the inputs are read, three outputs come back
    FG.in.in_consumed = f->id;
    for (int i = 0; i < 3; i++)
        ((void (*)(uint32_t, uint64_t))FG.in.cb_out)((uint32_t)(seq % FG_OUTS), ++seq);
}

// ---- the game ----
static struct {
    uint32_t w, h, rw, rh, xw, xh; // window, render, XeSS output
    VkFormat fmt, depth, of; // of: XeSS output's
} G = {320, 200, 160, 100, 320, 200, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_D32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
static VkSwapchainKHR new_sc(VkSwapchainKHR old) {
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.imageExtent = (VkExtent2D){G.w, G.h};
    ci.imageFormat = G.fmt;
    ci.minImageCount = 3;
    ci.oldSwapchain = old;
    VkSwapchainKHR n;
    assert(!xb_CreateSwapchainKHR(dev, &ci, NULL, &n));
    return n;
}
static void game_sc(int destroy_first) {
    VkSwapchainKHR old = sc;
    if (destroy_first)
        xb_DestroySwapchainKHR(dev, old, NULL);
    sc = new_sc(destroy_first ? VK_NULL_HANDLE : old);
    if (!destroy_first && old)
        xb_DestroySwapchainKHR(dev, old, NULL);
}
static double longest; // the longest a frame of the game took inside the layer
static uint64_t pid;
static void game_capture(void) {
    static Consts k;
    static xess_vk_execute_params_t x;
    static void *cmd[2];
    if (!LV.sr)
        return;
    x.depthTexture.image = (VkImage)0x10001;
    x.velocityTexture.image = (VkImage)0x10002;
    x.outputTexture.image = (VkImage)0x10003;
    fg_capture(&D, (VkCommandBuffer)cmd, &x, G.rw, G.rh, G.xw, G.xh, G.depth, VK_FORMAT_R16G16_SFLOAT,
               G.of, 0, 0, 0, 1, 1, &k);
}
static void game_frame(void) {
    double t = now_ms();
    uint32_t i = game_acquire();
    game_capture();
    xb_QueueSubmit(q, 0, NULL, VK_NULL_HANDLE);
    uint64_t id = ++pid;
    VkPresentIdKHR p = {VK_STRUCTURE_TYPE_PRESENT_ID_KHR, NULL, 1, &id};
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, &p, 0, NULL, 1, &sc, &i, NULL};
    assert(xb_QueuePresentKHR(q, &pi) == VK_SUCCESS);
    t = now_ms() - t;
    longest = t > longest ? t : longest;
    usleep(8000);
}
static void frames(double ms) {
    for (double end = now_ms() + ms; now_ms() < end;)
        game_frame();
}
// frames until frame generation takes them again; how long, or -1
static double until_back(double limit) {
    double t = now_ms();
    while (now_ms() - t < limit) {
        game_frame();
        uint64_t sent = FG.sent;
        if (FG.state == 1) {
            game_frame();
            if (FG.sent > sent)
                return now_ms() - t;
        }
    }
    return -1;
}
static int open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    int n = 0;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}
static int fails;
static void check(int ok, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "RESULT %s ", ok ? "ok  " : "FAIL");
    vfprintf(stderr, fmt, a);
    fprintf(stderr, "\n");
    va_end(a);
    fails += !ok;
    if (!ok) // what follows builds on it
        exit(1);
}
static int held_live, held_fds;
static void resize_meanwhile(void) {
    G.w = G.xw = 400, G.h = G.xh = 260;
    game_sc(1);
}
// the layer holds each input and output once, the way the service shares it, and none for an unused HUD-less color
static int held_right(void) {
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++) {
            int used = k != FGB_HUDLESS || FG.hud;
            if (!!FG.ini[s][k] != (used && share == 2) || !!FG.inb[s][k] != (used && share < 2))
                return 0;
        }
    for (int s = 0; s < FG_OUTS; s++)
        if (!!FG.outi[s] != (share > 0) || !!FG.outb[s] != !share)
            return 0;
    return !!FG.dstage == (share == 2);
}
// objects that should be live: held_live is with everything shared and the HUD-less color; host buffers need no depth
// staging (2 objects), and an unused HUD-less color takes FG_SLOTS images or buffers and their memory with it
static int live_due(void) {
    int flt = G.of == VK_FORMAT_B10G11R11_UFLOAT_PACK32; // (the pass captures such a scene into images of its own)
    int pass = share == 2 && FG.hud && (flt || G.of == VK_FORMAT_R8G8B8A8_UNORM);
    return held_live - (share < 2 ? 2 : 0) - (FG.hud ? 0 : 2 * FG_SLOTS) - (pass ? 0 : HP_OBJECTS) +
           (pass && flt ? 2 * FG_SLOTS : 0);
}
// the change is in G (and the swapchain): FG must come back for it, once, with nothing left over
static void comes_back(const char *name) {
    int n = resizes, p = presents;
    uint64_t sent = FG.sent;
    longest = 0;
    frames(120);
    check(FG.state != 1 && FG.sent == sent && presents > p && resizes == n,
          "%s: paused, the game presents by itself (state %d, %d presents, sent %lu)", name, FG.state, presents - p,
          (unsigned long)(FG.sent - sent));
    double t = until_back(1500);
    t = t < 0 ? -1 : t + 120;
    check(t >= 250 && t < 1000 && resizes == n + 1, "%s: back in %.0f ms, %d remade", name, t, resizes - n);
    check(asked.out_w == G.w && asked.out_h == G.h && asked.render_w == G.rw && asked.render_h == G.rh &&
              !(asked.flags & 2) == (G.xw == G.w && G.xh == G.h &&
                                     (G.of == VK_FORMAT_R8G8B8A8_UNORM || G.of == VK_FORMAT_B10G11R11_UFLOAT_PACK32)),
          "%s: made for %ux%u, render %ux%u, HUD-less color %d", name, asked.out_w, asked.out_h, asked.render_w,
          asked.render_h, !(asked.flags & 2));
    check(longest < 100, "%s: longest frame of the game %.1f ms with a service that takes 200 ms", name, longest);
    frames(100);
    check(held_right() && nlive == live_due() && live_at_resize == 0 && !bad_free && open_fds() == held_fds,
          "%s: %d objects live (%d due), %d at the service's turn, %d bad frees, %d descriptors (%d)", name, nlive,
          live_due(), live_at_resize, bad_free, open_fds(), held_fds);
}

// the live control's test_fg_release_ms, as a tool writes it, and time for the layer to read it
static void release_ms(int ms) {
    char p[512];
    snprintf(p, sizeof p, "%s/xessb", getenv("XDG_RUNTIME_DIR"));
    mkdir(p, 0700);
    snprintf(p + strlen(p), sizeof p - strlen(p), "/ctl.%d", (int)getpid());
    FILE *f = fopen(p, "w");
    assert(f);
    fprintf(f, "test_fg_release_ms=%d\n", ms);
    fclose(f);
    frames(300);
    assert(g_test_fg_release_ms == ms);
}
void hud_info(char *a, size_t na, char *b, size_t nb); // hud.c's two lines about frame generation
static int hud_says(const char *xefg, const char *rest) {
    char a[64], b[64];
    hud_info(a, sizeof a, b, sizeof b);
    return !strcmp(a, xefg) && !strcmp(b, rest);
}
// nothing asked of it: at 1x, or with XeSS off
static void ask_nothing(int xess_off) {
    if (xess_off)
        LV.sr = 0;
    else
        g_want_mult = 1;
}
static void ask(int mult) { LV.sr = 1, g_want_mult = mult; }
// freed since `r` releases and `n` resizes: XeFG at 32x18, nothing of the layer's left, the game on its own
static void is_released(const char *name, int r, int n) {
    int p = presents;
    uint64_t sent = FG.sent;
    frames(100);
    check(FG.state == 2 && releases == r + 1 && resizes == n && freed_as.out_w == 32 && freed_as.out_h == 18 &&
              presents > p && FG.sent == sent,
          "%s: state %d, freed %d time(s) at %ux%u, %d remade, %d presents", name, FG.state, releases - r,
          freed_as.out_w, freed_as.out_h, resizes - n, presents - p);
    check(!nlive && !live_at_resize && !bad_free && open_fds() == held_fds,
          "%s: %d objects live, %d at the service's turn, %d bad frees, %d descriptors (%d)", name, nlive,
          live_at_resize, bad_free, open_fds(), held_fds);
}
// frame generation is asked for again: made once for what the game does now, at the multiplier asked
static void comes_again(const char *name, int mult) {
    int n = resizes, r = releases;
    longest = 0;
    ask(mult);
    double t = until_back(1500);
    check(t >= 0 && t < 1000 && resizes == n + 1 && releases == r && asked.out_w == G.w && asked.render_w == G.rw &&
              asked.mult == (uint32_t)mult,
          "%s: back in %.0f ms, %d remade, for %u wide, render %u, x%u", name, t, resizes - n, asked.out_w,
          asked.render_w, asked.mult);
    frames(100);
    check(held_right() && nlive == live_due() && !bad_free && open_fds() == held_fds && longest < 100,
          "%s: %d objects live (%d due), %d descriptors (%d), longest frame %.1f ms", name, nlive, live_due(),
          open_fds(), held_fds, longest);
}
static void until_in_service(void) {
    double t = now_ms();
    while (!in_service && now_ms() - t < 3000)
        game_frame();
    assert(in_service);
}

int main(void) {
    setup();
    D.CreateBuffer = o_buffer;
    D.CreateImage = o_image;
    D.CreateImageView = o_view;
    D.CreateComputePipelines = o_pipeline;
    D.MapMemory = o_map;
    D.AllocateMemory = o_alloc;
    D.DestroyDevice = o_destroy_device;
    D.GetBufferMemoryRequirements = o_buffer_needs;
    D.GetImageMemoryRequirements = o_image_needs;
    D.GetMemoryHostPointerProperties = o_host;
    D.CreateSemaphore = o_semaphore;
    D.AllocateCommandBuffers = o_commands;
    D.QueuePresentKHR = o_present;
    D.gdpa = o_gdpa;
    static Inst I = {.gipa = (PFN_vkGetInstanceProcAddr)o_gipa};
    D.inst = &I;
    map_put(&g_qfam, (uint64_t)q, (void *)1); // family 0, as vkGetDeviceQueue's hook notes it
    static ImgI in[3] = {{.src = 1}, {.src = 1}, {.src = 1}};
    for (int i = 0; i < 3; i++)
        map_put(&g_imgs, 0x10001 + i, &in[i]);
    FG.mult = g_want_mult = 3;
    fifo = 0;
    FG.sc = 0;
    sc = VK_NULL_HANDLE;
    sc = new_sc(VK_NULL_HANDLE);

    // a format that cannot be used when it starts: not for good
    G.depth = VK_FORMAT_D16_UNORM;
    frames(50);
    check(FG.state == 0 && !inits, "unsupported depth at the start: not started (state %d)", FG.state);
    G.depth = VK_FORMAT_D32_SFLOAT;

    // at 1x, and with XeSS off, XeFG is not made: the game presents by itself, and may change meanwhile
    int before = presents;
    g_want_mult = 1;
    frames(100);
    LV.sr = 0, g_want_mult = 3;
    frames(100);
    LV.sr = 1, g_want_mult = 1;
    G.w = G.xw = 640, G.h = G.xh = 400;
    game_sc(0);
    frames(50);
    G.w = G.xw = 320, G.h = G.xh = 200, G.rw = 213, G.rh = 133;
    game_sc(1);
    frames(50);
    check(FG.state == 0 && !inits && !FG.sent && presents > before + 10, "1x and XeSS off: not made (state %d, %d made)",
          FG.state, inits);

    // 4x asked, another than XESSB_FG's: made at it, for what the game does now. The swapchain is replaced meanwhile
    g_want_mult = 4;
    in_init = resize_meanwhile;
    game_capture();
    check(inits == 1 && FG.state == 2 && asked.mult == 4 && asked.out_w == 320 && asked.render_w == 213,
          "then 4x: made once, at x%u for %u wide, render %u; paused by a swapchain replaced meanwhile (state %d)",
          asked.mult, asked.out_w, asked.render_w, FG.state);
    double back_new = until_back(1500);
    check(back_new >= 0 && resizes == 1 && asked.out_w == 400, "made again for the new one (%u wide, %d times)",
          asked.out_w, resizes);
    g_want_mult = 3;
    G.w = G.xw = 320, G.h = G.xh = 200, G.rw = 160, G.rh = 100;
    game_sc(0);
    double back_old = until_back(1500);
    check(back_old >= 0, "and for the old size again (state %d)", FG.state);
    frames(200);
    check(FG.state == 1 && inits == 1 && FG.sent > 5, "then a supported one: on (state %d, sent %lu)", FG.state,
          (unsigned long)FG.sent);
    held_live = nlive;
    held_fds = open_fds();

    // back to 1x it stays made, and 3x again makes nothing
    g_want_mult = 1;
    frames(100);
    uint64_t at_1x = FG.sent;
    frames(100);
    check(FG.state == 1 && FG.sent == at_1x, "back to 1x: made, nothing sent to it (state %d)", FG.state);
    g_want_mult = 3;
    frames(200);
    check(inits == 1 && FG.sent > at_1x + 5 && nlive == held_live, "3x again: not made again (%d made, %d objects)",
          inits, nlive);

    // render resolution only: the swapchain stays, and so must its images
    uint64_t old_id = pid;
    int waits = wait_calls;
    for (int i = 0; i < 6; i++) {
        G.rw = i & 1 ? 160 : 213, G.rh = i & 1 ? 100 : 133;
        char name[32];
        snprintf(name, sizeof name, "render %ux%u", G.rw, G.rh);
        comes_back(name);
    }
    check(xb_WaitForPresentKHR(dev, sc, old_id, 1000000000) == VK_SUCCESS && wait_calls == waits,
          "a wait for a present from before the changes does not reach the driver");
    // a larger window, a smaller one, another format, XeSS' output not the window's size and back
    G.w = G.xw = 640, G.h = G.xh = 400, G.rw = 320, G.rh = 200;
    game_sc(0);
    comes_back("larger, as oldSwapchain");
    G.w = G.xw = 320, G.h = G.xh = 200, G.rw = 160, G.rh = 100;
    game_sc(1);
    comes_back("smaller, destroyed first");
    G.fmt = VK_FORMAT_R8G8B8A8_UNORM;
    game_sc(0);
    comes_back("another format");
    G.w = 200, G.h = 120;
    game_sc(1);
    comes_back("XeSS' output larger than the window");
    // nothing is said of the HUD before XeSS has upscaled a frame (the test captures without one), however long
    frames(HM_SAY_MS + 500);
    check(!FG.hud && !hp_notice(), "then: nothing said before XeSS runs");
    g_exec = 1;
    check(!hp_notice(), "then: the wait starts when it has");
    frames(HM_SAY_MS + 500);
    check(hp_notice() && !strcmp(hp_notice(), "upscale is not the screen size"), "then: told (%s)",
          hp_notice() ? hp_notice() : "nothing");
    g_exec = 0;
    G.w = G.xw, G.h = G.xh;
    game_sc(0);
    comes_back("the window at XeSS' size again");
    G.of = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    comes_back("XeSS' output in a format the pass does not take");
    check(!FG.hud, "then: no HUD-less color, never its output as it is (%d)", FG.hud);
    G.of = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    comes_back("XeSS' output in floating point");
    check(FG.hud == 1, "then: a HUD-less color made of it (%d)", FG.hud);
    G.of = VK_FORMAT_R8G8B8A8_UNORM;
    comes_back("8 bits again");

    // back to what it was made for before it is made again: nothing to make
    int n = resizes;
    G.w = G.xw = 640, G.h = G.xh = 400;
    game_sc(0);
    frames(60);
    G.w = G.xw = 320, G.h = G.xh = 200;
    game_sc(0);
    check(until_back(1500) >= 0 && resizes == n, "there and back within 60 ms: nothing made again (%d)", resizes - n);

    // a dragged border
    n = resizes;
    for (int i = 0; i < 40; i++) {
        G.w = G.xw = 400 + i * 4, G.h = G.xh = 260;
        game_sc(i & 1);
        game_frame();
        game_frame();
    }
    check(resizes == n, "a new size every 16 ms for 0.6 s: nothing made meanwhile (%d)", resizes - n);
    comes_back("and once when it stops");

    // outputs XeFG still owes when the size changes are consumed, shown by nobody
    G.w = G.xw = 320, G.h = G.xh = 200;
    game_sc(0);
    for (int i = 0; i < 5; i++)
        ((void (*)(uint32_t, uint64_t))FG.in.cb_out)((uint32_t)(seq % FG_OUTS), ++seq);
    check(FG.in.out_consumed == seq && FG.qh == FG.qt, "late outputs of the old size: consumed %lu of %lu",
          (unsigned long)FG.in.out_consumed, (unsigned long)seq);
    comes_back("after them");

    // the host memory fallbacks, XESSB_SHARE=o and =0, each with and without the HUD-less color, and back to dma-bufs
    for (share = 1; share >= 0; share--) {
        const char *how = share ? "XESSB_SHARE=o" : "XESSB_SHARE=0";
        char name[64];
        G.rw = 213, G.rh = 133;
        snprintf(name, sizeof name, "%s", how);
        comes_back(name);
        G.xw = 640, G.xh = 400;
        snprintf(name, sizeof name, "%s, no HUD-less color", how);
        comes_back(name);
        G.xw = 320, G.xh = 200;
        snprintf(name, sizeof name, "%s, HUD-less color again", how);
        comes_back(name);
        G.rw = 160, G.rh = 100;
        comes_back(how);
    }
    share = 2;
    G.rw = 213, G.rh = 133;
    comes_back("dma-bufs again");
    G.rw = 160, G.rh = 100;
    comes_back("dma-bufs, the render size back");

    // the service refuses the new size: off, the game goes on, the next change tries again
    fail_resize = 1;
    n = resizes;
    G.rw = 213, G.rh = 133;
    frames(1200);
    check(FG.state == 2 && resizes == n + 1 && nlive == 0 && !bad_free && open_fds() == held_fds,
          "refused: state %d, asked %d time, %d objects live, %d descriptors", FG.state, resizes - n, nlive, open_fds());
    G.rw = 160, G.rh = 100; // even the size it had: the resources are gone, so it is made
    fail_resize = 0;
    comes_back("after the refusal");

    // a format that cannot be used while running: the resources stay, and fit again when the old one returns
    n = resizes;
    G.depth = VK_FORMAT_D16_UNORM;
    frames(800);
    check(FG.state == 2 && resizes == n && nlive == held_live, "unsupported depth while running: state %d, %d asked",
          FG.state, resizes - n);
    G.depth = VK_FORMAT_D32_SFLOAT;
    check(until_back(1500) >= 0 && resizes == n, "the old one again: back with nothing made (%d)", resizes - n);

    // the swapchain destroyed while it is being made: waited for, and the next one gets it
    n = resizes;
    resize_ms = 300;
    G.rw = 213, G.rh = 133;
    frames(330);
    double t = now_ms();
    game_sc(1);
    t = now_ms() - t;
    check(resizes == n + 1 && t < 400, "destroyed while being made: waited %.0f ms for it", t);
    resize_ms = 200;
    double back = until_back(1500);
    check(back >= 0, "and on with the next swapchain (state %d, %.0f ms)", FG.state, back);

    // ---- its memory, freed after a while at 1x or with XeSS off ----
    // the real 15 s, without a break
    int r = releases;
    n = resizes;
    g_want_mult = 1;
    frames(100);
    check(hud_says("XeFG off", "LowLat off cap off pace off"), "at 1x, still made: the HUD");
    frames(14400);
    check(FG.state == 1 && releases == r && nlive == held_live, "at 1x for 14.5 s: still made (state %d)", FG.state);
    frames(1000);
    is_released("at 1x for 15 s", r, n);
    check(hud_says("XeFG off", "LowLat off cap off pace off"), "freed at 1x: the HUD says the same");
    LV.sr = 0;
    check(hud_says("XeSS off", "LowLat off cap off pace off"), "freed, XeSS off: the HUD says XeSS off");
    // the frame cap holds as at 1x
    LV.sr = 1, g_fps_limit = 30;
    frames(200);
    int before_cap = presents;
    frames(1000);
    check(presents - before_cap >= 28 && presents - before_cap <= 33, "freed, cap 30: %d presents in 1 s",
          presents - before_cap);
    g_fps_limit = 0;
    comes_again("and 3x again", 3);

    // back before the wait is over: as before, and the count starts again
    release_ms(600);
    r = releases, n = resizes;
    for (int i = 0; i < 6; i++) {
        ask_nothing(i & 1);
        frames(400);
        ask(3);
        frames(50);
    }
    check(FG.state == 1 && releases == r && resizes == n && nlive == held_live,
          "1x and XeSS off for 400 ms, six times, of 600: never freed (%d)", releases - r);

    // three cycles, at 1x and with XeSS off: while freed, a new size or render resolution is only noted
    for (int i = 0; i < 3; i++) {
        char name[48];
        r = releases, n = resizes;
        ask_nothing(i & 1);
        frames(900);
        snprintf(name, sizeof name, "freed, cycle %d (%s)", i + 1, i & 1 ? "XeSS off" : "1x");
        is_released(name, r, n);
        G.rw = 213, G.rh = 133;
        G.w = G.xw = 400, G.h = G.xh = 260;
        game_sc(i & 1);
        frames(1200);
        snprintf(name, sizeof name, "another size while freed, cycle %d", i + 1);
        is_released(name, r, n);
        snprintf(name, sizeof name, "asked again, cycle %d", i + 1);
        comes_again(name, i == 0 ? 2 : i == 1 ? 4 : 3);
        G.w = G.xw = 320, G.h = G.xh = 200, G.rw = 160, G.rh = 100;
        game_sc(0);
        comes_back("the first size again");
    }

    // asked for 2x or more in the middle of the release
    resize_ms = 300;
    r = releases, n = resizes;
    ask_nothing(0);
    until_in_service();
    ask(3);
    double made = until_back(2000);
    check(made >= 0 && releases == r + 1 && resizes == n + 1, "3x while it is being freed: then made (%d, %d)",
          releases - r, resizes - n);
    frames(100);
    check(held_right() && nlive == live_due() && !bad_free && open_fds() == held_fds, "and whole: %d objects", nlive);

    // 1x again in the middle of the way back: made, and freed again after the wait
    r = releases, n = resizes;
    ask_nothing(0);
    frames(1100);
    is_released("freed", r, n);
    ask(3);
    until_in_service();
    ask_nothing(0);
    frames(450);
    check(FG.state == 1 && resizes == n + 1 && releases == r + 1, "1x while it is being made: made (state %d)",
          FG.state);
    frames(900);
    is_released("and freed again", r + 1, n + 1);

    // the swapchain destroyed during the way back, and during a release: both are waited for
    ask(3);
    until_in_service();
    game_sc(1);
    check(!in_service && resizes == n + 2, "swapchain destroyed during the way back: waited for it");
    check(until_back(1500) >= 0, "and on with the next one (state %d)", FG.state);
    r = releases, n = resizes;
    ask_nothing(0);
    until_in_service();
    game_sc(1);
    check(!in_service && releases == r + 1, "swapchain destroyed during a release: waited for it");
    frames(100);
    is_released("freed, on the next swapchain", r, n);
    resize_ms = 200;
    comes_again("and back", 3);

    // no memory left on the way back: the game stays at 1x, one try, and asking again tries again. The service's
    // resize fails, then the layer's own import
    for (int k = 0; k < 2; k++) {
        const char *who = k ? "the import" : "the service";
        r = releases, n = resizes;
        ask_nothing(0);
        frames(900);
        is_released("freed", r, n);
        fail_resize = !k, fail_alloc = k;
        ask(3);
        int p = presents;
        frames(1500);
        check(FG.state == 2 && resizes == n + 1 && releases == r + 2 && presents > p + 50,
              "%s fails: state %d, tried %d time, the service freed again %d, %d presents", who, FG.state, resizes - n,
              releases - r - 1, presents - p);
        check(!nlive && !bad_free && open_fds() == held_fds, "%s fails: %d objects live, %d descriptors", who, nlive,
              open_fds());
        ask(4);
        frames(900);
        check(FG.state == 2 && resizes == n + 2 && !nlive, "another multiplier: tried again, once (%d)", resizes - n);
        ask_nothing(k);
        frames(900);
        check(resizes == n + 2 && !nlive, "1x or XeSS off meanwhile: nothing tried (%d)", resizes - n);
        fail_resize = fail_alloc = 0;
        comes_again("memory again, 3x asked again", 3);
    }

    // the release itself fails: asked once, and it still comes back
    r = releases, n = resizes;
    fail_release = 1;
    ask_nothing(0);
    frames(1500);
    check(FG.state == 2 && releases == r + 1 && !nlive, "the release fails: asked %d time, %d objects", releases - r,
          nlive);
    fail_release = 0;
    comes_again("after a failed release", 3);

    xb_DestroySwapchainKHR(dev, sc, NULL);
    check(!bad_free && nlive == held_live, "swapchain gone: %d objects, %d bad frees", nlive, bad_free);
    sc = new_sc(VK_NULL_HANDLE);
    check(until_back(1500) >= 0, "a last swapchain (state %d)", FG.state);

    // the device destroyed during a release, the swapchain still there
    resize_ms = 300;
    r = releases;
    ask_nothing(0);
    until_in_service();
    xb_DestroyDevice(dev, NULL);
    check(!in_service && releases == r + 1 && !nlive && !bad_free,
          "device destroyed during a release: waited for it, %d objects", nlive);
    fprintf(stderr, "ALL OK\n");
    return fails;
}
