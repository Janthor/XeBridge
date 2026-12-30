#include "common.h"
#include "spoof.h"
#include "xess.h"
#include "fg.h"
#include "hudpass.h"
#include "sharpen.h"
#include "device.h"
#include <sys/prctl.h>

static Map g_dev = MAP_INIT;
Map g_inst = MAP_INIT;
Dev *g_the_dev; // (one game device)
// ---- loader plumbing ----
static VkLayerInstanceCreateInfo *find_ilink(const VkInstanceCreateInfo *ci) {
    for (VkLayerInstanceCreateInfo *i = (void *)ci->pNext; i; i = (void *)i->pNext)
        if (i->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && i->function == VK_LAYER_LINK_INFO)
            return i;
    return NULL;
}
static VkLayerDeviceCreateInfo *find_dlink(const VkDeviceCreateInfo *ci) {
    for (VkLayerDeviceCreateInfo *i = (void *)ci->pNext; i; i = (void *)i->pNext)
        if (i->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && i->function == VK_LAYER_LINK_INFO)
            return i;
    return NULL;
}
// The Wine side lives in the game's process, so the layer sees its instances too. DXVK and vkd3d-proton report the
// executable as the application name. The engine name cannot tell them apart: a game may use vkd3d as well.
// Wine's own instances (explorer.exe asking for the GPU's name, ...) report no name: only then does the thread's name
// decide, by the same rule as chain_handler (src/native/bridge.c).
static int wine_instance(const VkApplicationInfo *app) {
    const char *exe = getenv("XESSB_EXE") ? getenv("XESSB_EXE") : "xess_rt.exe"; // (as the bridge starts it)
    for (const char *p = exe; *p; p++)
        if (*p == '/' || *p == '\\')
            exe = p + 1;
    const char *name = app && app->pApplicationName ? app->pApplicationName : "(none)";
    const char *engine = app && app->pEngineName ? app->pEngineName : "(none)";
    char thread[16] = "";
    prctl(PR_GET_NAME, thread);
    int wine = app && app->pApplicationName
                   ? !strcmp(name, exe)
                   : !strncmp(thread, "wine", 4) || !strncmp(thread, "xess_rt", 7) || strstr(thread, ".exe");
    LOG("instance: program \"%s\", engine \"%s\", thread \"%s\": %s", name, engine, thread,
        wine ? "Wine side" : "game");
    return wine;
}
static int ext_listed(const char *const *list, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list[i], name))
            return 1;
    return 0;
}
// A game that shows windows also gets what the menu's V-Sync needs to switch without a new swapchain. The loader hands a
// driver only the extensions it has, so one without them is as before
static VkResult instance_create(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a, VkInstance *out,
                                PFN_vkCreateInstance next, VkLayerInstanceCreateInfo *l, int wine, int *maint) {
    static const char *const want[] = {"VK_KHR_get_surface_capabilities2", "VK_KHR_surface_maintenance1",
                                       "VK_EXT_surface_maintenance1"};
    uint32_t n = ci->enabledExtensionCount;
    if (!wine && ext_listed(ci->ppEnabledExtensionNames, n, "VK_KHR_surface")) {
        VkLayerInstanceLink *link = l->u.pLayerInfo; // the layer below moves it on
        const char **exts = calloc(n + 3, sizeof *exts);
        memcpy(exts, ci->ppEnabledExtensionNames, n * sizeof *exts);
        for (int k = 0; k < 3; k++)
            if (!ext_listed(exts, n, want[k]))
                exts[n++] = want[k];
        VkInstanceCreateInfo c = *ci;
        c.enabledExtensionCount = n;
        c.ppEnabledExtensionNames = exts;
        VkResult r = next(&c, a, out);
        free(exts);
        if (!r) {
            *maint = 1;
            return r;
        }
        l->u.pLayerInfo = link;
    }
    return next(ci, a, out);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *a,
                                                 VkInstance *out) {
    VkLayerInstanceCreateInfo *l = find_ilink(ci);
    if (!l)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    PFN_vkCreateInstance next = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    int wine = wine_instance(ci->pApplicationInfo), maint = 0;
    VkResult r = instance_create(ci, a, out, next, l, wine, &maint);
    if (r)
        return r;
    Inst *I = calloc(1, sizeof *I);
    I->h = *out;
    I->wine = wine;
    I->surface_maint = maint;
    I->gipa = gipa;
    I->destroy = (PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance");
    I->props = (PFN_vkGetPhysicalDeviceProperties)gipa(*out, "vkGetPhysicalDeviceProperties");
    map_put(&g_inst, (uint64_t)(uintptr_t)key(*out), I);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL xb_DestroyInstance(VkInstance i, const VkAllocationCallbacks *a) {
    Inst *I = map_get(&g_inst, (uint64_t)(uintptr_t)key(i));
    if (I)
        I->destroy(i, a);
}

// device create: add what XeSS asks for
uint32_t g_pfam = ~0u; /* the queue family the presenter's own queue comes from (~0: it shares the game's queue) */
static int ext_has(const VkExtensionProperties *ep, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(ep[i].extensionName, name))
            return 1;
    return 0;
}
// The game's extensions plus the ones XeSS, frame generation and the menu's V-Sync need. The caller frees the list,
// which ci points to until then; *fgx is set when the driver can do frame generation, *swm when each present can say its
// present mode.
static const char **dev_extensions(VkDeviceCreateInfo *ci, Inst *I, PFN_vkGetInstanceProcAddr gipa,
                                   VkPhysicalDevice phys, int *fgx, int *swm) {
    const char **exts = NULL;
    const char *want[5] = {"VK_EXT_mutable_descriptor_type", "VK_KHR_push_descriptor"};
    int nw = 2;
    PFN_vkEnumerateDeviceExtensionProperties en =
        I ? (PFN_vkEnumerateDeviceExtensionProperties)gipa(I->h, "vkEnumerateDeviceExtensionProperties") : NULL;
    uint32_t ne = 0;
    VkExtensionProperties *ep = NULL;
    if (en && !en(phys, NULL, &ne, NULL) && ne) {
        ep = calloc(ne, sizeof *ep);
        en(phys, NULL, &ne, ep);
    }
    if (fg_wanted()) { // frame generation needs the game's device to import the host memory XeFG's D3D12 device
                       // shares
        *fgx = ext_has(ep, ne, "VK_EXT_external_memory_host");
        if (!*fgx)
            LOG("frame generation off: the driver cannot import host memory");
        else {
            want[nw++] = "VK_EXT_external_memory_host";
            if (ext_has(ep, ne, "VK_KHR_external_memory_fd"))
                want[nw++] = "VK_KHR_external_memory_fd";
        }
    }
    if (I && I->surface_maint &&
        ext_listed(ci->ppEnabledExtensionNames, ci->enabledExtensionCount, "VK_KHR_swapchain")) {
        const char *m = ext_has(ep, ne, "VK_KHR_swapchain_maintenance1")   ? "VK_KHR_swapchain_maintenance1"
                        : ext_has(ep, ne, "VK_EXT_swapchain_maintenance1") ? "VK_EXT_swapchain_maintenance1"
                                                                           : NULL;
        if (m) {
            want[nw++] = m;
            *swm = 1;
        }
    }
    free(ep);
    exts = calloc(ci->enabledExtensionCount + 5, sizeof *exts);
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        if (spoof_on() && !strncmp(ci->ppEnabledExtensionNames[i], "VK_NVX_", 7))
            continue;
        exts[n++] = ci->ppEnabledExtensionNames[i];
    }
    for (int k = 0; k < nw; k++) {
        int has = 0;
        for (uint32_t i = 0; i < n; i++)
            if (!strcmp(exts[i], want[k]))
                has = 1;
        if (!has)
            exts[n++] = want[k];
    }
    ci->enabledExtensionCount = n;
    ci->ppEnabledExtensionNames = exts;
    return exts;
}
/* the presenter gets a queue of its own, from a copy-only engine when the GPU has one: its copies then do not wait
   behind the game's rendering */
