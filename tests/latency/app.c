// The latency app: a small "game" that the bridge takes for one. A scene pass (compute) writes color, depth and motion
// vectors at the render size; a second compute pass with FSR's names upscales it to the output size (the bridge
// replaces it with XeSS and takes it as the cue for frame generation); the result is blitted to a full-screen swapchain.
//
//   app [modo=mailbox|fifo] [segundos=60] [fps=0] [seed=1] [comandos=N] [atraso=0,10,...] [gpu=ms] [iter=N] [vary=PCT] [cpu=ms]
//
// A thread that knows nothing of the frames gives a command gap to 2 gap ms after the one before (drawn from the seed):
// it notes the time (t0) and pushes a key press into SDL's queue, where the bridge's event filter takes it for any key.
// The first frame that reads it changes the mark (mark.h) between dark and light and logs "MARK frame=N t=ms light=0|1".
// comandos caps their number (default: as many as fit in the window; 0: none). atraso waits that many ms between t0 and
// the push: each value once per group of commands, in a drawn order. gpu and cpu load every frame: GPU time by a shader
// loop sized during the warm-up (iter fixes its size instead: the same work whatever else runs; vary changes it from
// frame to frame by up to PCT percent either way, drawn from the seed), CPU time spun after the
// command is read. At the end the commands and every frame go to cmds.csv and frames.csv, in the current folder. All
// times are CLOCK_MONOTONIC in ms.
//
// APP_RENDER=WxH in the environment: the render resolution (not with renders=).
//
// gap=MS is the shortest time between two commands, the longest being twice it (default 200).
//
// swaps=N: replaces the swapchain N times, evenly spread over the window: the first half passing the old one as
// oldSwapchain and destroying it afterwards, the rest destroying it first. Each switches between Mailbox and FIFO, and
// with size=WxH also between that size and the window's. Each logs a "SWAP" line. An out-of-date swapchain is always
// replaced by one like it ("OUT_OF_DATE" in the log).
//
// resizes=N renders=M size=WxH: N changes of the swapchain's size and M of the render resolution, evenly spread over the
// window and among each other. A size change goes between size= and the window's, passing the old swapchain as
// oldSwapchain and destroying it first in turn, and the upscaler's output follows it (not in the last two, where it
// stays the window's). A render change goes between the normal resolution and about 0.84 of it; the render resolution
// keeps those proportions to the output. Each logs a "CHANGE" line with the time it began.
//
// plan=FILE: one launch runs a series of blocks, one line of FILE each, which may be appended while it runs, "end" after
// the last. A line is options of the above (segundos is the block's window) plus settle=MS and frames=N (not measured
// after the switch: at least that time, and that many frames once the bridge has read it; the first block has the
// warm-up), share=X (GPU work: X times what gpu= sized in the first block) and
// ctl=k=v;k=v, which the app writes to the bridge's live control of its own process. After each block, cmds.csv,
// frames.csv and the probe's presents.csv have everything up to there, and "DONE N" is logged.
//
// segundos is the measured window, after a warm-up; segundos=0 only creates the instance and the device (to see the
// layer chain) and opens no window. fps caps the app's own frame rate (0: no cap). Exit: 0 done, 1 failed, 3 the run
// does not count (the window was closed, hidden or lost focus).
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "scene.spv.h"
#include "upscale.spv.h"
#include "mark.h"

#define APP_NAME "xessb_latency_app" // the probe follows the instance with this name
#define WARMUP_MS 5000.0
#define TAIL_MS 1000.0 // past the window, so that its last presents are answered
#define BLOCK_TAIL_MS 500.0 // the same, between the blocks of a plan
#define CTL_MS 300.0 // the bridge looks at its live control every 250 ms
#define PLAN_WAIT_MS 60000.0 // for the next line of the plan
#define FRAMES 2       // in flight
#define MAX_CMDS 20000
#define CMD_MARGIN_MS 500.0         // no command this close to the window's end: its change must be seen inside it
#define CMD_KEY SDL_SCANCODE_F24    // on no keyboard: nothing but the command thread sends it

// the FSR constant block of upscale.comp (std140)
typedef struct {
    int32_t render[2], upscale[2];
    float d2v[4], jitter[2], mv_scale[2], delta_s, frame_index, tan_half_fov, pad;
} Consts;

typedef struct {
    VkCommandBuffer cmd;
    VkFence done;
    VkSemaphore acquired;
    Consts *consts; // mapped
    VkDescriptorSet upscale;
    uint32_t image; // swapchain image of this frame
    uint64_t number;
    float pos[2], prev[2];
    uint32_t light; // the mark
    uint32_t work;  // the load loop's iterations per pixel
    int used;
} Frame;

typedef struct {
    double delay, t0, t1; // t1: 0 until a frame reads it
    uint64_t frame;
    int pushed;
} Cmd;

// when the frame began (before waiting for its slot's fence), read its input, got the image, was recorded, called present
// (after the submit) and came back from it, and its GPU time
typedef struct {
    double start, read, acquired, recorded, call, ret, gpu;
    uint32_t light;
} Row;

// the push constants of scene.comp
typedef struct {
    float pos[2], prev[2], size;
    uint32_t frame, light, work;
} Object;

typedef struct {
    VkImage img;
    VkImageView view;
    VkDeviceMemory mem;
} Image;

