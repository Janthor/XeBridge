// what fg.cpp shares with the other files of the XeFG service
#pragma once
#include <windows.h>
#include <d3d12.h>
#include <stdint.h>
#include "../native/fg_proto.h"

void L(const char *f, ...);
extern FgInit *g_in;
extern ID3D12Device *g_dev;
extern ID3D12CommandQueue *g_q;
extern ID3D12Resource *g_outb[FG_OUTS], *g_outt[FG_OUTS];
extern UINT g_pitch[FGB_N];
extern ID3D12GraphicsCommandList *g_cl;
extern CRITICAL_SECTION g_cs;
extern uint64_t g_outseq;
extern volatile int g_fgoff; // XeFG's switch is off (1x)
extern volatile LONG g_presents, g_run, g_resizing;

unsigned long long vram_bytes(ID3D12Resource *r); // what the device allocates for it, 0: none
void begin_rec(); // g_cs held
void end_rec(int kind, uint32_t slot, uint64_t id);
D3D12_RESOURCE_BARRIER tr(ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b);
void tex_to_buf(ID3D12Resource *tex, ID3D12Resource *buf, DXGI_FORMAT f, UINT w, UINT h, UINT pitch);
