/* vulkan-1.dll for the in-process XeSS runtime. XeSS (a PE) sees a Vulkan loader; this one calls the game's own native
 * libvulkan, so the game's VkDevice and VkCommandBuffer are used as they are, nothing is wrapped. What XeSS finds
 * outside the Khronos registry (Intel's private structures, vkCmdPushXeSSDescriptorsINTEL) is answered here as the
 * layer VK_LAYER_XESS_xmx expects it. Ported from vkwrap.c of xess-xmx-linux (MIT, Hanasak); the heap mode for the
 * patched driver is left out: the layer serves stock Mesa. All native calls go through xb_call (xessb_unix.dll). */
/* vkwrap.c of xess-xmx-linux, which this file is ported from:
 *
 * MIT License
 *
 * Copyright (c) 2026 HHHHanasak1
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include <windows.h>
#include <vulkan/vulkan_core.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MSV __attribute__((ms_abi))
struct ncall {
    void *fn;
    uint64_t a[16];
    float f[8];
    uint64_t ret;
};
__declspec(dllimport) uint64_t xb_call(struct ncall *c);
#define NC(fn, ...) nc((void *)(fn), (uint64_t[16]){__VA_ARGS__})
static uint64_t nc(void *fn, const uint64_t *a) {
    struct ncall c = {fn};
    memcpy(c.a, a, 16 * 8);
    return xb_call(&c);
}
#define P(x) ((uint64_t)(uintptr_t)(x))

#include "thunks.inc"

typedef void *(*PFN_any)(void);
struct xtbl {
    void *a, *b, *c;
    void *gipa;
};
static struct xtbl *g_xt;
static void *sys_gipa, *sys_gdpa, *sys_csm, *sys_gpdp2, *sys_gpdp2khr, *sys_push, *g_instance;
static volatile LONG layer_ok = -1; /* -1 no device yet, 0 no layer (DP4a), 1 the layer serves this device */
static FILE *g_log;
static CRITICAL_SECTION log_cs;
static void logx(const char *fmt, ...) {
    if (!g_log)
        return;
    va_list ap;
    va_start(ap, fmt);
    EnterCriticalSection(&log_cs);
    vfprintf(g_log, fmt, ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&log_cs);
    va_end(ap);
}
static void *gipa(void *inst, const char *name) {
    if (g_xt)
        sys_gipa = g_xt->gipa;
    return (void *)NC(sys_gipa, P(inst), P(name));
}
static void *gdpa(void *dev, const char *name) { return (void *)NC(sys_gdpa, P(dev), P(name)); }

#define STYPE_INTEL_CM_MODULE 0x303268d0u
#define STYPE_INTEL_XESS_PROPS 0x303268d1u
#define PUSH_SET 0x58455353u
struct base {
    uint32_t sType;
    struct base *pNext;
};
static struct base *chain_unlink(const void *owner, uint32_t sType, struct base ***link) {
    for (struct base **l = &((struct base *)owner)->pNext; *l; l = &(*l)->pNext)
        if ((*l)->sType == sType) {
            struct base *s = *l;
            *l = s->pNext;
            *link = l;
            return s;
        }
    return NULL;
}

