// XeFG service (Wine side). The native layer hands over, per game frame, depth / motion vectors / HUD-less color / the
// final image in shared buffers; this feeds them to Intel's XeSS-FG (a D3D12 library) through a fake swap chain and
// passes every frame XeFG "presents" back to the native side in an output buffer. Buffers are shared D3D12 resources:
// the native side gets them as opaque fds (wine_server_handle_to_fd) and imports them into the game's VkDevice.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <utility>
#include "xess/xess_fg/xefg_swapchain_d3d12.h"
#include "fg.h"
#include "fake_dxgi.h"
#include "share.h"
#include "xell.h"

extern "C" {
struct ncall {
    void *fn;
    uint64_t a[16];
    float f[8];
    uint64_t ret;
};
__declspec(dllimport) uint64_t xb_call(struct ncall *c);
__declspec(dllimport) void xb_file_backed(HMODULE);
__declspec(dllimport) void xb_log(const char *);
}
void L(const char *f, ...) {
    char b[512];
    va_list a;
    va_start(a, f);
    vsnprintf(b, sizeof b, f, a);
    va_end(a);
    xb_log(b);
}
static uint64_t ncall1(void *fn, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0) {
    ncall c = {fn, {a0, a1, a2, a3}};
    return xb_call(&c);
}

FgInit *g_in;
ID3D12Device *g_dev;
ID3D12Device3 *g_dev3;
ID3D12CommandQueue *g_q;
IDXGIFactory4 *g_fac;
ID3D12Resource *g_inb[FG_SLOTS][FGB_N], *g_outb[FG_OUTS]; // over host memory
ID3D12Resource *g_outt[FG_OUTS];
ID3D12Resource *g_int[FG_SLOTS][FGB_N]; // GPU-shared inputs (when set, they replace g_inb)   // GPU-shared output
                                        // textures (when set, they replace g_outb)
ID3D12Resource *g_tex[FGB_N];           // depth, mv, hudless textures, for inputs in host memory
UINT g_dx[FGB_N], g_bpp[FGB_N], g_pitch[FGB_N];
struct Rec {
    ID3D12CommandAllocator *a;
    ID3D12GraphicsCommandList *l;
    UINT64 v;
};
ID3D12CommandAllocator *g_ca;
ID3D12GraphicsCommandList *g_cl;
Rec *g_cur;
ID3D12Fence *g_fence;
UINT64 g_fv;
HANDLE g_ev;
Rec g_rec[16];
unsigned g_recn;
struct Pend {
    UINT64 v;
    int kind;
    uint32_t slot;
    uint64_t id;
}; // kind 0: inputs of frame `id` consumed; 1: out buffer `slot` holds output `id`
Pend g_pend[256];
unsigned g_ph, g_pt;
HANDLE g_psem, g_pthr, g_pev;
CRITICAL_SECTION g_cs; // the command list (the frame thread and XeFG's present thread both use it)
xefg_swapchain_handle_t g_xc;
IDXGISwapChain4 *g_proxy;
uint64_t g_outseq;
uint32_t g_nout;
volatile LONG g_presents;
static LONG presents_count() { return g_presents; }
volatile int g_fgoff;
int g_mult;
uint32_t g_maxni = 3;
bool g_nohud;
HMODULE g_fg, g_xl;
#define FNP(n) decltype(&::n) p_##n
struct {
    FNP(xefgSwapChainD3D12CreateContext);
    FNP(xefgSwapChainD3D12InitFromSwapChainDesc);
    FNP(xefgSwapChainD3D12GetSwapChainPtr);
    FNP(xefgSwapChainD3D12TagFrameResource);
    FNP(xefgSwapChainSetLatencyReduction);
    FNP(xefgSwapChainSetEnabled);
    FNP(xefgSwapChainSetNumInterpolatedFrames);
    FNP(xefgSwapChainGetProperties);
    FNP(xefgSwapChainSetPresentId);
    FNP(xefgSwapChainTagFrameConstants);
    FNP(xefgSwapChainSetLoggingCallback);
    FNP(xefgSwapChainDestroy);
    FNP(xefgSwapChainSetUiCompositionState);
    FNP(xefgSwapChainGetLastPresentStatus);
} F;

// frame queue: the request thread must not block while XeFG paces its presents
FgFrame g_ring[16];
int g_rh, g_rt;
HANDLE g_sem;
CRITICAL_SECTION g_qcs;
HANDLE g_thr;
volatile LONG g_run, g_resizing;
// what make_resources made: free_resources releases it
ID3D12Heap *g_inh[FG_SLOTS][FGB_N], *g_outh[FG_OUTS];
void *g_inm[FG_SLOTS][FGB_N], *g_outm[FG_OUTS];
UINT g_bw, g_bh; // XeFG's swap chain, as last accepted
DXGI_FORMAT g_bf;
volatile unsigned g_done; // entries of g_pend the waiter has acted on
void *volatile g_rz_req;  // a resize asked for and not answered yet
FgInit *g_rz_in;
extern "C" __declspec(dllimport) void xb_complete(void *);

