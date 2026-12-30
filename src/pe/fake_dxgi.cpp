#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <string.h>
#include <vector>
#include <utility>
#include "fg.h"
#include "fake_dxgi.h"

// ---- the fake swap chain: XeFG "presents" into it; each present goes to the native side ----
struct FakeSC : IDXGISwapChain4 {
    LONG ref = 1;
    DXGI_SWAP_CHAIN_DESC1 d;
    std::vector<ID3D12Resource *> bufs;
    UINT cur = 0;
    HANDLE waitable;
    UINT maxlat = 1;
    volatile LONG presents = 0;
    int after_resize = 0; // outputs still to be logged
    FakeSC(const DXGI_SWAP_CHAIN_DESC1 *desc) : d(*desc) {
        if (d.BufferCount < 2)
            d.BufferCount = 2;
        make_bufs();
        waitable = CreateSemaphoreA(nullptr, 1, 8, nullptr);
    }
    HRESULT make_bufs() {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd = {D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                  0,
                                  d.Width,
                                  d.Height,
                                  1,
                                  1,
                                  d.Format,
                                  {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
        for (UINT i = 0; i < d.BufferCount; i++) {
            ID3D12Resource *r = nullptr;
            HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT,
                                                        nullptr, IID_PPV_ARGS(&r));
            if (hr) {
                rd.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
                hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PRESENT,
                                                    nullptr, IID_PPV_ARGS(&r));
            }
            if (hr)
                return hr;
            bufs.push_back(r);
        }
        L("fg: vram: stand-in swap chain under XeFG: %u buffers, %llu bytes", d.BufferCount,
          d.BufferCount * vram_bytes(bufs[0]));
        return S_OK;
    }
    // no list of ours is on the old buffers (fg_resize waited) and Present1 records nothing meanwhile
    HRESULT resize(UINT count, UINT w, UINT h, DXGI_FORMAT f) {
        EnterCriticalSection(&g_cs);
        for (auto *b : bufs)
            if (b)
                b->Release();
        bufs.clear();
        d.BufferCount = count ? count : d.BufferCount;
        d.Width = w ? w : d.Width;
        d.Height = h ? h : d.Height;
        d.Format = f != DXGI_FORMAT_UNKNOWN ? f : d.Format;
        cur = 0;
        HRESULT hr = make_bufs();
        after_resize = 6;
        LeaveCriticalSection(&g_cs);
        L("fg: XeFG resized its swap chain: %u buffers of %ux%u format %u -> %08lx", d.BufferCount, d.Width, d.Height,
          d.Format, hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void **o) override {
        if (r == __uuidof(IUnknown) || r == __uuidof(IDXGIObject) || r == __uuidof(IDXGIDeviceSubObject) ||
            r == __uuidof(IDXGISwapChain) || r == __uuidof(IDXGISwapChain1) || r == __uuidof(IDXGISwapChain2) ||
            r == __uuidof(IDXGISwapChain3) || r == __uuidof(IDXGISwapChain4)) {
            *o = this;
            AddRef();
            return S_OK;
        }
        *o = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&ref); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) override { return DXGI_ERROR_NOT_FOUND; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **o) override {
        *o = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void **o) override { return g_q->GetDevice(r, o); }
    HRESULT STDMETHODCALLTYPE Present(UINT s, UINT f) override { return Present1(s, f, nullptr); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT i, REFIID r, void **o) override {
        if (i >= bufs.size())
            return DXGI_ERROR_INVALID_CALL;
        return bufs[i]->QueryInterface(r, o);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *f, IDXGIOutput **o) override {
        if (f)
            *f = FALSE;
        if (o)
            *o = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *o) override {
        memset(o, 0, sizeof *o);
        o->BufferDesc.Width = d.Width;
        o->BufferDesc.Height = d.Height;
        o->BufferDesc.Format = d.Format;
        o->SampleDesc = d.SampleDesc;
        o->BufferUsage = d.BufferUsage;
        o->BufferCount = d.BufferCount;
        o->OutputWindow = (HWND)1;
        o->Windowed = TRUE;
        o->SwapEffect = d.SwapEffect;
        o->Flags = d.Flags;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT) override {
        return resize(n, w, h, f);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **o) override {
        *o = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *s) override {
        memset(s, 0, sizeof *s);
        s->PresentCount = presents;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *c) override {
        *c = presents;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *o) override {
        *o = d;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *o) override {
        memset(o, 0, sizeof *o);
        o->Windowed = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND *h) override {
        *h = (HWND)1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void **o) override {
        *o = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT, UINT f, const DXGI_PRESENT_PARAMETERS *) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **o) override {
        *o = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *r) override {
        *r = DXGI_MODE_ROTATION_IDENTITY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *w, UINT *h) override {
        *w = d.Width;
        *h = d.Height;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT l) override {
        maxlat = l;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *l) override {
        *l = maxlat;
        return S_OK;
    }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return waitable; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *) override { return S_OK; }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return cur; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT *s) override {
        *s = DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT, const UINT *,
                                             IUnknown *const *) override {
        return resize(n, w, h, f);
    }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE, UINT, void *) override { return S_OK; }
};
FakeSC *g_fake;
void fake_size(UINT *w, UINT *h) {
    *w = g_fake ? g_fake->d.Width : 0;
    *h = g_fake ? g_fake->d.Height : 0;
}

