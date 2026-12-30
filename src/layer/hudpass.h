#pragma once
#include "common.h"
#include "device.h"

// ---- the HUD-less color XeFG is given: T(scene) where the game's interface is, the final image elsewhere ----
// 1: the pass can be made: XeSS' output has the swapchain's size (of, sfmt: their formats; sfmt 8 bits per channel,
// of that or float) and this queue family can run it. 0: XeFG gets no HUD-less color (the reason is logged once, and kept for the notice)
int hp_can(Dev *D, uint32_t qfam, uint32_t w, uint32_t h, int same_size, VkFormat of, VkFormat sfmt);
// what the pass needs for the slots' shared images of this size. When it cannot be made, hp_record gives the final
// image
// fmt: the views'; of: XeSS' output's
void hp_make(Dev *D, VkFormat fmt, VkFormat of, uint32_t w, uint32_t h, const VkImage hud[FG_SLOTS],
             const VkImage back[FG_SLOTS]);
int hp_float(VkFormat of);
// a float scene cannot be captured into hud[slot], which has the final image's format: where to copy it instead. NULL
// for 8 bits per channel, or when the image could not be made
VkImage hp_scene(uint32_t slot);
void hp_free(Dev *D); // nothing on the GPU may be using it
// into the command buffer that copied the final image to back[slot]: leaves in hud[slot] what XeFG is to take, both
// images in TRANSFER_DST_OPTIMAL as they came. fence: the slots', signalled when their command buffers have run.
// compose: 0 with "Interpolate Game HUD", when only a float scene needs this: hud[slot] gets the final image
// 1: what it leaves is the composed image, the only one XeFG's UI composition is for. *changed: it is of another kind
// than the frame before (composed or the final image), which XeFG must be told
int hp_record(Dev *D, VkCommandBuffer c, uint32_t slot, const VkFence *fence, int compose, int *changed);
// NULL, or the game's HUD is interpolated although nobody asked for that: the reason, "" none to give (hm_why, hm_say)
const char *hp_notice(void);
unsigned hp_notices(void); // how many times it has begun to be so
