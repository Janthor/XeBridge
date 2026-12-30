#pragma once
#include "common.h"
#include "device.h"

// ---- libxess.so (the bridge) ----
struct XessLib {
    void *h;
    int tried;
    xess_result_t (*req_dev_ext)(VkInstance, VkPhysicalDevice, uint32_t *, const char *const **);
    xess_result_t (*req_dev_feat)(VkInstance, VkPhysicalDevice, void **);
    xess_result_t (*req_inst_ext)(uint32_t *, const char *const **, uint32_t *);
    xess_result_t (*create)(VkInstance, VkPhysicalDevice, VkDevice, xess_context_handle_t *);
    xess_result_t (*destroy)(xess_context_handle_t);
    xess_result_t (*props)(xess_context_handle_t, const xess_2d_t *, xess_properties_t *);
    xess_result_t (*opt_in)(xess_context_handle_t, const xess_2d_t *, xess_quality_settings_t, xess_2d_t *, xess_2d_t *,
                            xess_2d_t *);
    xess_result_t (*build)(xess_context_handle_t, VkPipelineCache, uint32_t, uint32_t);
    xess_result_t (*init)(xess_context_handle_t, const xess_vk_init_params_t *);
    xess_result_t (*exec)(xess_context_handle_t, VkCommandBuffer, const xess_vk_execute_params_t *);
    xess_result_t (*vel)(xess_context_handle_t, float, float);
    xess_result_t (*jit)(xess_context_handle_t, float, float);
    const char *(*missing)(void); // what the Wine runtime lacks, without starting it (bridge.c); NULL in an older one
};

extern volatile int g_up_in;
extern struct XessLib X;
int xload(void);
const char *rname(int r);
extern volatile int g_q_force, g_q_bad;
extern volatile unsigned long g_exec;
extern volatile int g_ctx_ow, g_ctx_oh, g_ctx_rw, g_ctx_rh, g_ctx_q;
extern volatile uint32_t g_ctx_flags;
int sr_context(Dev *D, uint32_t ow, uint32_t oh, uint32_t rw, uint32_t rh, uint32_t flags);
xess_result_t xess_exec(Dev *D, VkCommandBuffer c, xess_vk_execute_params_t *p, uint32_t ow, uint32_t oh, uint32_t rw,
                        uint32_t rh, uint32_t flags, float msx, float msy);
void bar(Dev *D, VkCommandBuffer c, const xess_vk_image_view_info *v, VkImageLayout from, VkImageLayout to,
         VkAccessFlags sa, VkAccessFlags da);
VkFormat vf_of(const xess_vk_execute_params_t *p);
int sr_usable(Dev *D);
// ---- standing aside: without XMX and every piece it needs, the game keeps its own upscaler and there is no XeFG ----
extern const char *volatile g_sr_off; // why, short enough for a menu row; NULL while the bridge can act
void sr_off(Dev *D, const char *why);
void sr_xmx_verdict(uint32_t ok); // the Wine side's self-test (vkbridge.c), through vkGetDeviceProcAddr
const char *sr_static_off(uint32_t vendor, uint32_t device); // what can be told before the Wine runtime is up
