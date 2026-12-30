#pragma once
#include "common.h"
#include "device.h"

struct GameSc {
    VkSwapchainKHR sc;
    VkImage *imgs;
    uint32_t n, w, h;
    VkFormat fmt;
};

extern pthread_mutex_t g_scpres;
extern struct GameSc SW;
extern pthread_mutex_t g_qlock;
extern Map g_qfam;
extern volatile int g_test_out_of_date; // live control only, see swapchain.c
// Who touches the game's swapchain: every real acquire and present goes through these, which record them and keep them
// one at a time (g_scpres)
enum {
    SW_GAME_ACQUIRE,
    SW_GAME_ACQUIRE2,
    SW_PRESENTER_ACQUIRE,
    SW_PRESENTER_PRESENT,
    SW_DIRECT_PRESENT,
    SW_HUD_PRESENT
};
// takes g_scpres itself; run: NULL, or a flag whose drop to 0 ends the wait with VK_TIMEOUT
VkResult sw_acquire(Dev *D, int who, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence,
                    const volatile int *run, uint32_t *idx);
VkResult sw_present(Dev *D, int who, VkQueue q, const VkPresentInfoKHR *pi); // call with g_scpres held
void sw_report(void);
uint64_t sw_vram_mib(Dev *D); // what this process uses of the device's memory, 0: not reported
void sw_game_present(const VkPresentInfoKHR *pi); // each present of the game, for the mode it asks
int sw_vsync_has(int v);  // 0: that V-Sync value (VS_*) cannot be had here, the game's own mode stays
int sw_vsync_waits(void); // 1: the menu's V-Sync changes only with the game's next swapchain
VKAPI_ATTR VkResult VKAPI_CALL xb_AcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem,
                                                      VkFence fence, uint32_t *idx);
VKAPI_ATTR VkResult VKAPI_CALL xb_AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *ai, uint32_t *idx);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR *ci,
                                                     const VkAllocationCallbacks *a, VkSwapchainKHR *o);
VKAPI_ATTR void VKAPI_CALL xb_DestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a);
VKAPI_ATTR void VKAPI_CALL xb_GetDeviceQueue(VkDevice d, uint32_t fam, uint32_t i, VkQueue *q);
VKAPI_ATTR void VKAPI_CALL xb_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2 *qi, VkQueue *q);
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitForPresentKHR(VkDevice d, VkSwapchainKHR sc, uint64_t id, uint64_t timeout);
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f);
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f);
VKAPI_ATTR VkResult VKAPI_CALL xb_QueueWaitIdle(VkQueue q);
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitForFences(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all,
                                                uint64_t timeout);
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout);
VKAPI_ATTR VkResult VKAPI_CALL xb_WaitSemaphoresKHR(VkDevice d, const VkSemaphoreWaitInfo *wi, uint64_t timeout);
