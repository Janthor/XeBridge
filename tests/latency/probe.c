// VK_LAYER_XESSB_latprobe: for every present of the latency app's swapchain, records when vkQueuePresentKHR was called
// and when the image reached the screen (VK_EXT_present_timing), or that it was discarded; with LATPROBE_READ=1, also what
// the image shows at the mark and at the frame number (mark.h), as raw means of 0 to 255. It sits next to the driver,
// below the bridge, so it sees the generated frames too. It only follows the instance named "xessb_latency_app": the
// instances of the Wine side, which also load it, pass through.
//
// LATPROBE_OUT=file.csv: one line per present, written when the swapchain is destroyed; file.csv.meta: key=value.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "mark.h"

#define APP_NAME "xessb_latency_app"
#define SAY(...) (fprintf(stderr, "latprobe: " __VA_ARGS__), fputc('\n', stderr))
#define STAGE VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT // the only on-screen stage Mesa has on Wayland
#define REC_MAX (1u << 19) // shortcut: about 10 min at 800 presents/s; past that presents are only counted

typedef struct {
    uint64_t call, ret;  // CLOCK_MONOTONIC ns
    uint64_t raw;        // the driver's time, in its own domain; 0: discarded
    int64_t screen;      // raw in CLOCK_MONOTONIC ns; 0: discarded or unanswered
    int32_t result;
    uint32_t image, tid;
    _Atomic int answered;
    // what the image shows: the mean of the mark's middle times 100, and of each square of the frame number
    uint16_t mark;
    uint8_t bits[CODE_BITS];
    _Atomic int read;
} Rec;
static Rec *recs;
static _Atomic uint32_t nrec;

#define TABLE 32
static struct {
    void *k;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance h;
    int follow;
} insts[TABLE];
static struct {
    void *k;
    PFN_vkGetDeviceProcAddr gdpa;
    int follow;
} devs[TABLE];
static pthread_mutex_t table_mu = PTHREAD_MUTEX_INITIALIZER;
static PFN_vkGetInstanceProcAddr next_gipa; // the loader's end of the chain: the same for every instance

// what reading the images needs from the next layer
#define DEVICE_FNS(F)                                                                                                  \
    F(GetDeviceQueue) F(GetSwapchainImagesKHR) F(CreateBuffer) F(GetBufferMemoryRequirements) F(AllocateMemory)       \
    F(BindBufferMemory) F(MapMemory) F(CreateCommandPool) F(AllocateCommandBuffers) F(BeginCommandBuffer)             \
    F(EndCommandBuffer) F(CmdPipelineBarrier) F(CmdCopyImageToBuffer) F(CreateFence) F(ResetFences)                   \
    F(GetFenceStatus) F(CreateSemaphore) F(QueueSubmit)
#define FAMILIES 8

// the one followed device (the app has one). The present hook is only handed out for it, so a queue that reaches the
// hook is one of its queues whatever its dispatch key is: the bridge takes its presenter queue straight from the next
// layer, without the loader
static struct {
    VkDevice h;
    VkPhysicalDevice phys;
    VkInstance inst;
    PFN_vkGetInstanceProcAddr gipa;
    int ext_listed, device_ok;
    PFN_vkQueuePresentKHR QueuePresent;
    PFN_vkCreateSwapchainKHR CreateSwapchain;
    PFN_vkDestroySwapchainKHR DestroySwapchain;
    PFN_vkSetSwapchainPresentTimingQueueSizeEXT SetQueueSize;
    PFN_vkGetSwapchainTimeDomainPropertiesEXT GetDomains;
    PFN_vkGetSwapchainTimingPropertiesEXT GetTiming;
    PFN_vkGetPastPresentationTimingEXT GetPast;
    PFN_vkGetCalibratedTimestampsKHR Calibrate;
    PFN_vkSetDeviceLoaderData set_loader_data;
    struct {
        VkQueue q;
        uint32_t family;
    } queues[16];
    uint32_t nqueues;
#define FIELD(n) PFN_vk##n n;
    struct {
        DEVICE_FNS(FIELD)
    } vk;
} D;

static struct { // the followed swapchain
    VkSwapchainKHR h;
    int timing;
    VkPresentTimingSurfaceCapabilitiesEXT caps;
    int id2_supported;
    VkTimeDomainKHR domain;
    uint64_t domain_id;
    int64_t offset, off_min, off_max;
    uint64_t dev_max, calib_ok, calib_fail;
    uint64_t refresh_duration, refresh_interval;
    uint32_t queue_full, no_stage, domain_changes;
    _Atomic int run;
    pthread_t th;
} S;

static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void *dkey(const void *h) { return *(void *const *)h; }

