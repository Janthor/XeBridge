// textures the vkd3d device creates and the game's Vulkan device imports as dma-buf
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>

int share_open(LUID luid);
ID3D12Resource *make_shared_tex(DXGI_FORMAT f, UINT w, UINT h, int *fd, int64_t *size);
