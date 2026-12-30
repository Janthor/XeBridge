// native test for the FG service: a bare Vulkan device (no layer), the shared buffers imported, patterns in, frames out
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "fg_proto.h"
#define CK(x) do { VkResult r_ = (x); if (r_) { fprintf(stderr, "%s -> %d (line %d)\n", #x, r_, __LINE__); exit(2); } } while (0)

static struct FgInit in;
static VkDevice dev; static VkSemaphore tl; static atomic_ulong nout; static atomic_uint lastslot;
static uint32_t wait_cb(uint64_t v) { VkSemaphoreWaitInfo w = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, 0, 0, 1, &tl, &v }; return vkWaitSemaphores(dev, &w, 5000000000ull); }
static void out_cb(uint32_t slot, uint64_t seq) { atomic_store(&lastslot, slot); atomic_store(&nout, seq); in.out_consumed = seq - 1; if (seq <= 8) fprintf(stderr, "out #%lu slot %u\n", (unsigned long)seq, slot); }

static int memtype(VkPhysicalDevice p, uint32_t bits) {
    VkPhysicalDeviceMemoryProperties m; vkGetPhysicalDeviceMemoryProperties(p, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++) if ((bits & 1u << i) && (m.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(m.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return i;
    for (uint32_t i = 0; i < m.memoryTypeCount; i++) if (bits & 1u << i) return i;
    return -1;
}
static VkPhysicalDevice phys;
static PFN_vkGetMemoryHostPointerPropertiesEXT getprops;
static VkBuffer import_buf(void *ptr, uint64_t size) {
    VkExternalMemoryBufferCreateInfo ei = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ei, 0, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer b; CK(vkCreateBuffer(dev, &bi, 0, &b));
    VkMemoryHostPointerPropertiesEXT hp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT }; CK(getprops(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hp));
    VkImportMemoryHostPointerInfoEXT hi = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr };
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, b, &rq);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &hi, size, memtype(phys, hp.memoryTypeBits & rq.memoryTypeBits) };
    VkDeviceMemory m; CK(vkAllocateMemory(dev, &ai, 0, &m)); CK(vkBindBufferMemory(dev, b, m, 0));
    return b;
}