// ---- reading the mark ----
// Before each present, a copy of a few pixels of the image goes to the queue that presents it (with frame generation a
// copy-only one), and the present waits for that copy. The poll thread reads the pixels once the copy's fence says so
#define SLOTS 64
#define MARK_READ 64 // pixels on a side, in the middle of the mark
#define CODE_READ 16 // and of each square of the frame number
#define CODE_AT (MARK_READ * MARK_READ * 4)
#define SLOT_BYTES (CODE_AT + CODE_BITS * CODE_READ * CODE_READ * 4)
static struct {
    int ready; // the swapchain's images are read
    VkBuffer buf;
    const uint8_t *map;
    VkBufferImageCopy copy[1 + CODE_BITS];
    VkImage img[16];
    VkSemaphore copied[16]; // by image: signalled by the copy, waited by the present
    VkFence fence[SLOTS];
    VkCommandBuffer cmd[FAMILIES][SLOTS];
    _Atomic uint32_t id[SLOTS]; // the record whose copy is in the slot; 0: free
    uint32_t next, skipped;
} R;

// Everything a present needs is made here, outside any present
static int read_setup(VkSwapchainKHR sc, VkExtent2D ext) {
    uint32_t n = 16;
    if (D.vk.GetSwapchainImagesKHR(D.h, sc, &n, R.img))
        return 0;
    for (int i = 0; i <= CODE_BITS; i++) {
        const int size = i ? CODE_READ : MARK_READ;
        const double x = i ? CODE_X + (i - 1) * CODE_STEP + CODE_SIZE / 2.0 : MARK_X + MARK_SIZE / 2.0;
        const double y = i ? CODE_Y + CODE_SIZE / 2.0 : MARK_Y + MARK_SIZE / 2.0;
        // on a grid of 16 pixels, which any transfer granularity of a copy queue divides
        const int px = ((int)(x * ext.width / RENDER_W) - size / 2 + 8) & ~15;
        const int py = ((int)(y * ext.height / RENDER_H) - size / 2 + 8) & ~15;
        R.copy[i] = (VkBufferImageCopy){.bufferOffset = i ? CODE_AT + (i - 1) * CODE_READ * CODE_READ * 4 : 0,
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                        .imageOffset = {px, py, 0},
                                        .imageExtent = {size, size, 1}};
    }
    if (R.map) // set last: the rest lasts as long as the device; shortcut: never freed, the app exits without destroying it
        return 1;

    VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)SLOTS * SLOT_BYTES,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (D.vk.CreateBuffer(D.h, &bc, NULL, &R.buf))
        return 0;
    VkMemoryRequirements rq;
    D.vk.GetBufferMemoryRequirements(D.h, R.buf, &rq);
    VkPhysicalDeviceMemoryProperties mp;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)D.gipa(D.inst, "vkGetPhysicalDeviceMemoryProperties"))(D.phys, &mp);
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int type = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((rq.memoryTypeBits >> i & 1) && (f & host) == host &&
            (type < 0 || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)))
            type = i;
    }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
                               .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory mem;
    void *map;
    if (type < 0 || D.vk.AllocateMemory(D.h, &ai, NULL, &mem) || D.vk.BindBufferMemory(D.h, R.buf, mem, 0) ||
        D.vk.MapMemory(D.h, mem, 0, VK_WHOLE_SIZE, 0, &map))
        return 0;

    VkFenceCreateInfo fc = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (int i = 0; i < SLOTS; i++)
        if (D.vk.CreateFence(D.h, &fc, NULL, &R.fence[i]))
            return 0;
    for (int i = 0; i < 16; i++)
        if (D.vk.CreateSemaphore(D.h, &si, NULL, &R.copied[i]))
            return 0;
    VkQueueFamilyProperties fam[FAMILIES];
    uint32_t nf = FAMILIES;
    ((PFN_vkGetPhysicalDeviceQueueFamilyProperties)D.gipa(D.inst, "vkGetPhysicalDeviceQueueFamilyProperties"))(D.phys,
                                                                                                                &nf, fam);
    for (uint32_t q = 0; q < D.nqueues; q++) {
        const uint32_t f = D.queues[q].family;
        if (f >= nf || R.cmd[f][0])
            continue;
        const VkExtent3D g = fam[f].minImageTransferGranularity;
        SAY("reading on queue family %u (flags 0x%x, granularity %u)", f, fam[f].queueFlags, g.width);
        VkCommandPoolCreateInfo pc = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = f};
        VkCommandPool pool;
        VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandBufferCount = SLOTS};
        if (!g.width || 16 % g.width || !g.height || 16 % g.height || D.vk.CreateCommandPool(D.h, &pc, NULL, &pool))
            return 0;
        ca.commandPool = pool;
        if (D.vk.AllocateCommandBuffers(D.h, &ca, R.cmd[f]))
            return 0;
        for (int i = 0; i < SLOTS && D.set_loader_data; i++)
            D.set_loader_data(D.h, R.cmd[f][i]); // as the loader asks of command buffers a layer allocates
    }
    R.map = map;
    return 1;
}