unsigned long long vram_bytes(ID3D12Resource *r) {
    if (!r)
        return 0;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    return g_dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
}
// the native side reads the driver's count and logs the step: it has the game's device
static void mem_step(const char *step) {
    if (g_in->cb_mem)
        ncall1(g_in->cb_mem, (uint64_t)(uintptr_t)step);
}
static void log_declared() {
    xefg_swapchain_properties_t p = {};
    F.p_xefgSwapChainGetProperties(g_xc, &p);
    L("fg: vram: XeFG declares: temp buffers %llu bytes, temp textures %llu bytes, constant buffer %llu bytes",
      (unsigned long long)p.tempBufferHeapSize, (unsigned long long)p.tempTextureHeapSize,
      (unsigned long long)p.constantBufferSize);
}
// a buffer over the native side's host memory (D3D12 opens it as a heap)
ID3D12Resource *make_host_buf(void *ptr, UINT64 size, ID3D12Heap **hp) {
    ID3D12Heap *heap = nullptr;
    HRESULT hr = g_dev3->OpenExistingHeapFromAddress(ptr, IID_PPV_ARGS(&heap));
    if (hr) {
        L("fg: OpenExistingHeapFromAddress %p -> %08lx", ptr, hr);
        return nullptr;
    }
    *hp = heap;
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_BUFFER,
                              0,
                              size,
                              1,
                              1,
                              1,
                              DXGI_FORMAT_UNKNOWN,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                              D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER};
    D3D12_HEAP_DESC hd = heap->GetDesc();
    static int once;
    if (!once++)
        L("fg: heap size %llu type %d cpu %d pool %d flags %x align %llu", (unsigned long long)hd.SizeInBytes,
          hd.Properties.Type, hd.Properties.CPUPageProperty, hd.Properties.MemoryPoolPreference, hd.Flags,
          (unsigned long long)hd.Alignment);
    ID3D12Resource *r = nullptr;
    hr = E_FAIL;
    const D3D12_RESOURCE_STATES sts[] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_GENERIC_READ};
    for (auto st : sts) {
        hr = g_dev->CreatePlacedResource(heap, 0, &rd, st, nullptr, IID_PPV_ARGS(&r));
        L("fg: CreatePlacedResource %llu state %x -> %08lx", (unsigned long long)size, st, hr);
        if (!hr)
            break;
    }
    return r;
}
ID3D12Resource *make_tex(DXGI_FORMAT f, UINT w, UINT h, D3D12_RESOURCE_STATES st) {
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                              0,
                              w,
                              h,
                              1,
                              1,
                              f,
                              {1, 0},
                              D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ID3D12Resource *x = nullptr;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&x));
    if (hr)
        L("fg: texture %ux%u fmt %u -> %08lx", w, h, f, hr);
    return x;
}
// a command list from the ring (its allocator's last use has finished); g_cs held
void begin_rec() {
    Rec &r = g_rec[g_recn++ % 16];
    if (g_fence->GetCompletedValue() < r.v) {
        g_fence->SetEventOnCompletion(r.v, g_ev);
        WaitForSingleObject(g_ev, 5000);
    }
    r.a->Reset();
    r.l->Reset(r.a, nullptr);
    g_cl = r.l;
    g_cur = &r;
}
// run the list, and have the waiter thread act once the GPU has got through it (nothing here waits: XeFG may queue GPU
// work behind a fence it signals only after our present call returns)
void end_rec(int kind, uint32_t slot, uint64_t id) {
    g_cl->Close();
    ID3D12CommandList *cls[] = {g_cl};
    g_q->ExecuteCommandLists(1, cls);
    UINT64 v = ++g_fv;
    g_q->Signal(g_fence, v);
    g_cur->v = v;
    EnterCriticalSection(&g_qcs);
    g_pend[g_pt++ % 256] = {v, kind, slot, id};
    LeaveCriticalSection(&g_qcs);
    ReleaseSemaphore(g_psem, 1, nullptr);
}
DWORD WINAPI waiter(void *) {
    while (g_run) {
        if (WaitForSingleObject(g_psem, 200) != WAIT_OBJECT_0)
            continue;
        EnterCriticalSection(&g_qcs);
        Pend p = g_pend[g_ph++ % 256];
        LeaveCriticalSection(&g_qcs);
        while (g_run && g_fence->GetCompletedValue() < p.v) {
            g_fence->SetEventOnCompletion(p.v, g_pev);
            WaitForSingleObject(g_pev, 100);
        }
        if (p.kind == 0)
            g_in->in_consumed = p.id;
        else
            ncall1(g_in->cb_out, p.slot, p.id);
        g_done = g_done + 1;
    }
    return 0;
}
D3D12_RESOURCE_BARRIER tr(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {};
    x.Transition.pResource = r;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return x;
}
void buf_to_tex(ID3D12Resource *buf, ID3D12Resource *tex, DXGI_FORMAT f, UINT w, UINT h, UINT pitch) {
    D3D12_TEXTURE_COPY_LOCATION s = {}, d = {};
    s.pResource = buf;
    s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    s.PlacedFootprint = {0, {f, w, h, 1, pitch}};
    d.pResource = tex;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g_cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}
