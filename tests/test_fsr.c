// The FSR passes outside any game: real SPIR-V through the real tracking and xb_CmdDispatch, over a fake device and a
// fake libxess. Built and run by test_fsr.py:
//   test_fsr classify FILE.spv...                       one line per file: class, FSR 2/3 flags, path
//   test_fsr fsr4 SPD PRE MODEL1 .. MODEL12 POST RCAS FSR3   the FSR 4 frame, sharpening on and off, and switching
//   test_fsr fsr2 LUM PREPARE RECONSTRUCT CLIP LOCK ACCUMULATE ACCUMULATE_SHARPEN RCAS ACCUMULATE_HIRES
//                 RECONSTRUCT_HIRES FSR3                     the FSR 2 frame of one version (PREPARE is - in 2.2)
//   test_fsr aside FSR3 DIR                              what makes the bridge stand aside (DIR: an empty folder)
// device.c and track.c are included for their maps
#include <sys/mman.h>
#include "../src/layer/device.c"
#include "../src/layer/track.c"
#include "../src/layer/config.h"
#include "../src/layer/fsr.h"
#include "../src/layer/sharpen.h"
#include "../src/layer/xess.h"

static int fails;
static void check(int ok, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("%s ", ok ? "ok  " : "FAIL");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
    fails += !ok;
}

static uint32_t *load(const char *path, size_t *words) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint32_t *w = malloc((size_t)n);
    if (fread(w, 1, (size_t)n, f) != (size_t)n)
        exit(1);
    fclose(f);
    *words = (size_t)n / 4;
    return w;
}
static const char *const kClass[] = {"other", "pre", "model", "post", "rcas", "spd"};

// ---- the fake device ----
static uintptr_t g_h = 100, g_fixed_view, g_set_pool;
static int g_native;
static uint8_t g_ubo[4096];
static VkResult noop() { return VK_SUCCESS; }
static VkResult mk_handle(void *o) {
    *(uint64_t *)o = ++g_h;
    return VK_SUCCESS;
}
static VkResult mk_module(VkDevice d, const void *ci, const void *a, VkShaderModule *o) { return mk_handle(o); }
static VkResult mk_pipes(VkDevice d, VkPipelineCache c, uint32_t n, const void *ci, const void *a, VkPipeline *o) {
    for (uint32_t i = 0; i < n; i++)
        mk_handle(&o[i]);
    return VK_SUCCESS;
}
// what sharpen.c asks of the device, counted: its images, barriers, the pass and the number it leaves for the CPU
static struct {
    int images, freed, no_image, barriers, passes, pushed, marks;
    VkImage last_bar;
    VkImageView from, to;
    VkDeviceSize strength;
    uint32_t serial;
    uint8_t mem[101 * 256 + 16];
} SH;
static VkResult mk_image(VkDevice d, const void *ci, const void *a, VkImage *o) {
    SH.images++;
    return SH.no_image ? VK_ERROR_OUT_OF_DEVICE_MEMORY : mk_handle(o);
}
static void rm_image(VkDevice d, VkImage i, const void *a) { SH.freed++; }
static PFN_vkVoidFunction dev_proc(VkDevice d, const char *n) {
    return !strcmp(n, "vkDestroyImage") ? (PFN_vkVoidFunction)rm_image : (PFN_vkVoidFunction)noop;
}
static void requirements(VkDevice d, uint64_t o, VkMemoryRequirements *r) { *r = (VkMemoryRequirements){4096, 1, 1}; }
static VkResult mk_memory(VkDevice d, const void *ci, const void *a, VkDeviceMemory *o) { return mk_handle(o); }
static void memory_properties(VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties *m) {
    memset(m, 0, sizeof *m);
    m->memoryTypeCount = 1;
    m->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}
static void barrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags t, VkDependencyFlags f, uint32_t nm,
                    const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                    const VkImageMemoryBarrier *i) {
    SH.barriers++;
    if (ni)
        SH.last_bar = i->image;
}
static void push_set(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                     const VkWriteDescriptorSet *w) {
    SH.pushed = 1;
    SH.from = w[0].pImageInfo->imageView;
    SH.to = w[1].pImageInfo->imageView;
    SH.strength = w[2].pBufferInfo->offset;
}
static void update_buffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkDeviceSize s, const void *p) {
    SH.marks++;
    memcpy(&SH.serial, p, 4);
}
static void gpu_done(void) { memcpy(SH.mem + 101 * 256, &SH.serial, 4); } // what the recorded passes would write
static VkResult mk_view(VkDevice d, const void *ci, const void *a, VkImageView *o) {
    if (g_fixed_view)
        return *o = (VkImageView)g_fixed_view, VK_SUCCESS;
    return mk_handle(o);
}
static VkResult mk_buffer(VkDevice d, const void *ci, const void *a, VkBuffer *o) { return mk_handle(o); }
static VkResult map_mem(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **pp) {
    *pp = m == (VkDeviceMemory)1 ? g_ubo : SH.mem; // (1: the game's constants)
    return VK_SUCCESS;
}
// like a pool that is reset every frame: the same handles come back
static VkResult alloc_sets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *o) {
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++)
        o[i] = (VkDescriptorSet)(0x100000 + ++g_set_pool);
    return VK_SUCCESS;
}
static void count_dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    if (SH.pushed) // only sharpen.c pushes: the game's passes here bind sets
        SH.passes++, SH.pushed = 0;
    else
        g_native++;
}