// Called inside the present, with the bridge's locks held: it records and submits, and never waits. A slot the GPU or
// the poll thread still has means this image goes unread. Returns what the present has to wait for instead of the
// caller's semaphores, VK_NULL_HANDLE if nothing was submitted
static VkSemaphore read_image(VkQueue q, const VkPresentInfoKHR *pi, uint32_t id) {
    const uint32_t image = pi->pImageIndices[0], slot = R.next % SLOTS;
    uint32_t f = FAMILIES;
    for (uint32_t i = 0; i < D.nqueues; i++)
        if (D.queues[i].q == q)
            f = D.queues[i].family;
    VkCommandBuffer c = f < FAMILIES ? R.cmd[f][slot] : VK_NULL_HANDLE;
    if (!c || image >= 16 || pi->waitSemaphoreCount > 8 || atomic_load(&R.id[slot])) {
        R.skipped++;
        return VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    D.vk.BeginCommandBuffer(c, &bi);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                              .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                              .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .image = R.img[image],
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    D.vk.CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                            1, &b);
    VkBufferImageCopy at[1 + CODE_BITS];
    for (int i = 0; i <= CODE_BITS; i++) {
        at[i] = R.copy[i];
        at[i].bufferOffset += (VkDeviceSize)slot * SLOT_BYTES;
    }
    D.vk.CmdCopyImageToBuffer(c, R.img[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, R.buf, 1 + CODE_BITS, at);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT, b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkMemoryBarrier host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_ACCESS_HOST_READ_BIT};
    D.vk.CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 1, &host, 0, NULL, 1,
                            &b);
    VkPipelineStageFlags stages[8];
    for (int i = 0; i < 8; i++)
        stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO,
                       .waitSemaphoreCount = pi->waitSemaphoreCount,
                       .pWaitSemaphores = pi->pWaitSemaphores,
                       .pWaitDstStageMask = stages,
                       .commandBufferCount = 1,
                       .pCommandBuffers = &c,
                       .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &R.copied[image]};
    if (D.vk.EndCommandBuffer(c) || D.vk.ResetFences(D.h, 1, &R.fence[slot]) ||
        D.vk.QueueSubmit(q, 1, &si, R.fence[slot])) {
        R.skipped++;
        return VK_NULL_HANDLE;
    }
    atomic_store(&R.id[slot], id);
    R.next++;
    return R.copied[image];
}

// mean of the color channels of n pixels (the colors are grays: RGBA or BGRA does not matter)
static double mean(const uint8_t *p, int n) {
    uint64_t sum = 0;
    for (int i = 0; i < n; i++, p += 4)
        sum += p[0] + p[1] + p[2];
    return (double)sum / (3 * n);
}

// takes the pixels of the finished copies; returns how many are still in the GPU
static int read_done(void) {
    int pending = 0;
    for (int i = 0; i < SLOTS; i++) {
        const uint32_t id = atomic_load(&R.id[i]);
        if (!id)
            continue;
        if (D.vk.GetFenceStatus(D.h, R.fence[i]) != VK_SUCCESS) {
            pending++;
            continue;
        }
        Rec *r = &recs[id - 1];
        const uint8_t *p = R.map + (size_t)i * SLOT_BYTES;
        r->mark = (uint16_t)(100 * mean(p, MARK_READ * MARK_READ) + 0.5);
        for (int k = 0; k < CODE_BITS; k++)
            r->bits[k] = (uint8_t)(mean(p + CODE_AT + k * CODE_READ * CODE_READ * 4, CODE_READ * CODE_READ) + 0.5);
        atomic_store(&r->read, 1);
        atomic_store(&R.id[i], 0);
    }
    return pending;
}

