// The sharpening pass on the real device, with no window and no game: sharpen.c records into command buffers of this
// program's device; where XeSS would write, an image is uploaded into the pass's own, and what reaches the "game's"
// image is read back and checked. Built and run by test_sharpen.py. The limits are the plan's
// (docs/planos/2026-12-25-sharpening.md)
#include "../src/layer/sharpen.c"
#include <math.h>

#define CHECK(x) /* not assert(): abort() raises the desktop's crash notice */                                         \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #x);                                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static VkInstance inst;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cb;
static VkQueryPool queries;
static VkFence fence;
static Dev D;
static Inst I;
static int errors, have_validation, failed;
static double tick_ms;

static VKAPI_ATTR VkBool32 VKAPI_CALL message(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                              VkDebugUtilsMessageTypeFlagsEXT t,
                                              const VkDebugUtilsMessengerCallbackDataEXT *d, void *u) {
    printf("VALIDATION %s\n", d->pMessage);
    errors++;
    return VK_FALSE;
}

static void device(void) {
    uint32_t n = 0;
    vkEnumerateInstanceLayerProperties(&n, NULL);
    VkLayerProperties lp[64];
    n = n > 64 ? 64 : n;
    vkEnumerateInstanceLayerProperties(&n, lp);
    const char *val = "VK_LAYER_KHRONOS_validation", *du = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    for (uint32_t i = 0; i < n; i++)
        have_validation |= !strcmp(lp[i].layerName, val);
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "test_sharpen", 0, NULL, 0, VK_API_VERSION_1_3};
    const VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT vf = {VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, NULL, 1, &sync, 0, NULL};
    VkInstanceCreateInfo ci = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, have_validation ? &vf : NULL, 0, &ai, have_validation, &val, 1, &du};
    CHECK(!vkCreateInstance(&ci, NULL, &inst));
    VkDebugUtilsMessengerCreateInfoEXT mi = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    mi.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    mi.pfnUserCallback = message;
    VkDebugUtilsMessengerEXT m;
    CHECK(!((PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(inst, "vkCreateDebugUtilsMessengerEXT"))(
        inst, &mi, NULL, &m));
    VkPhysicalDevice pd[8], phys = VK_NULL_HANDLE;
    n = 8;
    vkEnumeratePhysicalDevices(inst, &n, pd);
    VkPhysicalDeviceProperties pp;
    for (uint32_t i = 0; i < n && !phys; i++) {
        vkGetPhysicalDeviceProperties(pd[i], &pp);
        if (pp.vendorID == 0x8086)
            phys = pd[i];
    }
    CHECK(phys);
    printf("device: %s\n", pp.deviceName);
    tick_ms = pp.limits.timestampPeriod / 1e6;
    const float one = 1;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &one};
    const char *ext = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    VkPhysicalDeviceFeatures fe = {.shaderStorageImageWriteWithoutFormat = 1};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qi, 0, NULL, 1, &ext, &fe};
    CHECK(!vkCreateDevice(phys, &di, NULL, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    I = (Inst){.h = inst, .gipa = vkGetInstanceProcAddr};
    D = (Dev){.h = dev, .phys = phys, .inst = &I, .gdpa = vkGetDeviceProcAddr};
#define G(f) D.f = (PFN_vk##f)vkGetDeviceProcAddr(dev, "vk" #f)
    G(CreateShaderModule), G(CreateComputePipelines), G(CreateImage), G(CreateImageView), G(CreateBuffer);
    G(BindBufferMemory), G(BindImageMemory), G(MapMemory), G(AllocateMemory), G(GetImageMemoryRequirements);
    G(GetBufferMemoryRequirements), G(CmdBindPipeline), G(CmdDispatch), G(CmdUpdateBuffer), G(CmdPipelineBarrier);
    G(CreateDescriptorSetLayout), G(CreatePipelineLayout), G(CmdCopyImageToBuffer), G(CmdCopyBufferToImage);
    D.CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                  VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    CHECK(!vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(!vkAllocateCommandBuffers(dev, &ca, &cb));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(!vkCreateFence(dev, &fi, NULL, &fence));
    VkQueryPoolCreateInfo qp = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    CHECK(!vkCreateQueryPool(dev, &qp, NULL, &queries));
}

// ---- one size and format: the game's image and the staging ----
typedef struct {
    VkBuffer b;
    VkDeviceMemory m;
    void *p;
} Stage;
static struct {
    int w, h, wide; // wide: 16-bit float, else 8-bit (XeSS then writes 10 bits)
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    Stage up, down;
} T;

static void stage(Stage *s, uint64_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags extra) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    CHECK(!vkCreateBuffer(dev, &bi, NULL, &s->b));
    VkMemoryRequirements rq;
    vkGetBufferMemoryRequirements(dev, s->b, &rq);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int t = dev_memtype(&D, rq.memoryTypeBits, host | extra);
    if (t < 0)
        t = dev_memtype(&D, rq.memoryTypeBits, host);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    CHECK(!vkAllocateMemory(dev, &ai, NULL, &s->m));
    CHECK(!vkBindBufferMemory(dev, s->b, s->m, 0));
    CHECK(!vkMapMemory(dev, s->m, 0, VK_WHOLE_SIZE, 0, &s->p));
}

static VkFormat game_format(void) { return T.wide ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM; }

static void open_size(int w, int h, int wide) {
    T.w = w, T.h = h, T.wide = wide;
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ic.imageType = VK_IMAGE_TYPE_2D;
    ic.format = game_format();
    ic.extent = (VkExtent3D){w, h, 1};
    ic.mipLevels = ic.arrayLayers = 1;
    ic.samples = VK_SAMPLE_COUNT_1_BIT;
    ic.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    CHECK(!vkCreateImage(dev, &ic, NULL, &T.img));
    VkMemoryRequirements rq;
    vkGetImageMemoryRequirements(dev, T.img, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
                               (uint32_t)dev_memtype(&D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(!vkAllocateMemory(dev, &ai, NULL, &T.mem));
    CHECK(!vkBindImageMemory(dev, T.img, T.mem, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                NULL,
                                0,
                                T.img,
                                VK_IMAGE_VIEW_TYPE_2D,
                                game_format(),
                                {0},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    CHECK(!vkCreateImageView(dev, &vi, NULL, &T.view));
    size_t bytes = (size_t)w * h * (wide ? 8 : 4);
    stage(&T.up, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0);
    stage(&T.down, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
}

static void close_size(void) {
    vkDeviceWaitIdle(dev);
    sh_free(&D);
    vkDestroyImageView(dev, T.view, NULL);
    vkDestroyImage(dev, T.img, NULL);
    vkFreeMemory(dev, T.mem, NULL);
    vkDestroyBuffer(dev, T.up.b, NULL), vkFreeMemory(dev, T.up.m, NULL);
    vkDestroyBuffer(dev, T.down.b, NULL), vkFreeMemory(dev, T.down.m, NULL);
}

// one frame at this strength over what is in T.up: what reached the game's image is left in T.down. The pass's ms
static double frame(int pct) {
    g_sharpness = pct;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(!vkBeginCommandBuffer(cb, &bi));
    xess_vk_image_view_info game = {.imageView = T.view,
                                    .image = T.img,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                                    .format = game_format(),
                                    .width = T.w,
                                    .height = T.h};
    xess_vk_image_view_info ours = game;
    bar(&D, cb, &game, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_MEMORY_WRITE_BIT);
    CHECK(sh_begin(&D, cb, &ours, T.w, T.h));
    CHECK(ours.format == (T.wide ? game_format() : TEN));
    VkBufferImageCopy all = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {T.w, T.h, 1}};
    vkCmdCopyBufferToImage(cb, T.up.b, ours.image, VK_IMAGE_LAYOUT_GENERAL, 1, &all); // XeSS' place
    vkCmdResetQueryPool(cb, queries, 0, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
    sh_end(&D, cb, &ours, &game);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
    bar(&D, cb, &game, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT);
    vkCmdCopyImageToBuffer(cb, T.img, VK_IMAGE_LAYOUT_GENERAL, T.down.b, 1, &all);
    mbar(&D, cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
         VK_ACCESS_HOST_READ_BIT);
    CHECK(!vkEndCommandBuffer(cb));
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    CHECK(!vkQueueSubmit(queue, 1, &si, fence));
    CHECK(!vkWaitForFences(dev, 1, &fence, VK_TRUE, 3000000000ull));
    CHECK(!vkResetFences(dev, 1, &fence));
    uint64_t ts[2];
    CHECK(!vkGetQueryPoolResults(dev, queries, 0, 2, sizeof ts, ts, 8,
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    return (ts[1] - ts[0]) * tick_ms;
}

// ---- the image ----
static uint32_t rnd(void) {
    static uint32_t s = 1;
    s ^= s << 13, s ^= s >> 17, s ^= s << 5;
    return s;
}
static float level(void) { // 0, or 0.05 to 1: none so dark that a 16-bit float at 0.25 times loses digits
    uint32_t r = rnd() % 16;
    return r == 0 ? 0 : r == 1 ? 1 : 0.05f + 0.95f * (rnd() % 1000) / 999.0f;
}
// 32x32 tiles: flat (black, white and pure colors among them), a hard edge, grain, soft gradient, thin lines and dots.
// 4 floats a pixel in 0..1
static void picture(float *img) {
    int tiles = (T.w + 31) / 32;
    float(*c)[2][3] = malloc(sizeof *c * tiles);
    for (int y = 0; y < T.h; y++) {
        if (y % 32 == 0)
            for (int t = 0; t < tiles; t++)
                for (int k = 0; k < 6; k++)
                    c[t][k / 3][k % 3] = level();
        for (int x = 0; x < T.w; x++) {
            int t = x / 32, kind = (t + y / 32) % 6, u = x % 32, v = y % 32;
            float *p = img + 4 * ((size_t)y * T.w + x), grain = (int)(rnd() % 21) / 200.0f - 0.05f;
            for (int k = 0; k < 3; k++) {
                float a = c[t][0][k], b = c[t][1][k];
                p[k] = kind == 0   ? a
                       : kind == 1 ? (u + v / 2 < 24 ? a : b)
                       : kind == 2 ? fminf(1, fmaxf(0.05f, a + grain))
                       : kind == 3 ? 0.05f + 0.9f * (a * (31 - u) + b * u) / 31
                       : kind == 4 ? (u % 5 == 0 ? a : b)
                                   : (u % 9 == 4 && v % 9 == 4 ? a : b);
            }
            p[3] = (rnd() & 3) / 3.0f;
        }
    }
    free(c);
}

// the picture into T.up as the pass's image holds it; in: what the shader then reads. In 16 bits the values are linear
// light up to 3 (the picture squared), times scale
static void upload(const float *img, float *in, float scale) {
    size_t n = (size_t)T.w * T.h;
    for (size_t i = 0; i < n; i++) {
        const float *p = img + 4 * i;
        if (T.wide) {
            _Float16 *o = (_Float16 *)T.up.p + 4 * i;
            for (int k = 0; k < 4; k++) {
                o[k] = (_Float16)(k < 3 ? (_Float16)(3 * p[k] * p[k]) * scale : p[k]);
                in[4 * i + k] = o[k];
            }
        } else { // 8-bit levels in 10 bits, as if XeSS had those
            uint32_t v = 0;
            for (int k = 0; k < 4; k++) {
                uint32_t q = k < 3 ? (uint32_t)lroundf(lroundf(p[k] * 255) * 1023 / 255.0f)
                                   : (uint32_t)lroundf(p[k] * 3);
                v |= q << (10 * k);
                in[4 * i + k] = q / (k < 3 ? 1023.0f : 3.0f);
            }
            ((uint32_t *)T.up.p)[i] = v;
        }
    }
}

// what reached the game's image, as floats
static void download(float *out) {
    size_t n = (size_t)T.w * T.h * 4;
    for (size_t i = 0; i < n; i++)
        out[i] = T.wide ? (float)((const _Float16 *)T.down.p)[i] : ((const uint8_t *)T.down.p)[i] / 255.0f;
}

// ---- sharpen.comp on the CPU ----
static void cpu(const float *in, float *out, int pct, int denoise) {
    int w = T.w, h = T.h, linear = T.wide;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const float *px = in + 4 * ((size_t)y * w + x);
            const int at[5][2] = {{x, y - 1}, {x - 1, y}, {x, y}, {x + 1, y}, {x, y + 1}};
            float t[5][3], luma[5];
            for (int j = 0; j < 5; j++) {
                int sx = at[j][0] < 0 ? 0 : at[j][0] >= w ? w - 1 : at[j][0];
                int sy = at[j][1] < 0 ? 0 : at[j][1] >= h ? h - 1 : at[j][1];
                for (int k = 0; k < 3; k++) {
                    float v = in[4 * ((size_t)sy * w + sx) + k];
                    t[j][k] = linear ? sqrtf(fmaxf(v, 0)) : v;
                }
                luma[j] = 0.5f * t[j][0] + t[j][1] + 0.5f * t[j][2];
            }
            const float *b = t[0], *d = t[1], *e = t[2], *f = t[3], *hh = t[4];
            float l = -1;
            for (int k = 0; k < 3; k++) {
                float mn = fminf(fminf(b[k], d[k]), fminf(f[k], hh[k]));
                float mx = fmaxf(fmaxf(b[k], d[k]), fmaxf(f[k], hh[k]));
                l = fmaxf(l, -(mx > 0 ? mn / (4 * mx) : 1));
                if (!linear) // the ceiling
                    l = fmaxf(l, mn < 1 ? (1 - mx) / (4 * mn - 4) : -1);
            }
            float lobe = fmaxf(-(0.25f - 1.0f / 16), fminf(l, 0)) * (pct / 100.0f);
            if (denoise) {
                float big = luma[0], small = luma[0];
                for (int j = 1; j < 5; j++)
                    big = fmaxf(big, luma[j]), small = fminf(small, luma[j]);
                float nz = big > small ? fminf(fabsf(0.25f * (luma[0] + luma[1] + luma[3] + luma[4]) - luma[2]) /
                                                   (big - small),
                                               1)
                                       : 0;
                lobe *= 1 - 0.5f * nz;
            }
            float *o = out + 4 * ((size_t)y * w + x);
            for (int k = 0; k < 3; k++) {
                float delta =
                    lobe * ((b[k] - e[k]) + (d[k] - e[k]) + (f[k] - e[k]) + (hh[k] - e[k])) / (4 * lobe + 1);
                if (linear) {
                    delta = fmaxf(delta, -e[k]);
                    delta *= 2 * e[k] + delta;
                }
                o[k] = px[k] + delta;
                if (!linear)
                    o[k] = fminf(1, fmaxf(0, o[k]));
            }
            o[3] = px[3];
        }
}

// ---- the measures ----
static void verdict(const char *what, double value, double limit, const char *unit) {
    int ok = value <= limit;
    printf("%s %s: %.4g %s (limit %g)\n", ok ? "PASS" : "FAIL", what, value, unit, limit);
    failed += !ok;
}
static int by_value(const void *a, const void *b) { return *(const double *)a < *(const double *)b ? -1 : 1; }

static void times(void) {
    static const int size[][2] = {{1920, 1080}, {2560, 1440}, {3840, 2160}};
    for (int s = 0; s < 3; s++)
        for (int wide = 0; wide < 2; wide++)
            for (int denoise = 1; denoise >= 0; denoise--) {
                s_denoise = denoise;
                open_size(size[s][0], size[s][1], wide);
                float *img = malloc((size_t)T.w * T.h * 16), *in = malloc((size_t)T.w * T.h * 16);
                picture(img);
                upload(img, in, 1);
                double ms[99];
                for (int i = 0; i < 10; i++)
                    frame(100);
                for (int i = 0; i < 99; i++)
                    ms[i] = frame(100);
                qsort(ms, 99, sizeof *ms, by_value);
                VkMemoryRequirements rq;
                vkGetImageMemoryRequirements(dev, S.cur.img, &rq);
                double mib = rq.size / 1048576.0;
                char what[120];
                snprintf(what, sizeof what, "pass time %dx%d %d-bit, noise detection %s", T.w, T.h, wide ? 16 : 8,
                         denoise ? "on" : "off");
                if (T.h == 1440) {
                    verdict(what, ms[49], wide ? 0.25 : 0.15, "ms (median of 99)");
                    snprintf(what, sizeof what, "memory %dx%d %d-bit", T.w, T.h, wide ? 16 : 8);
                    if (denoise)
                        verdict(what, mib, wide ? 30 : 15, "MiB");
                } else
                    printf("     %s: %.4g ms (median of 99), image %.1f MiB (no limit in the plan)\n", what, ms[49],
                           mib);
                free(img), free(in);
                close_size();
            }
    s_denoise = 1;
}

// relative to the value, but never to less than the pixel had going in, nor than 0.001 (a result near 0 has no
// relative error worth the name)
static double apart(float a, float b, float in) {
    return fabs(a - b) / fmax(fmax(fabs(b), fabs(in)), 1e-3);
}

static void image(int wide) {
    // (sides that are no multiple of the workgroup's)
    open_size(1283, 721, wide);
    size_t n = (size_t)T.w * T.h * 4;
    float *img = malloc(n * 4), *in = malloc(n * 4), *out = malloc(n * 4), *ref = malloc(n * 4), *one = malloc(n * 4);
    picture(img);
    static const int pct[] = {25, 50, 100};
    for (int denoise = 1; denoise >= 0; denoise--) {
        s_denoise = denoise;
        sh_free(&D); // (the pipeline has the option built in)
        upload(img, in, 1);
        double worst = 0;
        size_t flat = 0, changed = 0, sharpened = 0;
        for (int s = 0; s < 3; s++) {
            frame(pct[s]);
            download(out);
            cpu(in, ref, pct[s], denoise);
            for (int y = 0; y < T.h; y++)
                for (int x = 0; x < T.w; x++) {
                    size_t i = 4 * ((size_t)y * T.w + x);
                    int is_flat = 1;
                    const int at[4] = {y ? -T.w : 0, x ? -1 : 0, x < T.w - 1 ? 1 : 0, y < T.h - 1 ? T.w : 0};
                    for (int j = 0; j < 4; j++)
                        is_flat &= !memcmp(in + i, in + i + 4 * at[j], 12);
                    flat += is_flat;
                    for (int k = 0; k < 4; k++) {
                        double e = wide ? 100 * apart(out[i + k], ref[i + k], in[i + k])
                                        : fabs(out[i + k] * 255.0 - lround(ref[i + k] * 255.0));
                        worst = fmax(worst, e);
                        // as it came in: the 16-bit value itself, or the 8-bit level the 10 bits stand for
                        float was = wide ? in[i + k] : lround(in[i + k] * 255.0) / 255.0f;
                        if (k < 3 && is_flat && out[i + k] != was)
                            changed++;
                        if (k < 3 && fabsf(out[i + k] - was) > 0.02f)
                            sharpened++;
                    }
                }
        }
        char what[120];
        snprintf(what, sizeof what, "shader against the CPU, %d-bit, noise detection %s", wide ? 16 : 8,
                 denoise ? "on" : "off");
        verdict(what, worst, wide ? 0.5 : 1.0, wide ? "% (worst)" : "levels of 255 (worst)");
        snprintf(what, sizeof what, "flat areas at 25, 50 and 100%%, %d-bit, noise detection %s: values changed",
                 wide ? 16 : 8, denoise ? "on" : "off");
        verdict(what, (double)changed, 0, "");
        CHECK(flat > n / 100 && sharpened > n / 100); // (the picture tests something: flat areas, and edges that move)
    }
    s_denoise = 1;
    sh_free(&D);
    if (wide) {
        upload(img, in, 1);
        frame(100);
        download(one);
        static const float scale[] = {0.25f, 4};
        for (int s = 0; s < 2; s++) {
            upload(img, out, scale[s]);
            frame(100);
            download(out);
            double worst = 0;
            for (size_t i = 0; i < n; i++)
                if (i % 4 < 3)
                    worst = fmax(worst, 100 * apart(out[i] / scale[s], one[i], in[i]));
            char what[120];
            snprintf(what, sizeof what, "HDR at %g times the brightness, against 1 time", scale[s]);
            verdict(what, worst, 1.0, "% (worst)");
        }
    }
    free(img), free(in), free(out), free(ref), free(one);
    close_size();
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    device();
    image(0);
    image(1);
    times();
    if (have_validation)
        verdict("Vulkan validation messages (with synchronization validation)", errors, 0, "");
    else
        printf("NOT CHECKED Vulkan validation: the layer is not installed (set VK_LAYER_PATH if it is elsewhere)\n");
    printf("%s: %d over the limit\n", failed ? "FAIL" : "ALL OK", failed);
    return failed != 0;
}