// ---- the fake libxess ----
static int g_nexec;
static xess_vk_execute_params_t g_p;
static xess_vk_init_params_t g_ip;
static int g_no10; // the fake XeSS does not write 10-bit images
static float g_vel[2];
static xess_result_t x_create(VkInstance i, VkPhysicalDevice p, VkDevice d, xess_context_handle_t *o) {
    *o = (xess_context_handle_t)1;
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_destroy(xess_context_handle_t c) { return XESS_RESULT_SUCCESS; }
static xess_result_t x_opt_in(xess_context_handle_t c, const xess_2d_t *out, xess_quality_settings_t q, xess_2d_t *o,
                              xess_2d_t *mn, xess_2d_t *mx) {
    o->x = out->x * 2 / 3, o->y = out->y * 2 / 3;
    mn->x = mn->y = 1;
    *mx = *out;
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_build(xess_context_handle_t c, VkPipelineCache p, uint32_t b, uint32_t f) {
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_init(xess_context_handle_t c, const xess_vk_init_params_t *p) {
    g_ip = *p;
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_exec(xess_context_handle_t c, VkCommandBuffer cb, const xess_vk_execute_params_t *p) {
    g_p = *p;
    g_nexec++;
    if (g_no10 && p->outputTexture.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_vel(xess_context_handle_t c, float x, float y) {
    g_vel[0] = x, g_vel[1] = y;
    return XESS_RESULT_SUCCESS;
}
static xess_result_t x_jit(xess_context_handle_t c, float x, float y) { return XESS_RESULT_SUCCESS; }

// ---- the game ----
static Dev D;
static struct { void *key; } dev_obj, cb_obj;
#define DEV ((VkDevice)&dev_obj)
#define CMD ((VkCommandBuffer)&cb_obj)

typedef struct {
    VkPipeline pipe;
    Mod *m;
} Pass;
static Pass pass(const char *path) {
    size_t n;
    uint32_t *w = load(path, &n);
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, n * 4, w};
    VkComputePipelineCreateInfo pi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    Pass p;
    xb_CreateShaderModule(DEV, &ci, 0, &pi.stage.module);
    xb_CreateComputePipelines(DEV, VK_NULL_HANDLE, 1, &pi, 0, &p.pipe);
    p.m = parse_spv(w, n);
    free(w);
    return p;
}

// one image per resource name, made the first time a pass binds it
static struct {
    char name[44];
    VkImageView view;
} res[64];
static int nres;
static VkImageView make_view(VkFormat f, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = (VkExtent3D){w, h, 1};
    VkImage img;
    xb_CreateImage(DEV, &ci, 0, &img);
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.format = f;
    VkImageView v;
    xb_CreateImageView(DEV, &vi, 0, &v);
    return v;
}
static uint32_t g_outw = 1920, g_outh = 1080;
static VkImageView view_of(const char *name) {
    for (int i = 0; i < nres; i++)
        if (!strcmp(res[i].name, name))
            return res[i].view;
    VkFormat f = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (strstr(name, "depth"))
        f = VK_FORMAT_D32_SFLOAT;
    else if (strstr(name, "velocity") || strstr(name, "motion"))
        f = VK_FORMAT_R16G16_SFLOAT;
    int out = strstr(name, "output") != NULL;
    snprintf(res[nres].name, sizeof res[0].name, "%s", name);
    res[nres].view = make_view(f, out ? g_outw : 1920, out ? g_outh : 1080);
    return res[nres++].view;
}

#define MLSR_OFF 256 // after the pre-pass weights, so that reading the wrong block shows
static VkBuffer g_buf;
static VkDeviceSize ubo_off(const char *name) {
    return !strcmp(name, "cbPass_Weights") ? 0 : !strncmp(name, "cbRCAS", 6) ? 1024 : !strcmp(name, "cbSPD") ? 1536
                                                                                                           : MLSR_OFF;
}
static int run(const Pass *p) { // bind everything the shader declares and dispatch; returns 1 if it ran natively
    uint32_t nsets = 1;
    for (int i = 0; i < p->m->nrb; i++)
        if (p->m->rb[i].set >= nsets)
            nsets = p->m->rb[i].set + 1; // FSR 2 has its samplers in set 0 and everything else in set 1
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, 0, nsets};
    VkDescriptorSet set[4];
    xb_AllocateDescriptorSets(DEV, &ai, set);
    for (int i = 0; i < p->m->nrb; i++) {
        const RB *r = &p->m->rb[i];
        VkDescriptorImageInfo ii = {0, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo bi = {g_buf, 0, 256};
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set[r->set];
        w.dstBinding = r->binding;
        w.descriptorCount = 1;
        if (r->ubo) {
            bi.offset = ubo_off(r->name);
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w.pBufferInfo = &bi;
        } else {
            ii.imageView = view_of(r->name);
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &ii;
        }
        xb_UpdateDescriptorSets(DEV, 1, &w, 0, 0);
    }
    xb_CmdBindPipeline(CMD, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    xb_CmdBindDescriptorSets(CMD, VK_PIPELINE_BIND_POINT_COMPUTE, VK_NULL_HANDLE, 0, nsets, set, 0, 0);
    int before = g_native;
    xb_CmdDispatch(CMD, 1, 1, 1);
    return g_native - before;
}
static void begin(void) {
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    g_set_pool = 0;
    xb_BeginCommandBuffer(CMD, &bi);
}

// the video memory reading asks the instance: nothing to report here
static PFN_vkVoidFunction no_proc(VkInstance i, const char *n) {
    return !strcmp(n, "vkGetPhysicalDeviceMemoryProperties") ? (PFN_vkVoidFunction)memory_properties : NULL;
}
static void setup(void) {
    void **a = (void **)&D.DestroyDevice, **b = (void **)(&D.UpdateTpl + 1);
    while (a < b)
        *a++ = (void *)noop;
    D.CreateShaderModule = (void *)mk_module;
    D.CreateComputePipelines = (void *)mk_pipes;
    D.CreateImage = (void *)mk_image;
    D.CreateImageView = (void *)mk_view;
    D.CreateBuffer = (void *)mk_buffer;
    D.MapMemory = map_mem;
    D.AllocateDescriptorSets = alloc_sets;
    D.CmdDispatch = count_dispatch;
    D.CmdPipelineBarrier = barrier;
    D.CmdPushDescriptorSet = push_set;
    D.CmdUpdateBuffer = update_buffer;
    D.GetImageMemoryRequirements = (void *)requirements;
    D.GetBufferMemoryRequirements = (void *)requirements;
    D.AllocateMemory = (void *)mk_memory;
    D.gdpa = dev_proc;
    D.inst = calloc(1, sizeof *D.inst);
    D.inst->gipa = no_proc;
    D.on = 1;
    D.sr_state = 1;
    dev_obj.key = cb_obj.key = &D;
    map_put(&g_dev, (uint64_t)(uintptr_t)&D, &D);
    X.create = x_create, X.destroy = x_destroy, X.opt_in = x_opt_in, X.build = x_build, X.init = x_init,
    X.exec = x_exec, X.vel = x_vel, X.jit = x_jit;
    VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, 0, 0, sizeof g_ubo};
    xb_CreateBuffer(DEV, &ci, 0, &g_buf);
    xb_BindBufferMemory(DEV, g_buf, (VkDeviceMemory)1, 0);
    void *p;
    xb_MapMemory(DEV, (VkDeviceMemory)1, 0, sizeof g_ubo, 0, &p);
}

// ---- sharpening ----
static int game_out(const char *out) { return g_p.outputTexture.imageView == view_of(out); }
// one frame and what sharpen.c recorded in it
static int sh_frame(int (*frame)(void)) {
    SH.barriers = SH.passes = SH.marks = 0;
    return frame();
}
static VkImage image_of(VkImageView v) { return ((ViewI *)map_get(&g_views, (uint64_t)v))->img; }
// frame: one frame of the upscaler under test, returns XeSS' executions; out: the image it writes; fixed: only one size
static void sharpening(const char *up, int (*frame)(void), const char *out, int fixed) {
    g_sharpness = 0;
    sh_frame(frame); // (the views exist from here on)
    int images = SH.images, n = sh_frame(frame);
    check(n == 1 && game_out(out) && !SH.passes && !SH.marks && SH.images == images && SH.barriers == 8,
          "%s, sharpness 0: as without it (XeSS %d, passes %d, images %d, barriers %d)", up, n, SH.passes,
          SH.images - images, SH.barriers);

    g_sharpness = 50;
    for (int i = 0; i < 2; i++) {
        n = sh_frame(frame);
        check(n == 1 && SH.passes == 1 && SH.images == images + 1 && !game_out(out) &&
                  SH.from == g_p.outputTexture.imageView && SH.to == view_of(out) && SH.strength == 50 * 256 &&
                  SH.barriers == 12 && SH.last_bar == image_of(view_of(out)) &&
                  g_p.outputTexture.format == VK_FORMAT_R16G16B16A16_SFLOAT,
              "%s, sharpness 50, frame %d: XeSS %d into an image of ours, one pass (%d) into the game's", up, i, n,
              SH.passes);
    }

    if (fixed) { // (the fake FSR 3 pass renders at 1920x1080: the sizes below do not fit it)
        g_sharpness = 0;
        sh_free(&D);
        return;
    }

    // another output size: the old image waits for the GPU
    ImgI *gi = map_get(&g_imgs, (uint64_t)image_of(view_of(out)));
    int freed = SH.freed;
    gi->w = 1600, gi->h = 900;
    sh_frame(frame);
    check(SH.passes == 1 && SH.images == images + 2 && SH.freed == freed && g_p.outputTexture.width == 1600,
          "%s, new size: a new image, the old one kept while the GPU may be on it (freed %d)", up, SH.freed - freed);
    gpu_done();
    sh_frame(frame);
    check(SH.passes == 1 && SH.freed == freed + 1, "%s, the GPU done: the old image freed (%d)", up, SH.freed - freed);

    // an image that cannot be made: XeSS writes the game's, and it is not tried again every frame
    SH.no_image = 1;
    gi->w = 1280, gi->h = 720;
    images = SH.images;
    for (int i = 0; i < 2; i++) {
        n = sh_frame(frame);
        check(n == 1 && !SH.passes && game_out(out) && SH.images == images + 1,
              "%s, image not made, frame %d: XeSS into the game's image, passes %d, tries %d", up, i, SH.passes,
              SH.images - images);
    }
    SH.no_image = 0;
    gi->w = g_outw, gi->h = g_outh;

    // an 8-bit output: XeSS writes 10 bits, or the game's format when it will not
    ViewI *gv = map_get(&g_views, (uint64_t)view_of(out));
    VkFormat was = gv->fmt;
    gv->fmt = VK_FORMAT_R8G8B8A8_UNORM;
    n = sh_frame(frame);
    check(n == 1 && SH.passes == 1 && g_p.outputTexture.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32,
          "%s, 8-bit output: XeSS writes format %d", up, g_p.outputTexture.format);
    g_no10 = 1;
    n = sh_frame(frame);
    check(n == 3 && SH.passes == 1 && g_p.outputTexture.format == VK_FORMAT_R8G8B8A8_UNORM && !game_out(out),
          "%s, 10 bits refused: XeSS %d (retried), then format %d, passes %d", up, n, g_p.outputTexture.format,
          SH.passes);
    n = sh_frame(frame);
    check(n == 1 && SH.passes == 1 && g_p.outputTexture.format == VK_FORMAT_R8G8B8A8_UNORM, "%s, next frame: XeSS %d",
          up, n);
    g_no10 = 0;
    gv->fmt = was;

    g_sharpness = 0;
    gpu_done();
    sh_frame(frame);
    check(!SH.passes && game_out(out) && SH.barriers == 8, "%s, back to 0: XeSS into the game's image, passes %d", up,
          SH.passes);
    sh_free(&D);
    check(SH.freed == freed + 4 && !SH.no_image, "%s: every image of ours freed (%d)", up, SH.freed - freed);
}

// ---- FSR 4 ----
struct Mlsr { // ffx_vk_fsr4_v07_provider.c
    float inv_size[2], scale[2], inv_scale[2], jitter[2], mv_scale[2], tex_size[2], max_render[2], mvjc[2];
    uint32_t width, height, reset, width_lr, height_lr;
    float pre_exposure, prev_pre_exposure;
    uint32_t rcas_enabled;
    float sharpness, pad;
};
static void constants(int rcas, int reset, float jx, float jy) {
    struct Mlsr c = {{1.0f / 1920, 1.0f / 1080}, {1.5f, 1.5f}, {0.667f, 0.667f}, {jx, jy}, {1.0f, -1.0f}};
    c.tex_size[0] = c.max_render[0] = 3840, c.tex_size[1] = c.max_render[1] = 2160;
    c.width = 1920, c.height = 1088;
    c.reset = (uint32_t)reset;
    c.width_lr = 1280, c.height_lr = 720;
    c.pre_exposure = 1;
    c.rcas_enabled = (uint32_t)rcas;
    memset(g_ubo, 0x7b, sizeof g_ubo);
    memcpy(g_ubo + MLSR_OFF, &c, sizeof c);
}

static Pass spd, pre, model[12], post, rcas, fsr3;
typedef struct {
    int native, execs;
} Got;
static Got frame(int sharpen, int reset) {
    int n = g_nexec;
    Got g = {0, 0};
    constants(sharpen, reset, 0.25f, -0.125f);
    begin();
    g.native += run(&spd);
    g.native += run(&pre);
    for (int i = 0; i < 12; i++)
        g.native += run(&model[i]);
    g.native += run(&post);
    if (sharpen)
        g.native += run(&rcas);
    g.execs = g_nexec - n;
    return g;
}
static Got frame3(void) {
    int n = g_nexec;
    memset(g_ubo, 0, sizeof g_ubo);
    begin();
    Got g = {run(&fsr3), 0};
    g.execs = g_nexec - n;
    return g;
}
static int run_fsr4(void) { return frame(1, 0).execs; }
static int run_fsr3(void) { return frame3().execs; }
static int inputs_ok(const char *out) {
    return g_p.outputTexture.imageView == view_of(out) && g_p.colorTexture.imageView == view_of("r_input_color") &&
           g_p.depthTexture.imageView == view_of("r_depth") && g_p.velocityTexture.imageView == view_of("r_velocity");
}

static int fsr4(char **f) {
    setup();
    spd = pass(f[0]);
    pre = pass(f[1]);
    for (int i = 0; i < 12; i++)
        model[i] = pass(f[2 + i]);
    post = pass(f[14]);
    rcas = pass(f[15]);
    fsr3 = pass(f[16]);

    Got g = frame(1, 0);
    check(g.execs == 1 && g.native == 1 && inputs_ok("rw_rcas_output"),
          "first frame, sharpening on: XeSS %d, native dispatches %d (the auto exposure one, before any pre-pass)",
          g.execs, g.native);
    check(g_p.inputWidth == 1280 && g_p.inputHeight == 720 && g_ip.outputResolution.x == 1920 &&
              g_ip.outputResolution.y == 1080 && g_p.jitterOffsetX == 0.25f && g_p.jitterOffsetY == -0.125f &&
              g_vel[0] == 1280 && g_vel[1] == -720 && !(g_ip.initFlags & XESS_INIT_FLAG_INVERTED_DEPTH) &&
              !g_p.resetHistory,
          "values: render %ux%u -> %ux%u, jitter %g %g, mv scale %g %g, flags 0x%x, reset %u", g_p.inputWidth,
          g_p.inputHeight, g_ip.outputResolution.x, g_ip.outputResolution.y, g_p.jitterOffsetX, g_p.jitterOffsetY,
          g_vel[0], g_vel[1], g_ip.initFlags, g_p.resetHistory);
    check(g_up_in == 4, "upscaler seen: FSR%d", g_up_in);
    size_t sets = g_sets.n;
    g = frame(1, 0);
    check(g.execs == 1 && !g.native && !g_p.resetHistory, "second frame: XeSS %d, native %d, reset %u", g.execs,
          g.native, g_p.resetHistory);
    check(g_sets.n == sets && sets == 16, "descriptor set records: %zu after one frame, %zu after two", sets, g_sets.n);
    g = frame(1, 1);
    check(g.execs == 1 && g_p.resetHistory, "reset asked by the game: reset %u", g_p.resetHistory);
    g = frame(0, 0);
    check(g.execs == 1 && !g.native && inputs_ok("rw_mlsr_output_color") && !g_p.resetHistory,
          "sharpening off: XeSS %d at the post-pass, native %d, reset %u", g.execs, g.native, g_p.resetHistory);

    LV.inv = 1;
    g = frame(1, 0);
    check(g.execs == 1 && (g_ip.initFlags & XESS_INIT_FLAG_INVERTED_DEPTH), "inverted forced: flags 0x%x",
          g_ip.initFlags);
    LV.inv = -1;

    begin(); // a game's own shader with the RCAS names, no pre-pass before it
    int n = g_nexec;
    check(run(&rcas) == 1 && g_nexec == n, "RCAS pass with no pre-pass before it runs as it is");

    g = frame3();
    check(g.execs == 1 && !g.native && g_up_in == 3 && g_p.resetHistory, "back to FSR 3: XeSS %d, FSR%d, reset %u",
          g.execs, g_up_in, g_p.resetHistory);
    g = frame(1, 0);
    check(g.execs == 1 && g_up_in == 4 && g_p.resetHistory, "to FSR 4: XeSS %d, FSR%d, reset %u", g.execs, g_up_in,
          g_p.resetHistory);
    g = frame(1, 0);
    check(g.execs == 1 && !g_p.resetHistory, "next frame: reset %u", g_p.resetHistory);

    sharpening("FSR 4", run_fsr4, "rw_rcas_output", 0);
    g_sharpness = 100; // FSR 4 writing part of a larger image: that part alone
    ImgI *gi = map_get(&g_imgs, (uint64_t)image_of(view_of("rw_rcas_output")));
    gi->w = 2560, gi->h = 1440;
    sh_frame(run_fsr4);
    check(SH.passes == 1 && g_p.outputTexture.width == 1920 && g_p.outputTexture.height == 1080 &&
              SH.strength == 100 * 256,
          "FSR 4 in part of a 2560x1440 image: an image of %ux%u", g_p.outputTexture.width, g_p.outputTexture.height);
    gi->w = 1920, gi->h = 1080;
    g_sharpness = 0;
    sh_free(&D);

    LV.sr = 0;
    g = frame(1, 0);
    check(!g.execs && g.native == 16, "XeSS off: XeSS %d, native dispatches %d of 16", g.execs, g.native);
    LV.sr = 1;

    g_fixed_view = 0x200000;
    make_view(VK_FORMAT_R8G8B8A8_UNORM, 8, 8);
    ViewI *v = map_get(&g_views, g_fixed_view);
    size_t views = g_views.n;
    make_view(VK_FORMAT_R16_SFLOAT, 8, 8);
    check(map_get(&g_views, g_fixed_view) == v && g_views.n == views && v->fmt == VK_FORMAT_R16_SFLOAT,
          "view handle seen before: record reused");
    return fails;
}

// ---- FSR 2 ----
// cbFSR2 as AMD declares it (ffx_fsr2_callbacks_glsl.h), std140
struct Cb20 { // 2.0, 2.1
    int32_t render[2], display[2], luma_dim[2], luma_level, frame_index;
    float display_rcp[2], jitter[2], d2v[4], depthclip[2], lockstatus[2], reactive[2], mv_scale[2], downscale[2];
    float pre_exposure, tan_half_fov, jitter_cancel[2], seq, lock_life, lock_tick, dtime, dyn_res, mip_rcp;
};
struct Cb22 {
    int32_t render[2], max_render[2], display[2], color_dim[2], luma_dim[2], luma_level, frame_index;
    float d2v[4], jitter[2], mv_scale[2], downscale[2], jitter_cancel[2];
    float pre_exposure, prev_pre_exposure, tan_half_fov, seq, dtime, dyn_res, meters;
};
static int old_fsr2, inverted;
static void constants2(int frame_index) {
    const float eps = 1.1920929e-07f, n = 0.5f, f = 100.0f;
    memset(g_ubo, 0x7b, sizeof g_ubo);
    if (old_fsr2) { // ffx_fsr2.cpp, 2.0 and 2.1: fixed factors whatever the camera
        struct Cb20 c = {{1280, 720}, {1920, 1080}};
        c.frame_index = frame_index;
        c.jitter[0] = 0.25f, c.jitter[1] = -0.125f;
        c.d2v[0] = inverted ? eps : -1.0f - eps, c.d2v[1] = -1.0f, c.d2v[2] = inverted ? 0.1f : -0.200019985f;
        c.mv_scale[0] = 1.0f, c.mv_scale[1] = -1.0f;
        c.tan_half_fov = 0.9f, c.dtime = 1.0f / 60;
        memcpy(g_ubo + MLSR_OFF, &c, sizeof c);
    } else { // 2.2: from near and far
        struct Cb22 c = {{1280, 720}, {1280, 720}, {1920, 1080}};
        float q = inverted ? n / (f - n) : f / (n - f);
        c.frame_index = frame_index;
        c.d2v[0] = -q, c.d2v[1] = q * (inverted ? f : n);
        c.jitter[0] = 0.25f, c.jitter[1] = -0.125f;
        c.mv_scale[0] = 1.0f, c.mv_scale[1] = -1.0f;
        c.d2v[2] = c.tan_half_fov = 0.9f, c.d2v[3] = 0.5f, c.dtime = 1.0f / 60;
        memcpy(g_ubo + MLSR_OFF, &c, sizeof c);
    }
}

static Pass lum, prepare, reconstruct, clip, lock, acc[3], rcas2, reconstruct_hi;
static int has_prepare;
static Got frame2(int sharpen, int hires, int frame_index) {
    int n = g_nexec;
    Got g = {0, 0};
    constants2(frame_index);
    begin();
    g.native += run(&lum);
    if (has_prepare)
        g.native += run(&prepare);
    g.native += run(hires ? &reconstruct_hi : &reconstruct);
    g.native += run(&clip);
    g.native += run(&lock);
    g.native += run(&acc[hires ? 2 : sharpen]);
    if (sharpen)
        g.native += run(&rcas2);
    g.execs = g_nexec - n;
    return g;
}
static int run_fsr2(void) { return frame2(0, 0, 7).execs; }
static int inputs2_ok(void) {
    const char *depth = old_fsr2 ? "r_depth" : "r_input_depth",
               *mv = old_fsr2 ? "r_motion_vectors" : "r_input_motion_vectors";
    return g_p.outputTexture.imageView == view_of("rw_upscaled_output") &&
           g_p.colorTexture.imageView == view_of("r_input_color_jittered") &&
           g_p.depthTexture.imageView == view_of(depth) && g_p.velocityTexture.imageView == view_of(mv);
}
static int values_ok(float mvx, float mvy) {
    return g_p.inputWidth == 1280 && g_p.inputHeight == 720 && g_ip.outputResolution.x == 1920 &&
           g_p.jitterOffsetX == 0.25f && g_p.jitterOffsetY == -0.125f && g_vel[0] == mvx && g_vel[1] == mvy &&
           !!(g_ip.initFlags & XESS_INIT_FLAG_INVERTED_DEPTH) == inverted;
}

static int fsr2(char **f) {
    setup();
    lum = pass(f[0]);
    has_prepare = strcmp(f[1], "-") != 0;
    if (has_prepare)
        prepare = pass(f[1]);
    reconstruct = pass(f[2]);
    clip = pass(f[3]);
    lock = pass(f[4]);
    acc[0] = pass(f[5]);
    acc[1] = pass(f[6]);
    rcas2 = pass(f[7]);
    acc[2] = pass(f[8]);
    reconstruct_hi = pass(f[9]);
    fsr3 = pass(f[10]);
    old_fsr2 = has_prepare;
    check(acc[0].m->accum && !acc[1].m->accum && rcas2.m->accum,
          "rw_upscaled_output: accumulate %d, accumulate with sharpening %d, RCAS %d", acc[0].m->accum,
          acc[1].m->accum, rcas2.m->accum);

    for (inverted = 0; inverted < 2; inverted++)
        for (int sharpen = 0; sharpen < 2; sharpen++) {
            Got g[3];
            int reset[3], ok = 1;
            for (int i = 0; i < 3; i++) {
                g[i] = frame2(sharpen, 0, i);
                reset[i] = g_p.resetHistory;
                ok &= g[i].execs == 1 && !g[i].native && inputs2_ok() && values_ok(1280, -720) &&
                      !(g_ip.initFlags & XESS_INIT_FLAG_HIGH_RES_MV);
            }
            check(ok && reset[0] && !reset[1] && !reset[2],
                  "sharpening %d, inverted %d: XeSS %d %d %d, native %d, reset %d %d %d, mv scale %g %g, flags 0x%x",
                  sharpen, inverted, g[0].execs, g[1].execs, g[2].execs, g[0].native, reset[0], reset[1], reset[2],
                  g_vel[0], g_vel[1], g_ip.initFlags);
        }
    inverted = 1;
    Consts *k = &cb_of(CMD)->c; // as frame generation reads it (fg_capture)
    float a = old_fsr2 ? 0 : -0.5f / 99.5f, b = old_fsr2 ? 0.1f : 0.5f * 100 / 99.5f;
    check(fabsf(k->d2v[0] - a) < 1e-5f && fabsf(k->d2v[1] - b) < 1e-5f && k->tan_half_fov == 0.9f &&
              k->dtime == 1.0f / 60,
          "inverted depth factors {%g, %g}, tan half fov %g, frame time %g", k->d2v[0], k->d2v[1], k->tan_half_fov,
          k->dtime);
    inverted = 0;
    frame2(0, 0, 3);
    a = old_fsr2 ? 1 : 100 / 99.5f, b = old_fsr2 ? -0.2f : -0.5f * 100 / 99.5f;
    k = &cb_of(CMD)->c;
    check(fabsf(k->d2v[0] - a) < 1e-4f && fabsf(k->d2v[1] - b) < 1e-4f, "depth factors {%g, %g}", k->d2v[0], k->d2v[1]);

    Got g = frame2(1, 0, 4);
    check(g.execs == 1 && !g_p.resetHistory, "next index: reset %u", g_p.resetHistory);
    g = frame2(1, 0, 1);
    check(g.execs == 1 && g_p.resetHistory, "the index went back: reset %u", g_p.resetHistory);

    g = frame2(0, 1, 2);
    check(g.execs == 1 && !g.native && inputs2_ok() && values_ok(1920, -1080) &&
              (g_ip.initFlags & XESS_INIT_FLAG_HIGH_RES_MV),
          "display-resolution motion vectors: mv scale %g %g, flags 0x%x", g_vel[0], g_vel[1], g_ip.initFlags);

    check(g_up_in == 2, "upscaler seen: FSR%d", g_up_in);
    g = frame3();
    check(g.execs == 1 && g_up_in == 3 && g_p.resetHistory, "to FSR 3: FSR%d, reset %u", g_up_in, g_p.resetHistory);
    g = frame2(0, 0, 5);
    check(g.execs == 1 && g_up_in == 2 && g_p.resetHistory, "back to FSR 2: FSR%d, reset %u", g_up_in,
          g_p.resetHistory);

    sharpening("FSR 2", run_fsr2, "rw_upscaled_output", 0);
    sharpening("FSR 3", run_fsr3, "rw_upscaled_output", 1);

    LV.sr = 0;
    g = frame2(1, 0, 6);
    check(!g.execs && g.native >= 6, "XeSS off: XeSS %d, native dispatches %d", g.execs, g.native);
    return fails;
}

// ---- standing aside ----
static int g_verdict, g_created, g_destroyed; // what the Wine side reports (-1: nothing), and the contexts
static xess_result_t g_create_r, g_init_r;
static xess_result_t a_create(VkInstance i, VkPhysicalDevice p, VkDevice d, xess_context_handle_t *o) {
    g_created++;
    if (g_verdict >= 0)
        sr_xmx_verdict((uint32_t)g_verdict);
    *o = (xess_context_handle_t)1;
    return g_create_r;
}
static xess_result_t a_destroy(xess_context_handle_t c) { return g_destroyed++, XESS_RESULT_SUCCESS; }
static xess_result_t a_init(xess_context_handle_t c, const xess_vk_init_params_t *p) { return g_init_r; }
static const char *a_missing(void) { return "no Intel DLLs"; }
// a device that has not tried XeSS yet, then two FSR 3 frames: want is the reason, NULL when XeSS has to run
static void aside_case(const char *what, int verdict, int create_r, int init_r, int lost, const char *want) {
    D.sr_state = 0, D.xctx = NULL, g_sr_off = NULL;
    g_verdict = verdict, g_create_r = create_r, g_init_r = init_r, g_created = g_destroyed = 0;
    Got a = frame3(), b = frame3();
    const char *got = g_sr_off;
    int ok = want ? got && !strcmp(got, want) && !a.execs && a.native == !lost && !b.execs && b.native == 1
                  : !got && a.execs == 1 && !a.native && b.execs == 1 && !b.native;
    check(ok, "%s: \"%s\", XeSS %d %d, the game's %d %d, contexts %d made %d destroyed", what, got ? got : "XeSS runs",
          a.execs, b.execs, a.native, b.native, g_created, g_destroyed);
}
static int aside(const char *shader, const char *dir) {
    setup();
    fsr3 = pass(shader);
    X.tried = 1, X.h = dlopen(NULL, RTLD_NOW);
    X.create = a_create, X.destroy = a_destroy, X.init = a_init;
    int none = (int)0x7fffffff; // the bridge's answer when the call is not there
    aside_case("all in place", 1, 0, 0, 0, NULL);
    aside_case("XeSS on DP4a, no XMX layer mapped", 0, 0, 0, 0, "no XMX layer");
    check(g_created == 1 && g_destroyed == 1, "the DP4a context is not kept");
    aside_case("no runtime", -1, none, 0, 0, "no Wine runtime");
    aside_case("no self-test report, no XMX layer mapped", -1, 0, 0, 0, "no XMX layer");
    char so[512]; // (a file with the layer's name, mapped: what xmx_layer_loaded looks for)
    snprintf(so, sizeof so, "%s/libVkLayer_xess_xmx.so", dir);
    FILE *f = fopen(so, "w+");
    fputc(0, f), fflush(f);
    void *layer = mmap(NULL, 1, PROT_READ, MAP_PRIVATE, fileno(f), 0);
    fclose(f);
    check(layer != MAP_FAILED, "a stand-in of the XMX layer is mapped");
    aside_case("no self-test report", -1, 0, 0, 0, "XMX not confirmed");
    munmap(layer, 1);
    X.missing = a_missing; // (NULL in the other cases, as in an older libxess.so)
    aside_case("the bridge reports a DLL missing", 1, 0, 0, 0, "no Intel DLLs");
    check(!g_created, "nothing asked of the runtime");
    X.missing = NULL;
    aside_case("xessVKCreateContext fails", 1, XESS_RESULT_ERROR_DEVICE, 0, 0, "XeSS did not start");
    aside_case("xessVKInit fails (one frame lost)", 1, 0, XESS_RESULT_ERROR_DEVICE, 1, "XeSS did not start");

    char helper[512], bin[512], ocloc[600];
    snprintf(helper, sizeof helper, "%s/tools/cm-compile.sh", dir);
    setenv("XMX_LAYER_HELPER", helper, 1);
    aside_case("no compile script", 1, 0, 0, 0, "no kernel compiler");
    check(!g_created, "nothing asked of the runtime");
    snprintf(bin, sizeof bin, "%s/tools", dir);
    mkdir(bin, 0700);
    fclose(fopen(helper, "w"));
    aside_case("compile script, no ocloc", 1, 0, 0, 0, "no kernel compiler");
    snprintf(bin, sizeof bin, "%s/igc", dir);
    mkdir(bin, 0700);
    snprintf(bin, sizeof bin, "%s/igc/neo", dir);
    mkdir(bin, 0700);
    snprintf(bin, sizeof bin, "%s/igc/neo/bin", dir);
    mkdir(bin, 0700);
    snprintf(ocloc, sizeof ocloc, "%s/ocloc-1", bin);
    fclose(fopen(ocloc, "w"));
    chmod(ocloc, 0700);
    aside_case("ocloc beside the script", 1, 0, 0, 0, NULL);
    setenv("XMX_IGC_DIR", "/nonexistent", 1);
    aside_case("XMX_IGC_DIR without ocloc", 1, 0, 0, 0, "no kernel compiler");
    return fails;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "classify")) {
        for (int i = 2; i < argc; i++) {
            size_t n;
            uint32_t *w = load(argv[i], &n);
            Mod *m = parse_spv(w, n);
            printf("%s %d %d %s\n", kClass[m->fsr4], m->fsr, m->accum, argv[i]);
            free(m);
            free(w);
        }
        return 0;
    }
    if (argc == 19 && !strcmp(argv[1], "fsr4"))
        return fsr4(argv + 2) != 0;
    if (argc == 4 && !strcmp(argv[1], "aside"))
        return aside(argv[2], argv[3]) != 0;
    if (argc == 13 && !strcmp(argv[1], "fsr2"))
        return fsr2(argv + 2) != 0;
    fprintf(stderr, "usage: see the head of tests/test_fsr.c\n");
    return 2;
}
