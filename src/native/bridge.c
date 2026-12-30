// libxess.so: native Linux stand-in for Intel's libxess. Every call is run by the real libxess.dll inside a Wine runtime
#define _GNU_SOURCE
#include <stdint.h>
#include <stdbool.h>
// that this library starts in the game's own process (same VkDevice, same VkCommandBuffer: no IPC, no copies).
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include "bridge_ids.h"
#define ID_selftest ID_COUNT

#define MS
#define API __attribute__((visibility("default")))

typedef struct req { int id; uint64_t a[6]; uint64_t ret; int done; struct req *next; } req;
typedef struct tbl {
    req *(MS *wait_req)(void);
    void (MS *complete)(req *);
    void (MS *log)(const char *);
    void *(MS *sysv_gipa)(void *, const char *);  // libvulkan's vkGetInstanceProcAddr (a sysv function: the PE side thunks it)
} tbl;

// Wine looks these up in the main program (loader/main.c); empty list: reserve nothing
API void *wine_main_preload_info[8];
API void *wine_r_debug[8];

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv_req = PTHREAD_COND_INITIALIZER, cv_done = PTHREAD_COND_INITIALIZER;
static req *queue_head, *queue_tail;
static int started, ready, failed;
static tbl T;
static pthread_t dispatcher; // the Wine thread that runs the requests

static int dbg(void) { static int d = -1; if (d < 0) d = getenv("XESSB_LOG") != NULL; return d; }
static void LOG(const char *f, ...) {
    if (!dbg()) return;
    char b[512]; va_list ap; va_start(ap, f); vsnprintf(b, sizeof b, f, ap); va_end(ap);
    fprintf(stderr, "[xessb] %s\n", b);
}

static req *MS t_wait_req(void) {
    pthread_mutex_lock(&mu);
    dispatcher = pthread_self();
    ready = 1; pthread_cond_broadcast(&cv_done);
    while (!queue_head) pthread_cond_wait(&cv_req, &mu);
    req *r = queue_head; queue_head = r->next; if (!queue_head) queue_tail = NULL;
    pthread_mutex_unlock(&mu);
    return r;
}
static void MS t_complete(req *r) { pthread_mutex_lock(&mu); r->done = 1; pthread_cond_broadcast(&cv_done); pthread_mutex_unlock(&mu); }
static void MS t_log(const char *s) { LOG("pe: %s", s); }

// The Wine runtime, our Wine-side files and the prefix: folders of the package this library is in (<pkg>/lib/libxess.so).
// The variables point elsewhere, for development (run_env.sh)
static char g_wine_dir[PATH_MAX], g_rt_dir[PATH_MAX], g_pfx[PATH_MAX];

