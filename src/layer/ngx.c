#include "common.h"
#include "xess.h"
#include "track.h"
#include "fg.h"
#include "config.h"
#include "device.h"

// ---- NVIDIA NGX stand-in: a game's DLSS (Super Resolution) calls are answered here and drawn by XeSS ----
// The game dlopens "libnvidia-ngx.so.1" and calls NVSDK_NGX_VULKAN_*; this file is exported by the layer itself, and
// libnvidia-ngx.so.1 is a symlink to the layer's library. NVSDK_NGX_Parameter is an Itanium C++ object with 17 virtual
// functions (Set x8, Get x8, Reset), built here by hand.
#define NGXAPI __attribute__((visibility("default")))
#define NGX_OK 1u
#define NGX_FAIL 0xBAD00000u
#define NGX_NOTSUP 0xBAD00001u
#define NGX_BADARG 0xBAD00005u
typedef struct {
    char k[44];
    int t;
    union {
        unsigned long long u;
        float f;
        double d;
        int i;
        unsigned ui;
        void *p;
    } v;
} NP;
typedef struct NGXP {
    void **vt;
    NP e[112];
    int n;
} NGXP;
enum { T_ULL = 1, T_F, T_D, T_UI, T_I, T_P };
static NP *ngp_find(NGXP *o, const char *k, int make) {
    for (int i = 0; i < o->n; i++)
        if (!strcmp(o->e[i].k, k))
            return &o->e[i];
    if (!make || o->n >= 112)
        return NULL;
    NP *e = &o->e[o->n++];
    snprintf(e->k, sizeof e->k, "%s", k);
    return e;
}
static void ngp_set(NGXP *o, const char *k, int t, double num, void *p) {
    NP *e = ngp_find(o, k, 1);
    if (!e)
        return;
    e->t = t;
    switch (t) {
    case T_ULL:
        e->v.u = (unsigned long long)num;
        break;
    case T_F:
        e->v.f = (float)num;
        break;
    case T_D:
        e->v.d = num;
        break;
    case T_UI:
        e->v.ui = (unsigned)num;
        break;
    case T_I:
        e->v.i = (int)num;
        break;
    default:
        e->v.p = p;
    }
}
static void s_ull(NGXP *o, const char *k, unsigned long long v) { ngp_set(o, k, T_ULL, (double)v, NULL); }
static void s_f(NGXP *o, const char *k, float v) { ngp_set(o, k, T_F, v, NULL); }
static void s_d(NGXP *o, const char *k, double v) { ngp_set(o, k, T_D, v, NULL); }
static void s_ui(NGXP *o, const char *k, unsigned v) { ngp_set(o, k, T_UI, v, NULL); }
static void s_i(NGXP *o, const char *k, int v) { ngp_set(o, k, T_I, v, NULL); }
static void s_d3d(NGXP *o, const char *k, void *v) { ngp_set(o, k, T_P, 0, v); }
static void s_p(NGXP *o, const char *k, void *v) { ngp_set(o, k, T_P, 0, v); }
static int ngp_num(NGXP *o, const char *k, double *out) {
    NP *e = ngp_find(o, k, 0);
    if (!e)
        return 0;
    switch (e->t) {
    case T_ULL:
        *out = (double)e->v.u;
        break;
    case T_F:
        *out = e->v.f;
        break;
    case T_D:
        *out = e->v.d;
        break;
    case T_UI:
        *out = e->v.ui;
        break;
    case T_I:
        *out = e->v.i;
        break;
    default:
        return 0;
    }
    return 1;
}
static unsigned g_ull(NGXP *o, const char *k, unsigned long long *r) {
    double v;
    if (!ngp_num(o, k, &v))
        return NGX_BADARG;
    *r = (unsigned long long)v;
    return NGX_OK;
}
static unsigned g_f(NGXP *o, const char *k, float *r) {
    double v;
    if (!ngp_num(o, k, &v))
        return NGX_BADARG;
    *r = (float)v;
    return NGX_OK;
}
static unsigned g_d(NGXP *o, const char *k, double *r) {
    double v;
    if (!ngp_num(o, k, &v))
        return NGX_BADARG;
    *r = v;
    return NGX_OK;
}
static unsigned g_ui(NGXP *o, const char *k, unsigned *r) {
    double v;
    if (!ngp_num(o, k, &v))
        return NGX_BADARG;
    *r = (unsigned)(long long)v;
    return NGX_OK;
}
static unsigned g_i(NGXP *o, const char *k, int *r) {
    double v;
    if (!ngp_num(o, k, &v))
        return NGX_BADARG;
    *r = (int)(long long)v;
    return NGX_OK;
}
static unsigned g_p(NGXP *o, const char *k, void **r) {
    NP *e = ngp_find(o, k, 0);
    if (!e || e->t != T_P)
        return NGX_BADARG;
    *r = e->v.p;
    return NGX_OK;
}
static void ngp_reset(NGXP *o) { o->n = 0; }
static void *g_ngx_vt[2 + 17] = {0,
                                 0,
                                 (void *)s_ull,
                                 (void *)s_f,
                                 (void *)s_d,
                                 (void *)s_ui,
                                 (void *)s_i,
                                 (void *)s_d3d,
                                 (void *)s_d3d,
                                 (void *)s_p,
                                 (void *)g_ull,
                                 (void *)g_f,
                                 (void *)g_d,
                                 (void *)g_ui,
                                 (void *)g_i,
                                 (void *)g_p,
                                 (void *)g_p,
                                 (void *)g_p,
                                 (void *)ngp_reset};