int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 20, mult = argc > 2 ? atoi(argv[2]) : 4;
    setenv("XESSB_SHARE", "0", 1); // this test fills and reads the host buffers
    void *lib = dlopen(getenv("XESSB_LIB"), RTLD_NOW | RTLD_GLOBAL); if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    int (*fg_init)(struct FgInit *) = dlsym(lib, "xessb_fg_init"); void (*fg_frame)(const struct FgFrame *) = dlsym(lib, "xessb_fg_frame"); void (*fg_down)(void) = dlsym(lib, "xessb_fg_shutdown");
    const char *ie[] = { "VK_KHR_get_physical_device_properties2" };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "t_fgn", 1, 0, 0, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 0, 0 }; (void)ie;
    VkInstance inst; CK(vkCreateInstance(&ici, 0, &inst));
    uint32_t n = 8; VkPhysicalDevice pd[8]; vkEnumeratePhysicalDevices(inst, &n, pd); phys = 0;
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i], &p); if (p.vendorID == 0x8086) { phys = pd[i]; break; } }
    if (!phys) return 1;
    float pr = 1; VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &pr };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES }; f12.timelineSemaphore = 1;
    const char *de[] = { "VK_EXT_external_memory_host" };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &qi, 0, 0, 1, de };
    CK(vkCreateDevice(phys, &dci, 0, &dev)); VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
    VkSemaphoreTypeCreateInfo tci = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, 0, VK_SEMAPHORE_TYPE_TIMELINE, 0 }; VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci };
    CK(vkCreateSemaphore(dev, &sci, 0, &tl));
    in.render_w = 1280; in.render_h = 720; in.out_w = 1920; in.out_h = 1080; in.fmt[FGB_DEPTH] = 126; in.fmt[FGB_MV] = 83; in.fmt[FGB_HUDLESS] = 37; in.fmt[FGB_BACK] = 37;
    in.mult = mult; in.flags = 0; in.cb_wait = wait_cb; in.cb_out = out_cb;
    getprops = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT");
    int r = fg_init(&in); fprintf(stderr, "fg_init -> %d result %d mult_ok %u\n", r, in.result, in.mult_ok); if (r || in.result) return 3;
    VkBuffer inb[FG_SLOTS][FGB_N], outb[FG_OUTS];
    for (int s = 0; s < FG_SLOTS; s++) for (int k = 0; k < FGB_N; k++) inb[s][k] = import_buf(in.in_ptr[s][k], in.in_size[k]);
    for (int s = 0; s < FG_OUTS; s++) outb[s] = import_buf(in.out_ptr[s], in.out_size);
    fprintf(stderr, "imported %d input + %d output buffers\n", FG_SLOTS * FGB_N, FG_OUTS);
    // host staging for readback
    VkBufferCreateInfo sb = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, in.out_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE }; VkBuffer stg; CK(vkCreateBuffer(dev, &sb, 0, &stg));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, stg, &mr); VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys, &mp); int ht = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits & 1u << i) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { ht = i; break; }
    VkMemoryAllocateInfo sa = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, ht }; VkDeviceMemory sm; CK(vkAllocateMemory(dev, &sa, 0, &sm)); CK(vkBindBufferMemory(dev, stg, sm, 0));
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 }; VkCommandPool pool; CK(vkCreateCommandPool(dev, &pci, 0, &pool));
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 }; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    for (int id = 1; id <= frames; id++) {
        while (in.in_consumed + FG_SLOTS < (uint64_t)id) usleep(500);
        int s = id % FG_SLOTS; VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        vkResetCommandBuffer(cb, 0); CK(vkBeginCommandBuffer(cb, &bi));
        vkCmdFillBuffer(cb, inb[s][FGB_DEPTH], 0, VK_WHOLE_SIZE, 0x3f000000); vkCmdFillBuffer(cb, inb[s][FGB_MV], 0, VK_WHOLE_SIZE, 0);
        vkCmdFillBuffer(cb, inb[s][FGB_HUDLESS], 0, VK_WHOLE_SIZE, 0xff0080ff); vkCmdFillBuffer(cb, inb[s][FGB_BACK], 0, VK_WHOLE_SIZE, 0xff0080ff);
        CK(vkEndCommandBuffer(cb));
        uint64_t sv = id; VkTimelineSemaphoreSubmitInfo ts = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, 0, 0, 0, 1, &sv };
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, &ts, 0, 0, 0, 1, &cb, 1, &tl }; CK(vkQueueSubmit(q, 1, &si, 0));
        struct FgFrame f = { .id = (uint64_t)id, .wait_value = (uint64_t)id, .slot = (uint32_t)s, .reset = id == 1, .jitter = { 0.1f * id, 0 }, .mvscale = { 1, 1 }, .dt_ms = 16.6f, .nearp = 0.1f, .farp = 1000.f, .fovy = 1.0f };
        fg_frame(&f); usleep(getenv("FGSLEEP") ? atoi(getenv("FGSLEEP")) : 33000);
    }
    usleep(1500000);
    unsigned long no = atomic_load(&nout); fprintf(stderr, "RESULT %lu outputs for %d frames (x%.2f)\n", no, frames, (double)no / frames);
    // read back the last output
    uint32_t slot = atomic_load(&lastslot); vkResetCommandBuffer(cb, 0); VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CK(vkBeginCommandBuffer(cb, &bi)); VkBufferCopy bc = { 0, 0, in.out_size }; vkCmdCopyBuffer(cb, outb[slot], stg, 1, &bc); CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb }; CK(vkQueueSubmit(q, 1, &si, 0)); vkQueueWaitIdle(q);
    uint32_t *px; CK(vkMapMemory(dev, sm, 0, VK_WHOLE_SIZE, 0, (void **)&px)); uint32_t pp = in.out_pitch / 4;
    fprintf(stderr, "pixels: (0,0) %08x  center %08x  last %08x (want ff0080ff)\n", px[0], px[540 * pp + 960], px[1079 * pp + 1919]);
    fg_down(); return no >= (unsigned long)frames ? 0 : 4;
}