static struct {
    int fifo;
    double seconds, fps, gpu, cpu, vary;
    uint32_t seed;
    int commands, ndelay, iter;
    double delay[8];
    const char *plan;
    double settle, share; // of a block of the plan; share < 0: not given
    double gap;
    int frames;
    int swaps, resizes, renders;
    uint32_t swap_w, swap_h;
    char ctl[512];
} opt = {.seconds = 60, .seed = 1, .commands = -1, .ndelay = 1, .share = -1, .gap = 200};

static uint32_t render_w = RENDER_W, render_h = RENDER_H, out_w, out_h, win_w, win_h;
static SDL_Window *window;
static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkSwapchainKHR swapchain;
static VkSurfaceKHR surface;
static uint32_t sc_w, sc_h; // the swapchain's size
static int out_of_date;     // a present said so: replace before the next frame
static VkImage sc_img[16];
static VkSemaphore rendered[16];
static uint32_t n_img;
static Image color, depth, motion, output;
static VkPipeline scene_pipe, upscale_pipe;
static VkPipelineLayout scene_layout, upscale_layout;
static VkDescriptorSet scene_set;
static Frame frames[FRAMES];
static Cmd cmds[MAX_CMDS];
static int n_cmds;                  // read after the command thread ends
static double cmd_from, cmd_to;     // the measured window
static VkQueryPool query;           // two timestamps per frame in flight
static double tick_ms;
static uint32_t work;               // iterations of the shader's load loop, per pixel

