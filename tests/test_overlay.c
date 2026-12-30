// ov_init runs at every present: the saved settings are read once, however early it gives up. And the layer's host
// memory: the opaque copies of the HUD and the menu exist only while the copy path is in use, at the size in use, are not
// freed under a copy, and opening or closing the menu makes and frees none. Built and run by test_menu.py (the linker drops everything of overlay.c that the calls
// below do not reach)
#include "../src/layer/overlay.c"
#include <assert.h>

// what overlay.c reaches in the rest of the layer
struct GameSc SW;
struct FgState FG;
struct Live LV;
Dev *g_the_dev;
volatile int g_hudcopy = 1, g_refresh_max = 165, g_q_force, g_q_bad, g_ctx_ow, g_ctx_oh, g_ctx_rw, g_ctx_rh, g_up_in;
const char *volatile g_sr_off;
volatile double g_gts[TS_N], g_sts[TS_N];
volatile unsigned g_gn, g_sn;
double tr_ov;
static int loads, bypass, ps = 2, us = 1, huds, menus; // (ps 2 is the automatic scale at 1440 lines)
void ov_load(void) { loads++; }
void LOG(const char *f, ...) { (void)f; }
const char *sc_name(int sc) { return ""; }
void ov_refresh(void) {}
double ov_rate(volatile double *ts, volatile unsigned *np) { return 0; }
double now_ms(void) {
    static double t = 1000;
    return t += 20; // (past the redraw's 16 ms at every call)
}
int fg_bypass(void) { return bypass; }
int ov_ps(void) { return ps; }
int ov_us(void) { return us; }
int ov_menu_x(void) { return 24; }
void hud_origin(int w, int h, int *x, int *y) { *x = *y = 8; }
void hud_draw(void) { huds++, OV.hh = 100; }
static const char *note;
const char *hud_note(void) { return note; }
void ov_draw(void) { menus++, OV.ph = 506; }