#define XMX_MAGIC 0x584d5843u
#define XMX_HASH_WG_Z 23
#define XMX_CANARY_WG_Z 19
static void placeholder(uint32_t *w, uint32_t z, uint32_t a, uint32_t b, uint32_t c) {
    const uint32_t words[] = {
        0x07230203, 0x00010000, 0,          9,          0,          0x00020011, 1,          0x0003000e, 0,
        1,          0x0005000f, 5,          1,          0x6e69616d, 0,          0x00060010, 1,          17,
        1,          1,          z,          0x00020013, 2,          0x00030021, 3,          2,          0x00040015,
        4,          32,         0,          0x0004002b, 4,          5,          a,          0x0004002b, 4,
        6,          b,          0x0004002b, 4,          7,          c,          0x00050036, 2,          1,
        0,          3,          0x000200f8, 8,          0x000100fd, 0x00010038,
    };
    memcpy(w, words, sizeof(words));
}
#define PLACEHOLDER_WORDS 51
static const char *const kdir = "C:\\igdext_kernels";
static uint64_t fnv1a(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
static BOOL write_once(const char *path, const void *data, size_t n) {
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
        return TRUE;
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%s.%lu.%lu.tmp", path, GetCurrentProcessId(), GetCurrentThreadId());
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
    const BOOL ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    if (!ok || !MoveFileExA(tmp, path, 0)) {
        DeleteFileA(tmp);
        return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
    }
    return TRUE;
}

/* CM kernel: its SPIR-V and options go to C:\igdext_kernels\<hash>.spv/.opt, the module becomes a placeholder with the
 * hash */
static int32_t MSV w_csm(void *dev, const VkShaderModuleCreateInfo *ci, const void *alloc, uint64_t *out) {
    struct base **link = NULL;
    struct base *cm = ci ? chain_unlink(ci, STYPE_INTEL_CM_MODULE, &link) : NULL;
    if (!cm)
        return (int32_t)NC(sys_csm, P(dev), P(ci), P(alloc), P(out));
    *link = cm;
    const char *opts = ((const char *const *)cm)[2] ? ((const char *const *)cm)[2] : "";
    const uint64_t h = fnv1a(fnv1a(14695981039346656037ull, ci->pCode, ci->codeSize), opts, strlen(opts));
    char p[MAX_PATH];
    CreateDirectoryA(kdir, NULL);
    snprintf(p, sizeof(p), "%s\\%016llx.spv", kdir, (unsigned long long)h);
    BOOL ok = write_once(p, ci->pCode, ci->codeSize);
    snprintf(p, sizeof(p), "%s\\%016llx.opt", kdir, (unsigned long long)h);
    ok = ok && write_once(p, opts, strlen(opts));
    uint32_t w[PLACEHOLDER_WORDS];
    placeholder(w, XMX_HASH_WG_Z, XMX_MAGIC, (uint32_t)h, (uint32_t)(h >> 32));
    VkShaderModuleCreateInfo pci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(w), w};
    const int32_t r = (int32_t)NC(sys_csm, P(dev), P(&pci), P(alloc), P(out));
    logx("CM kernel %016llx (%zu bytes, options \"%s\")%s -> placeholder %d", (unsigned long long)h, ci->codeSize, opts,
         ok ? "" : " FILES NOT WRITTEN", r);
    return r;
}

/* ---- shared resources: vkd3d-proton asks for VK_KHR_external_memory_win32; the native driver only has the fd flavour.
 * Handle types are translated, vkGetMemoryWin32HandleKHR is served by vkGetMemoryFdKHR. The HANDLE given back is a real
 * (event) handle so vkd3d can close/duplicate it; the fd behind it is kept in a table the runtime reads
 * (xessb_export_fd). */
#define ST_IMPORT_WIN32 1000073000u
#define ST_EXPORT_WIN32 1000073001u
#define ST_GET_WIN32 1000073003u
#define ST_IMPORT_FD 1000074000u
#define ST_GET_FD 1000074002u
#define ST_EXT_IMG 1000072001u
#define ST_EXT_BUF 1000072000u
#define ST_EXPORT_ALLOC 1000072002u
#define ST_EXT_IMG_FMT_INFO 1000071000u
#define ST_EXT_BUF_INFO 1000071002u
static uint32_t ht_fd(uint32_t t) { return (t & 0x7e) ? ((t & ~0x7eu) | 1u) : t; }
static struct {
    HANDLE h;
    int fd;
} g_exp[256];
static unsigned g_nexp;
static CRITICAL_SECTION g_exp_cs;
static void *sys_cdev, *sys_enumdev, *sys_getfd, *sys_alloc, *sys_cimg, *sys_cbuf, *sys_ifp2, *sys_ifp2khr, *sys_extbuf,
    *sys_extbufkhr;