void tex_to_buf(ID3D12Resource *tex, ID3D12Resource *buf, DXGI_FORMAT f, UINT w, UINT h, UINT pitch) {
    D3D12_TEXTURE_COPY_LOCATION s = {}, d = {};
    d.pResource = buf;
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint = {0, {f, w, h, 1, pitch}};
    s.pResource = tex;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g_cl->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}

void XLog(const char *m, xefg_swapchain_logging_level_t lv, void *) { L("xefg[%d]: %s", lv, m); }

// camera projection as a left-handed D3D matrix (XeFG reprojects with it)
void projection(float fovY, float aspect, float n, float f, bool inverted, bool infinite, float *m) {
    memset(m, 0, 16 * sizeof(float));
    if (!(fovY > 1e-4f) || !(aspect > 1e-4f) || !(n > 0) || n == f) {
        m[0] = m[5] = m[10] = m[15] = 1;
        return;
    }
    if (infinite)
        f = INFINITY;
    if (inverted) {
        float t = n;
        n = f;
        f = t;
    }
    float ys = 1.0f / tanf(fovY * 0.5f);
    m[0] = ys / aspect;
    m[5] = ys;
    m[11] = 1;
    if (isinf(f)) {
        m[10] = 1;
        m[14] = -n;
    } else if (isinf(n)) {
        m[10] = 0;
        m[14] = f;
    } else {
        m[10] = f / (f - n);
        m[14] = -n * f / (f - n);
    }
}

