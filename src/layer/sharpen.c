#include "common.h"
#include "config.h"
#include "xess.h"
#include "sharpen.h"
#include "sharpen.inc"

// the uniform buffer: one strength a percent, 256 bytes apart (no minUniformBufferOffsetAlignment is larger), so that
// nothing is written per frame. After them, the number of the last pass the GPU finished
#define PCTS 101
#define STEP 256
#define MARK (PCTS * STEP)
#define OLD 4
#define TEN VK_FORMAT_A2B10G10R10_UNORM_PACK32

typedef struct {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t used; // the number of the last pass recorded with it
} Img;

static struct {
    VkDevice dev;
    VkDescriptorSetLayout dl;
    VkPipelineLayout pl;
    VkPipeline pipe[2]; // display color, linear light
    VkBuffer b;
    VkDeviceMemory bm;
    uint8_t *map;
    Img cur, old[OLD]; // old: replaced, but the GPU may still be on them
    uint32_t w, h;
    VkFormat fmt, game; // of cur and of the game's image
    int no10; // XeSS would not write 10 bits
    uint32_t bad_w, bad_h; // what could not be made, not to be tried (and logged) every frame
    VkFormat bad_fmt;
    uint32_t serial; // passes recorded
    int pct, linear; // of the pass being recorded
} S;
static int s_denoise = 1; // (test_sharpen.c times the pass without it too)

static int eight_bits(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_A8B8G8R8_UNORM_PACK32;
}
// XeSS' LDR flag does not tell (Longshot: LDR input, linear output): the format does. A float image is linear light
static int linear_light(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT ||
           f == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
}

#define FN(n) ((PFN_vk##n)D->gdpa(D->h, "vk" #n))

static void img_free(Dev *D, Img *i) {
    if (!i->img)
        return;
    FN(DestroyImageView)(D->h, i->view, NULL);
    FN(DestroyImage)(D->h, i->img, NULL);
    FN(FreeMemory)(D->h, i->mem, NULL);
    *i = (Img){0};
}

// frees what the GPU is done with
static void reap(Dev *D) {
    uint32_t done = *(volatile uint32_t *)(S.map + MARK);
    for (int i = 0; i < OLD; i++)
        if (S.old[i].img && done >= S.old[i].used)
            img_free(D, &S.old[i]);
}

static int retire(void) {
    if (!S.cur.img)
        return 1;
    for (int i = 0; i < OLD; i++)
        if (!S.old[i].img) {
            S.old[i] = S.cur;
            S.cur = (Img){0};
            return 1;
        }
    return 0;
}

static int table_make(Dev *D) {
    if (S.map)
        return 1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, MARK + 4,
                             VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_SHARING_MODE_EXCLUSIVE};
    if (D->CreateBuffer(D->h, &bi, NULL, &S.b))
        return 0;
    VkMemoryRequirements rq;
    D->GetBufferMemoryRequirements(D->h, S.b, &rq);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int t = dev_memtype(D, rq.memoryTypeBits, host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0)
        t = dev_memtype(D, rq.memoryTypeBits, host);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    void *p;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &S.bm) || D->BindBufferMemory(D->h, S.b, S.bm, 0) ||
        D->MapMemory(D->h, S.bm, 0, VK_WHOLE_SIZE, 0, &p)) {
        FN(DestroyBuffer)(D->h, S.b, NULL);
        FN(FreeMemory)(D->h, S.bm, NULL);
        S.b = VK_NULL_HANDLE, S.bm = VK_NULL_HANDLE;
        return 0;
    }
    S.map = p;
    for (int i = 0; i < PCTS; i++)
        *(float *)(S.map + i * STEP) = i / 100.0f;
    *(uint32_t *)(S.map + MARK) = S.serial = 0;
    return 1;
}

static int pipeline_make(Dev *D, int linear) {
    if (S.pipe[linear])
        return 1;
    if (!D->CmdPushDescriptorSet)
        return 0;
    const VkDescriptorType type[3] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
    VkDescriptorSetLayoutBinding b[3];
    for (int i = 0; i < 3; i++)
        b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, type[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 3, b};
    if (!S.dl && D->CreateDescriptorSetLayout(D->h, &di, NULL, &S.dl))
        return 0;
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &S.dl, 0, NULL};
    if (!S.pl && D->CreatePipelineLayout(D->h, &li, NULL, &S.pl))
        return 0;
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof sharpen_comp_spv,
                                   sharpen_comp_spv};
    VkShaderModule mod;
    if (D->CreateShaderModule(D->h, &mi, NULL, &mod))
        return 0;
    const VkBool32 spec[2] = {(VkBool32)linear, (VkBool32)s_denoise};
    const VkSpecializationMapEntry at[2] = {{0, 0, 4}, {1, 4, 4}};
    VkSpecializationInfo si = {2, at, sizeof spec, spec};
    VkComputePipelineCreateInfo ci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        NULL,
        0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", &si},
        S.pl,
        VK_NULL_HANDLE,
        0};
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = D->CreateComputePipelines(D->h, VK_NULL_HANDLE, 1, &ci, NULL, &pipe);
    FN(DestroyShaderModule)(D->h, mod, NULL);
    S.pipe[linear] = r ? VK_NULL_HANDLE : pipe;
    return S.pipe[linear] != VK_NULL_HANDLE;
}