// A missing piece must be found before Wine starts: __wine_main ends the whole process, the game, on most of them.
// Returns what is missing, short enough for a row of the layer's menu, or NULL
static const char *find_runtime(void) {
    char pkg[PATH_MAX] = "";
    Dl_info di;
    if (dladdr((void *)find_runtime, &di) && di.dli_fname && realpath(di.dli_fname, pkg))
        for (int i = 0; i < 2; i++) { char *s = strrchr(pkg, '/'); if (s) *s = 0; }
    const struct { char *dir; const char *env, *sub; } d[] = {
        {g_wine_dir, "XESSB_WINE_DIR", "wine"}, {g_rt_dir, "XESSB_RT_DIR", "rt"}, {g_pfx, "XESSB_PREFIX", "pfx"}};
    for (int i = 0; i < 3; i++) {
        const char *e = getenv(d[i].env);
        if (e && *e) snprintf(d[i].dir, PATH_MAX, "%s", e);
        else snprintf(d[i].dir, PATH_MAX, "%s/%s", pkg, d[i].sub);
    }
    const char *exe = getenv("XESSB_EXE");
    const struct { const char *dir, *file; int intel; } need[] = {
        {g_wine_dir, "lib/wine/x86_64-unix/ntdll.so"}, {g_wine_dir, "lib/wine/i386-unix/wine64"}, {g_wine_dir, "bin/wineserver"},
        {g_rt_dir, exe ? exe : "xess_rt.exe"}, {g_rt_dir, "vulkan-1.dll"}, {g_rt_dir, "xessb_unix.dll"},
        {g_rt_dir, "xessb_unix.so"}, {g_pfx, "system.reg"},
        // (frame generation and low latency are not optional: without theirs the package is incomplete)
        {g_rt_dir, "libxess.dll", 1}, {g_rt_dir, "libxess_fg.dll", 1}, {g_rt_dir, "libxell.dll", 1}};
    for (size_t i = 0; i < sizeof need / sizeof *need; i++) {
        char p[PATH_MAX + 64];
        snprintf(p, sizeof p, "%s/%s", need[i].dir, need[i].file);
        if (access(p, R_OK)) { LOG("cannot start the Wine runtime: %s is missing", p); return need[i].intel ? "no Intel DLLs" : "no Wine runtime"; }
    }
    struct stat st; // Wine refuses, by exiting, a prefix of another user
    if (stat(g_pfx, &st) || st.st_uid != getuid()) { LOG("cannot start the Wine runtime: %s is not this user's", g_pfx); return "no Wine runtime"; }
    return NULL;
}
static const char *g_missing;
static void find_once(void) { g_missing = find_runtime(); }
// Also asked by the layer, before it offers or drops anything: reads files only, starts nothing; any thread, any time
API const char *xessb_missing(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_once);
    return g_missing;
}

static void runtime_failed(void) {
    pthread_mutex_lock(&mu);
    failed = 1; pthread_cond_broadcast(&cv_done);
    pthread_mutex_unlock(&mu);
}

static void *wine_thread(void *arg) {
    (void)arg;
    const char *wd = g_wine_dir, *rt = g_rt_dir;
    char p[PATH_MAX * 3];
    setenv("WINEPREFIX", g_pfx, 1);
    setenv("WINELOADERNOEXEC", "1", 1);
    snprintf(p, sizeof p, "%s/lib/wine/x86_64-unix/wine", wd); setenv("WINELOADER", p, 1);
    snprintf(p, sizeof p, "%s:%s/lib/wine:%s/lib/vkd3d", rt, wd, wd); setenv("WINEDLLPATH", p, 1);  // rt: our vulkan-1 and unixlib
    if (!getenv("WINEDEBUG")) setenv("WINEDEBUG", "-all", 1);
    // vulkan-1: ours (in the runtime's folder) must win over Wine's. services, explorer: off to save RAM (fg.cpp gives each
    // process its desktop). The user's entries go last and win
    { const char *o = getenv("WINEDLLOVERRIDES"); char ov[1024];
      snprintf(ov, sizeof ov, "vulkan-1=n,b;d3d12,d3d12core,dxgi=n;winemenubuilder.exe,services.exe,explorer.exe=d;mscoree,mshtml=%s%s", o ? ";" : "", o ? o : ""); setenv("WINEDLLOVERRIDES", ov, 1); }
    snprintf(p, sizeof p, "%p", (void *)&T); setenv("XESSB_TBL", p, 1);
    snprintf(p, sizeof p, "%s/lib/wine/x86_64-unix/ntdll.so", wd);
    void *h = dlopen(p, RTLD_NOW | RTLD_GLOBAL);
    if (!h) { LOG("dlopen ntdll.so: %s", dlerror()); runtime_failed(); return NULL; }
    void (*wm)(int, char **, char **) = dlsym(h, "__wine_main");
    char exe[PATH_MAX + 64]; snprintf(exe, sizeof exe, "Z:%s/%s", rt, getenv("XESSB_EXE") ? getenv("XESSB_EXE") : "xess_rt.exe");
    for (char *c = exe; *c; c++) if (*c == '\\') *c = '/';
    char *argv[] = {"xess_rt", exe, NULL};
    extern char **environ;
    LOG("starting wine runtime: %s", exe);
    wm(2, argv, environ);
    LOG("wine runtime exited");
    runtime_failed();
    return NULL;
}

