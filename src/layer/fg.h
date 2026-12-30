#pragma once
#include "common.h"
#include "track.h"
#include "device.h"

typedef struct {
    uint32_t slot;
    uint64_t seq;
    double tg;        // the game's latest present when the output arrived: pacing tells bursts apart with it
    uint64_t id;      // the frame this output came from, and when the game presented it (measures only, 0 unknown)
    double in, paced;
} Out;
#define PR_RING 2 /* the presenter's copies in flight */
struct FgState {
    int mult;
    // 0 not started, 1 running, 2 to be made again for a new size or format (the game presents by itself), -1 off for
    // this run
    volatile int state;
    int ready; // a capture came at 1x or with XeSS off: made when 2x or more is asked for
    struct FgInit in;
    uint32_t rw, rh, ow, oh;
    VkFormat fmt[FGB_N];
    VkBuffer inb[FG_SLOTS][FGB_N], outb[FG_OUTS];
    VkImage outi[FG_OUTS];
    int shared_out;
    VkImage ini[FG_SLOTS][FGB_N];
    int shared_in;
    VkBuffer dstage;
    VkFence fence[FG_SLOTS];
    VkCommandPool pool;
    VkCommandBuffer pcb[FG_SLOTS], rcb[PR_RING];
    VkFence rfence[PR_RING];
    VkQueue pq;
    VkCommandPool ppool;
    VkSemaphore sacq[8], srel[8];
    uint32_t nsem;
    VkSwapchainKHR sc;
    VkFormat sfmt;
    uint32_t sw, sh;
    VkImage *imgs;
    uint32_t nimg;
    uint32_t qfam;
    VkQueue queue;
    uint64_t sent, shown;
    struct {
        int valid; // 0 none, 1 waiting for a present, 2 a present is taking it
        struct FgFrame f;
    } pend;
    pthread_t th;
    volatile int run;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    Out q[64];
    unsigned qh, qt;
    uint32_t held[32], heldslot[32];
    int nheld;
    uint64_t pids[64], pid_done, pid_first;
    uint64_t shown_frames;
    uint64_t out_id; // the frame of the newest output counted as shown, and how many of its outputs were
    unsigned out_n;
    Dev *D;
    int sc_n;
    int hud;         // XeFG is given a HUD-less color, in the final image's format (hudpass.c)
    uint32_t xw, xh; // XeSS' output size
    VkFormat xfmt;   // and its format, when it has the swapchain's size; 0 otherwise
    // the swapchain the last fg_retire took frame generation from: the present ids it handled there, and when
    volatile unsigned gen; // counts the retires
    VkSwapchainKHR old_sc;
    uint64_t old_pid_last;
    double retired;
};

extern struct FgState FG;
extern uint64_t g_fg_pid_last;
int fg_wanted(void);
void ibar(Dev *D, VkCommandBuffer c, VkImage img, VkImageAspectFlags asp, VkImageLayout from, VkImageLayout to);
void fg_off(const char *why);
void fg_retire(void);
void fg_stale(const char *why);
void fg_remake(Dev *D, VkQueue q);
void fg_remake_wait(void);
void fg_capture(Dev *D, VkCommandBuffer c, xess_vk_execute_params_t *p, uint32_t rw, uint32_t rh, uint32_t ow,
                uint32_t oh, VkFormat df, VkFormat mf, VkFormat of, VkImageLayout ld, VkImageLayout lm, int inv,
                float msx, float msy, const Consts *k);
unsigned mu_now(void);
int fg_apply_mult(void);
int fg_bypass(void);
void fg_count_present(const VkPresentInfoKHR *pi, int takes);
extern volatile int g_old_frame_order; // the test switch behind fg_order_fix
int fg_order_fix(void);
void fg_present_enter(void);
void fg_present_leave(void);
int fg_take(struct FgFrame *f);
void fg_release(void);
int fg_claiming(void); // captures in progress
