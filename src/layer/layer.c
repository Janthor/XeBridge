// VK_LAYER_XESSB: replaces a native game's FSR 2/3/4 upscaler with Intel XeSS, without touching the game.
//
// It reads the game's FSR compute passes out of their SPIR-V names (r_input_color_jittered, rw_upscaled_output, ...),
// follows the descriptors they are given, drops the FSR dispatches and, at the accumulate pass, records xessVKExecute
// (the bridge's libxess.so: Intel's own libxess.dll in-process) in the game's command buffer. FSR 4 works the
// same way, from its own pass names. Needs the XMX layer in front of the driver.
#include "common.h"
#include "spoof.h"
#include "track.h"
#include "fsr.h"
#include "swapchain.h"
#include "present.h"
#include "frametime.h"
#include "device.h"
#include "xess.h"

#define EXPORT __attribute__((visibility("default")))
// ---- proc addr ----
#define H(n)                                                                                                           \
    if (!strcmp(name, "vk" #n))                                                                                        \
    return (PFN_vkVoidFunction)xb_##n
static PFN_vkVoidFunction hooks(const char *name, int dev, int fgdev) {
    if (dev) {
        H(DestroyDevice);
        H(CreateShaderModule);
        H(CreateComputePipelines);
        H(CreateImage);
        H(CreateImageView);
        H(CreateBuffer);
        H(BindBufferMemory);
        H(BindBufferMemory2);
        H(MapMemory);
        H(AllocateDescriptorSets);
        H(UpdateDescriptorSets);
        H(CmdBindPipeline);
        H(CmdBindDescriptorSets);
        if (!strcmp(name, "vkCmdPushDescriptorSetKHR") || !strcmp(name, "vkCmdPushDescriptorSet"))
            return (PFN_vkVoidFunction)xb_CmdPushDescriptorSet;
        H(AcquireNextImageKHR);
        H(AcquireNextImage2KHR);
        H(CmdDispatch);
        H(BeginCommandBuffer);
        H(AllocateCommandBuffers);
        if (!strcmp(name, "vkCreateDescriptorUpdateTemplate") || !strcmp(name, "vkCreateDescriptorUpdateTemplateKHR"))
            return (PFN_vkVoidFunction)xb_CreateDescriptorUpdateTemplate;
        if (!strcmp(name, "vkCmdPushDescriptorSetWithTemplate") ||
            !strcmp(name, "vkCmdPushDescriptorSetWithTemplateKHR"))
            return (PFN_vkVoidFunction)xb_CmdPushDescriptorSetWithTemplate;
        if (!strcmp(name, "vkUpdateDescriptorSetWithTemplate") || !strcmp(name, "vkUpdateDescriptorSetWithTemplateKHR"))
            return (PFN_vkVoidFunction)xb_UpdateDescriptorSetWithTemplate;
        if (!fgdev) {
            H(CreateSwapchainKHR);
            H(DestroySwapchainKHR);
            H(QueuePresentKHR);
            H(GetDeviceQueue);
            H(GetDeviceQueue2);
            H(QueueSubmit); // (the low latency wait looks at the GPU as the game submits)
            H(QueueSubmit2);
            if (!strcmp(name, "vkQueueSubmit2KHR"))
                return (PFN_vkVoidFunction)xb_QueueSubmit2;
        }
        if (fgdev) {
            H(CreateSwapchainKHR);
            H(DestroySwapchainKHR);
            H(QueuePresentKHR);
            H(QueueSubmit);
            H(QueueSubmit2);
            H(QueueWaitIdle);
            H(WaitForPresentKHR);
            H(GetDeviceQueue);
            H(GetDeviceQueue2);
            if (!strcmp(name, "vkQueueSubmit2KHR"))
                return (PFN_vkVoidFunction)xb_QueueSubmit2;
        }
    }
    H(CreateDevice);
    return NULL;
}
// the game's waits: hooked only while the stall recorder is on, and only those the next layer has
static PFN_vkVoidFunction waits(const char *name) {
    H(WaitForFences);
    H(WaitSemaphores);
    H(WaitSemaphoresKHR);
    H(QueueWaitIdle);
    return NULL;
}
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xessb_GetDeviceProcAddr(VkDevice d, const char *name) {
    if (!strcmp(name, "vkXessbXmxVerdict")) // (the Wine side's self-test reports here, vkbridge.c)
        return (PFN_vkVoidFunction)sr_xmx_verdict;
    Dev *D = d ? dev_of(d) : NULL;
    if (D && D->on) {
        PFN_vkVoidFunction f = hooks(name, 1, D->fg);
        if (!f && rec_on() && (f = waits(name)) && !D->gdpa(d, name))
            f = NULL;
        if (f)
            return f;
    } else if (D && !strcmp(name, "vkDestroyDevice"))
        return (PFN_vkVoidFunction)xb_DestroyDevice;
    return D ? D->gdpa(d, name) : NULL;
}
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xessb_GetInstanceProcAddr(VkInstance i, const char *name) {
    if (!strcmp(name, "vkCreateInstance"))
        return (PFN_vkVoidFunction)xb_CreateInstance;
    if (!strcmp(name, "vkDestroyInstance"))
        return (PFN_vkVoidFunction)xb_DestroyInstance;
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)xessb_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)xessb_GetDeviceProcAddr;
    if (!strcmp(name, "vkCreateDevice"))
        return (PFN_vkVoidFunction)xb_CreateDevice;
    Inst *I = i ? map_get(&g_inst, (uint64_t)(uintptr_t)key(i)) : NULL;
    if (!I)
        return NULL;
    if (spoof_on() && !I->wine) { // (XeFG has to see the real GPU)
        if (spoof_on() == SPOOF_NVIDIA) {
            if (!strcmp(name, "vkGetPhysicalDeviceProperties"))
                return (PFN_vkVoidFunction)xb_GetPhysicalDeviceProperties;
            if (!strcmp(name, "vkGetPhysicalDeviceProperties2"))
                return (PFN_vkVoidFunction)xb_GetPhysicalDeviceProperties2;
            if (!strcmp(name, "vkGetPhysicalDeviceProperties2KHR"))
                return (PFN_vkVoidFunction)xb_GetPhysicalDeviceProperties2KHR;
        }
        if (!strcmp(name, "vkEnumerateDeviceExtensionProperties"))
            return (PFN_vkVoidFunction)xb_EnumerateDeviceExtensionProperties;
    }
    if (!strcmp(name, "vkDestroyDevice"))
        return (PFN_vkVoidFunction)xb_DestroyDevice;
    PFN_vkVoidFunction f = hooks(name, 1, g_the_dev && g_the_dev->fg);
    if (f)
        return f; // (device functions asked through the instance)
    return I->gipa(i, name);
}
EXPORT VKAPI_ATTR VkResult VKAPI_CALL xessb_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *s) {
    if (s->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    s->loaderLayerInterfaceVersion = 2;
    s->pfnGetInstanceProcAddr = xessb_GetInstanceProcAddr;
    s->pfnGetDeviceProcAddr = xessb_GetDeviceProcAddr;
    s->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