static void fix_chain(const void *owner) {
    {
        char b[200];
        int n = 0;
        for (struct base *c = ((struct base *)owner)->pNext; c && n < 150; c = c->pNext)
            n += snprintf(b + n, 200 - n, " %u", c->sType);
        if (n)
            logx("chain(%u):%s", ((struct base *)owner)->sType, b);
    }
    for (struct base *c = ((struct base *)owner)->pNext; c; c = c->pNext) {
        uint32_t *t16 = (uint32_t *)((char *)c + 16), *t24 = (uint32_t *)((char *)c + 24);
        switch (c->sType) {
        case ST_EXT_IMG:
        case ST_EXT_BUF:
        case ST_EXPORT_ALLOC:
        case ST_EXT_IMG_FMT_INFO:
            *t16 = ht_fd(*t16);
            break; /* handleType(s) */
        case ST_EXT_BUF_INFO:
            *t24 = ht_fd(*t24);
            break; /* (flags, usage, handleType) */
        }
    }
}
static void fix_import(const void *owner) {
    for (struct base *c = ((struct base *)owner)->pNext; c; c = c->pNext)
        if (c->sType ==
            ST_IMPORT_WIN32) { /* {sType, pNext, handleType, handle, name} -> {sType, pNext, handleType, fd} */
            char *w = (char *)c;
            HANDLE h = *(HANDLE *)(w + 24);
            int fd = -1;
            EnterCriticalSection(&g_exp_cs);
            for (unsigned i = 0; i < g_nexp; i++)
                if (g_exp[i].h == h)
                    fd = g_exp[i].fd;
            LeaveCriticalSection(&g_exp_cs);
            c->sType = ST_IMPORT_FD;
            *(uint32_t *)(w + 16) = 1;
            *(int *)(w + 20) = fd;
            logx("import memory: handle %p -> fd %d", h, fd);
        }
}
static int32_t MSV w_alloc(void *dev, const void *ai, const void *alloc, uint64_t *out) {
    fix_chain(ai);
    fix_import(ai);
    return (int32_t)NC(sys_alloc, P(dev), P(ai), P(alloc), P(out));
}
static int32_t MSV w_cimg(void *dev, const void *ci, const void *alloc, uint64_t *out) {
    fix_chain(ci);
    return (int32_t)NC(sys_cimg, P(dev), P(ci), P(alloc), P(out));
}
static int32_t MSV w_cbuf(void *dev, const void *ci, const void *alloc, uint64_t *out) {
    fix_chain(ci);
    return (int32_t)NC(sys_cbuf, P(dev), P(ci), P(alloc), P(out));
}
static int32_t MSV w_ifp2(void *phys, const void *info, void *props) {
    fix_chain(info);
    return (int32_t)NC(sys_ifp2, P(phys), P(info), P(props));
}
static int32_t MSV w_ifp2khr(void *phys, const void *info, void *props) {
    fix_chain(info);
    return (int32_t)NC(sys_ifp2khr, P(phys), P(info), P(props));
}
static void MSV w_extbuf(void *phys, const void *info, void *props) {
    fix_chain(info);
    NC(sys_extbuf, P(phys), P(info), P(props));
}
static void MSV w_extbufkhr(void *phys, const void *info, void *props) {
    fix_chain(info);
    NC(sys_extbufkhr, P(phys), P(info), P(props));
}
static int32_t MSV w_getwin32(void *dev, const void *info, HANDLE *out) {
    if (!sys_getfd)
        sys_getfd = gdpa(dev, "vkGetMemoryFdKHR");
    if (!sys_getfd)
        return -3;            /* VK_ERROR_INITIALIZATION_FAILED-ish */
    const uint64_t *i = info; /* {sType|pad, pNext, memory, handleType} */
    struct {
        uint32_t sType;
        uint32_t pad;
        void *pNext;
        uint64_t memory;
        uint32_t handleType;
    } g = {ST_GET_FD, 0, NULL, i[2], 1};
    int fd = -1;
    int32_t r = (int32_t)NC(sys_getfd, P(dev), P(&g), P(&fd));
    if (r) {
        logx("vkGetMemoryFdKHR -> %d", r);
        return r;
    }
    HANDLE h = CreateEventA(NULL, FALSE, FALSE, NULL);
    EnterCriticalSection(&g_exp_cs);
    if (g_nexp < 256) {
        g_exp[g_nexp].h = h;
        g_exp[g_nexp].fd = fd;
        g_nexp++;
    }
    LeaveCriticalSection(&g_exp_cs);
    logx("export memory %llx -> fd %d (handle %p)", (unsigned long long)i[2], fd, h);
    *out = h;
    return 0;
}
__declspec(dllexport) int xessb_last_export_fd(void) {
    int fd = -1;
    EnterCriticalSection(&g_exp_cs);
    if (g_nexp)
        fd = g_exp[g_nexp - 1].fd;
    LeaveCriticalSection(&g_exp_cs);
    return fd;
}
__declspec(dllexport) int xessb_export_fd(HANDLE h) {
    int fd = -1;
    EnterCriticalSection(&g_exp_cs);
    for (unsigned i = 0; i < g_nexp; i++)
        if (g_exp[i].h == h)
            fd = g_exp[i].fd;
    LeaveCriticalSection(&g_exp_cs);
    return fd;
}
static int32_t MSV w_enumdev(void *phys, const char *layer, uint32_t *count, VkExtensionProperties *p) {
    if (layer)
        return (int32_t)NC(sys_enumdev, P(phys), P(layer), P(count), P(p));
    uint32_t n = 0;
    NC(sys_enumdev, P(phys), 0, P(&n), 0);
    VkExtensionProperties *all = calloc(n + 2, sizeof *all);
    uint32_t m = n;
    NC(sys_enumdev, P(phys), 0, P(&m), P(all));
    int fd = 0, win = 0;
    for (uint32_t i = 0; i < m; i++) {
        if (!strcmp(all[i].extensionName, "VK_KHR_external_memory_fd"))
            fd = 1;
        if (!strcmp(all[i].extensionName, "VK_KHR_external_memory_win32"))
            win = 1;
    }
    if (fd && !win) {
        strcpy(all[m].extensionName, "VK_KHR_external_memory_win32");
        all[m].specVersion = 1;
        m++;
    }
    int32_t r = 0;
    if (!p)
        *count = m;
    else {
        uint32_t c = *count < m ? *count : m;
        memcpy(p, all, c * sizeof *all);
        if (c < m)
            r = 5;
        *count = c;
    }
    free(all);
    return r;
}
static int32_t MSV w_cdev(void *phys, const VkDeviceCreateInfo *ci, const void *alloc, uint64_t *out) {
    VkDeviceCreateInfo n = *ci;
    const char **names = calloc(ci->enabledExtensionCount + 2, sizeof *names);
    uint32_t k = 0;
    int fd = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (!strcmp(e, "VK_KHR_external_memory_win32") || !strcmp(e, "VK_KHR_external_semaphore_win32"))
            continue;
        if (!strcmp(e, "VK_KHR_external_memory_fd"))
            fd = 1;
        names[k++] = e;
    }
    if (!fd)
        names[k++] = "VK_KHR_external_memory_fd";
    n.enabledExtensionCount = k;
    n.ppEnabledExtensionNames = names;
    int32_t r = (int32_t)NC(sys_cdev, P(phys), P(&n), P(alloc), P(out));
    free(names);
    return r;
}

