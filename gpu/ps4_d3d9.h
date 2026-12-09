// ps4-kit's D3D9-on-Vulkan layer: a small DXVK-style subset for ports of D3D9 programs.
// COM-style vtable interfaces, faithful signatures; implemented over the kit's RADV + presenter
// (gpu/ps4_d3d9.cpp; link with ps4_kit_link_d3d9() in ps4-kit.cmake). Every call is traced, so a
// client's usage shows what to implement next.
//
// Implemented: Direct3DCreate9, CreateDevice (1920x1080 swapchain on VideoOut, FIFO), Clear (TARGET),
// BeginScene/EndScene, Present, DrawPrimitiveUP (TRIANGLELIST; FVF XYZRHW|DIFFUSE and
// XYZRHW|DIFFUSE|TEX1), SetFVF, SetRenderState, SetTransform, SetTexture (stage 0),
// CreateTexture (A8R8G8B8/X8R8G8B8, initial bits only), TestCooperativeLevel.
// Not yet: depth buffers, index/vertex buffers, shaders, LockRect, more texture stages.
// Sample client: samples/d3d9-test.
#ifndef PS4_D3D9_H
#define PS4_D3D9_H

#include <stdint.h>

typedef int HRESULT;
#define S_OK       ((HRESULT)0)
#define D3D_OK     S_OK
#define E_FAIL     ((HRESULT)0x80004005)
#define D3DERR_INVALIDCALL ((HRESULT)0x8876086C)

#define D3D_SDK_VERSION 31

// --- constants (the used subset; names follow d3d9.h) -----------------------------------------
#define D3DCLEAR_TARGET 0x1
#define D3DCLEAR_ZBUFFER 0x2

#define D3DFVF_XYZRHW 0x4
#define D3DFVF_DIFFUSE 0x40
#define D3DFVF_TEX1 0x100

#define D3DTS_VIEW 2
#define D3DTS_PROJECTION 3
#define D3DTS_WORLD 256

#define D3DRS_ZENABLE 7
#define D3DRS_CULLMODE 22
#define D3DRS_ALPHABLENDENABLE 27
#define D3DRS_SRCBLEND 19
#define D3DRS_DESTBLEND 20
#define D3DBLEND_SRCALPHA 5
#define D3DBLEND_INVSRCALPHA 6
#define D3DCULL_NONE 1
#define D3DPT_TRIANGLELIST 4
#define D3DSWAPEFFECT_DISCARD 1

typedef enum {
    D3DFMT_UNKNOWN = 0,
    D3DFMT_A8R8G8B8 = 21,
    D3DFMT_X8R8G8B8 = 22,
    D3DFMT_D24S8 = 75,
} D3DFORMAT;

typedef struct D3DMATRIX {
    union {
        struct { float m[4][4]; };
        struct { float _11, _12, _13, _14, _21, _22, _23, _24, _31, _32, _33, _34, _41, _42, _43, _44; };
    };
} D3DMATRIX;

typedef struct D3DVIEWPORT9 {
    uint32_t x, y, width, height;
    float min_z, max_z;
} D3DVIEWPORT9;

typedef struct D3DPRESENT_PARAMETERS {
    uint32_t back_buffer_width, back_buffer_height;
    D3DFORMAT back_buffer_format;
    uint32_t back_buffer_count;
    uint32_t multi_sample_type;
    uint32_t multi_sample_quality;
    uint32_t swap_effect;
    void* device_window;
    int windowed;
    int enable_auto_depth_stencil;
    D3DFORMAT auto_depth_stencil_format;
    uint32_t flags;
    uint32_t full_screen_refresh_rate;
    uint32_t presentation_interval;
} D3DPRESENT_PARAMETERS;

typedef struct D3DCAPS9 {
    uint32_t device_type;
    uint32_t adapter_ordinal;
    // The renderer's real questions get filled as they come; zeros say "unsupported" for now.
    uint32_t max_texture_width, max_texture_height;
    uint32_t vertex_shader_version, pixel_shader_version;
    uint32_t texture_caps;
    uint32_t max_simultaneous_textures;
} D3DCAPS9;

// --- COM-shape interfaces (vtable structs; x86-64: plain C calling convention) ------------------
typedef struct IDirect3DDevice9 IDirect3DDevice9;
typedef struct IDirect3D9 IDirect3D9;
struct IDirect3DTexture9 { void* lpVtbl; };   // the layer's texture object inherits this shape

struct IDirect3DDevice9Vtbl;  // defined in the .cpp; apps hold the struct, we own the table
struct IDirect3D9Vtbl;

struct IDirect3DDevice9 { struct IDirect3DDevice9Vtbl* lpVtbl; };
struct IDirect3D9 { struct IDirect3D9Vtbl* lpVtbl; };

#ifdef __cplusplus
extern "C" {
#endif

// d3d9.dll's entry point; everything else rides the vtables.
IDirect3D9* Direct3DCreate9(uint32_t sdk_version);

// Typed surface of the implemented subset (the wrappers the layer's clients use until a client's
// own vtable calls are wired to these functions).
HRESULT D3D9_CreateDevice(IDirect3D9*, uint32_t adapter, uint32_t type, void* window, uint32_t behavior,
                          D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out);
HRESULT D3D9_Clear(IDirect3DDevice9*, uint32_t flags, uint32_t color, float z, uint32_t stencil);
HRESULT D3D9_BeginScene(IDirect3DDevice9*);
HRESULT D3D9_EndScene(IDirect3DDevice9*);
HRESULT D3D9_Present(IDirect3DDevice9*);
HRESULT D3D9_DrawPrimitiveUP(IDirect3DDevice9*, uint32_t prim, uint32_t count, const void* data, uint32_t stride);
HRESULT D3D9_SetRenderState(IDirect3DDevice9*, uint32_t state, uint32_t value);
HRESULT D3D9_SetTransform(IDirect3DDevice9*, uint32_t which, const D3DMATRIX* m);
HRESULT D3D9_SetFVF(IDirect3DDevice9*, uint32_t fvf);
HRESULT D3D9_SetTexture(IDirect3DDevice9*, uint32_t stage, IDirect3DTexture9* tex);
HRESULT D3D9_TestCooperativeLevel(IDirect3DDevice9*);
// Seed-only texture creation: bits are format-sized pixels, top-down, w pixels a row (a real
// LockRect/UnlockRect surface comes when a client needs it).
HRESULT D3D9_CreateTexture(IDirect3DDevice9*, uint32_t width, uint32_t height, D3DFORMAT format,
                           const void* bits, IDirect3DTexture9** out);
uint32_t D3D9_FrameCount();

// Where the layer's log lines go (nullptr = the kit's boot trace, the default).
void ps4_d3d9_set_log(void (*log)(const char* line));

#ifdef __cplusplus
}
#endif

#endif  // PS4_D3D9_H