static int img_make(Dev *D, Img *i, VkFormat fmt, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = (VkExtent3D){w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    // (TRANSFER_DST: an upscaler may clear its output; test_sharpen.c fills it with one)
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage img;
    if (D->CreateImage(D->h, &ci, NULL, &img))
        return 0;
    VkMemoryRequirements rq;
    D->GetImageMemoryRequirements(D->h, img, &rq);
    int t = dev_memtype(D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                NULL,
                                0,
                                img,
                                VK_IMAGE_VIEW_TYPE_2D,
                                fmt,
                                {0},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &mem) || D->BindImageMemory(D->h, img, mem, 0) ||
        D->CreateImageView(D->h, &vi, NULL, &view)) {
        FN(DestroyImage)(D->h, img, NULL);
        FN(FreeMemory)(D->h, mem, NULL);
        return 0;
    }
    *i = (Img){img, mem, view, 0};
    return 1;
}

int sh_begin(Dev *D, VkCommandBuffer c, xess_vk_image_view_info *out, uint32_t w, uint32_t h) {
    int pct = g_sharpness;
    if (S.dev && S.dev != D->h)
        return 0;
    if (!pct && S.cur.img)
        retire();
    if (S.map)
        reap(D);
    if (!pct)
        return 0;
    S.dev = D->h;
    VkFormat game = out->format, fmt = eight_bits(game) && !S.no10 ? TEN : game;
    int linear = linear_light(game);
    if (S.cur.img && (S.w != w || S.h != h || S.fmt != fmt) && !retire())
        return 0;
    if (w == S.bad_w && h == S.bad_h && fmt == S.bad_fmt)
        return 0;
    int made = !S.cur.img;
    if (!table_make(D) || !pipeline_make(D, linear) || (made && !img_make(D, &S.cur, fmt, w, h))) {
        S.bad_w = w, S.bad_h = h, S.bad_fmt = fmt;
        LOG("sharpening: %ux%u, format %d: could not be made: XeSS writes the game's image as it is", w, h, fmt);
        return 0;
    }
    if (made)
        LOG("sharpening: %ux%u, XeSS writes format %d for the game's %d (%s)", w, h, fmt, game,
            linear ? "linear light" : "display color");
    S.w = w, S.h = h, S.fmt = fmt, S.game = game, S.linear = linear;
    S.pct = pct < 0 || pct > 100 ? 100 : pct;
    S.cur.used = S.serial + 1;
    out->image = S.cur.img;
    out->imageView = S.cur.view;
    out->format = fmt;
    out->width = w;
    out->height = h;
    out->subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // what it held is not wanted; waits for the last pass to have read it
    bar(D, c, out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    return 1;
}

static void mbar(Dev *D, VkCommandBuffer c, VkPipelineStageFlags from, VkPipelineStageFlags to, VkAccessFlags sa,
                 VkAccessFlags da) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, sa, da};
    D->CmdPipelineBarrier(c, from, to, 0, 1, &b, 0, NULL, 0, NULL);
}

void sh_end(Dev *D, VkCommandBuffer c, const xess_vk_image_view_info *ours, const xess_vk_image_view_info *game) {
    bar(D, c, ours, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_SHADER_READ_BIT);
    VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, ours->imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {VK_NULL_HANDLE, game->imageView, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorBufferInfo bi = {S.b, (VkDeviceSize)S.pct * STEP, 4};
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < 3; i++)
        w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                      NULL,
                                      VK_NULL_HANDLE,
                                      (uint32_t)i,
                                      0,
                                      1,
                                      i == 0   ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                      : i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                               : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                      i < 2 ? &ii[i] : NULL,
                                      i < 2 ? NULL : &bi,
                                      NULL};
    D->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, S.pipe[S.linear]);
    D->CmdPushDescriptorSet(c, VK_PIPELINE_BIND_POINT_COMPUTE, S.pl, 0, 3, w);
    D->CmdDispatch(c, (S.w + 7) / 8, (S.h + 7) / 8, 1);
    // the pass's number, once it has run: what reap() waits for
    uint32_t n = ++S.serial;
    mbar(D, c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    D->CmdUpdateBuffer(c, S.b, MARK, 4, &n);
    mbar(D, c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_ACCESS_HOST_READ_BIT);
}

int sh_refused(void) {
    if (S.fmt != TEN || S.game == TEN)
        return 0;
    S.no10 = 1;
    LOG("sharpening: XeSS would not write a 10-bit image: it gets one in the game's format %d", S.game);
    return 1;
}

void sh_free(Dev *D) {
    if (!S.dev || S.dev != D->h)
        return;
    img_free(D, &S.cur);
    for (int i = 0; i < OLD; i++)
        img_free(D, &S.old[i]);
    for (int i = 0; i < 2; i++)
        if (S.pipe[i])
            FN(DestroyPipeline)(D->h, S.pipe[i], NULL);
    if (S.pl)
        FN(DestroyPipelineLayout)(D->h, S.pl, NULL);
    if (S.dl)
        FN(DestroyDescriptorSetLayout)(D->h, S.dl, NULL);
    if (S.b)
        FN(DestroyBuffer)(D->h, S.b, NULL);
    if (S.bm)
        FN(FreeMemory)(D->h, S.bm, NULL);
    memset(&S, 0, sizeof S);
}