// XeFG makes its own command queues on our device and runs the interpolation there. A real DXGI swap chain presents
// after that work because XeFG makes the swap chain's queue wait for it; our stand-in swap chain copies the buffer out
// on g_q, so it has to wait for those queues itself: every queue XeFG creates is remembered, and before a copy g_q
// waits for what each of them has been given so far.
struct FxQ {
    ID3D12CommandQueue *q;
    ID3D12Fence *f;
    UINT64 v;
};
std::vector<FxQ> g_fxq;
CRITICAL_SECTION g_fxcs;
typedef HRESULT(STDMETHODCALLTYPE *PFN_CCQ)(ID3D12Device *, const D3D12_COMMAND_QUEUE_DESC *, REFIID, void **);
PFN_CCQ g_orig_ccq;
HRESULT STDMETHODCALLTYPE hook_ccq(ID3D12Device *d, const D3D12_COMMAND_QUEUE_DESC *desc, REFIID riid, void **pp) {
    HRESULT hr = g_orig_ccq(d, desc, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) {
        ID3D12CommandQueue *q = nullptr;
        ID3D12Fence *f = nullptr;
        if (SUCCEEDED(((IUnknown *)*pp)->QueryInterface(IID_PPV_ARGS(&q))) && q) {
            if (SUCCEEDED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)))) {
                EnterCriticalSection(&g_fxcs);
                g_fxq.push_back({q, f, 0});
                LeaveCriticalSection(&g_fxcs);
                L("fg: XeFG made a command queue (type %d): g_q will wait for its work", desc ? (int)desc->Type : -1);
            } else
                q->Release();
        }
    }
    return hr;
}
void hook_queues() {
    InitializeCriticalSection(&g_fxcs);
    void **vt = *(void ***)g_dev;
    DWORD old; // (CreateCommandQueue is the 9th method: IUnknown 3, ID3D12Object 4, GetNodeCount)
    if (!VirtualProtect(&vt[8], sizeof(void *), PAGE_READWRITE, &old)) {
        L("fg: cannot hook CreateCommandQueue");
        return;
    }
    g_orig_ccq = (PFN_CCQ)vt[8];
    vt[8] = (void *)hook_ccq;
    VirtualProtect(&vt[8], sizeof(void *), old, &old);
}
void wait_fxq() {
    EnterCriticalSection(&g_fxcs);
    for (auto &x : g_fxq) {
        x.q->Signal(x.f, ++x.v);
        g_q->Wait(x.f, x.v);
    }
    LeaveCriticalSection(&g_fxcs);
}