// a device that adds up the host memory in use
static int memtype = -1;
int dev_memtype(Dev *D, uint32_t bits, VkMemoryPropertyFlags want) { return memtype; }
static uint64_t bsize[64], msize[64], made, allocs, frees, live;
static VkResult ok() { return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL no_buffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a,
                                                VkBuffer *b) {
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}
static VKAPI_ATTR VkResult VKAPI_CALL buffer(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a,
                                             VkBuffer *b) {
    bsize[++made % 64] = i->size;
    *b = (VkBuffer)(uintptr_t)made;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL needs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    *r = (VkMemoryRequirements){bsize[(uintptr_t)b % 64], 1, 1};
}
static VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice d, const VkMemoryAllocateInfo *i,
                                               const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    msize[++allocs % 64] = i->allocationSize;
    live += i->allocationSize;
    *m = (VkDeviceMemory)(uintptr_t)allocs;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL map(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize n,
                                          VkMemoryMapFlags f, void **p) {
    *p = calloc(1, msize[(uintptr_t)m % 64]);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL destroy(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {}
static VKAPI_ATTR void VKAPI_CALL release(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    live -= msize[(uintptr_t)m % 64];
    frees++;
}
static PFN_vkVoidFunction gdpa(VkDevice d, const char *n) {
    return !strcmp(n, "vkDestroyBuffer") ? (PFN_vkVoidFunction)destroy : (PFN_vkVoidFunction)release;
}

static Dev D;
static void present(void) { ov_init(&D, 0); }

int main(void) {
    D.CreateBuffer = no_buffer;
    SW.w = 800; // too narrow for the overlay
    for (int i = 0; i < 3; i++)
        present();
    assert(loads == 1 && !OV.ok);
    SW.w = 2560, SW.h = 1440; // wide enough, but the buffer cannot be made
    for (int i = 0; i < 3; i++)
        present();
    assert(loads == 1 && !OV.ok);
    D.CreateBuffer = buffer;
    D.GetBufferMemoryRequirements = needs;
    D.AllocateMemory = allocate;
    D.BindBufferMemory = (PFN_vkBindBufferMemory)ok;
    D.MapMemory = map;
    D.CreateSemaphore = (PFN_vkCreateSemaphore)ok;
    D.CreateFence = (PFN_vkCreateFence)ok;
    D.CreateCommandPool = (PFN_vkCreateCommandPool)ok;
    D.AllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)ok;
    D.WaitForFences = (PFN_vkWaitForFences)ok;
    D.CmdPipelineBarrier = (PFN_vkCmdPipelineBarrier)ok;
    D.CmdCopyBufferToImage = (PFN_vkCmdCopyBufferToImage)ok;
    D.gdpa = gdpa;
    g_the_dev = &D;
    memtype = 0;
    present();
    assert(OV.ok);
    OV.hudok = 1; // (this device cannot make the pipeline)
    const uint64_t MiB = 1 << 20, base = live, cursor = 30 * 256 * 4;
    const uint64_t slot1 = (uint64_t)OV_PW * OV_PHMAX * 4, hud1 = (uint64_t)HUD_W * HUD_H * 4 * HUD_SLOTS;

    // frame generation running, menu closed, HUD off: the menu's copy is ready, the HUD's is not made
    FG.state = 1, FG.run = 1, FG.sfmt = 44;
    present();
    const uint64_t menu = slot1 * MN_SLOTS + cursor;
    assert(live == base + menu && base <= 4 * MiB && live <= 10 * MiB && !OV.hobp && OV.mobp);

    OV.perf = 1; // the HUD on: its copy, drawn before the presenter can see it
    present();
    assert(live == base + menu + hud1 * 4 && live <= 17 * MiB && huds == 1 && hudcopy_on());
    for (ps = 1; ps <= 4; ps++) {
        present();
        assert(live == base + menu + hud1 * ps * ps && OV.hslotb == hud1 / HUD_SLOTS * ps * ps && OV.hps == ps);
    }
    ps = 2;
    present();

    // opening and closing the menu, at both interface scales that fit this screen: no buffer is made or freed
    for (us = 1; us <= 2; us++) {
        present(); // (the new scale: made here)
        uint64_t m = made, a = allocs, f = frees;
        assert(live == base + hud1 * 4 + slot1 * us * us * MN_SLOTS + cursor);
        for (int i = 0; i < 10; i++) {
            OV.open = OV.dirty = 1; // as ov_toggle leaves it
            present();
            ov_update(); // (what the present does next)
            assert(menucopy_on() && OV.mw[OV.mslot] == OV_PW * us);
            OV.open = 0;
            present();
            assert(!menucopy_on());
        }
        assert(made == m && allocs == a && frees == f);
    }
    us = 1;
    present();

    // nothing is freed under a copy: it waits for the next present
    ov_hud_copy(&D, VK_NULL_HANDLE, VK_NULL_HANDLE);
    uint64_t held = live;
    OV.perf = 0;
    present();
    assert(live == held);
    ov_copy_done();
    present();
    assert(live == base + menu && !OV.hobp);

    note = "why"; // the notice with the HUD off takes its place, and gives the memory back when it ends
    int drawn = huds;
    present();
    assert(live == base + menu + hud1 * 4 && huds == drawn + 1 && hudcopy_on() && ov_active());
    note = NULL;
    present();
    assert(live == base + menu && !hudcopy_on() && !ov_active());

    OV.open = OV.perf = 1; // 1x: the game's own presents draw into its frame, and neither copy is kept
    present();
    bypass = 1;
    present();
    assert(live == base && !OV.hobp && !OV.mobp && !hudcopy_on() && !menucopy_on());

    memtype = -1; // no memory on the way back: the old path, and no new attempt at every present
    bypass = 0;
    present();
    uint64_t tries = made;
    present();
    OV.open = 0;
    present();
    OV.open = 1;
    present();
    assert(made == tries && live == base && !hudcopy_on() && !menucopy_on() && ov_inframe());
    memtype = 0, bypass = 1;
    present();
    bypass = 0, OV.perf = 0;
    present();
    assert(menucopy_on());

    SW.w = 1100, SW.h = 400; // a smaller window: the menu's copy is made again, cut at the screen's height
    ov_sc_changed();
    present();
    assert(live == base + (uint64_t)OV_PW * (400 - OV_Y) * 4 * MN_SLOTS + cursor);
    puts("overlay: ok");
    return 0;
}
