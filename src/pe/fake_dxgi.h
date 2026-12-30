// the stand-in DXGI swap chain XeFG presents into
#pragma once
#include <dxgi1_6.h>

IDXGIFactory4 *fake_factory(IDXGIFactory4 *f); // hands out only the fake swap chain
void fake_size(UINT *w, UINT *h);              // the size of the swap chain under XeFG's
void hook_queues();                            // call once g_dev exists, before XeFG creates its queues