static void dev_own_queue(VkDeviceCreateInfo *ci, Inst *I, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice phys) {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties qf =
        I ? (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(I->h, "vkGetPhysicalDeviceQueueFamilyProperties") : NULL;
    uint32_t nf = 0;
    VkQueueFamilyProperties qp[16];
    if (qf) {
        qf(phys, &nf, NULL);
        if (nf > 16)
            nf = 16;
        qf(phys, &nf, qp);
    }
    uint32_t pf = ~0u;
    int used[16] = {0};
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++)
        if (ci->pQueueCreateInfos[i].queueFamilyIndex < 16)
            used[ci->pQueueCreateInfos[i].queueFamilyIndex] = 1; /* (taken by the game: a family has one queue here) */
    for (int pass = 0; pass < 2 && pf == ~0u; pass++)
        for (uint32_t i = 0; i < nf && pf == ~0u; i++) {
            uint32_t f = qp[i].queueFlags;
            if (used[i] || !(f & VK_QUEUE_TRANSFER_BIT))
                continue;
            if (pass == 0 ? !(f & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) : !(f & VK_QUEUE_GRAPHICS_BIT))
                pf = i;
        } /* a copy-only engine first */
    if (pf != ~0u) {
        static const float one = 1.0f;
        VkDeviceQueueCreateInfo *qc = calloc(ci->queueCreateInfoCount + 1, sizeof *qc);
        memcpy(qc, ci->pQueueCreateInfos, ci->queueCreateInfoCount * sizeof *qc);
        if (pf != ~0u) {
            qc[ci->queueCreateInfoCount++] =
                (VkDeviceQueueCreateInfo){VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, pf, 1, &one};
            g_pfam = pf;
            LOG("the presenter gets queue family %u of its own", pf);
        }
        ci->pQueueCreateInfos = qc;
    }
}
// Turns on XeSS's features, in the game's structures where it has them. Structures of ours are appended to the chain:
// *tail is the first of them, the return value is what it was appended to, for the caller to cut after vkCreateDevice.
// f2l is used when the game has no Features2; it has to live as long as ci.
static VkBaseOutStructure *dev_features(VkDeviceCreateInfo *ci, VkPhysicalDeviceFeatures2 *f2l,
                                        VkBaseOutStructure **tail, int swm) {
    VkBaseOutStructure *gtail = NULL;
    static VkPhysicalDeviceFeatures own_f;
    static VkPhysicalDeviceShaderFloat16Int8Features own_i8 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
    static VkPhysicalDeviceScalarBlockLayoutFeatures own_sb = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
    static VkPhysicalDeviceShaderIntegerDotProductFeatures own_dp = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES};
    static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT own_md = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    VkBaseOutStructure *head = (void *)ci->pNext, *g;
    VkPhysicalDeviceFeatures2 *f2 = NULL;
    VkPhysicalDeviceVulkan12Features *v12 = NULL;
    VkPhysicalDeviceVulkan13Features *v13 = NULL;
    VkPhysicalDeviceShaderFloat16Int8Features *i8 = NULL;
    VkPhysicalDeviceScalarBlockLayoutFeatures *sb = NULL;
    VkPhysicalDeviceShaderIntegerDotProductFeatures *dp = NULL;
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT *md = NULL;
    static VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR own_sm = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};
    VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR *sm = NULL;
    for (g = head; g; g = g->pNext) {
        gtail = g;
        switch (g->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
            f2 = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            v12 = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            v13 = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
            i8 = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES:
            sb = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES:
            dp = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT:
            md = (void *)g;
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR:
            sm = (void *)g;
            break;
        default:
            break;
        }
    }
    VkBaseOutStructure *kh = NULL, *kt = NULL;
