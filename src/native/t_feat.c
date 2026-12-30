#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "xess/xess.h"
#include "xess/xess_vk.h"
int main(void) {
    uint32_t nie = 0; const char *const *ie = 0, *const *de = 0; uint32_t minv = 0, nde = 0;
    xessVKGetRequiredInstanceExtensions(&nie, &ie, &minv);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "t", 1, "t", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai, 0, 0, nie, ie};
    VkInstance inst; vkCreateInstance(&ic, 0, &inst);
    uint32_t n = 4; VkPhysicalDevice pd[4]; vkEnumeratePhysicalDevices(inst, &n, pd);
    xessVKGetRequiredDeviceExtensions(inst, pd[0], &nde, &de);
    for (uint32_t i = 0; i < nde; i++) printf("EXT %s\n", de[i]);
    void *f = 0; xessVKGetRequiredDeviceFeatures(inst, pd[0], &f);
    for (VkBaseOutStructure *b = f; b; b = b->pNext) {
        printf("STRUCT sType=%d:", b->sType);
        uint32_t *w = (uint32_t *)(b + 1); for (int i = 0; i < 40; i++) if (w[i]) printf(" [%d]=%u", i, w[i]);   /* (the struct's size is unknown: the first words after the header) */
        printf("\n");
    }
    return 0;
}
