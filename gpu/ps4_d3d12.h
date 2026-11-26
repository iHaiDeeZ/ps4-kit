// ps4-kit: Direct3D 12 on the PS4 (ps4_d3d12.c; ps4_kit_link_vkd3d in ps4-kit.cmake).
//
// vkd3d (WineHQ's D3D12 on Vulkan, built by gpu/build-vkd3d.sh) runs on the kit's RADV. A port compiles its
// D3D12 code against vkd3d's headers through the kit's include/d3d folder (<d3d12.h>, <dxgi1_4.h>,
// <d3dcompiler.h>, ...) and links:
//   D3D12CreateDevice      vkd3d's device on RADV, with the VideoOut surface and swapchain extensions on
//   CreateDXGIFactory1/2   a factory that makes swap chains (no adapters: the device needs none)
//   IDXGISwapChain1..3     back buffers of any size and format vkd3d can wrap; Present blits the current one
//                          into a VideoOut image (1920x1080, scaled with a linear filter, letterboxed when its
//                          shape differs) on vkd3d's own queue and flips it at the next vblank
//   D3DCompile, D3DCreateBlob, D3DReflect, D3D12SerializeRootSignature, ...   vkd3d-utils (vkd3d's HLSL
//                          compiler is slow on the Jaguar: precompile shaders where a port can)
//
// Calling conventions: vkd3d's headers declare every COM method and WINAPI function ms_abi (as on Windows);
// include them before any header that defines WINAPI empty, or keep the two apart.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Fences' SetEventOnCompletion events: vkd3d signals one through this when its value is reached, so an app
// with its own Win32 layer passes its SetEvent (event: its HANDLE; returns an HRESULT, 0 for S_OK). Default:
// vkd3d-utils' events (vkd3d_create_event). May be set at any time.
typedef int (*ps4_d3d12_signal_event_fn)(void* event);
void ps4_d3d12_set_event_signaler(ps4_d3d12_signal_event_fn fn);

typedef struct {
    unsigned long long presents;  // Present calls that showed a frame
    unsigned long long dropped;   // Presents with sync interval 0 that found no free VideoOut image (frame dropped)
    unsigned back_width, back_height;  // the back buffers
    unsigned screen_width, screen_height;  // the VideoOut images
} ps4_d3d12_present_stats_t;
// The last swap chain's counts (zeroed when none was made).
void ps4_d3d12_present_stats(ps4_d3d12_present_stats_t* out);

#ifdef __cplusplus
}
#endif