void do_frame(const FgFrame &fr) {
    if (g_in->cb_wait)
        ncall1(g_in->cb_wait, fr.wait_value);
    const UINT RW = g_in->render_w, RH = g_in->render_h, W = g_in->out_w, H = g_in->out_h;
    UINT bi = g_proxy->GetCurrentBackBufferIndex();
    ID3D12Resource *bb = nullptr;
    g_proxy->GetBuffer(bi, IID_PPV_ARGS(&bb));
    const D3D12_RESOURCE_STATES SR =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    EnterCriticalSection(&g_cs);
    begin_rec();
    // XeFG is given the slot's shared textures as they are (the game's GPU wrote them); from host memory, private
    // ones filled here
    const bool sh = g_in->in_shared;
    ID3D12Resource **it = g_int[fr.slot % FG_SLOTS];
    ID3D12Resource **tex = sh ? it : g_tex;
    const D3D12_RESOURCE_STATES idle = sh ? D3D12_RESOURCE_STATE_COMMON : SR;
    const D3D12_RESOURCE_STATES fill = sh ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_BARRIER pre[4] = {tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
                                     tr(tex[FGB_DEPTH], idle, fill), tr(tex[FGB_MV], idle, fill),
                                     tr(tex[FGB_HUDLESS], idle, fill)};
    const UINT npre = g_nohud ? 3 : 4;
    g_cl->ResourceBarrier(npre, pre);
    ID3D12Resource **in = g_inb[fr.slot % FG_SLOTS];
    if (sh) {
        g_cl->CopyResource(bb, it[FGB_BACK]);
    } else {
        buf_to_tex(in[FGB_DEPTH], g_tex[FGB_DEPTH], (DXGI_FORMAT)g_dx[FGB_DEPTH], RW, RH, g_pitch[FGB_DEPTH]);
        buf_to_tex(in[FGB_MV], g_tex[FGB_MV], (DXGI_FORMAT)g_dx[FGB_MV], RW, RH, g_pitch[FGB_MV]);
        if (!g_nohud)
            buf_to_tex(in[FGB_HUDLESS], g_tex[FGB_HUDLESS], (DXGI_FORMAT)g_dx[FGB_HUDLESS], W, H, g_pitch[FGB_HUDLESS]);
        buf_to_tex(in[FGB_BACK], bb, (DXGI_FORMAT)g_dx[FGB_BACK], W, H, g_pitch[FGB_BACK]);
    }
    for (auto &b : pre)
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_cl->ResourceBarrier(sh ? 1 : npre, pre); // (shared inputs stay readable until they are tagged)
    uint32_t id = fr.present_id;
    xefg_swapchain_d3d12_resource_data_t rd = {};
    rd.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
    rd.incomingState = sh ? fill : SR;
    rd.type = XEFG_SWAPCHAIN_RES_DEPTH;
    rd.resourceSize = {RW, RH};
    rd.pResource = tex[FGB_DEPTH];
    auto t1 = F.p_xefgSwapChainD3D12TagFrameResource(g_xc, g_cl, id, &rd);
    rd.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
    rd.pResource = tex[FGB_MV];
    auto t2 = F.p_xefgSwapChainD3D12TagFrameResource(g_xc, g_cl, id, &rd);
    int t4 = 0;
    if (!g_nohud) {
        rd.type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR;
        rd.resourceSize = {W, H};
        rd.pResource = tex[FGB_HUDLESS];
        t4 = F.p_xefgSwapChainD3D12TagFrameResource(g_xc, g_cl, id, &rd);
    }
    if (sh) // XeFG has recorded its copies; the game's device writes these again, from COMMON
        g_cl->ResourceBarrier(npre - 1, pre + 1);
    xefg_swapchain_frame_constant_data_t c = {};
    static const float P[3] = {0, 0, 0}, R[3] = {1, 0, 0}, U[3] = {0, 1, 0}, Fw[3] = {0, 0, 1};
    const float v[16] = {R[0], U[0], Fw[0], 0, R[1], U[1], Fw[1], 0, R[2], U[2], Fw[2], 0, -P[0], -P[1], -P[2], 1};
    memcpy(c.viewMatrix, v, sizeof v);
    projection(fr.fovy, RH ? (float)RW / RH : 1.0f, fr.nearp, fr.farp, (g_in->flags & 1) != 0, fr.infinite != 0,
               c.projectionMatrix);
    c.jitterOffsetX = fr.jitter[0];
    c.jitterOffsetY = fr.jitter[1];
    c.motionVectorScaleX = fr.mvscale[0];
    c.motionVectorScaleY = fr.mvscale[1];
    c.resetHistory = fr.reset;
    c.frameRenderTime = fr.dt_ms;
    auto t3 = F.p_xefgSwapChainTagFrameConstants(g_xc, id, &c);
    end_rec(0, 0, fr.id); // (the native side may rewrite this slot's inputs once the copies are done)
    LeaveCriticalSection(&g_cs);
    static int n;
    if (n++ < 5 || t1 || t2 || t3 || t4)
        L("fg: frame %llu tags %d %d %d %d (dt %.2f ms, fov %.3f, near %.3f far %.1f)", (unsigned long long)fr.id, t1,
          t2, t4, t3, fr.dt_ms, fr.fovy, fr.nearp, fr.farp);
    xell_mark(id, XELL_PRESENT_START);
    F.p_xefgSwapChainSetPresentId(g_xc, id);
    F.p_xefgSwapChainSetEnabled(g_xc, g_fgoff ? 0 : 1);
    const bool noui = g_nohud || fr.interp_hud;
    int u = 0;
    if (F.p_xefgSwapChainSetUiCompositionState) // (each frame: a resize or the menu's option can change it)
        u = F.p_xefgSwapChainSetUiCompositionState(g_xc, noui ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED
                                                              : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED);
    static uint32_t interp_hud; // (off by default: a saved "on" is logged at the first frame)
    if (fr.interp_hud != interp_hud) {
        interp_hud = fr.interp_hud;
        L("fg: interpolate game HUD %s: UI composition %s (%d)", interp_hud ? "on" : "off", noui ? "off" : "on", u);
    }
    static int pn;
    int mypn = ++pn;
    if (mypn <= 12)
        L("fg: proxy Present #%d enter (t=%lu)", mypn, GetTickCount());
    {
        static LONG last;
        static int pn2;
        LONG now = presents_count();
        if (++pn2 <= 40 && pn2 > 1)
            L("fg: outputs since the previous proxy present: %ld", (long)(now - last));
        last = now;
    }
    HRESULT phr = g_proxy->Present(0, 0);
    xell_mark(id, XELL_PRESENT_END);
    if (mypn <= 12)
        L("fg: proxy Present #%d -> %08lx (t=%lu)", mypn, phr, GetTickCount());
    bb->Release();
}

static void do_resize();
DWORD WINAPI frame_thread(void *) {
    while (g_run) {
        WaitForSingleObject(g_sem, 200);
        for (;;) {
            FgFrame f;
            EnterCriticalSection(&g_qcs);
            bool have = g_rh != g_rt;
            if (have)
                f = g_ring[g_rh++ % 16];
            LeaveCriticalSection(&g_qcs);
            if (!have)
                break;
            do_frame(f);
        }
        if (g_rz_req)
            do_resize();
    }
    return 0;
}

