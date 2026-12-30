// shared by the native side (layer, bridge) and the Wine side (fg.cpp): how the game's process and XeFG talk
#pragma once
#include <stdint.h>
#define FG_SLOTS 2   // input sets in flight
#define FG_OUTS 8    // output buffers
// flags of a resize: free what was made for the size before and only resize XeFG's swap chain to out_w x out_h.
// Nothing is shared back; a resize without it makes frame generation again
#define FG_SHRINK 4u
enum { FGB_DEPTH, FGB_MV, FGB_HUDLESS, FGB_BACK, FGB_N };

struct FgInit {
    // in (native fills)
    uint32_t render_w, render_h, out_w, out_h;
    uint32_t fmt[FGB_N];   // VkFormat of depth, motion vectors, HUD-less color, final frame
    uint32_t mult, flags;  // total frames per rendered frame; bit0: inverted depth, bit1: no HUD-less color,
                           // FG_SHRINK
    void *cb_wait;         // native: uint32_t (*)(uint64_t value)    waits until the game's GPU work up to `value` is done
    void *cb_out;          // native: void (*)(uint32_t slot, uint64_t seq)   a frame is in out buffer `slot`
    void *cb_mem;          // native: void (*)(const char *step)   logs the video memory in use; NULL: not wanted
    // written by the Wine side, read by the native side's log: outputs by multiplier and by how many out buffers were
    // needed as each was taken (itself among them; FG_OUTS: it had to wait)
    volatile uint32_t out_depth[5][FG_OUTS + 1];
    volatile uint64_t in_consumed;   // written by the Wine side: last frame whose input buffers may be rewritten
    volatile uint64_t out_consumed;  // written by the native side: last out `seq` that was copied off its buffer
    // host memory both sides use (the Wine side allocates it): XeFG's D3D12 device opens it with
    // OpenExistingHeapFromAddress, the game's VkDevice imports it with VK_EXT_external_memory_host. Only for what has
    // no dma-buf below, NULL otherwise; with flags bit1 there is no HUD-less color, neither here nor below
    void *in_ptr[FG_SLOTS][FGB_N], *out_ptr[FG_OUTS];
    uint64_t in_size[FGB_N], out_size;   // bytes, a multiple of 64 KiB
    uint32_t in_pitch[FGB_N], out_pitch;
    // out (Wine fills)
    int32_t result; uint32_t mult_ok;
    // GPU-side sharing: when out_shared is set, the generated frames are dma-buf textures (one fd per out slot), not host memory
    int32_t out_shared, out_fd[FG_OUTS]; int64_t out_fd_size[FG_OUTS];
    int32_t in_shared, in_fd[FG_SLOTS][FGB_N]; int64_t in_fd_size[FG_SLOTS][FGB_N];   // same for the inputs of a frame
};
struct FgFrame {
    uint64_t id, wait_value;
    uint32_t slot, reset;
    float jitter[2], mvscale[2], dt_ms, nearp, farp, fovy;
    uint32_t infinite;
    uint32_t present_id; // XeFG's present id: XeLL's frame number
    uint32_t interp_hud; // XeFG's UI composition off: the game's HUD is interpolated with the scene
};
// VkFormat -> DXGI_FORMAT and bytes per pixel (0: unsupported). sRGB maps to UNORM: the bits are the same
static inline int fg_dxgi(uint32_t vk, uint32_t *bpp) {
    switch (vk) {
    case 126: case 100: case 130: *bpp = 4; return 41;   // D32_SFLOAT, R32_SFLOAT, D32S8 (depth aspect only) -> R32_FLOAT
    case 83: *bpp = 4; return 34;              // R16G16_SFLOAT
    case 78: *bpp = 4; return 37;              // R16G16_SNORM
    case 103: *bpp = 8; return 16;             // R32G32_SFLOAT
    case 97: *bpp = 8; return 10;              // R16G16B16A16_SFLOAT
    case 37: case 43: *bpp = 4; return 28;     // R8G8B8A8
    case 44: case 50: *bpp = 4; return 87;     // B8G8R8A8
    case 64: *bpp = 4; return 24;              // A2B10G10R10 -> R10G10B10A2
    case 122: *bpp = 4; return 26;             // B10G11R11 -> R11G11B10
    }
    return 0;
}
static inline uint32_t fg_pitch(uint32_t w, uint32_t bpp) { return (w * bpp + 255u) & ~255u; }
static inline uint64_t fg_size(uint32_t pitch, uint32_t h) { return ((uint64_t)pitch * h + 65535u) & ~65535ull; }