#define ADD(s)                                                                                                         \
    do {                                                                                                               \
        (s)->pNext = NULL;                                                                                             \
        VkBaseOutStructure *q_ = (void *)(s);                                                                          \
        if (kt)                                                                                                        \
            kt->pNext = q_;                                                                                            \
        else                                                                                                           \
            kh = q_;                                                                                                   \
        kt = q_;                                                                                                       \
    } while (0)
    if (f2)
        f2->features.shaderStorageImageWriteWithoutFormat = f2->features.shaderStorageImageReadWithoutFormat = 1;
    else {
        f2l->features = ci->pEnabledFeatures ? *ci->pEnabledFeatures : own_f;
        f2l->features.shaderStorageImageWriteWithoutFormat = f2l->features.shaderStorageImageReadWithoutFormat = 1;
        ci->pEnabledFeatures = NULL;
        f2l->pNext = (void *)head;
        head = (void *)f2l;
        ci->pNext = f2l;
        for (gtail = head; gtail->pNext; gtail = gtail->pNext) {
        }
    }
    if (v12)
        v12->shaderInt8 = v12->scalarBlockLayout = 1;
    else {
        if (i8)
            i8->shaderInt8 = 1;
        else {
            own_i8.shaderInt8 = 1;
            ADD(&own_i8);
        }
        if (sb)
            sb->scalarBlockLayout = 1;
        else {
            own_sb.scalarBlockLayout = 1;
            ADD(&own_sb);
        }
    }
    if (v13)
        v13->shaderIntegerDotProduct = 1;
    else if (dp)
        dp->shaderIntegerDotProduct = 1;
    else {
        own_dp.shaderIntegerDotProduct = 1;
        ADD(&own_dp);
    }
    if (md)
        md->mutableDescriptorType = 1;
    else {
        own_md.mutableDescriptorType = 1;
        ADD(&own_md);
    }
    if (swm && sm)
        sm->swapchainMaintenance1 = 1;
    else if (swm) {
        own_sm.swapchainMaintenance1 = 1;
        ADD(&own_sm);
    }
    if (kh) {
        if (gtail)
            gtail->pNext = kh;
        else
            ci->pNext = kh;
    }
    *tail = kh;
    return gtail;
}
// the next layer's functions for what the layer does on this device
static void dev_functions(Dev *D, int fgx) {
    VkDevice d = D->h;
    PFN_vkGetDeviceProcAddr gdpa = D->gdpa;
#define G(f) D->f = (PFN_vk##f)gdpa(d, "vk" #f)
    G(DestroyDevice);
    G(QueueSubmit); // (hooked on every device with the layer on, and asked through the instance on any)
    D->QueueSubmit2 = (PFN_vkQueueSubmit2)gdpa(d, "vkQueueSubmit2");
    if (!D->QueueSubmit2)
        D->QueueSubmit2 = (PFN_vkQueueSubmit2)gdpa(d, "vkQueueSubmit2KHR");
    G(CreateShaderModule);
    G(CreateComputePipelines);
    G(CreateImage);
    G(CreateImageView);
    G(CreateBuffer);
    G(BindBufferMemory);
    G(BindBufferMemory2);
    G(MapMemory);
    G(AllocateDescriptorSets);
    G(UpdateDescriptorSets);
    G(CmdBindPipeline);
    G(CmdBindDescriptorSets);
    D->CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)gdpa(d, "vkCmdPushDescriptorSetKHR");
    if (!D->CmdPushDescriptorSet)
        D->CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)gdpa(d, "vkCmdPushDescriptorSet");
    D->CreateTpl = (PFN_vkCreateDescriptorUpdateTemplate)gdpa(d, "vkCreateDescriptorUpdateTemplate");
    if (!D->CreateTpl)
        D->CreateTpl = (PFN_vkCreateDescriptorUpdateTemplate)gdpa(d, "vkCreateDescriptorUpdateTemplateKHR");
    D->PushTpl = (PFN_vkCmdPushDescriptorSetWithTemplateKHR)gdpa(d, "vkCmdPushDescriptorSetWithTemplateKHR");
    if (!D->PushTpl)
        D->PushTpl = (PFN_vkCmdPushDescriptorSetWithTemplateKHR)gdpa(d, "vkCmdPushDescriptorSetWithTemplate");
    D->UpdateTpl = (PFN_vkUpdateDescriptorSetWithTemplate)gdpa(d, "vkUpdateDescriptorSetWithTemplate");
    if (!D->UpdateTpl)
        D->UpdateTpl = (PFN_vkUpdateDescriptorSetWithTemplate)gdpa(d, "vkUpdateDescriptorSetWithTemplateKHR");
    G(CmdDispatch);
    G(CmdUpdateBuffer);
    G(CmdCopyBuffer);
    G(BeginCommandBuffer);
    G(CmdPipelineBarrier);
    G(CreateDescriptorSetLayout);
    G(CreatePipelineLayout);
    G(CmdPushConstants);
    G(AcquireNextImageKHR); // (hooked on every device with the layer on, with or without frame generation)
    G(AcquireNextImage2KHR);
    if (D->on) { // the stall recorder's (layer.c)
        G(WaitSemaphores);
        G(WaitSemaphoresKHR);
        G(QueueWaitIdle);
    }
    if (D->on) { /* the performance monitor draws in the game's present, with or without frame generation */
        G(CreateSwapchainKHR);
        G(DestroySwapchainKHR);
        G(GetSwapchainImagesKHR);
        G(QueuePresentKHR);
        G(GetDeviceQueue);
        G(CreateFence);
        G(WaitForFences);
        G(GetFenceStatus);
        G(ResetFences);
        G(CreateSemaphore);
        G(CreateCommandPool);
        G(AllocateCommandBuffers);
        G(EndCommandBuffer);
        G(ResetCommandBuffer);
        G(GetBufferMemoryRequirements);
        G(AllocateMemory);
        G(CmdCopyBufferToImage);
        G(CreateRenderPass);
        G(CreateFramebuffer);
        G(CreateGraphicsPipelines);
        G(CmdBeginRenderPass);
        G(CmdEndRenderPass);
        G(CmdSetViewport);
        G(CmdSetScissor);
        G(CmdDraw);
        G(DestroyFramebuffer);
        G(DestroyImageView);
        G(GetImageMemoryRequirements); // sharpening's image (sharpen.c)
        G(BindImageMemory);
        D->GetDeviceQueue2 = (PFN_vkGetDeviceQueue2)gdpa(d, "vkGetDeviceQueue2");
    }
    if (D->on && fgx) {
        D->fg = 1;
        G(CreateSwapchainKHR);
        G(DestroySwapchainKHR);
        G(GetSwapchainImagesKHR);
        G(QueuePresentKHR);
        G(QueueWaitIdle);
        G(GetDeviceQueue);
        G(CmdCopyImageToBuffer);
        G(CmdCopyBufferToImage);
        G(CreateFence);
        G(WaitForFences);
        G(GetFenceStatus);
        G(ResetFences);
        G(CreateSemaphore);
        G(CreateCommandPool);
        G(AllocateCommandBuffers);
        G(CmdCopyImage);
        G(CmdClearColorImage);
        G(EndCommandBuffer);
        G(ResetCommandBuffer);
        G(GetBufferMemoryRequirements);
        G(AllocateMemory);
        D->GetDeviceQueue2 = (PFN_vkGetDeviceQueue2)gdpa(d, "vkGetDeviceQueue2");
        D->WaitForPresentKHR = (PFN_vkWaitForPresentKHR)gdpa(d, "vkWaitForPresentKHR");
        D->GetMemoryHostPointerProperties =
            (PFN_vkGetMemoryHostPointerPropertiesEXT)gdpa(d, "vkGetMemoryHostPointerPropertiesEXT");
        if (!D->GetMemoryHostPointerProperties || !D->CreateSwapchainKHR || !D->QueuePresentKHR)
            D->fg = 0;
    }
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci0,
                                               const VkAllocationCallbacks *a, VkDevice *out) {
    VkLayerDeviceCreateInfo *l = find_dlink(ci0);
    if (!l)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    Inst *I = map_get(&g_inst, (uint64_t)(uintptr_t)key(phys));
    PFN_vkCreateDevice next = (PFN_vkCreateDevice)gipa(I ? I->h : NULL, "vkCreateDevice");
    VkDeviceCreateInfo ci = *ci0;
    VkPhysicalDeviceFeatures2 f2l = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkBaseOutStructure *tail = NULL, *gtail = NULL;
    const char **exts = NULL;
    int intel = 0, fgx = 0, swm = 0;
    if (I && I->props) {
        VkPhysicalDeviceProperties p;
        I->props(phys, &p);
        intel = p.vendorID == 0x8086;
    }
    int patch = intel && env_on("XESSB_SR", 1) && xload();
    if (!patch && (!I || !I->wine) && env_on("XESSB_SR", 1))
        sr_off(NULL, intel ? "no libxess.so" : "not an Intel GPU");
    if (patch) {
        // What XeSS 2.0 asks of the device (queried once with xessVKGetRequiredDevice*: the loader's lock keeps the
        // bridge from asking here): VK_EXT_mutable_descriptor_type, VK_KHR_push_descriptor;
        // shaderStorageImageWriteWithoutFormat, shaderInt8, scalarBlockLayout, shaderIntegerDotProduct,
        // mutableDescriptorType
        {
            void (*sg)(void *) = (void (*)(void *))dlsym(X.h, "xessb_set_gipa");
            if (sg)
                sg((void *)I->gipa);
        }
        exts = dev_extensions(&ci, I, gipa, phys, &fgx, &swm);
        if (fgx && env_on("XESSB_OWNQ", 1))
            dev_own_queue(&ci, I, gipa, phys);
        gtail = dev_features(&ci, &f2l, &tail, swm);
        LOG("device: XeSS's extensions and features added");
    }
    VkResult r = next(phys, &ci, a, out);
    if (patch && gtail) { /* the game's structures: leave XeSS's off them again */
        VkBaseOutStructure *g = gtail;
        while (g && g->pNext && g->pNext != tail)
            g = g->pNext;
        if (g && g->pNext == tail)
            g->pNext = NULL;
    }
    free(exts);
    if (r)
        return r;
    Dev *D = calloc(1, sizeof *D);
    D->h = *out;
    D->phys = phys;
    D->inst = I;
    D->gdpa = gdpa;
    D->intel = intel;
    D->on = patch;
    D->swm = swm;
    dev_functions(D, fgx);
    map_put(&g_dev, (uint64_t)(uintptr_t)key(*out), D);
    if (!I || !I->wine)
        g_the_dev = D;
    LOG("device created (intel %d, layer %s, frame generation %d: swapchain %p present %p hostptr %p)", intel,
        patch ? "on" : "off", D->fg, (void *)D->CreateSwapchainKHR, (void *)D->QueuePresentKHR,
        (void *)D->GetMemoryHostPointerProperties);
    return VK_SUCCESS;
}
// the first memory type among bits that has all of want, -1 when there is none
int dev_memtype(Dev *D, uint32_t bits, VkMemoryPropertyFlags want) {
    PFN_vkGetPhysicalDeviceMemoryProperties gm =
        (PFN_vkGetPhysicalDeviceMemoryProperties)D->inst->gipa(D->inst->h, "vkGetPhysicalDeviceMemoryProperties");
    VkPhysicalDeviceMemoryProperties m;
    gm(D->phys, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++)
        if ((bits >> i & 1) && (m.memoryTypes[i].propertyFlags & want) == want)
            return (int)i;
    return -1;
}
Dev *dev_of(void *h) { return map_get(&g_dev, (uint64_t)(uintptr_t)key(h)); }
VKAPI_ATTR void VKAPI_CALL xb_DestroyDevice(VkDevice d, const VkAllocationCallbacks *a) {
    Dev *D = dev_of(d);
    if (D && D == FG.D) {
        fg_remake_wait(); // (still running only if the game did not destroy the swapchain first)
        hp_free(D);       // its thread must not be left behind: the loader may unload the layer next
    }
    if (D) {
        sh_free(D);
        D->DestroyDevice(d, a);
    }
}