__attribute__((noreturn)) static void stop(int code) {
    fflush(NULL); // the bridge's trace too
    _exit(code);  // the bridge keeps Wine running in this process: no teardown of it
}
#define DIE(...) (fprintf(stderr, "FAIL: " __VA_ARGS__), fputc('\n', stderr), stop(1))
#define VK(call)                                                                                                       \
    do {                                                                                                               \
        VkResult r_ = (call);                                                                                          \
        if (r_ != VK_SUCCESS)                                                                                          \
            DIE("%s returned %d (app.c:%d)", #call, r_, __LINE__);                                                     \
    } while (0)

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void set_option(const char *arg) {
    char *e;
    if (!strcmp(arg, "modo=mailbox"))
        opt.fifo = 0;
    else if (!strcmp(arg, "modo=fifo"))
        opt.fifo = 1;
    else if (!strncmp(arg, "segundos=", 9) && (opt.seconds = strtod(arg + 9, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "fps=", 4) && (opt.fps = strtod(arg + 4, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "seed=", 5) && (opt.seed = strtoul(arg + 5, &e, 10)) != 0 && !*e) {
    } else if (!strncmp(arg, "comandos=", 9) && (opt.commands = strtol(arg + 9, &e, 10)) >= 0 && !*e) {
    } else if (!strncmp(arg, "gpu=", 4) && (opt.gpu = strtod(arg + 4, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "iter=", 5) && (opt.iter = strtol(arg + 5, &e, 10)) > 0 && !*e) {
    } else if (!strncmp(arg, "cpu=", 4) && (opt.cpu = strtod(arg + 4, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "vary=", 5) && (opt.vary = strtod(arg + 5, &e)) >= 0 && opt.vary <= 100 && !*e) {
    } else if (!strncmp(arg, "atraso=", 7)) {
        const char *v = arg + 7;
        opt.ndelay = 0;
        do {
            if (opt.ndelay == 8 || (opt.delay[opt.ndelay++] = strtod(v, &e)) < 0 || e == v || (*e && *e != ','))
                DIE("bad option %s", arg);
            v = e + 1;
        } while (*e);
    } else if (!strncmp(arg, "plan=", 5))
        opt.plan = arg + 5;
    else if (!strncmp(arg, "settle=", 7) && (opt.settle = strtod(arg + 7, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "frames=", 7) && (opt.frames = strtol(arg + 7, &e, 10)) >= 0 && !*e) {
    } else if (!strncmp(arg, "gap=", 4) && (opt.gap = strtod(arg + 4, &e)) > 0 && !*e) {
    } else if (!strncmp(arg, "share=", 6) && (opt.share = strtod(arg + 6, &e)) >= 0 && !*e) {
    } else if (!strncmp(arg, "swaps=", 6) && (opt.swaps = strtol(arg + 6, &e, 10)) >= 0 && !*e) {
    } else if (!strncmp(arg, "resizes=", 8) && (opt.resizes = strtol(arg + 8, &e, 10)) >= 0 && !*e) {
    } else if (!strncmp(arg, "renders=", 8) && (opt.renders = strtol(arg + 8, &e, 10)) >= 0 && !*e) {
    } else if (!strncmp(arg, "size=", 5) && sscanf(arg + 5, "%ux%u", &opt.swap_w, &opt.swap_h) == 2) {
    } else if (!strncmp(arg, "ctl=", 4) && strlen(arg + 4) < sizeof opt.ctl)
        strcpy(opt.ctl, arg + 4);
    else
        DIE("unknown option %s", arg);
}

static void read_options(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        set_option(argv[i]);
    const char *r = getenv("APP_RENDER"); // WxH, instead of the normal render resolution
    if (r && sscanf(r, "%ux%u", &render_w, &render_h) != 2)
        DIE("bad APP_RENDER %s", r);
    printf("options: modo=%s segundos=%g fps=%g seed=%u comandos=%d gpu=%g cpu=%g atraso=", opt.fifo ? "fifo" : "mailbox",
           opt.seconds, opt.fps, opt.seed, opt.commands, opt.gpu, opt.cpu);
    for (int i = 0; i < opt.ndelay; i++)
        printf("%s%g", i ? "," : "", opt.delay[i]);
    printf(" vary=%g iter=%d\n", opt.vary, opt.iter);
    // the bridge's test switches act in this process: the log says which it saw
    for (char **v = environ; *v; v++)
        if (!strncmp(*v, "XESSB_TEST_", 11))
            printf("env: %s\n", *v);
}

static void open_window(void) {
    // The bridge's environment (run_env.sh) puts Proton's folders first in LD_LIBRARY_PATH. Their libxkbcommon is older
    // than the one the system's SDL3 was built for, and SDL then cannot load its Wayland driver: load the system's first.
    // shortcut: Arch's path; find it at build time if the app has to run on another distribution
    dlopen("/usr/lib/libxkbcommon.so.0", RTLD_NOW | RTLD_GLOBAL);
    // without this SDL falls back to X11 in silence. SDL3's name for it is not SDL2's SDL_VIDEODRIVER
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "wayland", SDL_HINT_OVERRIDE);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        Dl_info lib = {0};
        dladdr((void *)SDL_Init, &lib);
        int v = SDL_GetVersion();
        DIE("SDL cannot open Wayland: %s (SDL %d.%d.%d, %s)", SDL_GetError(), SDL_VERSIONNUM_MAJOR(v),
            SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v), lib.dli_fname ? lib.dli_fname : "library unknown");
    }
    window = SDL_CreateWindow("xessb latency", 2560, 1440,
                              SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!window)
        DIE("SDL_CreateWindow: %s", SDL_GetError());
    SDL_SyncWindow(window);
    int w = 0, h = 0;
    for (double end = now_ms() + 3000; now_ms() < end && !(w == 2560 && h == 1440); SDL_Delay(10)) {
        SDL_PumpEvents();
        SDL_GetWindowSizeInPixels(window, &w, &h);
    }
    if (w != 2560 || h != 1440)
        DIE("the full-screen window is %dx%d, not 2560x1440", w, h);
    win_w = w, win_h = h;
    out_w = win_w, out_h = win_h; // the bridge only uses the HUD-less color when the output is the window's size
    SDL_DisplayID id = SDL_GetDisplayForWindow(window);
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(id);
    printf("window %ux%u on %s at %.3f Hz, render %ux%u, output %ux%u\n", win_w, win_h, SDL_GetDisplayName(id),
           m ? m->refresh_rate : 0.0, render_w, render_h, out_w, out_h);
}

static void make_device(void) {
    uint32_t ne = 0;
    const char *const *exts = window ? SDL_Vulkan_GetInstanceExtensions(&ne) : NULL;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = APP_NAME,
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ic = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = ne, .ppEnabledExtensionNames = exts};
    VK(vkCreateInstance(&ic, NULL, &inst));
    VkPhysicalDevice list[8];
    uint32_t n = 8;
    VkResult r = vkEnumeratePhysicalDevices(inst, &n, list);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE)
        DIE("vkEnumeratePhysicalDevices: %d", r);
    VkPhysicalDeviceDriverProperties drv = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
    for (uint32_t i = 0; i < n && !phys; i++) {
        vkGetPhysicalDeviceProperties2(list[i], &p);
        if (p.properties.vendorID == 0x8086)
            phys = list[i];
    }
    if (!phys)
        DIE("no Intel GPU");
    printf("GPU %s, driver %s %s\n", p.properties.deviceName, drv.driverName, drv.driverInfo);
    float one = 1.0f;
    // family 0 only (graphics, compute, copy): the bridge's presenter takes family 2
    VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &one};
    VkPhysicalDeviceFeatures f = {.shaderStorageImageExtendedFormats = VK_TRUE}; // rg16f storage
    const char *swap = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo dc = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                             .enabledExtensionCount = window ? 1 : 0, .ppEnabledExtensionNames = &swap,
                             .pEnabledFeatures = &f};
    VK(vkCreateDevice(phys, &dc, NULL, &dev));
    vkGetDeviceQueue(dev, 0, 0, &queue);
}

static void make_swapchain(VkSwapchainKHR old) {
    if (!surface && !SDL_Vulkan_CreateSurface(window, inst, NULL, &surface))
        DIE("SDL_Vulkan_CreateSurface: %s", SDL_GetError());
    VkBool32 ok = 0;
    VK(vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0, surface, &ok));
    if (!ok)
        DIE("queue family 0 cannot present");
    VkPresentModeKHR want = opt.fifo ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_MAILBOX_KHR, modes[16];
    uint32_t n = 16, has = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &n, modes);
    for (uint32_t i = 0; i < n; i++)
        has |= modes[i] == want;
    if (!has)
        DIE("the surface has no %s present mode", opt.fifo ? "FIFO" : "Mailbox");
    VkSurfaceFormatKHR fmts[64];
    uint32_t nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &nf, fmts);
    VkFormat format = VK_FORMAT_UNDEFINED;
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
            (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM ||
             (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && !format)))
            format = fmts[i].format;
    if (!format)
        DIE("no RGBA8 or BGRA8 surface format");
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
    VkSwapchainCreateInfoKHR sc = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                   .surface = surface,
                                   .minImageCount = caps.minImageCount + 1 > 3 ? caps.minImageCount + 1 : 3,
                                   .imageFormat = format,
                                   .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                   .imageExtent = {sc_w, sc_h},
                                   .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   .preTransform = caps.currentTransform,
                                   .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                   .presentMode = want,
                                   .clipped = VK_TRUE,
                                   .oldSwapchain = old};
    VK(vkCreateSwapchainKHR(dev, &sc, NULL, &swapchain));
    n_img = 16;
    VK(vkGetSwapchainImagesKHR(dev, swapchain, &n_img, sc_img));
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < n_img; i++)
        if (!rendered[i])
            VK(vkCreateSemaphore(dev, &si, NULL, &rendered[i]));
    printf("swapchain %ux%u format %d, %u images, %s\n", sc_w, sc_h, format, n_img, opt.fifo ? "FIFO" : "Mailbox");
}