#define LD(h, n)                                                                                                       \
    do {                                                                                                               \
        *(void **)&F.p_##n = (void *)GetProcAddress(h, #n);                                                            \
        if (!F.p_##n) {                                                                                                \
            L("fg: missing " #n);                                                                                      \
            return -3;                                                                                                 \
        }                                                                                                              \
    } while (0)

template <class T> static void drop(T *&p) {
    if (p)
        p->Release();
    p = nullptr;
}
// The buffers, textures and host memory of one size. Nothing may be using them: our lists are done (drain) and the
// native side has freed its imports of the same memory
static void free_resources() {
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++) {
            drop(g_int[s][k]);
            drop(g_inb[s][k]);
            drop(g_inh[s][k]);
            if (g_inm[s][k])
                VirtualFree(g_inm[s][k], 0, MEM_RELEASE);
            g_inm[s][k] = nullptr;
        }
    for (int s = 0; s < FG_OUTS; s++) {
        drop(g_outt[s]);
        drop(g_outb[s]);
        drop(g_outh[s]);
        if (g_outm[s])
            VirtualFree(g_outm[s], 0, MEM_RELEASE);
        g_outm[s] = nullptr;
    }
    for (auto &t : g_tex)
        drop(t);
}
// what one size needs, as `in` asks: 0, or why not (free_resources releases what was made)
static int make_resources(FgInit *in) {
    g_nohud = (in->flags & 2) != 0;
    for (int k = 0; k < FGB_N; k++) {
        g_dx[k] = fg_dxgi(in->fmt[k], &g_bpp[k]);
        if (!g_dx[k]) {
            L("fg: VkFormat %u not supported", in->fmt[k]);
            return -2;
        }
    }
    // buffers shared with the native side
    const UINT dim[FGB_N][2] = {
        {in->render_w, in->render_h}, {in->render_w, in->render_h}, {in->out_w, in->out_h}, {in->out_w, in->out_h}};
    for (int k = 0; k < FGB_N; k++) {
        g_pitch[k] = fg_pitch(dim[k][0], g_bpp[k]);
        in->in_pitch[k] = g_pitch[k];
        in->in_size[k] = fg_size(g_pitch[k], dim[k][1]);
    }
    in->out_pitch = g_pitch[FGB_BACK];
    in->out_size = in->in_size[FGB_BACK];
    memset(in->in_ptr, 0, sizeof in->in_ptr);
    memset(in->out_ptr, 0, sizeof in->out_ptr);
    // without HUD-less color XeFG gets none: nothing is made for it
    auto unused = [](int k) { return g_nohud && k == FGB_HUDLESS; };
    // generated frames: dma-buf textures when the platform allows it (XESSB_SHARE=0 forces host memory)
    {
        const char *e = getenv("XESSB_SHARE");
        static int shares = -1; // one D3DKMT device for the whole run
        if (shares < 0)
            shares = !(e && *e == '0') && share_open(g_dev->GetAdapterLuid());
        int ok = shares;
        for (int s = 0; ok && s < FG_OUTS; s++) {
            g_outt[s] =
                make_shared_tex((DXGI_FORMAT)g_dx[FGB_BACK], in->out_w, in->out_h, &in->out_fd[s], &in->out_fd_size[s]);
            if (!g_outt[s])
                ok = 0;
        }
        if (ok)
            in->out_shared = 1;
        else {
            for (auto &t : g_outt)
                drop(t);
            L("fg: GPU-side sharing unavailable, using host memory");
        }
        if (in->out_shared && !(e && *e == 'o')) { // the inputs too (XESSB_SHARE=o: outputs only)
            int iok = 1;
            for (int sl = 0; iok && sl < FG_SLOTS; sl++)
                for (int k = 0; iok && k < FGB_N; k++) {
                    if (unused(k))
                        continue;
                    g_int[sl][k] = make_shared_tex((DXGI_FORMAT)g_dx[k], dim[k][0], dim[k][1], &in->in_fd[sl][k],
                                                   &in->in_fd_size[sl][k]);
                    if (!g_int[sl][k])
                        iok = 0;
                }
            in->in_shared = iok;
            if (!iok) { // the descriptors of those made are closed by the native side
                for (auto &slot : g_int)
                    for (auto &t : slot)
                        drop(t);
                L("fg: inputs stay in host memory");
            }
        }
        if (in->out_shared)
            L("fg: generated frames shared on the GPU (%d dma-bufs of %lld bytes)", FG_OUTS,
              (long long)in->out_fd_size[0]);
    }
    // host memory only for what the dma-bufs do not carry
    int nh = 0;
    unsigned long long host = 0;
    for (int s = 0; !in->in_shared && s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++) {
            if (unused(k))
                continue;
            in->in_ptr[s][k] = VirtualAlloc(nullptr, in->in_size[k], MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            g_inm[s][k] = in->in_ptr[s][k];
            g_inb[s][k] = make_host_buf(in->in_ptr[s][k], in->in_size[k], &g_inh[s][k]);
            if (!g_inb[s][k])
                return -5;
            nh++, host += in->in_size[k];
        }
    for (int s = 0; !in->out_shared && s < FG_OUTS; s++) {
        in->out_ptr[s] = VirtualAlloc(nullptr, in->out_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        g_outm[s] = in->out_ptr[s];
        g_outb[s] = make_host_buf(in->out_ptr[s], in->out_size, &g_outh[s]);
        if (!g_outb[s])
            return -5;
        nh++, host += in->out_size;
    }
    const D3D12_RESOURCE_STATES SR =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    for (int k = 0; !in->in_shared && k < FGB_BACK; k++) { // (the back buffer is XeFG's)
        if (unused(k))
            continue;
        g_tex[k] = make_tex((DXGI_FORMAT)g_dx[k], dim[k][0], dim[k][1], SR);
        if (!g_tex[k])
            return -6;
    }
    unsigned long long shared = 0, own = 0;
    int ns = 0, no = 0;
    for (int s = 0; s < FG_OUTS; s++)
        if (g_outt[s])
            ns++, shared += in->out_fd_size[s];
    for (int s = 0; s < FG_SLOTS; s++)
        for (int k = 0; k < FGB_N; k++)
            if (g_int[s][k])
                ns++, shared += in->in_fd_size[s][k];
    for (auto *t : g_tex)
        if (t)
            no++, own += vram_bytes(t);
    L("fg: vram: created on XeFG's device: %llu bytes in %d dma-buf textures, %llu bytes in %d private textures; "
      "%d buffers in host memory, %llu bytes",
      shared, ns, own, no, nh, host);
    return 0;
}
// Everything given to the GPU is done, the lists that mark resources among it, and the waiter has acted on it
static int drain() {
    for (int i = 0; i < 2000 && (g_fence->GetCompletedValue() < g_fv || g_done != g_pt); i++)
        Sleep(1);
    return g_fence->GetCompletedValue() >= g_fv && g_done == g_pt;
}
// The one place XeFG learns of a new size. shortcut: if its ResizeBuffers does not take it, destroying and making the
// context again goes here
static int resize_xefg(UINT w, UINT h, DXGI_FORMAT f) {
    L("fg: ResizeBuffers %ux%u format %u -> %ux%u format %u", g_bw, g_bh, g_bf, w, h, f);
    HRESULT hr = g_proxy->ResizeBuffers(3, w, h, f, 0);
    ID3D12Resource *bb = nullptr;
    D3D12_RESOURCE_DESC bd = {};
    if (SUCCEEDED(g_proxy->GetBuffer(g_proxy->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))) && bb) {
        bd = bb->GetDesc();
        bb->Release();
    }
    UINT fw, fh;
    fake_size(&fw, &fh);
    int ok = SUCCEEDED(hr) && bd.Width == w && bd.Height == h && fw == w && fh == h;
    L("fg: ResizeBuffers %s: hr %08lx, XeFG's back buffer %ux%u format %u, the swap chain under XeFG %ux%u",
      ok ? "ACCEPTED" : "REFUSED", hr, (UINT)bd.Width, bd.Height, bd.Format, fw, fh);
    if (!ok) {
        g_bw = 0; // XeFG may be left at either size: the next resize asks it again
        return -11;
    }
    g_bw = w;
    g_bh = h;
    g_bf = f;
    return 0;
}
// on the frame thread, with no frame left to do: XeFG's context, XeLL's and the frame numbers stay
static int resize(FgInit *in) {
    const bool small = (in->flags & FG_SHRINK) != 0; // shrunk: nothing of ours, only XeFG's swap chain changes
    g_resizing = 1;                // Present1 records nothing from here on
    EnterCriticalSection(&g_cs);   // and one that was recording is through
    LeaveCriticalSection(&g_cs);
    if (!drain()) {
        L("fg: resize: the GPU did not finish the frames before it");
        return -10;
    }
    free_resources();
    mem_step("our D3D12 textures freed");
    int r = small ? 0 : make_resources(in);
    if (!small)
        mem_step("our D3D12 textures");
    const DXGI_FORMAT bf = small ? g_bf : (DXGI_FORMAT)g_dx[FGB_BACK];
    if (!r && (in->out_w != g_bw || in->out_h != g_bh || bf != g_bf)) {
        r = resize_xefg(in->out_w, in->out_h, bf);
        mem_step("XeFG resize");
        log_declared();
    }
    if (r) { // frame generation stays off (and g_resizing set) until a resize succeeds
        free_resources();
        return r;
    }
    if (small) // (g_resizing stays set: there is nothing to copy an output to)
        return 0;
    if (!g_fgoff && g_mult > 1)
        L("fg: multiplier x%d set again (%d)", g_mult,
          (int)F.p_xefgSwapChainSetNumInterpolatedFrames(g_xc, (uint32_t)(g_mult - 1)));
    g_resizing = 0;
    L("fg: ready again %ux%u (render %ux%u)%s", in->out_w, in->out_h, in->render_w, in->render_h,
      g_nohud ? ", no HUD-less color" : "");
    return 0;
}
static void do_resize() {
    void *req = g_rz_req;
    g_rz_req = nullptr;
    g_rz_in->result = resize(g_rz_in);
    xb_complete(req);
}
// answers `req` when done: from the frame thread, so that the calls queued behind it (XeSS') go on
extern "C" void fg_resize(FgInit *in, void *req) {
    if (!g_run) {
        in->result = -1;
        xb_complete(req);
        return;
    }
    g_rz_in = in;
    g_rz_req = req; // the only one: the native side builds one at a time
    ReleaseSemaphore(g_sem, 1, nullptr);
}

// Loads the display driver before DXVK's first Vulkan call. With explorer.exe off (bridge.c's WINEDLLOVERRIDES),
// win32u would load it from inside its one-time Vulkan init, enumerate GPUs there and deadlock on itself.
// Loading it also sends a message, with no time limit, to the desktop window. Without explorer that window is of the
// first thread that asked for it, which reads no messages: a second game in the prefix would wait for the first one to
// exit. So each process takes a desktop of its own, and never closes it. With explorer on, each desktop would start one
static void load_display_driver() {
    static HDESK desk;
    // the loader refuses a disabled module by the same rule that keeps win32u from starting it
    HMODULE explorer = LoadLibraryExA("C:\\windows\\system32\\explorer.exe", nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (explorer)
        FreeLibrary(explorer);
    else if (!desk) {
        char name[32];
        snprintf(name, sizeof name, "xessb%lu", GetCurrentProcessId());
        desk = CreateDesktopA(name, nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (desk && SetThreadDesktop(desk))
            L("fg: explorer.exe is off: desktop %s", name);
        else
            L("fg: explorer.exe is off, and no desktop of our own: err=%lu", GetLastError());
    }
    DISPLAY_DEVICEA dd = {sizeof dd};
    EnumDisplayDevicesA(nullptr, 0, &dd, 0);
}

extern "C" int fg_init(FgInit *in) {
    g_in = in;
    in->result = -1;
    uint32_t mult = in->mult < 2 ? 2 : in->mult > 4 ? 4 : in->mult;
    // ControlLib answers for XeFG's multiplier: always the maximum (3 generated frames, Intel's own 4x), the real one is
    // set (and changed) with SetNumInterpolatedFrames. Not XESS_FG: see keep_intel_dlls_whole (rt.c)
    SetEnvironmentVariableA("XESS_FG_PROBE", "3");
    load_display_driver(); // before Intel's DLLs and any other user32 or DXGI call
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_qcs);
    g_fg = LoadLibraryA("libxess_fg.dll");
    g_xl = LoadLibraryA("libxell.dll");
    if (!g_fg || !g_xl) {
        L("fg: libxess_fg.dll/libxell.dll: %p %p", g_fg, g_xl);
        return -3;
    }
    xb_file_backed(g_fg);
    xb_file_backed(g_xl);
    LD(g_fg, xefgSwapChainD3D12CreateContext);
    LD(g_fg, xefgSwapChainD3D12InitFromSwapChainDesc);
    LD(g_fg, xefgSwapChainD3D12GetSwapChainPtr);
    LD(g_fg, xefgSwapChainD3D12TagFrameResource);
    LD(g_fg, xefgSwapChainSetLatencyReduction);
    LD(g_fg, xefgSwapChainSetEnabled);
    LD(g_fg, xefgSwapChainSetNumInterpolatedFrames);
    LD(g_fg, xefgSwapChainGetProperties);
    LD(g_fg, xefgSwapChainSetPresentId);
    LD(g_fg, xefgSwapChainTagFrameConstants);
    LD(g_fg, xefgSwapChainSetLoggingCallback);
    F.p_xefgSwapChainSetUiCompositionState =
        (decltype(F.p_xefgSwapChainSetUiCompositionState))GetProcAddress(g_fg, "xefgSwapChainSetUiCompositionState");
    if (!xell_load(g_xl))
        return -3;
    CreateDXGIFactory1(IID_PPV_ARGS(&g_fac));
    IDXGIAdapter1 *a = nullptr;
    for (UINT i = 0; g_fac && g_fac->EnumAdapters1(i, &a) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (d.VendorId == 0x8086)
            break;
        a->Release();
        a = nullptr;
    }
    if (!a) // DXVK can report an Intel GPU as another vendor's
        L("fg: no DXGI adapter reports Intel's vendor id: expect 2x at most");
    HRESULT hr = D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev));
    if (hr) {
        L("fg: D3D12CreateDevice %08lx", hr);
        return -4;
    }
    if (g_dev->QueryInterface(IID_PPV_ARGS(&g_dev3))) {
        L("fg: no ID3D12Device3");
        return -4;
    }
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_q));
    hook_queues();
    for (auto &r : g_rec) {
        g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.a));
        g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.a, nullptr, IID_PPV_ARGS(&r.l));
        r.l->Close();
    }
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    g_ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_pev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_psem = CreateSemaphoreA(nullptr, 0, 1024, nullptr);
    mem_step("D3D12 device for XeFG");
    int mr = make_resources(in);
    if (mr)
        return mr;
    mem_step("our D3D12 textures");
    // XeFG
    xefg_swapchain_result_t r = F.p_xefgSwapChainD3D12CreateContext(g_dev, &g_xc);
    if (r) {
        L("fg: CreateContext %d", r);
        return -7;
    }
    if (GetEnvironmentVariableA("XESSB_LOG", nullptr, 0))
        F.p_xefgSwapChainSetLoggingCallback(g_xc, XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG, XLog, nullptr);
    if (xell_context_handle_t xell = xell_create(g_dev))
        F.p_xefgSwapChainSetLatencyReduction(g_xc, xell);
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = in->out_w;
    sd.Height = in->out_h;
    sd.Format = (DXGI_FORMAT)g_dx[FGB_BACK];
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = {};
    fs.Windowed = TRUE;
    static IDXGIFactory4 *ff = fake_factory(g_fac);
    xefg_swapchain_d3d12_init_params_t ip = {};
    ip.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
    ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    ip.initFlags = (in->flags & 1) ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : 0;
    g_bw = sd.Width;
    g_bh = sd.Height;
    g_bf = sd.Format;
    r = F.p_xefgSwapChainD3D12InitFromSwapChainDesc(g_xc, (HWND)1, &sd, &fs, g_q, ff, &ip);
    if (r) {
        L("fg: InitFromSwapChainDesc %d", r);
        return -8;
    }
    r = F.p_xefgSwapChainD3D12GetSwapChainPtr(g_xc, IID_PPV_ARGS(&g_proxy));
    if (r) {
        L("fg: GetSwapChainPtr %d", r);
        return -9;
    }
    xefg_swapchain_properties_t pr = {};
    F.p_xefgSwapChainGetProperties(g_xc, &pr);
    g_maxni = pr.maxSupportedInterpolations;
    uint32_t ni = mult - 1 < pr.maxSupportedInterpolations ? mult - 1 : pr.maxSupportedInterpolations;
    r = F.p_xefgSwapChainSetNumInterpolatedFrames(g_xc, ni);
    mem_step("XeFG context and swap chain");
    log_declared();
    in->mult_ok = ni + 1;
    g_mult = ni + 1;
    L("fg: ready %ux%u (render %ux%u), x%u (max %u, set %d)", in->out_w, in->out_h, in->render_w, in->render_h, ni + 1,
      pr.maxSupportedInterpolations, r);
    g_sem = CreateSemaphoreA(nullptr, 0, 64, nullptr);
    g_run = 1;
    g_thr = CreateThread(nullptr, 0, frame_thread, nullptr, 0, nullptr);
    g_pthr = CreateThread(nullptr, 0, waiter, nullptr, 0, nullptr);
    in->result = 0;
    return 0;
}
// the multiplier, while running (ControlLib was told 4 at init)
extern "C" void fg_mult(uint32_t mult) {
    if (mult && g_xc && F.p_xefgSwapChainSetNumInterpolatedFrames) {
        {
            char m[4] = {(char)('0' + mult - 1), 0}; // generated frames
            SetEnvironmentVariableA("XESS_FG_PROBE", m);
        }
        uint32_t ni = mult - 1 > g_maxni ? g_maxni : mult - 1;
        g_fgoff = mult == 1;
        auto r = mult == 1 ? 0 : F.p_xefgSwapChainSetNumInterpolatedFrames(g_xc, ni);
        g_mult = ni + 1;
        g_in->mult_ok = ni + 1;
        L("fg: multiplier now x%u (%d)", ni + 1, (int)r);
    }
}
extern "C" void fg_frame(const FgFrame *f) {
    if (!g_run)
        return;
    EnterCriticalSection(&g_qcs);
    if (g_rt - g_rh < 16) {
        g_ring[g_rt++ % 16] = *f;
        ReleaseSemaphore(g_sem, 1, nullptr);
    } else
        g_in->in_consumed = f->id; // (a full ring drops the frame: the game is far ahead of XeFG)
    LeaveCriticalSection(&g_qcs);
}
extern "C" void fg_shutdown(void) {
    g_run = 0;
    if (g_pthr) {
        WaitForSingleObject(g_pthr, 2000);
        g_pthr = nullptr;
    }
    if (g_thr) {
        WaitForSingleObject(g_thr, 2000);
        g_thr = nullptr;
    }
}