// ---- results ----
static void calibrate(void) {
    VkSwapchainCalibratedTimestampInfoEXT sc = {VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, S.h,
                                                STAGE, S.domain_id};
    VkCalibratedTimestampInfoKHR in[2] = {
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, NULL, VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR},
        {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, NULL, S.domain}};
    if (S.domain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT || S.domain == VK_TIME_DOMAIN_SWAPCHAIN_LOCAL_EXT)
        in[1].pNext = &sc;
    uint64_t t[2], dev = 0;
    VkResult r = D.Calibrate ? D.Calibrate(D.h, 2, in, t, &dev) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (r) {
        if (!S.calib_fail++)
            SAY("vkGetCalibratedTimestampsKHR failed (%d): screen times stay in the driver's clock", r);
        return;
    }
    S.offset = (int64_t)(t[0] - t[1]);
    if (!S.calib_ok++)
        S.off_min = S.off_max = S.offset;
    S.off_min = S.offset < S.off_min ? S.offset : S.off_min;
    S.off_max = S.offset > S.off_max ? S.offset : S.off_max;
    S.dev_max = dev > S.dev_max ? dev : S.dev_max;
}

static void drain(void) {
    VkPastPresentationTimingEXT t[64];
    VkPresentStageTimeEXT st[64][4];
    for (;;) {
        for (int i = 0; i < 64; i++)
            t[i] = (VkPastPresentationTimingEXT){VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT,
                                                 .presentStageCount = 4, .pPresentStages = st[i]};
        VkPastPresentationTimingInfoEXT in = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT, NULL,
                                              VK_PAST_PRESENTATION_TIMING_ALLOW_OUT_OF_ORDER_RESULTS_BIT_EXT, S.h};
        VkPastPresentationTimingPropertiesEXT out = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT,
                                                     .presentationTimingCount = 64, .pPresentationTimings = t};
        VkResult r = D.GetPast(D.h, &in, &out);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE)
            return;
        for (uint32_t i = 0; i < out.presentationTimingCount; i++) {
            uint64_t id = t[i].presentId;
            if (!id || id > atomic_load(&nrec) || id > REC_MAX)
                continue;
            const VkPresentStageTimeEXT *s = NULL;
            for (uint32_t k = 0; k < t[i].presentStageCount; k++)
                if (st[i][k].stage == STAGE)
                    s = &st[i][k];
            if (!s) {
                S.no_stage++;
                continue;
            }
            if (t[i].timeDomain != S.domain || t[i].timeDomainId != S.domain_id) {
                S.domain = t[i].timeDomain;
                S.domain_id = t[i].timeDomainId;
                S.domain_changes++;
                calibrate();
            }
            Rec *rc = &recs[id - 1];
            rc->raw = s->time;
            rc->screen = s->time ? (int64_t)s->time + S.offset : 0;
            atomic_store(&rc->answered, 1);
        }
        if (out.presentationTimingCount < 64)
            return;
    }
}

static void *poll_thread(void *arg) {
    (void)arg;
    uint64_t next = 0;
    while (S.run) {
        if (mono_ns() >= next) {
            calibrate();
            next = mono_ns() + 500000000ull;
        }
        drain();
        read_done();
        usleep(2000);
    }
    return NULL;
}

static uint32_t unanswered(void) {
    uint32_t n = atomic_load(&nrec), miss = 0;
    for (uint32_t i = 0; i < n && i < REC_MAX; i++)
        if ((recs[i].result == VK_SUCCESS || recs[i].result == VK_SUBOPTIMAL_KHR) && !atomic_load(&recs[i].answered))
            miss++;
    return miss;
}

static void write_out(void) {
    const char *path = getenv("LATPROBE_OUT");
    uint32_t n = atomic_load(&nrec), kept = n < REC_MAX ? n : REC_MAX;
    if (!path) {
        SAY("LATPROBE_OUT not set: %u records dropped", n);
        return;
    }
    FILE *f = fopen(path, "w");
    char meta[1024];
    snprintf(meta, sizeof meta, "%s.meta", path);
    FILE *m = fopen(meta, "w");
    if (!f || !m) {
        SAY("cannot write %s", path);
        if (f)
            fclose(f);
        if (m)
            fclose(m);
        return;
    }
    fprintf(f, "id,image,tid,result,call_ns,ret_ns,answered,raw_ns,screen_ns,read,mark_x100,bits\n");
    for (uint32_t i = 0; i < kept; i++) {
        const Rec *r = &recs[i];
        fprintf(f, "%u,%u,%u,%d,%llu,%llu,%d,%llu,%lld,%d,%u,", i + 1, r->image, r->tid, r->result,
                (unsigned long long)r->call, (unsigned long long)r->ret, atomic_load(&r->answered),
                (unsigned long long)r->raw, (long long)r->screen, atomic_load(&r->read), r->mark);
        for (int k = 0; k < CODE_BITS; k++)
            fprintf(f, "%02x", r->bits[k]);
        fputc('\n', f);
    }
    fclose(f);
#define M(k, v) fprintf(m, k "=%lld\n", (long long)(v))
    M("ext_listed", D.ext_listed);
    M("surface_timing", S.caps.presentTimingSupported);
    M("surface_stage_first_pixel_out", (S.caps.presentStageQueries & STAGE) != 0);
    M("surface_present_id2", S.id2_supported);
    M("timing_on", S.timing);
    M("domain", S.domain);
    M("domain_id", S.domain_id);
    M("refresh_duration_ns", S.refresh_duration);
    M("refresh_interval_ns", S.refresh_interval);
    M("presents", n);
    M("overflow", n - kept);
    M("queue_full", S.queue_full);
    M("no_stage", S.no_stage);
    M("domain_changes", S.domain_changes);
    M("calib_ok", S.calib_ok);
    M("calib_fail", S.calib_fail);
    M("calib_offset_min_ns", S.off_min);
    M("calib_offset_max_ns", S.off_max);
    M("calib_deviation_max_ns", S.dev_max);
    M("read_on", R.ready);
    M("read_skipped", R.skipped);
#undef M
    fclose(m);
    SAY("%u presents written to %s, %u unanswered", kept, path, S.timing ? unanswered() : kept);
}

