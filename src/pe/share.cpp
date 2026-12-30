#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include "fg.h"
#include "share.h"

struct kmtfd {
    uint32_t handle;
    int32_t fd;
    int64_t size;
    char name[96];
};
extern "C" __declspec(dllimport) int xb_kmt_fd(uint32_t local, struct kmtfd *o);

// ---- GPU-side sharing: textures the vkd3d device creates and the game's Vulkan device imports as dma-buf ----
static UINT g_kdev;
int share_open(LUID luid) {
    HMODULE g = LoadLibraryA("gdi32.dll");
    typedef LONG(NTAPI * F1)(void *);
    F1 oa = (F1)GetProcAddress(g, "D3DKMTOpenAdapterFromLuid"), cd = (F1)GetProcAddress(g, "D3DKMTCreateDevice");
    if (!oa || !cd)
        return 0;
    struct {
        LUID l;
        UINT h;
    } a = {luid, 0};
    if (oa(&a))
        return 0;
    uint8_t dv[64] = {};
    *(UINT *)dv = a.h;
    if (cd(dv))
        return 0;
    g_kdev = *(UINT *)(dv + 12);
    return g_kdev != 0;
}
// the dma-buf behind a shared texture (nt: its CreateSharedHandle handle)
static int share_fd(HANDLE nt, int64_t *size) {
    HMODULE g = LoadLibraryA("gdi32.dll");
    typedef LONG(NTAPI * F1)(void *);
    F1 qr = (F1)GetProcAddress(g, "D3DKMTQueryResourceInfoFromNtHandle"),
       orr = (F1)GetProcAddress(g, "D3DKMTOpenResourceFromNtHandle");
    if (!qr || !orr)
        return -1;
    static uint8_t rt[8192], rt2[8192], rpd_b[8192], tot_b[65536];
    uint8_t ai[80 * 8] = {}, q[40] = {};
    *(UINT *)q = g_kdev;
    *(HANDLE *)(q + 8) = nt;
    *(void **)(q + 16) = rt;
    *(UINT *)(q + 24) = sizeof rt;
    if (qr(q))
        return -1;
    UINT rts = *(UINT *)(q + 24), tot = *(UINT *)(q + 28), rpd = *(UINT *)(q + 32), na = *(UINT *)(q + 36);
    if (rts > sizeof rt2 || rpd > sizeof rpd_b || tot > sizeof tot_b || na > 8)
        return -1;
    uint8_t o[112] = {};
    *(UINT *)o = g_kdev;
    *(HANDLE *)(o + 8) = nt;
    *(UINT *)(o + 16) = na;
    *(void **)(o + 24) = ai;
    *(UINT *)(o + 32) = rts;
    *(void **)(o + 40) = rt2;
    *(UINT *)(o + 48) = rpd;
    *(void **)(o + 56) = rpd_b;
    *(UINT *)(o + 64) = tot;
    *(void **)(o + 72) = tot_b;
    if (orr(o))
        return -1;
    kmtfd k = {};
    int fd = xb_kmt_fd(*(UINT *)(o + 80), &k);
    *size = k.size;
    // the descriptor holds the memory from here: the resource opened to get it would hold it past the texture's end
    F1 da = (F1)GetProcAddress(g, "D3DKMTDestroyAllocation");
    if (da) {
        struct {
            UINT dev, resource;
            const UINT *list;
            UINT n;
        } x = {g_kdev, *(UINT *)(o + 80), nullptr, 0};
        da(&x);
    }
    return fd;
}
ID3D12Resource *make_shared_tex(DXGI_FORMAT f, UINT w, UINT h, int *fd, int64_t *size) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ID3D12Resource *r = nullptr;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&r))))
        return nullptr;
    HANDLE nt = nullptr;
    if (FAILED(g_dev->CreateSharedHandle(r, nullptr, GENERIC_ALL, nullptr, &nt)) || !nt) {
        r->Release();
        return nullptr;
    }
    *fd = share_fd(nt, size);
    CloseHandle(nt);
    if (*fd < 0) {
        r->Release();
        return nullptr;
    }
    return r;
}
