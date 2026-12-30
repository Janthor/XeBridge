#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>
int main(void) {
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "t", 1, "t", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai};
    VkInstance inst; if (vkCreateInstance(&ic, 0, &inst)) return 1;
    uint32_t n = 4; VkPhysicalDevice pd[4]; vkEnumeratePhysicalDevices(inst, &n, pd);
    float pr = 1; VkDeviceQueueCreateInfo qc = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &pr};
    VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc};
    VkDevice d; printf("create device\n"); fflush(stdout);
    VkResult r = vkCreateDevice(pd[0], &dc, 0, &d); printf("vkCreateDevice = %d\n", r); return 0;
}
