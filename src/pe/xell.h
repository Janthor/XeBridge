// XeLL (Intel's low latency). It depends on the XeFG service: the context is made on XeFG's D3D12 device and handed to
// XeFG.
#pragma once
#include <windows.h>
#include <d3d12.h>
#include "xess/xell/xell.h"

int xell_load(HMODULE dll);                           // 0: an entry point is missing
xell_context_handle_t xell_create(ID3D12Device *dev); // low latency on; NULL if XeLL refused
extern "C" void xell_mark(uint32_t frame, uint32_t marker); // only for a frame xellSleep returned for
