// ps4-kit: <dxgi1_2.h> for D3D12 ports: vkd3d's DXGI headers (up to dxgi1_4: no IDXGIFactory5/6, no
// adapters) with the structs they leave incomplete (ps4_dxgi_complete.h). gpu/ps4_d3d12.h.
#pragma once
#include "ps4_d3d_prologue.h"
#include <vkd3d_dxgi1_4.h>
#include "ps4_dxgi_complete.h"