static void replace_swapchain(int destroy_first) {
    VK(vkQueueWaitIdle(queue)); // the frames and their presents are done with the images and the semaphores
    VkSwapchainKHR old = swapchain;
    if (destroy_first)
        vkDestroySwapchainKHR(dev, old, NULL);
    make_swapchain(destroy_first ? VK_NULL_HANDLE : old);
    if (!destroy_first)
        vkDestroySwapchainKHR(dev, old, NULL);
    out_of_date = 0;
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(phys, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; i++)
        if ((bits >> i & 1) && (m.memoryTypes[i].propertyFlags & want) == want)
            return i;
    DIE("no memory type");
}

static Image make_image(VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags use) {
    Image im;
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .imageType = VK_IMAGE_TYPE_2D,
                            .format = fmt,
                            .extent = {w, h, 1},
                            .mipLevels = 1,
                            .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT,
                            .usage = use};
    VK(vkCreateImage(dev, &ic, NULL, &im.img));
    VkMemoryRequirements rq;
    vkGetImageMemoryRequirements(dev, im.img, &rq);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
                               .memoryTypeIndex = memory_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VK(vkAllocateMemory(dev, &ai, NULL, &im.mem));
    VK(vkBindImageMemory(dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = im.img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK(vkCreateImageView(dev, &vc, NULL, &im.view));
    return im;
}

static VkPipeline make_pipeline(const uint32_t *spv, size_t size, const VkDescriptorType *types, uint32_t n,
                                uint32_t push, VkPipelineLayout *layout, VkDescriptorSetLayout *set) {
    VkDescriptorSetLayoutBinding b[8];
    for (uint32_t i = 0; i < n; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo dl = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n,
                                          .pBindings = b};
    VK(vkCreateDescriptorSetLayout(dev, &dl, NULL, set));
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = set, .pushConstantRangeCount = push ? 1 : 0,
                                     .pPushConstantRanges = &pr};
    VK(vkCreatePipelineLayout(dev, &pl, NULL, layout));
    VkShaderModuleCreateInfo mc = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = spv};
    VkShaderModule mod;
    VK(vkCreateShaderModule(dev, &mc, NULL, &mod));
    VkComputePipelineCreateInfo cp = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = mod, .pName = "main"},
        .layout = *layout};
    VkPipeline p;
    VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, NULL, &p));
    return p;
}

static void write_image(VkDescriptorSet set, uint32_t binding, VkDescriptorType type, VkImageView view,
                        VkImageLayout layout, VkSampler sampler) {
    VkDescriptorImageInfo ii = {sampler, view, layout};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binding,
                              .descriptorCount = 1, .descriptorType = type, .pImageInfo = &ii};
    vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
}

static VkSampler sampler;

static void destroy_image(Image im) {
    vkDestroyImageView(dev, im.view, NULL);
    vkDestroyImage(dev, im.img, NULL);
    vkFreeMemory(dev, im.mem, NULL);
}