API void xessb_set_gipa(void *g) { T.sysv_gipa = (void *(MS *)(void *, const char *))g; }

// Wine installs SIGSEGV/SIGBUS handlers for the whole process. Games (emulators, GC runtimes) use them too.
// Keep the game'"'"'s handler for native threads; Wine'"'"'s threads (named wine*, xess_rt* or *.exe) still go to Wine'"'"'s.
static struct sigaction g_game_sa[2], g_wine_sa[2]; static const int g_sigs[2] = { SIGSEGV, SIGBUS };
static void chain_handler(int sig, siginfo_t *si, void *uc) {
    int i = sig == SIGBUS; char nm[24] = ""; prctl(PR_GET_NAME, nm); int gs = !strncmp(nm, "wine", 4) || !strncmp(nm, "xess_rt", 7) || strstr(nm, ".exe");
    struct sigaction *t = gs ? &g_wine_sa[i] : &g_game_sa[i];
    if (t->sa_flags & SA_SIGINFO) { if (t->sa_sigaction) { t->sa_sigaction(sig, si, uc); return; } }
    else if (t->sa_handler != SIG_DFL && t->sa_handler != SIG_IGN) { t->sa_handler(sig); return; }
    signal(sig, SIG_DFL); raise(sig);
}
static void chain_install(void) {
    for (int i = 0; i < 2; i++) {
        sigaction(g_sigs[i], NULL, &g_wine_sa[i]);
        if (!(g_game_sa[i].sa_flags & SA_SIGINFO) && g_game_sa[i].sa_handler == SIG_DFL) continue;
        struct sigaction n = g_wine_sa[i]; n.sa_sigaction = chain_handler; n.sa_flags |= SA_SIGINFO | SA_ONSTACK | g_game_sa[i].sa_flags;
        sigaction(g_sigs[i], &n, NULL);
    }
    LOG("signal chain: game handlers kept for native threads");
}
static int start_runtime(void) {
    pthread_mutex_lock(&mu);
    if (!started && (started = 1) && !(failed = xessb_missing() != NULL)) {
        T.wait_req = t_wait_req; T.complete = t_complete; T.log = t_log;
        void *vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (vk && !T.sysv_gipa) T.sysv_gipa = (void *(MS *)(void *, const char *))dlsym(vk, "vkGetInstanceProcAddr");
        for (int i = 0; i < 2; i++) sigaction(g_sigs[i], NULL, &g_game_sa[i]);
        pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&t, &at, wine_thread, NULL);
    }
    while (!ready && !failed) pthread_cond_wait(&cv_done, &mu);
    int ok = ready; static int chained; if (ok && !chained) { chained = 1; chain_install(); }
    pthread_mutex_unlock(&mu);
    return ok;
}

static void post(req *r) { // mu held
    if (queue_tail) queue_tail->next = r; else queue_head = r;
    queue_tail = r;
    pthread_cond_signal(&cv_req);
}

static uint64_t call(int id, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    if (!start_runtime()) return 0x7fffffff;
    req r = {.id = id, .a = {a0, a1, a2, a3, a4, a5}};
    pthread_mutex_lock(&mu);
    post(&r);
    while (!r.done) pthread_cond_wait(&cv_done, &mu);
    pthread_mutex_unlock(&mu);
    return r.ret;
}

