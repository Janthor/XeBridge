#include "common.h"
#include "xess.h"
#include "track.h"
#include "device.h"
#include "swapchain.h"
#include "sharpen.h"
#include "fg.h"
#include <dirent.h>

volatile int g_up_in; /* the upscaler the game runs: 0 not seen yet, 2 FSR 2, 3 FSR 3, 4 FSR 4, 10 DLSS */
struct XessLib X;
static int load_bridge(void) {
    if (X.tried)
        return X.h != NULL;
    X.tried = 1;
    char p[1024];
    const char *e = getenv("XESSB_LIB");
    snprintf(p, sizeof p, "%s", e ? e : "");
    if (!e)
        snprintf(p, sizeof p, "%s/lib/libxess.so", home());
    X.h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!X.h) {
        LOG("cannot load %s: %s", p, dlerror());
        return 0;
    }
#define L(n, f) *(void **)&X.f = dlsym(X.h, n)
    L("xessVKGetRequiredDeviceExtensions", req_dev_ext);
    L("xessVKGetRequiredDeviceFeatures", req_dev_feat);
    L("xessVKGetRequiredInstanceExtensions", req_inst_ext);
    L("xessVKCreateContext", create);
    L("xessDestroyContext", destroy);
    L("xessGetProperties", props);
    L("xessGetOptimalInputResolution", opt_in);
    L("xessVKBuildPipelines", build);
    L("xessVKInit", init);
    L("xessVKExecute", exec);
    L("xessSetVelocityScale", vel);
    L("xessSetJitterScale", jit);
    L("xessb_missing", missing);
    if (!X.exec || !X.create || !X.init) {
        LOG("libxess.so lacks entry points");
        dlclose(X.h);
        X.h = NULL;
        return 0;
    }
    return 1;
}
int xload(void) { // (also asked from the game's properties queries, when a spoof is on)
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int ok = load_bridge();
    pthread_mutex_unlock(&mu);
    return ok;
}
// ---- XeSS ----
const char *rname(int r) {
    static char b[16];
    snprintf(b, sizeof b, "%d", r);
    return b;
}
volatile int g_q_force, g_q_bad;
volatile unsigned long g_exec;
volatile int g_ctx_ow, g_ctx_oh, g_ctx_rw, g_ctx_rh, g_ctx_q;
volatile uint32_t g_ctx_flags;
// ---- standing aside ----
const char *volatile g_sr_off;
static volatile int g_xmx = -1; // the self-test's answer: -1 none yet, 0 XeSS would run on DP4a, 1 XMX
void sr_xmx_verdict(uint32_t ok) { g_xmx = ok == 1; }
void sr_off(Dev *D, const char *why) {
    if (D)
        D->sr_state = -1;
    if (!g_sr_off) { // (always printed: the one line that says why nothing changed)
        g_sr_off = why;
        fprintf(stderr, "xessb: XeSS and frame generation off, the game's own upscaler runs: %s\n", why);
    }
    if (FG.state > 0) // failed mid-run: nothing more will be captured
        fg_off(why);
}
// The XMX kernels are compiled at run time by the package's ocloc, found as cm-compile.sh is told to find it
static int compiler_missing(void) {
    const char *helper = getenv("XMX_LAYER_HELPER"), *igc = getenv("XMX_IGC_DIR");
    if (!helper)
        helper = getenv("ANV_CM_HELPER");
    if (igc && !*igc) // (cm-compile.sh takes an empty one as unset)
        igc = NULL;
    if (!helper && !igc)
        return 0; // nothing says where it is: not ours to judge
    if (helper && access(helper, R_OK))
        return 1;
    char d[1024];
    const char *slash = helper ? strrchr(helper, '/') : NULL;
    if (igc)
        snprintf(d, sizeof d, "%s/neo/bin", igc);
    else
        snprintf(d, sizeof d, "%.*s/../igc/neo/bin", slash ? (int)(slash - helper) : 1, slash ? helper : ".");
    DIR *dir = opendir(d);
    if (!dir)
        return 1;
    int missing = 1;
    for (struct dirent *e; missing && (e = readdir(dir));)
        if (!strncmp(e->d_name, "ocloc", 5) && !faccessat(dirfd(dir), e->d_name, X_OK, 0))
            missing = 0;
    closedir(dir);
    return missing;
}
static int xmx_layer_loaded(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return 0;
    char l[1024];
    int found = 0;
    while (!found && fgets(l, sizeof l, f))
        found = strstr(l, "libVkLayer_xess_xmx") != NULL;
    fclose(f);
    return found;
}
static const char *files_missing(void) {
    if (!xload())
        return "no libxess.so";
    const char *why = X.missing ? X.missing() : NULL; // the Wine runtime and Intel's DLLs
    return why ? why : compiler_missing() ? "no kernel compiler" : NULL;
}
const char *sr_static_off(uint32_t vendor, uint32_t device) {
    if (vendor != 0x8086)
        return "not an Intel GPU";
    if (!env_on("XESSB_SR", 1))
        return "XESSB_SR=0";
    // Xe2 and Xe3, the families the XMX layer serves on the package's driver
    if (!((device >= 0xb080 && device <= 0xb0ff) || (device >= 0xfd80 && device <= 0xfd8f) ||
          (device >= 0x6420 && device <= 0x64ff) || (device >= 0xe200 && device <= 0xe2ff)))
        return "GPU/Mesa without XMX";
    static const char *why;
    static int done; // (asked on every properties query of a spoofed game)
    if (!done) {
        why = files_missing();
        if (!why && !xmx_layer_loaded())
            why = "no XMX layer";
        done = 1;
    }
    return why;
}
// Before the first FSR pass is dropped: would XeSS run, and on XMX? Only a context tells (the self-test needs the
// finished device and the runtime), so one is made and thrown away. Never from vkCreateDevice: the loader's lock
static void sr_probe(Dev *D) {
    const char *why = files_missing();
    if (!why) {
        xess_context_handle_t ctx = NULL;
        g_xmx = -1;
        int r = (int)X.create(D->inst->h, D->phys, D->h, &ctx);
        why = g_xmx < 0 ? (r ? "no Wine runtime" : xmx_layer_loaded() ? "XMX not confirmed" : "no XMX layer")
              : !g_xmx  ? (xmx_layer_loaded() ? "GPU/Mesa without XMX" : "no XMX layer")
              : r       ? "XeSS did not start"
                        : NULL;
        if (!r)
            X.destroy(ctx);
    }
    if (why)
        sr_off(D, why);
    else {
        D->sr_state = 1;
        g_sr_off = NULL;
    }
}