static void make_images(void) {
    const VkImageUsageFlags in = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    color = make_image(VK_FORMAT_R8G8B8A8_UNORM, render_w, render_h, in);
    depth = make_image(VK_FORMAT_R32_SFLOAT, render_w, render_h, in);
    motion = make_image(VK_FORMAT_R16G16_SFLOAT, render_w, render_h, in);
    output = make_image(VK_FORMAT_R8G8B8A8_UNORM, out_w, out_h,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
}

// the sets' images, again after make_images
static void write_sets(void) {
    const VkDescriptorType si = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, cs = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write_image(scene_set, 0, si, color.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE);
    write_image(scene_set, 1, si, depth.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE);
    write_image(scene_set, 2, si, motion.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE);
    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    for (int i = 0; i < FRAMES; i++) {
        write_image(frames[i].upscale, 0, cs, color.view, ro, sampler);
        write_image(frames[i].upscale, 1, cs, depth.view, ro, sampler);
        write_image(frames[i].upscale, 2, cs, motion.view, ro, sampler);
        write_image(frames[i].upscale, 3, si, output.view, VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE);
    }
}

static void make_resources(void) {
    make_images();

    const VkDescriptorType si = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, cs = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType scene_types[] = {si, si, si},
                           up_types[] = {cs, cs, cs, si, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
    VkDescriptorSetLayout scene_dl, up_dl;
    scene_pipe = make_pipeline(scene_spv, sizeof scene_spv, scene_types, 3, sizeof(Object), &scene_layout, &scene_dl);
    upscale_pipe = make_pipeline(upscale_spv, sizeof upscale_spv, up_types, 5, 0, &upscale_layout, &up_dl);

    VkDescriptorPoolSize sizes[] = {{si, 3 + FRAMES}, {cs, 3 * FRAMES}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, FRAMES}};
    VkDescriptorPoolCreateInfo pc = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1 + FRAMES,
                                     .poolSizeCount = 3, .pPoolSizes = sizes};
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(dev, &pc, NULL, &pool));
    VkDescriptorSetAllocateInfo da = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
                                      .descriptorSetCount = 1, .pSetLayouts = &scene_dl};
    VK(vkAllocateDescriptorSets(dev, &da, &scene_set));

    VkSamplerCreateInfo smp = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                               .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VK(vkCreateSampler(dev, &smp, NULL, &sampler));

    VkCommandPoolCreateInfo cp = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool_cmd;
    VK(vkCreateCommandPool(dev, &cp, NULL, &pool_cmd));
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    tick_ms = props.limits.timestampPeriod / 1e6;
    VkQueryPoolCreateInfo qc = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                .queryCount = 2 * FRAMES};
    VK(vkCreateQueryPool(dev, &qc, NULL, &query));
    for (int i = 0; i < FRAMES; i++) {
        Frame *f = &frames[i];
        VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool_cmd,
                                          .commandBufferCount = 1};
        VK(vkAllocateCommandBuffers(dev, &ca, &f->cmd));
        VkFenceCreateInfo fc = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VK(vkCreateFence(dev, &fc, NULL, &f->done));
        VkSemaphoreCreateInfo sc = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(dev, &sc, NULL, &f->acquired));

        // host memory, written before the dispatch is recorded: the bridge reads the constants at that point
        VkBufferCreateInfo bc = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof(Consts),
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VkBuffer buf;
        VK(vkCreateBuffer(dev, &bc, NULL, &buf));
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(dev, buf, &rq);
        VkMemoryAllocateInfo ai = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = rq.size,
            .memoryTypeIndex = memory_type(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        VkDeviceMemory mem;
        VK(vkAllocateMemory(dev, &ai, NULL, &mem));
        VK(vkBindBufferMemory(dev, buf, mem, 0));
        void *map;
        VK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &map));
        f->consts = map;

        da.pSetLayouts = &up_dl;
        VK(vkAllocateDescriptorSets(dev, &da, &f->upscale));
        VkDescriptorBufferInfo bi = {buf, 0, sizeof(Consts)};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = f->upscale, .dstBinding = 4,
                                  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  .pBufferInfo = &bi};
        vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
    }
    write_sets();
}

// change `j` of the resizes= and renders=: the renders are spread among the resizes
static void change(int j) {
    static int sizes, rends; // rends odd: the smaller render resolution
    const int total = opt.resizes + opt.renders, render = (j + 1) * opt.renders / total > j * opt.renders / total;
    const double t = now_ms();
    VK(vkQueueWaitIdle(queue));
    destroy_image(color), destroy_image(depth), destroy_image(motion), destroy_image(output);
    const char *way = "render only";
    if (render)
        rends++;
    else {
        const int small = ++sizes % 2, destroy_first = !(sizes % 4 == 1 || sizes % 4 == 2); // both ways, each both sizes
        sc_w = small ? opt.swap_w : win_w, sc_h = small ? opt.swap_h : win_h;
        const int follows = sizes + 2 <= opt.resizes;
        out_w = follows ? sc_w : win_w, out_h = follows ? sc_h : win_h;
        way = destroy_first ? "destroyed first" : "as oldSwapchain";
        replace_swapchain(destroy_first);
    }
    // of a 2560x1440 output
    render_w = out_w * (rends % 2 ? 1440 : RENDER_W) / 2560, render_h = out_h * (rends % 2 ? 810 : RENDER_H) / 1440;
    make_images();
    write_sets();
    printf("CHANGE %d t=%.3f %s: swapchain %ux%u output %ux%u render %ux%u\n", j + 1, t, way, sc_w, sc_h, out_w, out_h,
           render_w, render_h);
}

static void barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags src) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              .oldLayout = from,
                              .newLayout = to,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .image = img,
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(c, src, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void record(Frame *f, double dt_s) {
    Consts k = {.render = {render_w, render_h},
                .upscale = {out_w, out_h},
                .d2v = {1.0f, -0.1f},                                   // infinite far plane, near 0.1, not inverted
                .mv_scale = {1.0f / render_w, 1.0f / render_h},         // FSR's: the vectors are in pixels
                .delta_s = (float)dt_s,
                .frame_index = (float)f->number,
                .tan_half_fov = 1.0f};
    *f->consts = k;

    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkImageLayout general = VK_IMAGE_LAYOUT_GENERAL, ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkCommandBuffer c = f->cmd;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(c, &bi));
    const uint32_t q = 2 * (uint32_t)(f - frames);
    vkCmdResetQueryPool(c, query, q, 2);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query, q);
    barrier(c, color.img, VK_IMAGE_LAYOUT_UNDEFINED, general, all);
    barrier(c, depth.img, VK_IMAGE_LAYOUT_UNDEFINED, general, all);
    barrier(c, motion.img, VK_IMAGE_LAYOUT_UNDEFINED, general, all);
    barrier(c, output.img, VK_IMAGE_LAYOUT_UNDEFINED, general, all);
    Object push = {{f->pos[0], f->pos[1]}, {f->prev[0], f->prev[1]}, 200.0f, (uint32_t)f->number, f->light,
                   f->work};
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, scene_pipe);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, scene_layout, 0, 1, &scene_set, 0, NULL);
    vkCmdPushConstants(c, scene_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(c, (render_w + 7) / 8, (render_h + 7) / 8, 1);
    barrier(c, color.img, general, ro, all);
    barrier(c, depth.img, general, ro, all);
    barrier(c, motion.img, general, ro, all);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, upscale_pipe);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, upscale_layout, 0, 1, &f->upscale, 0, NULL);
    vkCmdDispatch(c, (out_w + 7) / 8, (out_h + 7) / 8, 1);
    barrier(c, output.img, general, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, all);
    VkImage img = sc_img[f->image];
    // from TRANSFER: the stage the submit waits for the acquire at
    barrier(c, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit blit = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        {{0}, {out_w, out_h, 1}},
                        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        {{0}, {sc_w, sc_h, 1}}};
    vkCmdBlitImage(c, output.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &blit, VK_FILTER_LINEAR);
    barrier(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, all);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query, q + 1);
    VK(vkEndCommandBuffer(c));
}

