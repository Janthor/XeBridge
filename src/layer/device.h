#pragma once
#include "common.h"

// ---- instance / device records ----
typedef struct Inst {
    VkInstance h;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance destroy;
    PFN_vkGetPhysicalDeviceProperties props;
    int wine; // made by our Wine side (DXVK, vkd3d-proton), not by the game
    int surface_maint; // VK_KHR/EXT_surface_maintenance1 enabled, for the menu's V-Sync (swapchain.c)
} Inst;
typedef struct Dev {
    VkDevice h;
    VkPhysicalDevice phys;
    Inst *inst;
    PFN_vkGetDeviceProcAddr gdpa;
    int intel, on;
    int swm; // VK_KHR/EXT_swapchain_maintenance1: each present can say its present mode
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkCreateComputePipelines CreateComputePipelines;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCmdCopyImage CmdCopyImage;
    PFN_vkCmdClearColorImage CmdClearColorImage;
    PFN_vkCreateImage CreateImage;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkBindBufferMemory2 BindBufferMemory2;
    PFN_vkMapMemory MapMemory;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSet;
    PFN_vkCmdDispatch CmdDispatch;
    PFN_vkCmdUpdateBuffer CmdUpdateBuffer;
    PFN_vkCmdCopyBuffer CmdCopyBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkDestroyFramebuffer DestroyFramebuffer;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCmdSetViewport CmdSetViewport;
    PFN_vkCmdSetScissor CmdSetScissor;
    PFN_vkCmdDraw CmdDraw;
    PFN_vkCreateDescriptorUpdateTemplate CreateTpl;
    PFN_vkCmdPushDescriptorSetWithTemplateKHR PushTpl;
    PFN_vkUpdateDescriptorSetWithTemplate UpdateTpl;
    // frame generation (set when XESSB_FG is on and the driver can import host memory)
    int fg;
    PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR AcquireNextImageKHR;
    PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR;
    PFN_vkQueuePresentKHR QueuePresentKHR;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkQueueSubmit2 QueueSubmit2;
    PFN_vkWaitForPresentKHR WaitForPresentKHR;
    PFN_vkQueueWaitIdle QueueWaitIdle;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkGetDeviceQueue2 GetDeviceQueue2;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
    PFN_vkCreateFence CreateFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkWaitSemaphores WaitSemaphores;
    PFN_vkWaitSemaphoresKHR WaitSemaphoresKHR;
    PFN_vkGetFenceStatus GetFenceStatus;
    PFN_vkResetFences ResetFences;
    VkFence cap_fence; // the frame cap's (present.c)
    // The low latency wait (present.c): a fence a present, more than one as a deep queue may still hold the ones
    // before. Under g_qlock: the last one placed and its queue, what the last submit since found
    VkFence ll_fence[4], ll_last;
    VkQueue ll_q;
    double ll_sub;
    int ll_busy;
    PFN_vkCreateSemaphore CreateSemaphore;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerProperties;
    // XeSS
    int sr_state; // 0 not tried, 1 ok, -1 failed for good
    void *xctx;
    uint32_t ow, oh, flags;
    int quality, qreq, retried;
} Dev;

extern Map g_inst;
extern Dev *g_the_dev; // the game's device, never one of the Wine side's
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a,
                                                 VkInstance *out);
VKAPI_ATTR void VKAPI_CALL xb_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a);
extern uint32_t g_pfam;
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci0,
                                               const VkAllocationCallbacks *a, VkDevice *out);
Dev *dev_of(void *h);
int dev_memtype(Dev *D, uint32_t bits, VkMemoryPropertyFlags want);
VKAPI_ATTR void VKAPI_CALL xb_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a);
