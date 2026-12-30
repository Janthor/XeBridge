#pragma once
#include "common.h"
#include "device.h"

// ---- sharpening of XeSS' output (g_sharpness, config.h) ----
// XeSS writes an image of ours and a compute pass writes the game's from it, all in the game's command buffer
// 1: out, the game's output image, now describes ours: give it to XeSS, then call sh_end. 0: nothing of ours is in use
int sh_begin(Dev *D, VkCommandBuffer c, xess_vk_image_view_info *out, uint32_t w, uint32_t h);
// after XeSS wrote `ours`: the pass into the game's image, which is in GENERAL. The game's push constants are not touched
void sh_end(Dev *D, VkCommandBuffer c, const xess_vk_image_view_info *ours, const xess_vk_image_view_info *game);
// XeSS would not write the image sh_begin gave. 1: it was 10-bit, the next sh_begin uses the game's format
int sh_refused(void);
void sh_free(Dev *D); // nothing on the GPU may be using it
