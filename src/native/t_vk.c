// Native Vulkan app: runs XeSS (via the bridge's libxess.so) on synthetic inputs and checks the output.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "xess/xess.h"
#include "xess/xess_vk.h"
#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(1); } } while (0)
#define XK(x) do { xess_result_t r_ = (x); if (r_) { printf("FAIL %s = %d (line %d)\n", #x, r_, __LINE__); exit(1); } else printf("ok %s\n", #x); } while (0)
static VkPhysicalDevice pd; static VkDevice dev; static VkQueue q; static uint32_t qf;
static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    exit(2);
}
typedef struct { VkImage im; VkImageView v; } Img;
static Img mk(VkFormat f, uint32_t w, uint32_t h, VkImageUsageFlags u) {
    Img i; VkImageCreateInfo c = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, 0, 0, VK_IMAGE_TYPE_2D, f, {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u, VK_SHARING_MODE_EXCLUSIVE};
    CK(vkCreateImage(dev, &c, 0, &i.im)); VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, i.im, &mr);
    VkMemoryAllocateInfo a = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory m; CK(vkAllocateMemory(dev, &a, 0, &m)); CK(vkBindImageMemory(dev, i.im, m, 0));
    VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, 0, 0, i.im, VK_IMAGE_VIEW_TYPE_2D, f, {0,0,0,0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CK(vkCreateImageView(dev, &vc, 0, &i.v)); return i;
}
static xess_vk_image_view_info info(Img i, VkFormat f, uint32_t w, uint32_t h) {
    xess_vk_image_view_info x = {i.v, i.im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, f, w, h}; return x;
}
static void barrier(VkCommandBuffer cb, VkImage im, VkImageLayout o, VkImageLayout n, VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, 0, sa, da, o, n, ~0u, ~0u, im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
int main(int argc, char **argv) {
    uint32_t OW = 1920, OH = 1080, IW = 1280, IH = 720; xess_version_t ver; XK(xessGetVersion(&ver)); printf("xess %u.%u.%u\n", ver.major, ver.minor, ver.patch);
    uint32_t nie = 0; const char *const *ie = 0; uint32_t minv = 0;
    XK(xessVKGetRequiredInstanceExtensions(&nie, &ie, &minv)); printf("instance exts %u, min api 0x%x\n", nie, minv); for (uint32_t i = 0; i < nie; i++) printf("  %s\n", ie[i]);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "t_vk", 1, "t", 1, minv > VK_API_VERSION_1_3 ? minv : VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai, 0, 0, nie, ie};
    VkInstance inst; CK(vkCreateInstance(&ic, 0, &inst));
    uint32_t n = 8; VkPhysicalDevice pds[8]; CK(vkEnumeratePhysicalDevices(inst, &n, pds)); pd = 0;
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.vendorID == 0x8086) { pd = pds[i]; printf("GPU %s\n", p.deviceName); break; } }
    if (!pd) { printf("no intel gpu\n"); return 1; }
    uint32_t nde = 0; const char *const *de = 0; XK(xessVKGetRequiredDeviceExtensions(inst, pd, &nde, &de)); for (uint32_t i = 0; i < nde; i++) printf("  dev ext %s\n", de[i]);
    void *feat = 0; XK(xessVKGetRequiredDeviceFeatures(inst, pd, &feat));
    float pr = 1; VkDeviceQueueCreateInfo qc = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &pr}; qf = 0;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, feat};
    VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qc, 0, 0, nde, de};
    CK(vkCreateDevice(pd, &dc, 0, &dev)); vkGetDeviceQueue(dev, qf, 0, &q);
    xess_context_handle_t ctx; XK(xessVKCreateContext(inst, pd, dev, &ctx));
    xess_2d_t out = {OW, OH}; xess_properties_t pr2; XK(xessGetProperties(ctx, &out, &pr2));
    xess_2d_t in; XK(xessGetInputResolution(ctx, &out, XESS_QUALITY_SETTING_QUALITY, &in)); printf("input res %ux%u\n", in.x, in.y); IW = in.x; IH = in.y;
    uint32_t flags = XESS_INIT_FLAG_LDR_INPUT_COLOR;
    XK(xessVKBuildPipelines(ctx, 0, 1, flags));
    xess_vk_init_params_t ip; memset(&ip, 0, sizeof ip); ip.outputResolution = out; ip.qualitySetting = XESS_QUALITY_SETTING_QUALITY; ip.initFlags = flags;
    XK(xessVKInit(ctx, &ip));
    Img col = mk(VK_FORMAT_R16G16B16A16_SFLOAT, IW, IH, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img mv = mk(VK_FORMAT_R16G16_SFLOAT, IW, IH, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img dep = mk(VK_FORMAT_R32_SFLOAT, IW, IH, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img oi = mk(VK_FORMAT_R16G16B16A16_SFLOAT, OW, OH, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    VkBuffer rb; { VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, OW * OH * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT}; CK(vkCreateBuffer(dev, &bc, 0, &rb)); }
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, rb, &mr); VkDeviceMemory rm;
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    CK(vkAllocateMemory(dev, &ma, 0, &rm)); CK(vkBindBufferMemory(dev, rb, rm, 0));
    VkCommandPool cp; VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qf}; CK(vkCreateCommandPool(dev, &cpi, 0, &cp));
    VkCommandBuffer cb; VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1}; CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkFence fe; VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; CK(vkCreateFence(dev, &fci, 0, &fe));
    int frames = argc > 1 ? atoi(argv[1]) : 4; float lastpx = 0;
    for (int fr = 0; fr < frames; fr++) {
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; CK(vkBeginCommandBuffer(cb, &bi));
        VkClearColorValue c1 = {{0.5f, 0.25f, 0.75f, 1.f}}, c0 = {{0, 0, 0, 0}}, cd = {{0.5f}};
        VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageLayout lo = fr ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        barrier(cb, col.im, lo, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier(cb, mv.im, lo, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        barrier(cb, dep.im, lo, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdClearColorImage(cb, col.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c1, 1, &sr);
        vkCmdClearColorImage(cb, mv.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c0, 1, &sr);
        vkCmdClearColorImage(cb, dep.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cd, 1, &sr);
        barrier(cb, col.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        barrier(cb, mv.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        barrier(cb, dep.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        barrier(cb, oi.im, fr ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
        xess_vk_execute_params_t ep; memset(&ep, 0, sizeof ep);
        ep.colorTexture = info(col, VK_FORMAT_R16G16B16A16_SFLOAT, IW, IH); ep.velocityTexture = info(mv, VK_FORMAT_R16G16_SFLOAT, IW, IH);
        ep.depthTexture = info(dep, VK_FORMAT_R32_SFLOAT, IW, IH); ep.outputTexture = info(oi, VK_FORMAT_R16G16B16A16_SFLOAT, OW, OH);
        ep.jitterOffsetX = (fr & 1) ? 0.25f : -0.25f; ep.jitterOffsetY = 0.1f; ep.exposureScale = 1.f; ep.resetHistory = fr == 0; ep.inputWidth = IW; ep.inputHeight = IH;
        xess_result_t xr = xessVKExecute(ctx, cb, &ep); printf("frame %d xessVKExecute = %d\n", fr, xr);
        barrier(cb, oi.im, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy bc = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {OW, OH, 1}};
        vkCmdCopyImageToBuffer(cb, oi.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bc);
        CK(vkEndCommandBuffer(cb)); VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb}; CK(vkQueueSubmit(q, 1, &si, fe));
        CK(vkWaitForFences(dev, 1, &fe, 1, 60ull * 1000000000ull)); CK(vkResetFences(dev, 1, &fe)); CK(vkResetCommandBuffer(cb, 0));
        void *p; CK(vkMapMemory(dev, rm, 0, VK_WHOLE_SIZE, 0, &p)); uint16_t *h = (uint16_t *)p + 4 * (OH / 2 * OW + OW / 2);
        // half -> float for the centre pixel
        float v[3]; for (int k = 0; k < 3; k++) { uint16_t x = h[k]; int e = (x >> 10) & 31; float m = (x & 1023) / 1024.f; v[k] = e ? (1 + m) * (e >= 15 ? (float)(1 << (e - 15)) : 1.f / (1 << (15 - e))) : 0; }
        printf("frame %d centre pixel rgb = %.3f %.3f %.3f (input 0.5 0.25 0.75)\n", fr, v[0], v[1], v[2]); lastpx = v[0]; vkUnmapMemory(dev, rm);
    }
    printf("%s\n", lastpx > 0.4f && lastpx < 0.6f ? "RESULT: PASS" : "RESULT: FAIL"); return lastpx > 0.4f && lastpx < 0.6f ? 0 : 3;
}
