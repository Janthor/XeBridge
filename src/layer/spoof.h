#pragma once
#include "common.h"

// XESSB_SPOOF: ngx only offers the extensions DLSS needs, nvidia also gives the GPU an NVIDIA identity
enum { SPOOF_OFF, SPOOF_NGX, SPOOF_NVIDIA };
int spoof_on(void);
VKAPI_ATTR VkResult VKAPI_CALL xb_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                     uint32_t *n, VkExtensionProperties *o);
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *o);
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *o);
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *o);