// (slot order: Set ULL F D UI I D3D11 D3D12 void*, Get ULL F D UI I D3D11 D3D12 void*, Reset; the two D3D slots are
// never used on Vulkan)
static NGXP *ngp_new(void) {
    NGXP *o = calloc(1, sizeof *o);
    o->vt = &g_ngx_vt[2];
    return o;
}
static NGXP *g_ngx_caps;
static VkInstance g_ngx_inst;
static VkPhysicalDevice g_ngx_phys;
static VkDevice g_ngx_dev;
typedef struct {
    unsigned feature, flags, w, h, ow, oh;
    int perf;
    Dev *D;
} NGXH;
static const float k_perf_ratio[] = {2.0f, 1.7f, 1.5f, 3.0f,
                                     1.3f, 1.0f}; // MaxPerf, Balanced, MaxQuality, UltraPerformance, UltraQuality, DLAA
static unsigned ngx_optimal(NGXP *p) {
    unsigned w, h;
    int q;
    if (g_ui(p, "Width", &w) != NGX_OK || g_ui(p, "Height", &h) != NGX_OK || g_i(p, "PerfQualityValue", &q) != NGX_OK)
        return NGX_FAIL;
    float r = q >= 0 && q < 6 ? k_perf_ratio[q] : 1.5f;
    unsigned ow = (unsigned)(w / r), oh = (unsigned)(h / r);
    s_f(p, "SuperSampling.ScaleFactor", 1.0f / r);
    s_f(p, "Scale", 1.0f / r);
    s_ui(p, "OutWidth", ow);
    s_ui(p, "OutHeight", oh);
    // dynamic range: from the output's half to its full size (the DLSS range), widened to take the mode's own size
    s_ui(p, "DLSS.Get.Dynamic.Min.Render.Width", ow < w / 2 ? ow : w / 2);
    s_ui(p, "DLSS.Get.Dynamic.Min.Render.Height", oh < h / 2 ? oh : h / 2);
    s_ui(p, "DLSS.Get.Dynamic.Max.Render.Width", q == 5 ? w : (ow > w ? ow : w));
    s_ui(p, "DLSS.Get.Dynamic.Max.Render.Height", q == 5 ? h : (oh > h ? oh : h));
    s_f(p, "Sharpness", 0.0f);
    return NGX_OK;
}
static void ngx_caps_fill(NGXP *c) {
    s_i(c, "SuperSampling.Available", 1);
    s_i(c, "SuperSampling.NeedsUpdatedDriver", 0);
    s_ui(c, "SuperSampling.MinDriverVersionMajor", 0);
    s_ui(c, "SuperSampling.MinDriverVersionMinor", 0);
    s_i(c, "SuperSampling.FeatureInitResult", (int)NGX_OK);
    s_p(c, "DLSSOptimalSettingsCallback", (void *)ngx_optimal);
    s_ui(c, "SuperSampling.MinDriverVersionMajor", 0);
}
static unsigned ngx_init_any(VkInstance i, VkPhysicalDevice p, VkDevice d) {
    g_ngx_inst = i;
    g_ngx_phys = p;
    g_ngx_dev = d;
    static int n;
    if (!n++)
        LOG("NGX stand-in: DLSS calls are drawn by XeSS");
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Init_Ext2(unsigned long long a, const void *path, VkInstance i, VkPhysicalDevice p,
                                           VkDevice d, void *g1, void *g2, int ver, const void *info) {
    return ngx_init_any(i, p, d);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Init_ProjectID_Ext(const char *pid, int et, const char *ev, const void *path,
                                                    VkInstance i, VkPhysicalDevice p, VkDevice d, void *g1, void *g2,
                                                    int ver, const void *info) {
    return ngx_init_any(i, p, d);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Init_Ext(unsigned long long a, const void *path, VkInstance i, VkPhysicalDevice p,
                                          VkDevice d, int ver, const void *info) {
    return ngx_init_any(i, p, d);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Init(unsigned long long a, const void *path, VkInstance i, VkPhysicalDevice p,
                                      VkDevice d, const void *info, int ver) {
    return ngx_init_any(i, p, d);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Init_with_ProjectID(const char *pid, int et, const char *ev, const void *path,
                                                     VkInstance i, VkPhysicalDevice p, VkDevice d, void *g1, void *g2,
                                                     const void *info, int ver) {
    return ngx_init_any(i, p, d);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_Shutdown(void) { return NGX_OK; }
NGXAPI unsigned NVSDK_NGX_VULKAN_Shutdown1(VkDevice d) { return NGX_OK; }
NGXAPI unsigned NVSDK_NGX_VULKAN_GetCapabilityParameters(NGXP **o) {
    if (!g_ngx_caps) {
        g_ngx_caps = ngp_new();
        ngx_caps_fill(g_ngx_caps);
    }
    *o = g_ngx_caps;
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_AllocateParameters(NGXP **o) {
    *o = ngp_new();
    ngx_caps_fill(*o);
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_DestroyParameters(NGXP *p) {
    if (p && p != g_ngx_caps)
        free(p);
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_GetScratchBufferSize(int f, const void *p, unsigned long long *sz) {
    if (sz)
        *sz = 0;
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_GetFeatureRequirements(VkInstance i, VkPhysicalDevice p, const void *info,
                                                        unsigned *out) {
    if (out)
        memset(out, 0, 16);
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(const void *info, unsigned *n, void **e) {
    if (n)
        *n = 0;
    if (e)
        *e = NULL;
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(VkInstance i, VkPhysicalDevice p,
                                                                       const void *info, unsigned *n, void **e) {
    if (n)
        *n = 0;
    if (e)
        *e = NULL;
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_CreateFeature1(VkDevice dev, VkCommandBuffer cmd, int feature, NGXP *p, NGXH **out) {
    if (feature != 1) {
        LOG("NGX stand-in: feature %d is not supported", feature);
        return NGX_NOTSUP;
    }
    NGXH *h = calloc(1, sizeof *h);
    h->feature = 1;
    h->D = dev_of(dev);
    if (!h->D || !sr_usable(h->D)) { // no XeSS on XMX here: the game is told so, and picks something else
        free(h);
        return NGX_FAIL;
    }
    g_ui(p, "Width", &h->w);
    g_ui(p, "Height", &h->h);
    g_ui(p, "OutWidth", &h->ow);
    g_ui(p, "OutHeight", &h->oh);
    g_i(p, "PerfQualityValue", &h->perf);
    int fl = 0;
    g_i(p, "DLSS.Feature.Create.Flags", &fl);
    h->flags = (unsigned)fl;
    *out = h;
    g_up_in = 10;
    LOG("NGX stand-in: DLSS feature %ux%u -> %ux%u, flags 0x%x (HDR %d, MV low res %d, jittered MV %d, inverted depth %d, auto exposure %d)",
        h->w, h->h, h->ow, h->oh, h->flags, fl & 1, (fl >> 1) & 1, (fl >> 2) & 1, (fl >> 3) & 1, (fl >> 6) & 1);
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_CreateFeature(VkCommandBuffer cmd, int feature, NGXP *p, NGXH **out) {
    return NVSDK_NGX_VULKAN_CreateFeature1(g_ngx_dev, cmd, feature, p, out);
}
NGXAPI unsigned NVSDK_NGX_VULKAN_ReleaseFeature(NGXH *h) {
    free(h);
    return NGX_OK;
}
typedef struct {
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat fmt;
    unsigned w, h;
} NRes;
static int ngx_res(NGXP *p, const char *k, xess_vk_image_view_info *o) {
    void *v;
    if (g_p(p, k, &v) != NGX_OK || !v)
        return 0;
    const NRes *r = v;
    o->imageView = r->view;
    o->image = r->image;
    o->subresourceRange = r->range;
    o->format = r->fmt;
    o->width = r->w;
    o->height = r->h;
    return 1;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_EvaluateFeature(VkCommandBuffer c, NGXH *h, NGXP *p, void *cb) {
    Dev *D = dev_of(c);
    if (!D || !h || h->feature != 1)
        return NGX_BADARG;
    if (!sr_usable(D))
        return NGX_FAIL;
    xess_vk_execute_params_t x;
    memset(&x, 0, sizeof x);
    if (!ngx_res(p, "Color", &x.colorTexture) || !ngx_res(p, "Depth", &x.depthTexture) ||
        !ngx_res(p, "MotionVectors", &x.velocityTexture) || !ngx_res(p, "Output", &x.outputTexture)) {
        LOG("NGX stand-in: an input is missing");
        return 0xBAD0000Au;
    }
    uint32_t ow = x.outputTexture.width, oh = x.outputTexture.height, rw = x.colorTexture.width,
             rh = x.colorTexture.height;
    unsigned sw, sh;
    if (g_ui(p, "DLSS.Render.Subrect.Dimensions.Width", &sw) == NGX_OK &&
        g_ui(p, "DLSS.Render.Subrect.Dimensions.Height", &sh) == NGX_OK && sw && sh)
        rw = sw, rh = sh;
    VkFormat df = x.depthTexture.format, mf = x.velocityTexture.format, cf = x.colorTexture.format;
    int hdr = h->flags & 1, inv = (h->flags >> 3) & 1;
    uint32_t flags = 0;
    int ldr = !hdr;
    if (LV.ldr >= 0)
        ldr = LV.ldr;
    (void)cf;
    if (ldr)
        flags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
    if ((h->flags >> 6) & 1 || (!ldr && (LV.autoexp >= 0 ? LV.autoexp : 0)))
        flags |= XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
    if (LV.inv >= 0)
        inv = LV.inv;
    if (inv)
        flags |= XESS_INIT_FLAG_INVERTED_DEPTH;
    if ((h->flags >> 2) & 1)
        flags |= XESS_INIT_FLAG_JITTERED_MV;
    if (!((h->flags >> 1) & 1) && x.velocityTexture.width > rw)
        flags |= XESS_INIT_FLAG_HIGH_RES_MV;
    if (!sr_context(D, ow, oh, rw, rh, flags))
        return NGX_FAIL;
    float jx = 0, jy = 0, sx = 1, sy = 1, exp = 1;
    int reset = 0;
    g_f(p, "Jitter.Offset.X", &jx);
    g_f(p, "Jitter.Offset.Y", &jy);
    g_f(p, "MV.Scale.X", &sx);
    g_f(p, "MV.Scale.Y", &sy);
    g_i(p, "Reset", &reset);
    if (g_f(p, "DLSS.Pre.Exposure", &exp) != NGX_OK || exp == 0) {
        exp = 1;
        g_f(p, "DLSS.Exposure.Scale", &exp);
        if (exp == 0)
            exp = 1;
    }
    float msx = sx * LV.mvs, msy = sy * LV.mvs;
    X.vel(D->xctx, msx, msy);
    X.jit(D->xctx, 1.0f, 1.0f);
    x.jitterOffsetX = jx * LV.jit;
    x.jitterOffsetY = jy * LV.jit;
    x.exposureScale = exp * LV.expo;
    x.inputWidth = rw;
    x.inputHeight = rh;
    x.resetHistory = reset != 0;
    if (LV.reset_n != LV.seen_reset) {
        LV.seen_reset = LV.reset_n;
        x.resetHistory = 1;
    }
    // NGX takes its resources in VK_IMAGE_LAYOUT_GENERAL
    const VkImageLayout R = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, G = VK_IMAGE_LAYOUT_GENERAL;
    const VkAccessFlags any = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    bar(D, c, &x.colorTexture, G, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &x.depthTexture, G, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &x.velocityTexture, G, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &x.outputTexture, G, G, any, any);
    xess_result_t r = xess_exec(D, c, &x, ow, oh, rw, rh, flags, msx, msy);
    bar(D, c, &x.colorTexture, R, G, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &x.depthTexture, R, G, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &x.velocityTexture, R, G, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &x.outputTexture, G, G, any, any);
    static int n;
    if (r || n++ < 3)
        LOG("NGX stand-in: xessVKExecute %s: render %ux%u -> %ux%u jitter %+.3f %+.3f mvscale %g,%g inverted %d ldr %d reset %u",
            rname(r), rw, rh, ow, oh, x.jitterOffsetX, x.jitterOffsetY, msx, msy, inv, ldr, x.resetHistory);
    if (r)
        return NGX_FAIL;
    g_exec++;
    Consts k;
    memset(&k, 0, sizeof k);
    fg_capture(D, c, &x, rw, rh, ow, oh, df, mf, vf_of(&x), G, G, inv, msx, msy, &k);
    return NGX_OK;
}
NGXAPI unsigned NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer c, NGXH *h, NGXP *p, void *cb) {
    return NVSDK_NGX_VULKAN_EvaluateFeature(c, h, p, cb);
}
// the SDK's C wrappers over the parameter object
NGXAPI void NVSDK_NGX_Parameter_SetULL(NGXP *o, const char *k, unsigned long long v) { s_ull(o, k, v); }
NGXAPI void NVSDK_NGX_Parameter_SetF(NGXP *o, const char *k, float v) { s_f(o, k, v); }
NGXAPI void NVSDK_NGX_Parameter_SetD(NGXP *o, const char *k, double v) { s_d(o, k, v); }
NGXAPI void NVSDK_NGX_Parameter_SetUI(NGXP *o, const char *k, unsigned v) { s_ui(o, k, v); }
NGXAPI void NVSDK_NGX_Parameter_SetI(NGXP *o, const char *k, int v) { s_i(o, k, v); }
NGXAPI void NVSDK_NGX_Parameter_SetVoidPointer(NGXP *o, const char *k, void *v) { s_p(o, k, v); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetULL(NGXP *o, const char *k, unsigned long long *r) { return g_ull(o, k, r); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetF(NGXP *o, const char *k, float *r) { return g_f(o, k, r); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetD(NGXP *o, const char *k, double *r) { return g_d(o, k, r); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetUI(NGXP *o, const char *k, unsigned *r) { return g_ui(o, k, r); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetI(NGXP *o, const char *k, int *r) { return g_i(o, k, r); }
NGXAPI unsigned NVSDK_NGX_Parameter_GetVoidPointer(NGXP *o, const char *k, void **r) { return g_p(o, k, r); }
