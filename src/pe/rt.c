// xess_rt.exe: the Wine-side half. Runs inside the game's process (started by libxess.so), loads Intel's real
// libxess.dll and executes the calls that the native threads queue.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../native/bridge_ids.h"

#define MS __attribute__((ms_abi))
typedef struct req {
    int id;
    uint64_t a[6];
    uint64_t ret;
    int done;
    struct req *next;
} req;
__declspec(dllimport) void *xb_wait(void);
__declspec(dllimport) void xb_complete(void *);
__declspec(dllimport) void xb_log(const char *);
__declspec(dllimport) void xb_file_backed(HMODULE);
struct ncall {
    void *fn;
    uint64_t a[16];
    float f[8];
    uint64_t ret;
};
__declspec(dllimport) uint64_t xb_call(struct ncall *c);

static const char *const names[] = XESSB_NAMES;
static void *fn[ID_COUNT + 1];
#define ID_selftest ID_COUNT
#include "../native/fg_proto.h"
void fg_mult(uint32_t);
void xell_cfg(uint32_t, uint32_t);
void xell_frame(uint32_t, uint32_t, void *);
void xell_mark(uint32_t, uint32_t);
int fg_init(struct FgInit *);
void fg_frame(const struct FgFrame *);
void fg_resize(struct FgInit *, void *);
void fg_shutdown(void);
static void(MS *selftest)(void *, void *, void *);
static void *g_native_cb;
static void MS log_tramp(const char *msg, int level) {
    if (g_native_cb) {
        struct ncall c = {g_native_cb, {(uint64_t)(uintptr_t)msg, (uint64_t)level}};
        xb_call(&c);
    }
}

static void L(const char *f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    xb_log(b);
}

typedef uint64_t(MS *F0)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef int(MS *Fff)(void *, float, float);
typedef int(MS *Ff)(void *, float);

static void dispatch(req *r) {
    uint64_t *a = r->a;
    void *f = fn[r->id];
    if (r->id == ID_selftest) {
        if (selftest)
            selftest((void *)a[0], (void *)a[1], (void *)a[2]);
        r->ret = 0;
        return;
    }
    if (r->id == ID_fg_init) {
        r->ret = (uint64_t)(int64_t)fg_init((struct FgInit *)a[0]);
        return;
    }
    if (r->id == ID_fg_mult) {
        fg_mult((uint32_t)a[0]);
        r->ret = 0;
        return;
    }
    if (r->id == ID_xell_cfg) {
        xell_cfg((uint32_t)a[0], (uint32_t)a[1]);
        r->ret = 0;
        return;
    }
    if (r->id == ID_xell_mark) {
        xell_mark((uint32_t)a[0], (uint32_t)a[1]);
        r->ret = 0;
        return;
    }
    if (r->id == ID_fg_frame) {
        fg_frame((const struct FgFrame *)a[0]);
        r->ret = 0;
        return;
    }
    if (r->id == ID_fg_shutdown) {
        fg_shutdown();
        r->ret = 0;
        return;
    }
    if (!f) {
        r->ret = 0x7fffffff;
        return;
    }
    const char *n = names[r->id];
    float f1, f2;
    uint32_t u1 = (uint32_t)a[1], u2 = (uint32_t)a[2];
    memcpy(&f1, &u1, 4);
    memcpy(&f2, &u2, 4);
    if (!strcmp(n, "xessSetJitterScale") || !strcmp(n, "xessSetVelocityScale"))
        r->ret = (uint32_t)((Fff)f)((void *)a[0], f1, f2);
    else if (!strcmp(n, "xessSetExposureMultiplier") || !strcmp(n, "xessSetMaxResponsiveMaskValue"))
        r->ret = (uint32_t)((Ff)f)((void *)a[0], f1);
    else if (!strcmp(n, "xessSetLoggingCallback")) {
        g_native_cb = (void *)a[2];
        r->ret = (uint32_t)((F0)f)(a[0], a[1], (uint64_t)log_tramp, 0, 0, 0);
    } else if (!strcmp(n, "xessForceLegacyScaleFactors"))
        r->ret = (uint32_t)((F0)f)(a[0], a[1] & 1, 0, 0, 0, 0);
    else
        r->ret = (uint32_t)((F0)f)(a[0], a[1], a[2], a[3], a[4], a[5]);
}

// Intel's license allows no change to its DLLs, in memory either. xess-xmx's igdext64.dll redirects functions of
// libxess_fg.dll and libxell.dll from its DllMain unless the environment says not to. Set before any DLL is loaded, it
// holds whichever DLL brings igdext64.dll in, and for each copy of it in the prefix. XESS_FG, which also asks for the
// hooks, is never set: ControlLib.dll is answered through XESS_FG_PROBE (fg.cpp)
static void keep_intel_dlls_whole(void) {
    static const char *const env[][2] = {
        {"IGDEXT_XELL_CAP", "off"},  {"IGDEXT_XEFG_SWAPCHAIN_IMAGES", "off"}, {"IGDEXT_XEFG_LATENCY_FRAMES", "off"},
        {"IGDEXT_XELL_LOG", NULL},   {"IGDEXT_XELL_FIXCAP", NULL},            {"IGDEXT_XELL_PROBE", NULL},
        {"IGDEXT_XEFG_LOG", NULL},   {"IGDEXT_XEFG_ASYNC", NULL},             {"XESS_FG", NULL}};
    for (unsigned i = 0; i < sizeof env / sizeof env[0]; i++)
        SetEnvironmentVariableA(env[i][0], env[i][1]);
}

int main(void) {
    keep_intel_dlls_whole();
    char dll[MAX_PATH];
    GetModuleFileNameA(NULL, dll, MAX_PATH);
    char *s = strrchr(dll, '\\');
    if (s)
        *s = 0;
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\libxess.dll", dll);
    SetDllDirectoryA(dll);
    HMODULE h = LoadLibraryA(path);
    L("LoadLibrary(%s) = %p err=%lu", path, (void *)h, GetLastError());
    if (h)
        xb_file_backed(h);
    HMODULE vk = LoadLibraryA(strcat(strcpy(path, dll), "\\vulkan-1.dll"));
    if (vk)
        selftest = (void *)GetProcAddress(vk, "xessb_selftest");
    L("vulkan-1 = %p selftest=%p", (void *)vk, (void *)selftest);
    snprintf(path, sizeof path, "%s\\libxess.dll", dll);
    if (h)
        for (int i = 0; i < ID_COUNT; i++) {
            fn[i] = (void *)GetProcAddress(h, names[i]);
        }
    for (;;) {
        req *r = xb_wait();
        if (r->id == ID_xell_frame) { // completed by XeLL's thread, so that the sleep holds back no other call
            xell_frame((uint32_t)r->a[0], (uint32_t)r->a[1], r);
            continue;
        }
        if (r->id == ID_fg_resize) { // completed by XeFG's frame thread: XeSS' calls must not wait for it
            fg_resize((struct FgInit *)r->a[0], r);
            continue;
        }
        dispatch(r);
        xb_complete(r);
    }
}