static int xmx_kind(uint32_t device) {
    static const struct {
        uint32_t lo, hi;
        int kind;
    } ranges[] = {
        {0xb080, 0xb0ff, 2}, {0xfd80, 0xfd8f, 2}, {0x6420, 0x64ff, 2}, {0xe200, 0xe2ff, 2},
        {0x5690, 0x56ff, 1}, {0x7d51, 0x7d51, 1}, {0x7dd1, 0x7dd1, 1},
    };
    for (unsigned i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++)
        if (device >= ranges[i].lo && device <= ranges[i].hi)
            return ranges[i].kind;
    return 0;
}
static void props2(void *sys, void *phys, void *props) {
    struct base **link = NULL;
    struct base *x = props ? chain_unlink(props, STYPE_INTEL_XESS_PROPS, &link) : NULL;
    NC(sys, P(phys), P(props));
    if (!x)
        return;
    *link = x;
    const uint32_t vendor = *(const uint32_t *)((const uint8_t *)props + 24);
    const uint32_t device = *(const uint32_t *)((const uint8_t *)props + 28);
    uint32_t *f = (uint32_t *)((uint8_t *)x + 16);
    const int kind = vendor == 0x8086 ? xmx_kind(device) : 0;
    f[0] = kind != 0 && layer_ok == 1;
    f[1] = kind != 0;
    f[2] = 1;
    f[3] = kind == 2;
    f[4] = 0;
    logx("XeSS properties for %04x:%04x: supported %u, xmx %u, simd16 %u", vendor, device, f[0], f[1], f[3]);
}
static void MSV w_gpdp2(void *phys, void *props) { props2(sys_gpdp2, phys, props); }
static void MSV w_gpdp2khr(void *phys, void *props) { props2(sys_gpdp2khr, phys, props); }
static void MSV w_push(void *cb, uint32_t n, const void *writes) {
    NC(sys_push, P(cb), 1 /* COMPUTE */, 0, PUSH_SET, n, P(writes));
}

