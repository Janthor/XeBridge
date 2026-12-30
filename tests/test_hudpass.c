// The HUD-less pass on the real device, with no window and no game: hudpass.c
// records into command buffers of this program's device, over images it
// uploads, and what comes back is checked against the same math on the CPU
// (hm_pixel). Also times it. Built and run by test_hudpass.py
#include "../src/layer/hudpass.c"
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
static Dev D;
static Inst I;
static VkFence fences[FG_SLOTS];
static int errors;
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
    int have = 0;
    for (uint32_t i = 0; i < n; i++)
        have |= !strcmp(lp[i].layerName, val);
    printf("validation layer: %s\n", have ? "on" : "NOT FOUND");
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "test_hudpass", 0, NULL, 0, VK_API_VERSION_1_3};
    const VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT vf = {VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, NULL, 1, &sync, 0, NULL};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, have ? &vf : NULL, 0, &ai, have, &val, 1, &du};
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
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qi, 0, NULL, 1, &ext, NULL};
    CHECK(!vkCreateDevice(phys, &di, NULL, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
    I = (Inst){.h = inst, .gipa = vkGetInstanceProcAddr};
    D = (Dev){.h = dev, .phys = phys, .inst = &I, .gdpa = vkGetDeviceProcAddr};
#define G(f) D.f = (PFN_vk##f)vkGetDeviceProcAddr(dev, "vk" #f)
    G(CreateShaderModule), G(CreateComputePipelines), G(CreateImage), G(CreateImageView), G(CreateBuffer);
    G(BindBufferMemory), G(MapMemory), G(CmdBindPipeline), G(CmdDispatch), G(CmdUpdateBuffer), G(CmdCopyBuffer);
    G(CmdPipelineBarrier), G(CreateDescriptorSetLayout), G(CreatePipelineLayout), G(CmdPushConstants);
    G(CmdCopyImage), G(CmdCopyImageToBuffer), G(CmdCopyBufferToImage), G(GetBufferMemoryRequirements);
    G(AllocateMemory), G(GetFenceStatus), G(GetImageMemoryRequirements), G(BindImageMemory);
    D.CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                  VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool pool;
    CHECK(!vkCreateCommandPool(dev, &pi, NULL, &pool));
    VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(!vkAllocateCommandBuffers(dev, &ca, &cb));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
    for (int s = 0; s < FG_SLOTS; s++)
        CHECK(!vkCreateFence(dev, &fi, NULL, &fences[s]));
    VkQueryPoolCreateInfo qp = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    CHECK(!vkCreateQueryPool(dev, &qp, NULL, &queries));
}

// ---- a size's images and staging ----
static struct {
    uint32_t w, h;
    uint32_t sbpp; // bytes of a scene pixel
    VkImage hud[FG_SLOTS], back[FG_SLOTS];
    VkDeviceMemory mem[FG_SLOTS * 2];
    Buf up, down; // scene then final; what was left in hud[slot] then back[slot]
} T;

static void images(uint32_t w, uint32_t h, VkFormat fmt, VkFormat of) {
    T.w = w, T.h = h;
    T.sbpp = of == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    VkImage *all[] = {&T.hud[0], &T.back[0], &T.hud[1], &T.back[1]};
    for (int i = 0; i < FG_SLOTS * 2; i++) {
        VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = fmt;
        ic.extent = (VkExtent3D){w, h, 1};
        ic.mipLevels = ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        CHECK(!vkCreateImage(dev, &ic, NULL, all[i]));
        VkMemoryRequirements rq;
        vkGetImageMemoryRequirements(dev, *all[i], &rq);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size,
                                   (uint32_t)dev_memtype(&D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        CHECK(!vkAllocateMemory(dev, &ai, NULL, &T.mem[i]));
        CHECK(!vkBindImageMemory(dev, *all[i], T.mem[i], 0));
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    CHECK(buf_make(&D, &T.up, (uint64_t)w * h * (T.sbpp + 4), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, host));
    CHECK(buf_make(&D, &T.down, (uint64_t)w * h * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                   host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, host));
}

static void images_free(void) {
    vkDeviceWaitIdle(dev);
    hp_free(&D);
    for (int s = 0; s < FG_SLOTS; s++)
        vkDestroyImage(dev, T.hud[s], NULL), vkDestroyImage(dev, T.back[s], NULL);
    for (int i = 0; i < FG_SLOTS * 2; i++)
        vkFreeMemory(dev, T.mem[i], NULL);
    vkDestroyBuffer(dev, T.up.b, NULL), vkFreeMemory(dev, T.up.m, NULL);
    vkDestroyBuffer(dev, T.down.b, NULL), vkFreeMemory(dev, T.down.m, NULL);
}

static int g_changed; // what hp_record said of the last frame

// one present: the scene and the final image go into a slot's images, the pass
// runs, both come back. ms: the pass's time
static double frame(const void *scene, const uint32_t *final, const uint32_t **hud, const uint32_t **back) {
    static uint32_t n;
    uint32_t slot = n++ % FG_SLOTS;
    size_t px = (size_t)T.w * T.h;
    CHECK(!vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 3000000000ull));
    memcpy(T.up.p, scene, px * T.sbpp);
    memcpy((char *)T.up.p + px * T.sbpp, final, px * 4);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VkImage img[2] = {T.hud[slot], T.back[slot]}, into = hp_scene(slot) ? hp_scene(slot) : T.hud[slot];
    VkImage up[2] = {into, T.back[slot]};
    VkBufferImageCopy rg = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {T.w, T.h, 1}};
    for (int i = 0; i < 2; i++) {
        ibar(&D, cb, up[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        rg.bufferOffset = (uint64_t)i * px * T.sbpp;
        vkCmdCopyBufferToImage(cb, T.up.b, up[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    }
    for (int i = 0; i < 2; i++) // (ALL_COMMANDS on both sides, after the upload:
                                // as fg_capture leaves them)
        ibar(&D, cb, up[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdResetQueryPool(cb, queries, 0, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
    int composed = hp_record(&D, cb, slot, fences, 1, &g_changed);
    CHECK(composed == (P.made && P.t.valid && P.net.composed));
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
    for (int i = 0; i < 2; i++) {
        ibar(&D, cb, img[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rg.bufferOffset = (uint64_t)i * px * 4;
        vkCmdCopyImageToBuffer(cb, img[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, T.down.b, 1, &rg);
    }
    mbar(&D, cb);
    vkEndCommandBuffer(cb);
    vkResetFences(dev, 1, &fences[slot]);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    CHECK(!vkQueueSubmit(queue, 1, &si, fences[slot]));
    CHECK(!vkWaitForFences(dev, 1, &fences[slot], VK_TRUE, 3000000000ull));
    uint64_t ts[2];
    CHECK(!vkGetQueryPoolResults(dev, queries, 0, 2, sizeof ts, ts, 8,
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    *hud = T.down.p;
    *back = (const uint32_t *)T.down.p + px;
    return (ts[1] - ts[0]) * tick_ms;
}

// presents until T is found, then no more samples, so that the table under test
// stays the one that was uploaded
static int learn_it(const void *scene, const uint32_t *final) {
    const uint32_t *h, *b;
    double t0 = now_ms();
    int found = 0;
    while (!found) {
        if (now_ms() - t0 > 10000)
            return 0;
        frame(scene, final, &h, &b);
        if (!P.t.valid) // never the scene as it is
            CHECK(!memcmp(h, final, (size_t)T.w * T.h * 4));
        usleep(20000);
        pthread_mutex_lock(&P.mu);
        found = P.t.valid && P.sample_at == S_FREE;
        if (found)
            P.next = 1e300;
        pthread_mutex_unlock(&P.mu);
    }
    for (int i = 0; i < 2; i++) // a frame to count with T, and the composed image from the next
        frame(scene, final, &h, &b);
    CHECK(P.net.composed);
    return 1;
}

static int by_value(const void *a, const void *b) { return *(const double *)a < *(const double *)b ? -1 : 1; }
static double median(const void *scene, const uint32_t *final) {
    const uint32_t *hud, *back;
    double ms[99];
    for (int i = 0; i < 99; i++)
        ms[i] = frame(scene, final, &hud, &back);
    qsort(ms, 99, sizeof *ms, by_value);
    return ms[49];
}

// what hud.comp should have composed, and how many pixels it marked
static size_t expect(const uint32_t *scene, const uint32_t *final, uint32_t *out) {
    size_t marked = 0;
    int w = T.w, h = T.h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx = x - P.t.dx, sy = y - P.t.dy;
            uint32_t f = final[(size_t)y * w + x], o;
            int m = sx >= 0 && sy >= 0 && sx < w && sy < h && hm_pixel(&P.t, scene[(size_t)sy * w + sx], f, &o) &&
                    !hm_sharpened(&P.t, scene, w, sx, sy, w, h, f, o);
            out[(size_t)y * w + x] = m ? o : f;
            marked += m;
        }
    return marked;
}

static uint32_t rnd(void) {
    static uint32_t s = 1;
    s ^= s << 13, s ^= s >> 17, s ^= s << 5;
    return s;
}
static void scene_make(uint32_t *img, int w, int h) {
    uint32_t big[3][256] = {{0}}, block[3] = {0};
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (x % 16 == 0 && y % 16 == 0)
                for (int c = 0; c < 3; c++)
                    big[c][x / 16 % 256] = rnd() % 176;
            if (x % 3 == 0)
                for (int c = 0; c < 3; c++)
                    block[c] = rnd() % 80;
            uint32_t v = 0xff000000u;
            for (int c = 0; c < 3; c++)
                v |= (big[c][x / 16 % 256] + block[c]) << (8 * c);
            img[(size_t)y * w + x] = v;
        }
}
// channels swapped, moved, curved, and interface over about 5%
static void final_make(const uint32_t *scene, uint32_t *final, int w, int h, int dx, int dy) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int sx = x - dx, sy = y - dy;
            sx = sx < 0 ? 0 : sx >= w ? w - 1 : sx;
            sy = sy < 0 ? 0 : sy >= h ? h - 1 : sy;
            uint32_t a = scene[(size_t)sy * w + sx], v = 0xff000000u;
            const int perm[3] = {2, 1, 0};
            for (int c = 0; c < 3; c++)
                v |= (uint32_t)(255 * pow((a >> (8 * perm[c]) & 255) / 255.0, c == 1 ? 1.3 : 1.18) + 0.5) << (8 * c);
            if (x > w / 20 && x < w / 20 + w / 4 && y > h / 20 && y < h / 20 + h / 5)
                v = 0xff30e0f0u;
            final[(size_t)y * w + x] = v;
        }
}

static void made_up(uint32_t w, uint32_t h, VkFormat fmt) {
    size_t px = (size_t)w * h, bytes = px * 4;
    uint32_t *scene = malloc(bytes), *final = malloc(bytes), *other = malloc(bytes), *want = malloc(bytes);
    scene_make(scene, w, h);
    final_make(scene, final, w, h, -4, -3);
    scene_make(other, w,
               h); // a final image with nothing of the scene: far over 15% marked
    images(w, h, fmt, fmt);
    CHECK(!hp_can(&D, 0, w, h, 0, 0, fmt) && !strcmp(P.why, "upscale is not the screen size"));
    CHECK(!hp_can(&D, 0, w, h, 1, VK_FORMAT_A2B10G10R10_UNORM_PACK32, fmt) &&
          !strcmp(P.why, "scene format not supported"));
    CHECK(!hp_can(&D, 0, w, h, 1, fmt, VK_FORMAT_A2B10G10R10_UNORM_PACK32) &&
          !strcmp(P.why, "screen format not supported"));
    CHECK(hp_can(&D, 0, w, h, 1, fmt, fmt) && !P.why);
    hp_make(&D, fmt, fmt, w, h, T.hud, T.back);
    CHECK(P.made);
    CHECK(learn_it(scene, final));
    CHECK(P.t.dx == -4 && P.t.dy == -3 && P.t.perm[0] == 2 && P.t.perm[2] == 0);
    const uint32_t *hud, *back;
    size_t marked = expect(scene, final, want);
    CHECK(marked > px / 25 && marked < px / 10);
    for (int i = 0; i < 8; i++) {
        frame(scene, final, &hud, &back);
        CHECK(!memcmp(hud, want, bytes) && !memcmp(back, final, bytes));
    }
    double composed = median(scene, final);
    double net = median(scene, other); // (all of these but the first have the net up)
    for (int i = 0; i < 9; i++)
        frame(scene, final, &hud, &back);
    CHECK(!memcmp(hud, want, bytes) && P.net.composed);

    // the net: what the GPU counted decides from the next frame on, which is marked, and so is the way back
    frame(scene, other, &hud, &back);
    CHECK(!g_changed && memcmp(hud, other, bytes));
    for (int i = 0; i < 8; i++) {
        frame(scene, final, &hud, &back);
        CHECK(g_changed == !i && !memcmp(hud, final, bytes) && !memcmp(back, final, bytes));
    }
    frame(scene, final, &hud, &back);
    CHECK(g_changed && !memcmp(hud, want, bytes));

    g_test_hud_net = 1; // forced: 8 frames each way, every change marked once
    int whole = 0, changes = 0, was = 0;
    for (int i = 0; i < 32; i++) {
        frame(scene, final, &hud, &back);
        int now = !memcmp(hud, final, bytes);
        CHECK(now || !memcmp(hud, want, bytes));
        CHECK(g_changed == (now != was));
        whole += now, changes += g_changed, was = now;
    }
    CHECK(whole == 16 && changes >= 3);
    g_test_hud_net = 0;
    frame(scene, final, &hud, &back);
    CHECK(!memcmp(hud, want, bytes));
    g_test_hud_show = 1;
    frame(scene, final, &hud, &back);
    CHECK(!memcmp(hud, want, bytes) && !memcmp(back, want, bytes));
    g_test_hud_show = 0;
    printf("%ux%u format %d: %zu pixels marked, same as the CPU; net, forced net "
           "and shown image right; pass %.3f ms, "
           "with the net up %.3f ms (medians)\n",
           w, h, fmt, marked, composed, net);
    images_free();
    free(scene), free(final), free(other), free(want);
}

// a float scene: B10G11R11 or half floats, an 8-bit final image made of it as Longshot does (squared, then sRGB), then
// sharpened, with interface over about 5%
static double value_of(uint32_t c) { return c >> 6 ? ldexp(1 + (c & 63) / 64.0, (int)(c >> 6) - 15) : ldexp(c, -20); }
static void float_up(uint32_t w, uint32_t h, VkFormat of, VkFormat fmt) {
    size_t px = (size_t)w * h, bytes = px * 4;
    uint32_t *words = malloc(bytes), *final = malloc(bytes), *plain = malloc(bytes), *want = malloc(bytes),
             *other = malloc(bytes);
    uint16_t *half = malloc(px * 8);
    uint32_t pal[48], fine[3] = {0}, big[3][256] = {{0}};
    for (int i = 0; i < 48; i++)
        pal[i] = (10 << 6) + i * ((15 << 6) - (10 << 6)) / 47 / 2 * 2;
    for (int y = 0; y < (int)h; y++)
        for (int x = 0; x < (int)w; x++) {
            if (x % 16 == 0 && y % 16 == 0)
                for (int c = 0; c < 3; c++)
                    big[c][x / 16 % 256] = rnd() % 36;
            if (x % 3 == 0)
                for (int c = 0; c < 3; c++)
                    fine[c] = rnd() % 12;
            size_t q = (size_t)y * w + x;
            uint32_t code[3], v = 0xff000000u;
            for (int c = 0; c < 3; c++) {
                code[c] = pal[big[c][x / 16 % 256] + fine[c]];
                double s = value_of(code[c]) * value_of(code[c]);
                s = s > 1 ? 1 : s;
                s = s <= 0.0031308 ? s * 12.92 : 1.055 * pow(s, 1 / 2.4) - 0.055;
                v |= (uint32_t)(255 * s + 0.5) << (8 * (2 - c)); // BGRA in memory
                // (the bits under the code must not change what the pass reads, but for blue's lowest of the code)
                half[q * 4 + c] = (uint16_t)(code[c] << 4 | (rnd() & 15));
            }
            half[q * 4 + 3] = 0x3c00;
            words[q] = code[0] | code[1] << 11 | (code[2] >> 1) << 22;
            plain[q] = v;
        }
    memcpy(final, plain, bytes);
    for (int y = 1; y < (int)h - 1; y++)
        for (int x = 1; x < (int)w - 1; x++) {
            size_t q = (size_t)y * w + x;
            uint32_t v = 0xff000000u;
            for (int c = 0; c < 3; c++) {
                int at = plain[q] >> (8 * c) & 255, around = 0;
                const size_t k[4] = {q - 1, q + 1, q - w, q + w};
                for (int i = 0; i < 4; i++)
                    around += plain[k[i]] >> (8 * c) & 255;
                int o = (int)floor(at + 0.015 * (4 * at - around) + 0.5);
                v |= (uint32_t)(o < 0 ? 0 : o > 255 ? 255 : o) << (8 * c);
            }
            final[q] = v;
        }
    for (int y = h / 20; y < (int)h / 4; y++)
        for (int x = w / 20; x < (int)w * 3 / 10; x++)
            final[(size_t)y * w + x] = 0xff30e0f0u;
    for (size_t i = 0; i < px; i++)
        other[i] = final[i] ^ 0xffffff;
    const void *scene = of == VK_FORMAT_R16G16B16A16_SFLOAT ? (void *)half : (void *)words;
    images(w, h, fmt, of);
    CHECK(hp_can(&D, 0, w, h, 1, of, fmt));
    hp_make(&D, fmt, of, w, h, T.hud, T.back);
    CHECK(P.made && P.flt && hp_scene(0) && hp_scene(1));
    CHECK(learn_it(scene, final));
    CHECK(!P.t.dx && !P.t.dy && P.t.flt && P.t.perm[0] == 2 && P.t.perm[2] == 0);
    const uint32_t *hud, *back;
    size_t marked = expect(words, final, want), strict = 0;
    for (size_t i = 0; i < px; i++) {
        uint32_t o;
        strict += hm_pixel(&P.t, words[i], final[i], &o);
    }
    CHECK(marked > px / 25 && marked < px / 10 && strict > marked + px / 200);
    for (int i = 0; i < 8; i++) {
        frame(scene, final, &hud, &back);
        CHECK(!memcmp(hud, want, bytes) && !memcmp(back, final, bytes));
    }
    double composed = median(scene, final);
    double net = median(scene, other); // (every pixel off T: the contrast is read for all of them)
    CHECK(P.net.net == 1);
    printf("%ux%u scene format %d, final %d: %zu pixels marked (%zu without the tolerance), same as the CPU; pass "
           "%.3f ms, with the net up %.3f ms (medians)\n",
           w, h, of, fmt, marked, strict, composed, net);
    images_free();
    free(words), free(final), free(plain), free(want), free(other), free(half);
}

// dumped frames: the live path over them, checked against the CPU
static uint32_t *load(const char *dir, int id, const char *what, uint32_t w, uint32_t h, uint32_t pitch) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%d_%s.raw", dir, id, what);
    FILE *f = fopen(path, "rb");
    CHECK(f);
    uint32_t *img = malloc((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++)
        CHECK(!fseek(f, (long)y * pitch, SEEK_SET) && fread(img + (size_t)y * w, 4, w, f) == w);
    fclose(f);
    return img;
}
static void dumped(const char *dir) {
    char path[1024], line[512];
    snprintf(path, sizeof path, "%s/meta.txt", dir);
    FILE *f = fopen(path, "r");
    CHECK(f);
    int id[16], n = 0, w = 0, h = 0, hf = 0, hp, bf = 0, bp;
    uint32_t *scene[16], *final[16];
    while (n < 16 && fgets(line, sizeof line, f)) {
        const char *rest = strstr(line, "width="); // (hudless-probe's dumps have two more fields before it)
        if (sscanf(line, "id=%d", &id[n]) != 1 || !rest ||
            sscanf(rest, "width=%d height=%d hudless_format=%d hudless_pitch=%d back_format=%d back_pitch=%d", &w, &h,
                   &hf, &hp, &bf, &bp) != 6)
            break;
        scene[n] = load(dir, id[n], "hudless", w, h, hp);
        final[n] = load(dir, id[n], "back", w, h, bp);
        n++;
    }
    fclose(f);
    CHECK(n);
    VkFormat of = hf == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? (VkFormat)hf : (VkFormat)bf;
    images(w, h, (VkFormat)bf, of);
    hp_make(&D, (VkFormat)bf, of, w, h, T.hud, T.back);
    CHECK(P.made);
    if (!learn_it(scene[0], final[0])) {
        printf("%s: no T from this scene alone, not tested\n", dir);
        for (int k = 0; k < n; k++)
            free(scene[k]), free(final[k]);
        images_free();
        return;
    }
    uint32_t *want = malloc((size_t)w * h * 4);
    printf("%s:", dir);
    for (int k = 0; k < n; k++) {
        const uint32_t *hud, *back;
        size_t marked = expect(scene[k], final[k], want);
        double ms = frame(scene[k], final[k], &hud, &back);
        CHECK(!memcmp(hud, want, (size_t)w * h * 4));
        printf(" %.3f%% %.2fms", 100.0 * marked / ((double)w * h), ms);
    }
    double composed = median(scene[0], final[0]);
    for (size_t i = 0; i < (size_t)w * h; i++) // (the same image inverted: all of it off T, as compressible as it
                                               // was)
        want[i] = final[0][i] ^ 0xffffff;
    double net = median(scene[0], want);
    CHECK(P.net.net == 1);
    printf("\nmedians: composed %.3f ms, with the net up %.3f ms\n", composed, net);
    for (int k = 0; k < n; k++)
        free(scene[k]), free(final[k]);
    free(want);
    images_free();
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    device();
    made_up(1283, 721, VK_FORMAT_R8G8B8A8_UNORM); // (sides that are no multiple
                                                  // of the workgroup's)
    made_up(2560, 1440, VK_FORMAT_B8G8R8A8_UNORM);
    float_up(1283, 721, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM);
    float_up(2560, 1440, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_B8G8R8A8_UNORM);
    for (int i = 1; i < argc; i++)
        dumped(argv[i]);
    ((PFN_vkDestroyPipeline)vkGetDeviceProcAddr(dev, "vkDestroyPipeline"))(dev, P.pipe, NULL);
    vkDestroyPipelineLayout(dev, P.pl, NULL);
    vkDestroyDescriptorSetLayout(dev, P.dl, NULL);
    printf("validation messages: %d\n", errors);
    CHECK(!errors);
    printf("ALL OK\n");
    return 0;
}