static inline uint64_t F(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

// logging callback: native sysv callback pointer, stored for the PE side to call back through a trampoline
API int xessSetLoggingCallback(void *ctx, int level, void *cb) { return (int)call(ID_xessSetLoggingCallback, (uint64_t)ctx, level, (uint64_t)cb, 0, 0, 0); }
// XeSS' Vulkan device needs VK_KHR_push_descriptor (the layer's descriptor channel): ask the game for it as well
#define OVERRIDE_xessVKGetRequiredDeviceExtensions
API int xessVKGetRequiredDeviceExtensions(void *inst, void *phys, uint32_t *count, const char *const **exts) {
    int r = (int)call(ID_xessVKGetRequiredDeviceExtensions, (uint64_t)inst, (uint64_t)phys, (uint64_t)count, (uint64_t)exts, 0, 0);
    if (r) return r;
    static __thread const char *list[64];
    uint32_t n = *count, have = 0;
    if (n > 60) return 0;
    for (uint32_t i = 0; i < n; i++) { list[i] = (*exts)[i]; have |= !strcmp(list[i], "VK_KHR_push_descriptor"); }
    if (!have) list[n++] = "VK_KHR_push_descriptor";
    *count = n; *exts = list;
    return 0;
}
// the self-test (XeSS' kernels served by the layer?) needs the finished device, so it runs before the context is made
#define OVERRIDE_xessVKCreateContext
API int xessVKCreateContext(void *inst, void *phys, void *dev, void **ctx) {
    call(ID_selftest, (uint64_t)inst, (uint64_t)phys, (uint64_t)dev, 0, 0, 0);
    return (int)call(ID_xessVKCreateContext, (uint64_t)inst, (uint64_t)phys, (uint64_t)dev, (uint64_t)ctx, 0, 0);
}
#include "bridge_stubs.inc"

// frame generation: the game-side layer talks to the XeFG service in the Wine runtime (src/pe/fg.cpp)
#include "fg_proto.h"
API int xessb_fg_init(struct FgInit *in) {
    return (int)call(ID_fg_init, (uint64_t)(uintptr_t)in, 0, 0, 0, 0, 0);
}
// frame generation's resources made again for a new size; the service's frame thread answers, other calls go on
API int xessb_fg_resize(struct FgInit *in) {
    return (int)call(ID_fg_resize, (uint64_t)(uintptr_t)in, 0, 0, 0, 0, 0);
}
API void xessb_fg_mult(uint32_t mult) { call(ID_fg_mult, mult, 0, 0, 0, 0, 0); }
API void xessb_xell_cfg(uint32_t lowlat, uint32_t interval_us) { call(ID_xell_cfg, lowlat, interval_us, 0, 0, 0, 0); }
// Blocks for XeLL's sleep, but not past XELL_MAX_NS: a sleep that does not come back must not hold the game (nor its
// exit, or a change to 1x). The request outlives the wait, and until it is answered no other sleep is asked for
#define XELL_MAX_NS 250000000L
API void xessb_xell_frame(uint32_t frame, uint32_t hold) {
    static req r = {.done = 1};
    if (!start_runtime()) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += XELL_MAX_NS;
    if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
    pthread_mutex_lock(&mu);
    if (r.done) {
        r = (req){.id = ID_xell_frame, .a = {frame, hold}};
        post(&r);
        while (!r.done && !pthread_cond_timedwait(&cv_done, &mu, &ts)) {}
        if (!r.done) LOG("xell: a sleep is over %ld ms, the game goes on without it", XELL_MAX_NS / 1000000);
    }
    pthread_mutex_unlock(&mu);
}
// sent from the layer's submit hook: a submit made by XeSS inside a request would otherwise wait for its own thread
API void xessb_xell_mark(uint32_t frame, uint32_t marker) { if (!pthread_equal(pthread_self(), dispatcher)) call(ID_xell_mark, frame, marker, 0, 0, 0, 0); }
API void xessb_fg_frame(const struct FgFrame *f) { call(ID_fg_frame, (uint64_t)(uintptr_t)f, 0, 0, 0, 0, 0); }
API void xessb_fg_shutdown(void) { call(ID_fg_shutdown, 0, 0, 0, 0, 0, 0); }
