#pragma once
#include "common.h"
#include "device.h"

#define OV_PW 940
#define OV_PHMAX 512
#define OV_ACCENT 0xfff6a300u /* Intel Graphics Software's blue (0xAABBGGRR), for the menu and the HUD */
#define HUD_W 344
#define HUD_H 330
#define HUD_SLOTS 4
#define MN_SLOTS 3 /* the menu's opaque copies (the presenter may still read one while the next is written) */
#define OV_Y 24
#define OV_N 30
// gamepad buttons, a bit each in SDL's order (SDL2 and SDL3 agree on the first PAD_N)
#define PAD_N 21
#define PAD_DEFAULT (1u << 4 | 1u << 6) /* Select+Start */
#define PAD_IN_MENU (1u << 0 | 1u << 1 | 3u << 9 | 0xfu << 11) /* A, B, L1, R1, d-pad: they drive the menu */
// what may open and close the menu: a button the menu has no use for, or up to 4 held together
static inline int pad_combo_ok(uint32_t b) {
    int n = __builtin_popcount(b);
    return n && n <= 4 && !(b >> PAD_N) && (n > 1 || !(b & PAD_IN_MENU));
}
typedef struct {
    int y0, y1, tx0, tx1, steps;
} Rc;
struct OvState {
    volatile int padkey, padbind; // the menu's gamepad buttons, and whether they are being captured
    volatile int hslot, perf, uis, pscl, hh, open, sel, key, rebind, dirty, sdl3, hooked, hov, drag, mx, my, mouse,
        refresh, ph, hfmt, hpos, hw;
    uint32_t *pix, *gpu, *cur,
        *hud; /* pix: where the panel is drawn; gpu: the buffer the GPU reads (it gets a finished copy) */
    VkBuffer buf, hob; /* hob, mob: the opaque copies, made only while the copy path is in use (ov_fit) */
    uint32_t *hobp;
    uint64_t hslotb; /* one of hob's slots, in bytes, */
    int hps;         /* and the HUD scale it was made for (0: none) */
    int hobw[HUD_SLOTS], hobh[HUD_SLOTS];
    VkBuffer mob;
    uint32_t *mobp;
    uint64_t mslotb;
    volatile int mslot;
    int mw[MN_SLOTS], mh[MN_SLOTS], mpx[MN_SLOTS], mpy[MN_SLOTS], curdone[5];
    VkImageView *views;
    VkFramebuffer *fbs;
    uint32_t nv;
    VkRenderPass rp;
    VkShaderModule vs, fs;
    VkFormat pfmt;
    int rebuild, srgb;
    VkSemaphore hs[2];
    VkFence hf[2];
    VkCommandPool hpool;
    VkCommandBuffer hcb[2];
    VkPipeline pipe;
    VkPipelineLayout pl;
    int hudok;
    int bgra, ok;
    double next, last;
    int tab; /* the menu's tab: Main, HUD, Advanced */
    int (*old)(void *, void *);
    void *old_ud;
    Rc rc[OV_N];
    char status[200];
    unsigned el; /* the performance HUD's elements that are shown (one bit each) */
    const char *volatile note; /* hud_note()'s answer at this present: the notice takes the HUD's place */
};

extern struct OvState OV;
int ov_inframe(void);
int ov_active(void);
void ov_update(void);
void ov_blend(Dev *D, VkCommandBuffer c, VkImage img, uint32_t idx, VkImageLayout from, VkImageLayout to);
VkResult hud_present(Dev *D, VkQueue q, const VkPresentInfoKHR *pi);
void ov_sc_changed(void);
void ov_config(void);
void ov_init(Dev *D, uint32_t qfam);
int hudcopy_on(void);
int menucopy_on(void);
void ov_hud_copy(Dev *D, VkCommandBuffer c, VkImage img);
void ov_copy_done(void); // after every ov_hud_copy, once the GPU is done with what it recorded