/* the layer answers a placeholder pipeline of workgroup 1x1x19 with a file: the proof that it serves this device */
static void layer_test(void *dev) {
    void *csm = gdpa(dev, "vkCreateShaderModule"), *dsm = gdpa(dev, "vkDestroyShaderModule"),
         *cpl = gdpa(dev, "vkCreatePipelineLayout"), *dpl = gdpa(dev, "vkDestroyPipelineLayout"),
         *ccp = gdpa(dev, "vkCreateComputePipelines"), *dp = gdpa(dev, "vkDestroyPipeline");
    char mark[MAX_PATH];
    snprintf(mark, sizeof(mark), "%s\\layer_canary", kdir);
    CreateDirectoryA(kdir, NULL);
    DeleteFileA(mark);
    LONG ok = 0;
    if (csm && dsm && cpl && dpl && ccp && dp) {
        uint32_t w[PLACEHOLDER_WORDS];
        placeholder(w, XMX_CANARY_WG_Z, XMX_MAGIC, 0x00414e43u, 0x7fa15952u);
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof(w), w};
        VkPipelineLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        uint64_t m = 0, l = 0, p = 0;
        if (!(int32_t)NC(csm, P(dev), P(&mci), 0, P(&m)) && !(int32_t)NC(cpl, P(dev), P(&lci), 0, P(&l))) {
            VkComputePipelineCreateInfo pci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                               NULL,
                                               0,
                                               {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                VK_SHADER_STAGE_COMPUTE_BIT, (VkShaderModule)m, "main"},
                                               (VkPipelineLayout)l,
                                               0,
                                               -1};
            if (!(int32_t)NC(ccp, P(dev), 0, 1, P(&pci), 0, P(&p)) && p)
                NC(dp, P(dev), p, 0);
            if (GetFileAttributesA(mark) != INVALID_FILE_ATTRIBUTES)
                ok = 1;
        }
        if (l)
            NC(dpl, P(dev), l, 0);
        if (m)
            NC(dsm, P(dev), m, 0);
    }
    InterlockedExchange(&layer_ok, ok);
    logx("layer self-test: %s",
         ok ? "the layer serves this device (XeSS on XMX)" : "no layer (the bridge stands aside rather than run DP4a)");
}
__declspec(dllexport) void xessb_selftest(void *instance, void *phys, void *device) {
    (void)phys;
    if (!sys_gdpa)
        sys_gdpa = gipa(instance, "vkGetDeviceProcAddr");
    layer_test(device);
    // the game-side layer (xess.c) decides from this whether XeSS may run at all: not on DP4a
    void *tell = gdpa(device, "vkXessbXmxVerdict");
    if (tell)
        NC(tell, (uint64_t)layer_ok);
}