static void submit(Frame *f) {
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO,
                       .waitSemaphoreCount = 1,
                       .pWaitSemaphores = &f->acquired,
                       .pWaitDstStageMask = &wait,
                       .commandBufferCount = 1,
                       .pCommandBuffers = &f->cmd,
                       .signalSemaphoreCount = 1,
                       .pSignalSemaphores = &rendered[f->image]};
    VK(vkResetFences(dev, 1, &f->done));
    VK(vkQueueSubmit(queue, 1, &si, f->done));
}

static void present(Frame *f) {
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &rendered[f->image],
                           .swapchainCount = 1,
                           .pSwapchains = &swapchain,
                           .pImageIndices = &f->image};
    VkResult r = vkQueuePresentKHR(queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
        out_of_date = 1;
    else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        DIE("vkQueuePresentKHR returned %d", r);
}

// the frame cap: an absolute grid, restarted after a stall
static void limit(void) {
    static uint64_t next;
    if (opt.fps <= 0)
        return;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t now = t.tv_sec * 1000000000ull + t.tv_nsec, step = (uint64_t)(1e9 / opt.fps);
    if (now > next + step)
        next = now;
    t.tv_sec = next / 1000000000ull;
    t.tv_nsec = next % 1000000000ull;
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    next += step;
}

// a square going left and right at 400 render pixels a second
static float object_x(double s) {
    double span = render_w - 200.0, d = fmod(s * 400.0, 2 * span);
    return (float)(100.0 + (d < span ? d : 2 * span - d));
}

static uint32_t xorshift(uint32_t *x) {
    *x ^= *x << 13, *x ^= *x >> 17, *x ^= *x << 5;
    return *x;
}

static void sleep_until(double ms) {
    struct timespec t = {(time_t)(ms / 1000), (long)(fmod(ms, 1000.0) * 1e6)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
}

// the bridge's live control file of this process (docs/arquitetura.md), whole or not at all
static void write_ctl(const char *text) {
    const char *run = getenv("XDG_RUNTIME_DIR");
    char dir[256], path[300], part[320];
    snprintf(dir, sizeof dir, "%s/xessb", run && *run ? run : "/tmp");
    mkdir(dir, 0700);
    snprintf(path, sizeof path, "%s/ctl.%d", dir, (int)getpid());
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "w");
    if (!f)
        DIE("cannot write %s", part);
    for (; *text; text++)
        fputc(*text == ';' ? '\n' : *text, f);
    fputc('\n', f);
    if (fclose(f) | rename(part, path))
        DIE("cannot write %s", path);
}

// the next line of the plan, applied: 1; not written yet: 0; "end": -1
static int next_block(FILE *plan) {
    char line[1024];
    const long at = ftell(plan);
    clearerr(plan);
    if (!fgets(line, sizeof line, plan) || !strchr(line, '\n')) {
        fseek(plan, at, SEEK_SET);
        return 0;
    }
    if (!strncmp(line, "end", 3))
        return -1;
    opt.gpu = 0, opt.iter = 0, opt.share = -1, opt.settle = 0, opt.frames = 0, opt.gap = 200, opt.ctl[0] = 0; // own
    for (char *word = strtok(line, " \n"); word; word = strtok(NULL, " \n"))
        set_option(word);
    if (opt.ctl[0])
        write_ctl(opt.ctl);
    return 1;
}

// the "user"
static int command_thread(void *unused) {
    (void)unused;
    uint32_t x = opt.seed;
    const SDL_WindowID win = SDL_GetWindowID(window);
    double next = cmd_from, group[8];
    const int first = n_cmds; // of this block: the thread of the one before is over
    for (int i = 0; i != opt.commands && first + i < MAX_CMDS; i++) {
        next += opt.gap + opt.gap * xorshift(&x) / UINT32_MAX;
        if (next >= cmd_to - CMD_MARGIN_MS)
            break;
        sleep_until(next);
        const int k = i % opt.ndelay;
        if (!k)
            memcpy(group, opt.delay, sizeof group);
        const int j = k + xorshift(&x) % (opt.ndelay - k);
        Cmd *c = &cmds[first + i];
        c->delay = group[j];
        group[j] = group[k];
        SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .windowID = win, .which = first + i + 1, .scancode = CMD_KEY,
                               .key = SDLK_F24, .down = true}};
        c->t0 = now_ms();
        if (c->delay > 0)
            sleep_until(c->t0 + c->delay);
        c->pushed = SDL_PushEvent(&e);
        n_cmds = first + i + 1;
    }
    return 0;
}

