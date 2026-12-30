// XESSB_SPOOF outside any game, with a fake driver and no GPU: what the game and the Wine side are told about the GPU
// and which extensions reach vkCreateDevice. The argument is the expected mode: off, ngx, nvidia, or aside (a spoof is
// asked for and the bridge cannot act: nothing is offered). "nolayer" as a second argument leaves the XMX layer unmapped.
// Built and run by test_spoof.py
#include "../src/layer/common.h"
#include "../src/layer/xess.h"
#include <assert.h>
#include <fcntl.h>
#include <sys/mman.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xessb_GetInstanceProcAddr(VkInstance, const char *);

static void *table; // one dispatch key for every handle
static struct { void *key; } h_inst = {&table}, h_phys = {&table}, h_dev = {&table};
static int asked_nvx, asked, spoofing;

static VkResult d_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *o) {
    *o = (VkInstance)&h_inst;
    return VK_SUCCESS;
}
static void real_props(VkPhysicalDevice p, VkPhysicalDeviceProperties *o) {
    memset(o, 0, sizeof *o);
    o->vendorID = 0x8086;
    o->deviceID = 0xe20b;
    o->driverVersion = 123;
    strcpy(o->deviceName, "Intel(R) Arc(tm) B580 Graphics");
}
static void real_props2(VkPhysicalDevice p, VkPhysicalDeviceProperties2 *o) {
    real_props(p, &o->properties);
    for (VkBaseOutStructure *c = o->pNext; c; c = c->pNext)
        if (c->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            VkPhysicalDeviceDriverProperties *d = (void *)c;
            d->driverID = VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
            strcpy(d->driverName, "Mesa");
            strcpy(d->driverInfo, "26.0");
        } else if (c->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
            VkPhysicalDeviceVulkan12Properties *d = (void *)c;
            d->driverID = VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
            strcpy(d->driverName, "Mesa");
            strcpy(d->driverInfo, "26.0");
        }
}
static VkResult d_extensions(VkPhysicalDevice p, const char *layer, uint32_t *n, VkExtensionProperties *o) {
    if (o && *n)
        o[0] = (VkExtensionProperties){"VK_KHR_swapchain", 70};
    *n = o && !*n ? 0 : 1;
    return VK_SUCCESS;
}
static VkResult d_device(VkPhysicalDevice p, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *a, VkDevice *o) {
    asked = asked_nvx = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++, asked++)
        asked_nvx += !strncmp(ci->ppEnabledExtensionNames[i], "VK_NVX_", 7);
    *o = (VkDevice)&h_dev;
    return VK_SUCCESS;
}
static PFN_vkVoidFunction d_gipa(VkInstance i, const char *n) {
    if (!strcmp(n, "vkCreateInstance"))
        return (PFN_vkVoidFunction)d_instance;
    if (!strcmp(n, "vkCreateDevice"))
        return (PFN_vkVoidFunction)d_device;
    if (!strcmp(n, "vkGetPhysicalDeviceProperties"))
        return (PFN_vkVoidFunction)real_props;
    if (!strcmp(n, "vkGetPhysicalDeviceProperties2") || !strcmp(n, "vkGetPhysicalDeviceProperties2KHR"))
        return (PFN_vkVoidFunction)real_props2;
    if (!strcmp(n, "vkEnumerateDeviceExtensionProperties"))
        return (PFN_vkVoidFunction)d_extensions;
    return NULL;
}
static PFN_vkVoidFunction d_gdpa(VkDevice d, const char *n) { return NULL; }

// what a program named exe sees: nvx is whether the extensions are offered, nvidia whether the identity is replaced
static void check(const char *exe, int nvx, int nvidia) {
    VkLayerInstanceLink il = {NULL, d_gipa, NULL};
    VkLayerInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, NULL, VK_LAYER_LINK_INFO};
    ic.u.pLayerInfo = &il;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, exe};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, &ic, 0, &app};
    VkInstance inst;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)xessb_GetInstanceProcAddr(NULL, "vkCreateInstance");
    assert(!create(&ci, NULL, &inst));
    VkPhysicalDevice phys = (VkPhysicalDevice)&h_phys;