static void timing_properties(void) {
    VkSwapchainTimingPropertiesEXT p = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
    uint64_t c = 0;
    if (D.GetTiming && D.GetTiming(D.h, S.h, &p, &c) == VK_SUCCESS)
        S.refresh_duration = p.refreshDuration, S.refresh_interval = p.refreshInterval;
}

// outside any present: the only place the probe waits
static void unfollow(void) {
    if (!S.h)
        return;
    if (S.timing) {
        S.run = 0;
        pthread_join(S.th, NULL);
        int copying = R.ready;
        for (uint64_t end = mono_ns() + 1000000000ull; (unanswered() || copying) && mono_ns() < end; usleep(2000)) {
            drain();
            copying = R.ready && read_done();
        }
        timing_properties();
    }
    write_out();
    R.ready = 0;
    S.h = VK_NULL_HANDLE;
}

// ---- swapchain and present ----
static VKAPI_ATTR VkResult VKAPI_CALL probe_CreateSwapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci,
                                                            const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    VkSwapchainCreateInfoKHR c = *ci;
    VkPresentTimingSurfaceCapabilitiesEXT caps = {VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT};
    VkSurfaceCapabilitiesPresentId2KHR id2 = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR, &caps};
    VkSurfaceCapabilities2KHR caps2 = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &id2};
    VkPhysicalDeviceSurfaceInfo2KHR si = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, NULL, ci->surface};
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)D.gipa(D.inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    int timing = D.device_ok && get && !get(D.phys, &si, &caps2) && caps.presentTimingSupported &&
                 (caps.presentStageQueries & STAGE) && id2.presentId2Supported;
    SAY("surface: present timing %d, stages 0x%x, present id2 %d", caps.presentTimingSupported,
        caps.presentStageQueries, id2.presentId2Supported);
    if (timing)
        c.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
    else
        SAY("NO SCREEN TIMES on this swapchain: only the present calls are recorded");
    const char *want = getenv("LATPROBE_READ");
    const int reading = timing && want && !strcmp(want, "1") &&
                        (caps2.surfaceCapabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (reading)
        c.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkResult r = D.CreateSwapchain(d, &c, a, out);
    if (r)
        return r;
    unfollow();
    S.h = *out;
    S.timing = timing;
    S.caps = caps;
    S.id2_supported = id2.presentId2Supported;
    if (!timing)
        return r;
    VkResult q = D.SetQueueSize(d, *out, 1024);
    VkTimeDomainKHR dom[16];
    uint64_t ids[16], counter = 0;
    VkSwapchainTimeDomainPropertiesEXT tp = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT,
                                             .timeDomainCount = 16, .pTimeDomains = dom, .pTimeDomainIds = ids};
    VkResult t = D.GetDomains(d, *out, &tp, &counter);
    if (q || (t != VK_SUCCESS && t != VK_INCOMPLETE) || !tp.timeDomainCount) {
        SAY("NO SCREEN TIMES: queue size %d, time domains %d (%u)", q, t, tp.timeDomainCount);
        S.timing = 0;
        return r;
    }
    uint32_t best = 0;
    for (uint32_t i = 0; i < tp.timeDomainCount; i++) {
        SAY("time domain %d, id %llu", dom[i], (unsigned long long)ids[i]);
        if (dom[i] == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT)
            best = i;
    }
    S.domain = dom[best];
    S.domain_id = ids[best];
    calibrate();
    timing_properties();
    R.ready = reading && read_setup(*out, ci->imageExtent);
    if (want && !strcmp(want, "1") && !R.ready)
        SAY("NOT READING the mark on this swapchain");
    S.run = 1;
    pthread_create(&S.th, NULL, poll_thread, NULL);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL probe_DestroySwapchain(VkDevice d, VkSwapchainKHR sc,
                                                         const VkAllocationCallbacks *a) {
    if (sc && sc == S.h)
        unfollow();
    D.DestroySwapchain(d, sc, a);
}

// Never waits: the bridge calls this with its locks held. Vulkan gives one thread at a time a swapchain's presents, and
// the poll thread only writes the answer's fields of a record
static VKAPI_ATTR VkResult VKAPI_CALL probe_QueuePresent(VkQueue q, const VkPresentInfoKHR *pi) {
    if (!S.h || pi->swapchainCount != 1 || pi->pSwapchains[0] != S.h)
        return D.QueuePresent(q, pi);
    uint32_t i = atomic_load(&nrec);
    if (i >= REC_MAX) {
        atomic_store(&nrec, i + 1);
        return D.QueuePresent(q, pi);
    }
    Rec *r = &recs[i];
    static _Thread_local uint32_t tid;
    if (!tid)
        tid = (uint32_t)gettid();
    r->tid = tid;
    r->image = pi->pImageIndices[0];
    atomic_store(&nrec, i + 1); // before the call: the answer can come before it returns
    r->call = mono_ns();        // before the copy: what reading costs is part of the time to the screen

    VkPresentInfoKHR p = *pi;
    VkSemaphore copied = R.ready ? read_image(q, pi, i + 1) : VK_NULL_HANDLE;
    if (copied) {
        p.waitSemaphoreCount = 1;
        p.pWaitSemaphores = &copied;
    }
    uint64_t id = i + 1;
    VkPresentId2KHR pid = {VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, p.pNext, 1, &id};
    VkPresentTimingInfoEXT ti = {VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT, .timeDomainId = S.domain_id,
                                 .presentStageQueries = STAGE,
                                 .targetTimeDomainPresentStage =
                                     S.domain == VK_TIME_DOMAIN_PRESENT_STAGE_LOCAL_EXT ? STAGE : 0};
    VkPresentTimingsInfoEXT ts = {VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT, &pid, 1, &ti};
    if (S.timing)
        p.pNext = &ts;
    VkResult res = D.QueuePresent(q, &p);
    r->ret = mono_ns();
    r->result = res;
    if (res == VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT && !S.queue_full++)
        SAY("PRESENT TIMING QUEUE FULL: a present was rejected, this run is invalid");
    return res;
}

// ---- instance and device ----
static VKAPI_ATTR VkResult VKAPI_CALL probe_CreateInstance(const VkInstanceCreateInfo *ci,
                                                           const VkAllocationCallbacks *a, VkInstance *out) {
    VkLayerInstanceCreateInfo *l = (void *)ci->pNext;
    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO))
        l = (void *)l->pNext;
    // no link info: not the loader building its chain but a by-hand call from below the bridge: as without the probe
    if (!l)
        return next_gipa ? ((PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance"))(ci, a, out)
                         : VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = next_gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    VkInstanceCreateInfo c = *ci;
    int follow = ci->pApplicationInfo && ci->pApplicationInfo->pApplicationName &&
                 !strcmp(ci->pApplicationInfo->pApplicationName, APP_NAME);
    const char **exts = NULL;
    if (follow) {
        const char *want = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
        uint32_t n = c.enabledExtensionCount, has = 0;
        exts = calloc(n + 1, sizeof *exts);
        for (uint32_t i = 0; i < n; i++)
            has |= !strcmp(exts[i] = c.ppEnabledExtensionNames[i], want);
        if (!has)
            exts[n++] = want;
        c.ppEnabledExtensionNames = exts;
        c.enabledExtensionCount = n;
    }
    VkResult r = ((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&c, a, out);
    free(exts);
    if (r)
        return r;
    pthread_mutex_lock(&table_mu);
    int i = 0;
    while (i < TABLE && insts[i].k)
        i++;
    if (i < TABLE)
        insts[i].k = dkey(*out), insts[i].h = *out, insts[i].gipa = gipa, insts[i].follow = follow;
    pthread_mutex_unlock(&table_mu);
    if (i == TABLE)
        SAY("too many instances");
    return i == TABLE ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS;
}

static int inst_of(const void *h) {
    for (int i = 0; i < TABLE; i++)
        if (insts[i].k && insts[i].k == dkey(h))
            return i;
    return -1;
}
static int dev_of(const void *h) {
    for (int i = 0; i < TABLE; i++)
        if (devs[i].k && devs[i].k == dkey(h))
            return i;
    return -1;
}

static VKAPI_ATTR void VKAPI_CALL probe_DestroyInstance(VkInstance h, const VkAllocationCallbacks *a) {
    if (!h || !next_gipa)
        return;
    int i = inst_of(h);
    PFN_vkDestroyInstance next = (PFN_vkDestroyInstance)next_gipa(h, "vkDestroyInstance");
    if (i >= 0)
        insts[i].k = NULL;
    next(h, a);
}

// The app's device also gets present timing, present_id2 and calibrated timestamps, in copies of the caller's structs.
// Returns 1 if it could.
static int add_timing(VkPhysicalDevice phys, VkInstance inst, PFN_vkGetInstanceProcAddr gipa, VkDeviceCreateInfo *c,
                      const char **exts, VkPhysicalDevicePresentTimingFeaturesEXT *ft,
                      VkPhysicalDevicePresentId2FeaturesKHR *fi) {
    static const char *const want[3] = {VK_KHR_PRESENT_ID_2_EXTENSION_NAME,
                                        VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
                                        VK_EXT_PRESENT_TIMING_EXTENSION_NAME};
    PFN_vkEnumerateDeviceExtensionProperties en =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t ne = 0;
    en(phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    en(phys, NULL, &ne, ep);
    int listed = 0;
    for (int k = 0; k < 3; k++) {
        int found = 0;
        for (uint32_t i = 0; i < ne; i++)
            found |= !strcmp(ep[i].extensionName, want[k]);
        if (!found)
            SAY("the driver does not list %s", want[k]);
        listed += found;
        if (k == 2)
            D.ext_listed = found;
    }
    free(ep);
    ft->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT;
    fi->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR;
    ft->pNext = fi;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, ft};
    PFN_vkGetPhysicalDeviceFeatures2 gf =
        (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
    if (listed == 3 && gf)
        gf(phys, &f2);
    if (listed != 3 || !ft->presentTiming || !fi->presentId2) {
        SAY("NO SCREEN TIMES: extensions %d of 3, presentTiming %d, presentId2 %d", listed, ft->presentTiming,
            fi->presentId2);
        return 0;
    }
    ft->presentAtAbsoluteTime = ft->presentAtRelativeTime = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->enabledExtensionCount; i++)
        exts[n++] = c->ppEnabledExtensionNames[i];
    for (int k = 0; k < 3; k++) {
        int has = 0;
        for (uint32_t i = 0; i < n; i++)
            has |= !strcmp(exts[i], want[k]);
        if (!has)
            exts[n++] = want[k];
    }
    c->ppEnabledExtensionNames = exts;
    c->enabledExtensionCount = n;
    fi->pNext = (void *)c->pNext;
    c->pNext = ft;
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL probe_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci,
                                                         const VkAllocationCallbacks *a, VkDevice *out) {
    VkLayerDeviceCreateInfo *l = (void *)ci->pNext;
    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO))
        l = (void *)l->pNext;
    int in = inst_of(phys);
    if (!l && next_gipa) // by hand, as in probe_CreateInstance
        return ((PFN_vkCreateDevice)next_gipa(in < 0 ? NULL : insts[in].h, "vkCreateDevice"))(phys, ci, a, out);
    if (!l || in < 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;
    VkInstance inst = insts[in].h;
    PFN_vkSetDeviceLoaderData set_loader_data = NULL;
    for (const VkLayerDeviceCreateInfo *n = ci->pNext; n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && n->function == VK_LOADER_DATA_CALLBACK)
            set_loader_data = n->u.pfnSetDeviceLoaderData;

    VkDeviceCreateInfo c = *ci;
    int follow = 0, ok = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && insts[in].follow; i++)
        follow |= !strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    VkPhysicalDevicePresentTimingFeaturesEXT ft = {0};
    VkPhysicalDevicePresentId2FeaturesKHR fi = {0};
    const char **exts = calloc(ci->enabledExtensionCount + 3, sizeof *exts);
    if (follow)
        ok = add_timing(phys, inst, gipa, &c, exts, &ft, &fi);
    VkResult r = ((PFN_vkCreateDevice)gipa(inst, "vkCreateDevice"))(phys, &c, a, out);
    free(exts);
    if (r)
        return r;
    pthread_mutex_lock(&table_mu);
    int i = 0;
    while (i < TABLE && devs[i].k)
        i++;
    if (i < TABLE)
        devs[i].k = dkey(*out), devs[i].gdpa = gdpa, devs[i].follow = follow;
    pthread_mutex_unlock(&table_mu);
    if (i == TABLE) {
        SAY("too many devices");
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (follow) {
        D.h = *out;
        D.phys = phys;
        D.inst = inst;
        D.gipa = gipa;
        D.device_ok = ok;
        if (!recs)
            recs = calloc(REC_MAX, sizeof *recs);
#define G(field, name) D.field = (PFN_##name)gdpa(*out, #name)
        G(QueuePresent, vkQueuePresentKHR);
        G(CreateSwapchain, vkCreateSwapchainKHR);
        G(DestroySwapchain, vkDestroySwapchainKHR);
        G(SetQueueSize, vkSetSwapchainPresentTimingQueueSizeEXT);
        G(GetDomains, vkGetSwapchainTimeDomainPropertiesEXT);
        G(GetTiming, vkGetSwapchainTimingPropertiesEXT);
        G(GetPast, vkGetPastPresentationTimingEXT);
        G(Calibrate, vkGetCalibratedTimestampsKHR);
#undef G
#define LOAD(n) D.vk.n = (PFN_vk##n)gdpa(*out, "vk" #n);
        DEVICE_FNS(LOAD)
#undef LOAD
        D.set_loader_data = set_loader_data;
        D.nqueues = 0; // every queue of the device: the bridge takes the presenter's from the next layer too
        for (uint32_t k = 0; k < ci->queueCreateInfoCount; k++)
            for (uint32_t j = 0; j < ci->pQueueCreateInfos[k].queueCount && !ci->pQueueCreateInfos[k].flags; j++)
                if (D.nqueues < 16) {
                    D.queues[D.nqueues].family = ci->pQueueCreateInfos[k].queueFamilyIndex;
                    D.vk.GetDeviceQueue(*out, D.queues[D.nqueues].family, j, &D.queues[D.nqueues].q);
                    D.nqueues++;
                }
        if (D.device_ok && !(D.SetQueueSize && D.GetDomains && D.GetPast))
            D.device_ok = 0, SAY("NO SCREEN TIMES: present timing entry points missing");
        SAY("following the app's device: present timing %s", D.device_ok ? "on" : "off");
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL probe_DestroyDevice(VkDevice h, const VkAllocationCallbacks *a) {
    int i = h ? dev_of(h) : -1;
    if (i < 0)
        return;
    PFN_vkDestroyDevice next = (PFN_vkDestroyDevice)devs[i].gdpa(h, "vkDestroyDevice");
    if (devs[i].follow)
        unfollow();
    devs[i].k = NULL;
    next(h, a);
}

#define EXPORT __attribute__((visibility("default")))
// the app asks for what was recorded so far, between two blocks of a plan: outside anything measured
EXPORT void latprobe_flush(void) { write_out(); }
#define HOOK(n, f)                                                                                                     \
    if (!strcmp(name, n))                                                                                              \
    return (PFN_vkVoidFunction)f
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL latprobe_GetDeviceProcAddr(VkDevice d, const char *name) {
    int i = d ? dev_of(d) : -1;
    if (i < 0)
        return NULL;
    PFN_vkVoidFunction next = devs[i].gdpa(d, name);
    HOOK("vkGetDeviceProcAddr", latprobe_GetDeviceProcAddr);
    HOOK("vkDestroyDevice", probe_DestroyDevice);
    if (devs[i].follow && next) {
        HOOK("vkQueuePresentKHR", probe_QueuePresent);
        HOOK("vkCreateSwapchainKHR", probe_CreateSwapchain);
        HOOK("vkDestroySwapchainKHR", probe_DestroySwapchain);
    }
    return next;
}
// The bridge hands this function (its next layer's) to the Wine side, which calls what it gets here around the loader.
// Answering vkGetDeviceProcAddr with the probe's own would give XeSS functions that skip the layers above (XMX): only
// the links of the chain are answered here. The loader gets the device one from the negotiation below.
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL latprobe_GetInstanceProcAddr(VkInstance h, const char *name) {
    HOOK("vkGetInstanceProcAddr", latprobe_GetInstanceProcAddr);
    HOOK("vkCreateInstance", probe_CreateInstance);
    HOOK("vkDestroyInstance", probe_DestroyInstance);
    HOOK("vkCreateDevice", probe_CreateDevice);
    int i = h ? inst_of(h) : -1;
    PFN_vkGetInstanceProcAddr next = i < 0 ? next_gipa : insts[i].gipa;
    return next ? next(h, name) : NULL;
}
EXPORT VKAPI_ATTR VkResult VKAPI_CALL latprobe_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *s) {
    if (s->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    s->loaderLayerInterfaceVersion = 2;
    s->pfnGetInstanceProcAddr = latprobe_GetInstanceProcAddr;
    s->pfnGetDeviceProcAddr = latprobe_GetDeviceProcAddr;
    s->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