static void *thunk_for(const char *name, void *sys) {
    for (size_t i = 0; i < sizeof(thunk_tab) / sizeof(thunk_tab[0]); i++)
        if (!strcmp(thunk_tab[i].name, name)) {
            *thunk_tab[i].slot = sys;
            return thunk_tab[i].fn;
        }
    logx("no thunk for %s", name);
    return NULL;
}
void *MSV bridge_vkGetDeviceProcAddr(void *device, const char *name);
void *MSV bridge_vkGetInstanceProcAddr(void *instance, const char *name);
static void *own(void *device, const char *name, void *sys) {
    if (name && (strstr(name, "AllocateMemory") || strstr(name, "CreateDevice") || strstr(name, "Win32") ||
                 strstr(name, "GetMemoryFd")))
        logx("proc %s (device %p) sys %p", name, device, sys);
    if (!name)
        return sys;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (void *)bridge_vkGetDeviceProcAddr;
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (void *)bridge_vkGetInstanceProcAddr;
    if (!strcmp(name, "vkCmdPushXeSSDescriptorsINTEL")) {
        if (device && !sys_push)
            sys_push = gdpa(device, "vkCmdPushDescriptorSetKHR");
        return sys_push ? (void *)w_push : NULL;
    }
    if (!strcmp(name, "vkGetMemoryWin32HandleKHR"))
        return (void *)w_getwin32;
    if (!sys)
        return NULL;
    if (!strcmp(name, "vkCreateShaderModule")) {
        sys_csm = sys;
        return (void *)w_csm;
    }
    if (!strcmp(name, "vkCreateDevice")) {
        sys_cdev = sys;
        return (void *)w_cdev;
    }
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) {
        sys_enumdev = sys;
        return (void *)w_enumdev;
    }
    if (!strcmp(name, "vkAllocateMemory")) {
        sys_alloc = sys;
        return (void *)w_alloc;
    }
    if (!strcmp(name, "vkCreateImage")) {
        sys_cimg = sys;
        return (void *)w_cimg;
    }
    if (!strcmp(name, "vkCreateBuffer")) {
        sys_cbuf = sys;
        return (void *)w_cbuf;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceImageFormatProperties2")) {
        sys_ifp2 = sys;
        return (void *)w_ifp2;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceImageFormatProperties2KHR")) {
        sys_ifp2khr = sys;
        return (void *)w_ifp2khr;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceExternalBufferProperties")) {
        sys_extbuf = sys;
        return (void *)w_extbuf;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceExternalBufferPropertiesKHR")) {
        sys_extbufkhr = sys;
        return (void *)w_extbufkhr;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) {
        sys_gpdp2 = sys;
        return (void *)w_gpdp2;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2KHR")) {
        sys_gpdp2khr = sys;
        return (void *)w_gpdp2khr;
    }
    return thunk_for(name, sys);
}
static int is_own_name(const char *n) {
    return n && (!strcmp(n, "vkGetDeviceProcAddr") || !strcmp(n, "vkGetInstanceProcAddr") ||
                 !strcmp(n, "vkCmdPushXeSSDescriptorsINTEL"));
}
void *MSV bridge_vkGetDeviceProcAddr(void *device, const char *name) {
    if (!sys_gdpa && g_instance)
        sys_gdpa = gipa(g_instance, "vkGetDeviceProcAddr");
    return own(device, name, is_own_name(name) || !sys_gdpa ? NULL : gdpa(device, name));
}
void *MSV bridge_vkGetInstanceProcAddr(void *instance, const char *name) {
    if (instance)
        g_instance = instance;
    if (instance && !sys_gdpa)
        sys_gdpa = gipa(instance, "vkGetDeviceProcAddr");
    return own(NULL, name, is_own_name(name) ? NULL : gipa(instance, name));
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;
    DisableThreadLibraryCalls(inst);
    InitializeCriticalSection(&log_cs);
    InitializeCriticalSection(&g_exp_cs);
    char e[8];
    if (GetEnvironmentVariableA("VKWRAP_LOG", e, sizeof(e)) > 0 && strcmp(e, "0")) {
        char path[MAX_PATH];
        GetModuleFileNameA(inst, path, MAX_PATH);
        char *s = strrchr(path, '\\');
        if (s) {
            strcpy(s + 1, "vkwrap.log");
            g_log = fopen(path, "w");
        }
    }
    const char *tb = getenv("XESSB_TBL");
    if (tb) {
        g_xt = (struct xtbl *)(uintptr_t)strtoull(tb, NULL, 16);
        sys_gipa = g_xt->gipa;
    }
    logx("vkbridge: native vkGetInstanceProcAddr %p", sys_gipa);
    return sys_gipa != NULL;
}
