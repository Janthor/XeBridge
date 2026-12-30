#include "common.h"
#include "spoof.h"
#include "device.h"
#include "xess.h"

// ---- DLSS spoof (XESSB_SPOOF): the game is offered what DLSS needs; the layer itself still sees the real GPU ----
// ngx: the VK_NVX extensions only, for a game that asks nothing else; nvidia: an NVIDIA GPU as well, for one that
// checks the vendor
int spoof_on(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("XESSB_SPOOF");
        v = !e ? SPOOF_OFF : !strcmp(e, "nvidia") ? SPOOF_NVIDIA : !strcmp(e, "ngx") ? SPOOF_NGX : SPOOF_OFF;
    }
    return v;
}
static Inst *inst_of_phys(VkPhysicalDevice p) { return map_get(&g_inst, (uint64_t)(uintptr_t)key(p)); }
// Only where the bridge can already be seen to act: a game that takes DLSS has no upscaler to go back to
static int offered(const VkPhysicalDeviceProperties *p) {
    const char *why = sr_static_off(p->vendorID, p->deviceID);
    static int logged;
    if (why && !logged++)
        fprintf(stderr, "xessb: DLSS not offered: %s\n", why);
    return !why;
}
static void spoof_props(VkPhysicalDeviceProperties *p) {
    if (!offered(p))
        return;
    p->vendorID = 0x10de;
    p->deviceID = 0x2786;
    p->driverVersion = (580u << 22) | (82u << 14) | (7u << 6);
    snprintf(p->deviceName, sizeof p->deviceName, "NVIDIA GeForce RTX 4070");
}
// DLSS needs VK_NVX_binary_import and VK_NVX_image_view_handle: listed to the game, taken out again at vkCreateDevice
// (the stand-in NGX never uses them)
static const char *k_nvx[] = {"VK_NVX_binary_import", "VK_NVX_image_view_handle"};
VKAPI_ATTR VkResult VKAPI_CALL xb_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                     uint32_t *n, VkExtensionProperties *o) {
    Inst *I = inst_of_phys(pd);
    PFN_vkEnumerateDeviceExtensionProperties f =
        (PFN_vkEnumerateDeviceExtensionProperties)I->gipa(I->h, "vkEnumerateDeviceExtensionProperties");
    VkPhysicalDeviceProperties pp;
    I->props(pd, &pp);
    if (layer || !offered(&pp))
        return f(pd, layer, n, o);
    static int logged;
    if (spoof_on() == SPOOF_NGX && !logged++)
        LOG("spoof: VK_NVX extensions listed, GPU identity untouched");
    uint32_t c = 0;
    VkResult r = f(pd, NULL, &c, NULL);
    if (r)
        return r;
    VkExtensionProperties *a = calloc(c + 2, sizeof *a);
    r = f(pd, NULL, &c, a);
    if (r && r != VK_INCOMPLETE) {
        free(a);
        return r;
    }
    for (int k = 0; k < 2; k++) {
        int has = 0;
        for (uint32_t i = 0; i < c; i++)
            if (!strcmp(a[i].extensionName, k_nvx[k]))
                has = 1;
        if (!has) {
            snprintf(a[c].extensionName, sizeof a[c].extensionName, "%s", k_nvx[k]);
            a[c++].specVersion = 1;
        }
    }
    if (!o) {
        *n = c;
        free(a);
        return VK_SUCCESS;
    }
    uint32_t m = *n < c ? *n : c;
    memcpy(o, a, m * sizeof *o);
    *n = m;
    free(a);
    return m < c ? VK_INCOMPLETE : VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *o) {
    Inst *I = inst_of_phys(pd);
    I->props(pd, o);
    static int n;
    if (!n++)
        LOG("spoof: vkGetPhysicalDeviceProperties (vendor %#x)", o->vendorID);
    spoof_props(o);
}
static void spoof_chain(VkPhysicalDeviceProperties2 *o) {
    if (!offered(&o->properties))
        return;
    spoof_props(&o->properties);
    for (VkBaseOutStructure *c = o->pNext; c; c = c->pNext) {
        if (c->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            VkPhysicalDeviceDriverProperties *d = (void *)c;
            d->driverID = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
            snprintf(d->driverName, sizeof d->driverName, "NVIDIA");
            snprintf(d->driverInfo, sizeof d->driverInfo, "580.00");
        } else if (c->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
            VkPhysicalDeviceVulkan12Properties *d = (void *)c;
            d->driverID = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
            snprintf(d->driverName, sizeof d->driverName, "NVIDIA");
            snprintf(d->driverInfo, sizeof d->driverInfo, "580.00");
        }
    }
}
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *o) {
    Inst *I = inst_of_phys(pd);
    PFN_vkGetPhysicalDeviceProperties2 f =
        (PFN_vkGetPhysicalDeviceProperties2)I->gipa(I->h, "vkGetPhysicalDeviceProperties2");
    f(pd, o);
    static int n;
    if (!n++)
        LOG("spoof: vkGetPhysicalDeviceProperties2 (vendor %#x)", o->properties.vendorID);
    spoof_chain(o);
}
VKAPI_ATTR void VKAPI_CALL xb_GetPhysicalDeviceProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *o) {
    Inst *I = inst_of_phys(pd);
    PFN_vkGetPhysicalDeviceProperties2 f =
        (PFN_vkGetPhysicalDeviceProperties2)I->gipa(I->h, "vkGetPhysicalDeviceProperties2KHR");
    if (!f)
        f = (PFN_vkGetPhysicalDeviceProperties2)I->gipa(I->h, "vkGetPhysicalDeviceProperties2");
    f(pd, o);
    spoof_chain(o);
}
