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
//   D3DCompile             ps4_d3dcompile.c: Microsoft's compiler's bytecode from the package's pack, the
//                          console's cache or a helper on a PC (scripts/d3dcompile-helper.py), vkd3d's HLSL
//                          compiler (slow on the Jaguar, part of the language) only without them
//   D3DCreateBlob, D3DReflect, D3D12SerializeRootSignature, ...   vkd3d-utils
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

// D3DCompile's sources of bytecode (ps4_d3dcompile.c), before the first D3DCompile:
//   cache_dir  the console's cache (made if missing): <key>.dxbc per shader, src/<key>.req per request that
//              only vkd3d could compile; NULL: none
//   pack       the package's pack (scripts/d3dcompile-helper.py pack); NULL or missing: none
//   port       the TCP port helpers connect to (scripts/d3dcompile-helper.py serve <console address>); 0: none.
//              The first shader that neither the pack nor the cache has waits up to 10 s for a helper.
// Overrides: PS4_D3DCOMPILE_PORT (0: no helpers), PS4_D3DCOMPILE_WAIT_MS, PS4_D3DCOMPILE_VKD3D=0 (no vkd3d
// compiles: a shader with no compiled copy fails).
void ps4_d3dcompile_setup(const char* cache_dir, const char* pack, int port);

typedef struct {
    unsigned long long pack, cache;            // found compiled
    unsigned long long helper, helper_failed;  // compiled by a helper; its compiler refused the source
    unsigned long long vkd3d, vkd3d_failed;    // compiled by vkd3d; it could not
    unsigned helpers;                          // helper connections now
} ps4_d3dcompile_stats_t;
void ps4_d3dcompile_stats(ps4_d3dcompile_stats_t* out);

#ifdef __cplusplus
}
#endif