static void write_data(const Row *row, uint64_t n) {
    FILE *f = fopen("cmds.csv", "w"), *g = fopen("frames.csv", "w");
    if (!f || !g)
        DIE("cannot write cmds.csv and frames.csv");
    fprintf(f, "id,delay_ms,t0,pushed,t1,frame\n");
    for (int i = 0; i < n_cmds; i++)
        fprintf(f, "%d,%g,%.3f,%d,%.3f,%llu\n", i + 1, cmds[i].delay, cmds[i].t0, cmds[i].pushed, cmds[i].t1,
                (unsigned long long)cmds[i].frame);
    fprintf(g, "frame,start,read,acquired,recorded,call,ret,light,gpu_ms\n");
    for (uint64_t i = 0; i < n; i++)
        fprintf(g, "%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%.3f\n", (unsigned long long)i, row[i].start, row[i].read,
                row[i].acquired, row[i].recorded, row[i].call, row[i].ret, row[i].light, row[i].gpu);
    if (fclose(f) | fclose(g))
        DIE("cannot write cmds.csv and frames.csv");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    read_options(argc, argv);
    if (opt.seconds == 0) {
        make_device();
        printf("device created, no window asked for\n");
        stop(0);
    }
    open_window();
    make_device();
    // the probe's layer is loaded with the device: between two blocks it is asked for what it has recorded
    void (*probe_flush)(void) = NULL;
    FILE *plan = NULL;
    if (opt.plan) {
        const char *slash = strrchr(argv[0], '/');
        char probe[1024];
        snprintf(probe, sizeof probe, "%.*s/libVkLayer_latprobe.so", slash ? (int)(slash - argv[0]) : 1,
                 slash ? argv[0] : ".");
        void *lib = dlopen(probe, RTLD_NOW | RTLD_NOLOAD);
        if (!lib || !(probe_flush = (void (*)(void))dlsym(lib, "latprobe_flush")))
            DIE("a plan needs the probe layer: %s is not loaded", probe);
        if (!(plan = fopen(opt.plan, "r")) || next_block(plan) != 1)
            DIE("no block in %s", opt.plan);
    }
    sc_w = win_w, sc_h = win_h;
    make_swapchain(VK_NULL_HANDLE);
    make_resources();
    int swapped = 0, changed = 0;
    if (opt.resizes && !opt.swap_w)
        DIE("resizes= needs size=WxH");

    double start = now_ms(), from = start, to = 0, last = start, waiting = 0; // waiting: for the plan, since then
    int block = 1;
    double switched = 0; // the switch of the block that is settling
    uint64_t counted = 0; // its first frame after the bridge read it
    uint32_t sized = 0; // the GPU work of the first block
    int measured = 0, hidden = 0;
    uint32_t light = 0;
    float prev = object_x(0);
    Row *row = NULL;
    size_t rows = 0;
    SDL_Thread *commander = NULL;
    work = opt.iter ? (uint32_t)opt.iter : opt.gpu > 0 ? 16 : 0;
    uint64_t n;
    uint32_t load = opt.seed * 2654435761u | 1; // its own stream: the same loads whatever the commands draw
    for (n = 0;; n++) {
        Frame *f = &frames[n % FRAMES];
        limit();
        const double begun = now_ms();
        VkResult r = vkWaitForFences(dev, 1, &f->done, VK_TRUE, 5000000000ull);
        if (r)
            DIE("frame %llu: the GPU did not finish in 5 s (%d)", (unsigned long long)n, r);
        double t = now_ms();
        if (!to && n) { // the clock starts with the first present done: creating XeFG takes seconds inside frame 0
            from = t + WARMUP_MS;
            to = from + opt.seconds * 1000.0;
            cmd_from = from, cmd_to = to;
            if (opt.commands && !(commander = SDL_CreateThread(command_thread, "commands", NULL)))
                DIE("SDL_CreateThread: %s", SDL_GetError());
            if (plan)
                printf("BLOCK %d from=%.3f to=%.3f\n", block, from, to);
        }
        if (n >= rows && !(row = realloc(row, (rows = rows ? 2 * rows : 4096) * sizeof *row)))
            DIE("out of memory");
        row[n] = (Row){0};
        if (f->used) { // the GPU time of the frame that last had this slot
            uint64_t ts[2];
            VK(vkGetQueryPoolResults(dev, query, 2 * (uint32_t)(f - frames), 2, sizeof ts, ts, sizeof *ts,
                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            const double ms = (ts[1] - ts[0]) * tick_ms;
            row[n - FRAMES].gpu = ms;
            // sized in the warm-up and then left alone; every 8 frames, so that the time read is of the current size
            if (opt.gpu > 0 && !opt.iter && (!to || t < from) && n % 8 == 0 && ms > 0) {
                const double k = opt.gpu / ms;
                work = (uint32_t)(work * (k < 0.5 ? 0.5 : k > 2 ? 2 : k) + 0.5);
                work += !work;
            }
        }
        int commanded = 0;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == CMD_KEY && e.key.which - 1 < MAX_CMDS) {
                cmds[e.key.which - 1].t1 = now_ms();
                cmds[e.key.which - 1].frame = n;
                commanded = 1;
            }
            if (e.type == SDL_EVENT_QUIT) {
                fprintf(stderr, "INVALID: the window was closed\n");
                stop(3);
            }
            if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_MINIMIZED ||
                e.type == SDL_EVENT_WINDOW_OCCLUDED) {
                printf("window event 0x%x at %.3f ms\n", e.type, t);
                if (to && t >= from && t < to)
                    hidden = 1;
            }
        }
        if (to && t >= to + (plan ? BLOCK_TAIL_MS : TAIL_MS)) {
            if (!plan)
                break;
            if (!waiting) { // the block is over: hand its data to whoever reads the files
                if (commander)
                    SDL_WaitThread(commander, NULL), commander = NULL;
                write_data(row, n);
                probe_flush();
                printf("DONE %d fps=%.3f\n", block, measured / opt.seconds);
                sized = block == 1 ? work : sized;
                measured = 0;
                waiting = t;
            }
            const int next = next_block(plan);
            if (next < 0 || t - waiting > PLAN_WAIT_MS)
                break;
            if (next) { // the frames go on while the plan is read: the switch counts from here
                block++;
                waiting = 0;
                work = opt.share >= 0 ? (uint32_t)(sized * opt.share + 0.5) : (uint32_t)opt.iter;
                switched = now_ms(), counted = 0;
                from = to = HUGE_VAL; // settling
            }
        }
        if (from == HUGE_VAL) {
            if (!counted && t >= switched + CTL_MS)
                counted = n;
            if (counted && n >= counted + opt.frames && t >= switched + opt.settle) {
                from = now_ms();
                to = from + opt.seconds * 1000.0;
                cmd_from = from, cmd_to = to;
                if (opt.commands && !(commander = SDL_CreateThread(command_thread, "commands", NULL)))
                    DIE("SDL_CreateThread: %s", SDL_GetError());
                printf("BLOCK %d from=%.3f to=%.3f\n", block, from, to);
            }
        }
        const double got = now_ms(); // the frame's input is read
        while (now_ms() < got + opt.cpu)
            ;
        if (swapped < opt.swaps && to && t >= from + (swapped + 1) * opt.seconds * 1000.0 / (opt.swaps + 1)) {
            const int destroy_first = swapped++ >= opt.swaps / 2;
            opt.fifo = !opt.fifo;
            if (opt.swap_w)
                sc_w = swapped % 2 ? opt.swap_w : win_w, sc_h = swapped % 2 ? opt.swap_h : win_h;
            replace_swapchain(destroy_first);
            printf("SWAP %d t=%.3f %s\n", swapped, now_ms(), destroy_first ? "destroyed first" : "as oldSwapchain");
        } else if (out_of_date) {
            replace_swapchain(0);
        }
        if (changed < opt.resizes + opt.renders && to && from != HUGE_VAL &&
            t >= from + (changed + 1) * opt.seconds * 1000.0 / (opt.resizes + opt.renders + 1))
            change(changed++);
        for (;;) {
            r = vkAcquireNextImageKHR(dev, swapchain, 5000000000ull, f->acquired, VK_NULL_HANDLE, &f->image);
            if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
                break;
            if (r != VK_ERROR_OUT_OF_DATE_KHR)
                DIE("vkAcquireNextImageKHR returned %d", r);
            printf("OUT_OF_DATE at %.3f ms\n", now_ms());
            replace_swapchain(0);
        }
        const double acquired = now_ms();
        f->number = n;
        if (commanded) {
            light = !light;
            printf("MARK frame=%llu t=%.3f light=%u\n", (unsigned long long)n, got, light);
        }
        f->light = light;
        f->work = opt.vary > 0
                      ? (uint32_t)(work * (1 + (2.0 * xorshift(&load) / UINT32_MAX - 1) * opt.vary / 100) + 0.5)
                      : work;
        f->prev[0] = prev, f->prev[1] = f->pos[1] = render_h / 2.0f;
        f->pos[0] = prev = object_x((t - start) / 1000.0);
        record(f, (t - last) / 1000.0);
        last = t;
        const double recorded = now_ms();
        submit(f);
        double p = now_ms();
        present(f);
        f->used = 1;
        row[n] = (Row){begun, got, acquired, recorded, p, now_ms(), 0, light};
        if (to && p >= from && p < to)
            measured++;
    }
    if (commander)
        SDL_WaitThread(commander, NULL); // its last command is CMD_MARGIN_MS before the end of the window
    SDL_EventFilter filter;
    void *data;
    printf("event filter: %s\n", SDL_GetEventFilter(&filter, &data) ? "installed" : "none");
    printf("load: gpu work %u\n", work);
    write_data(row, n);
    printf("RESULT window_start_ms=%.3f window_end_ms=%.3f frames=%d fps=%.3f\n", from, to, measured,
           measured / opt.seconds);
    for (int i = 0; i < FRAMES; i++)
        vkWaitForFences(dev, 1, &frames[i].done, VK_TRUE, 5000000000ull);
    // destroying the swapchain stops the bridge's presenter and makes the probe write its records. No
    // vkDeviceWaitIdle before it: the presenter may still be submitting
    vkDestroySwapchainKHR(dev, swapchain, NULL);
    if (hidden) {
        fprintf(stderr, "INVALID: the window lost focus or was hidden during the measurement\n");
        stop(3);
    }
    stop(0);
}