int sr_context(Dev *D, uint32_t ow, uint32_t oh, uint32_t rw, uint32_t rh, uint32_t flags) {
    if (D->xctx && D->ow == ow && D->oh == oh && D->flags == flags && D->qreq == g_q_force) {
        xess_2d_t out = {ow, oh}, o, mn, mx;
        if (!X.opt_in(D->xctx, &out, (xess_quality_settings_t)D->quality, &o, &mn, &mx) && rw >= mn.x && rh >= mn.y &&
            rw <= mx.x && rh <= mx.y)
            return 1;
    }
    if (D->xctx) {
        X.destroy(D->xctx);
        D->xctx = NULL;
    }
    uint64_t mem = sw_vram_mib(D);
    xess_context_handle_t ctx = NULL;
    xess_result_t r = X.create(D->inst->h, D->phys, D->h, &ctx);
    if (r) {
        LOG("xessVKCreateContext %s", rname(r));
        sr_off(D, "XeSS did not start");
        return 0;
    }
    xess_2d_t out = {ow, oh};
    int q = -1;
    double best = 1e9;
    static const int qs[] = {106, 104, 103, 102, 101, 100, 105};
    int want = g_q_force;
    if (want) {
        xess_2d_t o, mn, mx;
        if (!X.opt_in(ctx, &out, (xess_quality_settings_t)want, &o, &mn, &mx) && rw >= mn.x && rh >= mn.y &&
            rw <= mx.x && rh <= mx.y) {
            q = want;
            g_q_bad = 0;
        } else {
            g_q_bad = want;
            LOG("XeSS preset %d does not fit the game's render size %ux%u (it expects %ux%u): using the automatic one",
                want, rw, rh, o.x, o.y);
        }
    }
    if (q < 0)
        for (unsigned i = 0; i < sizeof qs / sizeof *qs; i++) {
            xess_2d_t o, mn, mx;
            if (X.opt_in(ctx, &out, (xess_quality_settings_t)qs[i], &o, &mn, &mx))
                continue;
            if (rw < mn.x || rh < mn.y || rw > mx.x || rh > mx.y)
                continue;
            double d = (double)o.x > rw ? o.x - rw : rw - o.x;
            if (d < best)
                best = d, q = qs[i];
        }
    if (q < 0) {
        LOG("no XeSS quality for render %ux%u -> %ux%u", rw, rh, ow, oh);
        X.destroy(ctx);
        return 0;
    }
    if ((r = X.build(ctx, VK_NULL_HANDLE, 1, flags))) {
        LOG("xessVKBuildPipelines %s", rname(r));
        X.destroy(ctx);
        sr_off(D, "XeSS did not start");
        return 0;
    }
    xess_vk_init_params_t ip;
    memset(&ip, 0, sizeof ip);
    ip.outputResolution = out;
    ip.qualitySetting = (xess_quality_settings_t)q;
    ip.initFlags = flags;
    if ((r = X.init(ctx, &ip))) {
        LOG("xessVKInit %s", rname(r));
        X.destroy(ctx);
        sr_off(D, "XeSS did not start");
        return 0;
    }
    D->xctx = ctx;
    D->ow = ow;
    D->oh = oh;
    D->flags = flags;
    D->quality = q;
    D->qreq = g_q_force;
    g_ctx_ow = ow;
    g_ctx_oh = oh;
    g_ctx_rw = rw;
    g_ctx_rh = rh;
    g_ctx_q = q;
    g_ctx_flags = flags;
    LOG("XeSS context: %ux%u from %ux%u, quality %d, flags 0x%x", ow, oh, rw, rh, q, flags);
    uint64_t now = sw_vram_mib(D);
    LOG("vram: XeSS context: %llu -> %llu MiB (%+lld)", (unsigned long long)mem, (unsigned long long)now,
        (long long)(now - mem));
    xess_properties_t pr;
    if (X.props && !X.props(ctx, &out, &pr))
        LOG("vram: XeSS declares: temp buffers %llu bytes, temp textures %llu bytes",
            (unsigned long long)pr.tempBufferHeapSize, (unsigned long long)pr.tempTextureHeapSize);
    return 1;
}
// xessVKExecute refused (the context's quality does not suit this render size, e.g. native 100%): make the context
// again with the best-fitting quality and retry once
static xess_result_t exec_retry(Dev *D, VkCommandBuffer c, xess_vk_execute_params_t *p, uint32_t ow, uint32_t oh,
                                uint32_t rw, uint32_t rh, uint32_t flags, float msx, float msy) {
    g_xcmd = c;
    xess_result_t r = X.exec(D->xctx, c, p);
    g_xcmd = NULL;
    if (r && !D->retried) {
        D->retried = 1;
        D->qreq = -999;
        LOG("xessVKExecute %s at %ux%u with quality %d: making the context again", rname(r), rw, rh, D->quality);
        if (sr_context(D, ow, oh, rw, rh, flags)) {
            X.vel(D->xctx, msx, msy);
            X.jit(D->xctx, 1.0f, 1.0f);
            p->resetHistory = 1;
            g_xcmd = c;
            r = X.exec(D->xctx, c, p);
            g_xcmd = NULL;
        }
        D->retried = 0;
    }
    return r;
}
// with sharpening, XeSS writes an image of ours and the pass writes the game's (sharpen.c). p->outputTexture is the
// game's again on return: the caller's barriers and fg_capture want it
xess_result_t xess_exec(Dev *D, VkCommandBuffer c, xess_vk_execute_params_t *p, uint32_t ow, uint32_t oh, uint32_t rw,
                        uint32_t rh, uint32_t flags, float msx, float msy) {
    const xess_vk_image_view_info game = p->outputTexture;
    int sharp = sh_begin(D, c, &p->outputTexture, ow, oh);
    xess_result_t r = exec_retry(D, c, p, ow, oh, rw, rh, flags, msx, msy);
    if (r && sharp && sh_refused()) {
        p->outputTexture = game;
        sharp = sh_begin(D, c, &p->outputTexture, ow, oh);
        r = exec_retry(D, c, p, ow, oh, rw, rh, flags, msx, msy);
    }
    if (sharp && !r)
        sh_end(D, c, &p->outputTexture, &game);
    p->outputTexture = game;
    return r;
}
void bar(Dev *D, VkCommandBuffer c, const xess_vk_image_view_info *v, VkImageLayout from, VkImageLayout to,
         VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              NULL,
                              sa,
                              da,
                              from,
                              to,
                              VK_QUEUE_FAMILY_IGNORED,
                              VK_QUEUE_FAMILY_IGNORED,
                              v->image,
                              v->subresourceRange};
    D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                          NULL, 1, &b);
}
VkFormat vf_of(const xess_vk_execute_params_t *p) {
    ImgI *i = map_get(&g_imgs, (uint64_t)p->outputTexture.image);
    return i ? i->fmt : VK_FORMAT_UNDEFINED;
}

int sr_usable(Dev *D) {
    if (!D->on)
        return 0;
    if (!D->sr_state) {
        static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&mu);
        if (!D->sr_state)
            sr_probe(D);
        pthread_mutex_unlock(&mu);
    }
    return D->sr_state > 0;
}