#define F(n) PFN_##n n = (PFN_##n)xessb_GetInstanceProcAddr(inst, #n)
    F(vkGetPhysicalDeviceProperties);
    F(vkGetPhysicalDeviceProperties2);
    F(vkGetPhysicalDeviceProperties2KHR);
    F(vkEnumerateDeviceExtensionProperties);
    F(vkCreateDevice);

    VkExtensionProperties ext[4];
    uint32_t n = 0;
    assert(!vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL) && n == (nvx ? 3 : 1));
    n = 4;
    assert(!vkEnumerateDeviceExtensionProperties(phys, NULL, &n, ext) && n == (nvx ? 3 : 1));
    if (nvx)
        assert(!strcmp(ext[1].extensionName, "VK_NVX_binary_import") &&
               !strcmp(ext[2].extensionName, "VK_NVX_image_view_handle"));

    VkPhysicalDeviceProperties real, got;
    real_props(phys, &real);
    vkGetPhysicalDeviceProperties(phys, &got);
    if (nvidia)
        assert(got.vendorID == 0x10de && got.deviceID == 0x2786 && got.driverVersion != real.driverVersion &&
               !strcmp(got.deviceName, "NVIDIA GeForce RTX 4070"));
    else
        assert(!memcmp(&got, &real, sizeof got));

    PFN_vkGetPhysicalDeviceProperties2 both[] = {vkGetPhysicalDeviceProperties2, vkGetPhysicalDeviceProperties2KHR};
    for (int k = 0; k < 2; k++) {
        VkPhysicalDeviceDriverProperties dp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceVulkan12Properties v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, &dp};
        VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &v12};
        both[k](phys, &p2);
        VkDriverId id = nvidia ? VK_DRIVER_ID_NVIDIA_PROPRIETARY : VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
        const char *name = nvidia ? "NVIDIA" : "Mesa", *info = nvidia ? "580.00" : "26.0";
        assert(dp.driverID == id && !strcmp(dp.driverName, name) && !strcmp(dp.driverInfo, info));
        assert(v12.driverID == id && !strcmp(v12.driverName, name) && !strcmp(v12.driverInfo, info));
        assert(p2.properties.vendorID == (nvidia ? 0x10de : 0x8086));
        assert(nvidia || !memcmp(&p2.properties, &real, sizeof real));
    }

    VkLayerDeviceLink dl = {NULL, d_gipa, d_gdpa};
    VkLayerDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, NULL, VK_LAYER_LINK_INFO};
    dc.u.pLayerInfo = &dl;
    const char *want[] = {"VK_KHR_swapchain", "VK_NVX_binary_import", "VK_NVX_image_view_handle"};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dc};
    di.enabledExtensionCount = 3;
    di.ppEnabledExtensionNames = want;
    VkDevice dev;
    assert(!vkCreateDevice(phys, &di, NULL, &dev));
    // taken out under either spoof, whoever asks; untouched without one
    // (aside: the game is not offered them, so it does not ask; stripped or not depends on the layer being on)
    assert(spoofing < 0 || (asked_nvx == (spoofing ? 0 : 2) && asked > asked_nvx));
}

// the XMX layer as the loader leaves it: a mapping with its name
static void map_xmx_layer(void) {
    char p[512];
    snprintf(p, sizeof p, "%s/libVkLayer_xess_xmx.so", getenv("HOME"));
    int f = open(p, O_CREAT | O_RDWR, 0600);
    assert(f >= 0 && !ftruncate(f, 4096) && mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, f, 0) != MAP_FAILED);
}

static const char *missing(void) { return "no Wine runtime"; }

int main(int argc, char **argv) {
    assert(argc >= 2);
    X.tried = 1; // the program stands in for libxess.so: the layer is on, and only then touches the extension list
    X.h = dlopen(NULL, RTLD_NOW);
    if (getenv("TEST_MISSING"))
        X.missing = missing;
    if (argc == 2)
        map_xmx_layer();
    spoofing = !strcmp(argv[1], "off") ? 0 : !strcmp(argv[1], "aside") ? -1 : 1;
    check("game", spoofing > 0, !strcmp(argv[1], "nvidia"));
    check("xess_rt.exe", 0, 0); // the Wine side sees the real GPU
    printf("ALL OK %s\n", argv[1]);
    return 0;
}