HRESULT STDMETHODCALLTYPE FakeSC::Present1(UINT, UINT f, const DXGI_PRESENT_PARAMETERS *) {
    if (f & DXGI_PRESENT_TEST)
        return S_OK;
    InterlockedIncrement(&presents);
    InterlockedIncrement(&g_presents);
    // flow control: the native side must have freed the out buffer we are about to overwrite
    EnterCriticalSection(&g_cs); // (the sequence number is taken under the lock: the two threads that present must get
                                 // slots in the order they record)
    if (g_resizing) { // being made again: nothing of this frame is wanted, and nothing may be recorded
        cur = (cur + 1) % d.BufferCount;
        LeaveCriticalSection(&g_cs);
        ReleaseSemaphore(waitable, 1, nullptr);
        return S_OK;
    }
    uint64_t seq = ++g_outseq;
    uint64_t depth = seq - g_in->out_consumed; // before any wait
    g_in->out_depth[g_in->mult_ok > 4 ? 4 : g_in->mult_ok][depth > FG_OUTS ? FG_OUTS : depth]++;
    for (int i = 0; i < 2000 && seq - g_in->out_consumed > FG_OUTS - 1 && g_run && !g_resizing; i++)
        Sleep(1);
    uint32_t slot = (uint32_t)((seq - 1) % FG_OUTS);
    wait_fxq();
    UINT idx = cur;
    cur = (cur + 1) % d.BufferCount;
    begin_rec();
    D3D12_RESOURCE_BARRIER b = tr(bufs[idx], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_cl->ResourceBarrier(1, &b);
    if (g_outt[slot]) {
        D3D12_RESOURCE_BARRIER ob = tr(g_outt[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        g_cl->ResourceBarrier(1, &ob);
        g_cl->CopyResource(g_outt[slot], bufs[idx]);
        std::swap(ob.Transition.StateBefore, ob.Transition.StateAfter);
        g_cl->ResourceBarrier(1, &ob);
    } else
        tex_to_buf(bufs[idx], g_outb[slot], d.Format, d.Width, d.Height, g_pitch[FGB_BACK]);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_cl->ResourceBarrier(1, &b);
    end_rec(1, slot, seq);
    if (after_resize) {
        after_resize--;
        L("fg: output %llu after the resize: %ux%u", (unsigned long long)seq, d.Width, d.Height);
    }
    LeaveCriticalSection(&g_cs);
    ReleaseSemaphore(waitable, 1, nullptr);
    return S_OK;
}

// a factory that hands out only the fake swap chain; the rest is DXGI's
struct FakeFactory : IDXGIFactory4 {
    IDXGIFactory4 *r;
    LONG ref = 1;
    FakeFactory(IDXGIFactory4 *f) : r(f) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID i, void **o) override {
        if (i == __uuidof(IUnknown) || i == __uuidof(IDXGIObject) || i == __uuidof(IDXGIFactory) ||
            i == __uuidof(IDXGIFactory1) || i == __uuidof(IDXGIFactory2) || i == __uuidof(IDXGIFactory3) ||
            i == __uuidof(IDXGIFactory4)) {
            *o = this;
            AddRef();
            return S_OK;
        }
        return r->QueryInterface(i, o);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&ref); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID a, UINT b, const void *c) override {
        return r->SetPrivateData(a, b, c);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID a, const IUnknown *b) override {
        return r->SetPrivateDataInterface(a, b);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID a, UINT *b, void *c) override {
        return r->GetPrivateData(a, b, c);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID a, void **b) override { return r->GetParent(a, b); }
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT a, IDXGIAdapter **b) override { return r->EnumAdapters(a, b); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *h) override {
        *h = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE, IDXGIAdapter **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT a, IDXGIAdapter1 **b) override { return r->EnumAdapters1(a, b); }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return TRUE; }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *d,
                                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *,
                                                     IDXGISwapChain1 **o) override {
        if (g_fake)
            L("fg: XeFG made another swap chain");
        g_fake = new FakeSC(d);
        *o = g_fake;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown *, IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *,
                                                           IDXGIOutput *, IDXGISwapChain1 **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *,
                                                            IDXGISwapChain1 **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE a, LUID *b) override {
        return r->GetSharedResourceAdapterLuid(a, b);
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND, UINT, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE, DWORD *) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD) override {}
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND, UINT, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE, DWORD *) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD) override {}
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID a, REFIID b, void **c) override {
        return r->EnumAdapterByLuid(a, b, c);
    }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID a, void **b) override { return r->EnumWarpAdapter(a, b); }
};

IDXGIFactory4 *fake_factory(IDXGIFactory4 *f) { return new FakeFactory(f); }
