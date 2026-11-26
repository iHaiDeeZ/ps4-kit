// ps4-kit: the DXGI structs vkd3d's headers declare without defining (and the types and values they need),
// with Microsoft's layouts, so D3D12 code that fills or reads them compiles. Included by the kit's dxgi*.h
// after vkd3d's.
//
// DXGI_FRAME_STATISTICS holds LARGE_INTEGERs, which vkd3d doesn't define: an app with its own Win32 layer
// includes that first (its LARGE_INTEGER is then the one used); otherwise define
// PS4KIT_DXGI_DEFINE_LARGE_INTEGER before including a DXGI header to get one here.
#pragma once

#ifdef PS4KIT_DXGI_DEFINE_LARGE_INTEGER
typedef union _LARGE_INTEGER {
    struct {
        DWORD LowPart;
        LONG HighPart;
    };
    struct {
        DWORD LowPart;
        LONG HighPart;
    } u;
    INT64 QuadPart;
} LARGE_INTEGER;
#endif

typedef struct DXGI_RATIONAL {
    UINT Numerator;
    UINT Denominator;
} DXGI_RATIONAL;

typedef enum DXGI_MODE_SCANLINE_ORDER {
    DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED = 0,
    DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE = 1,
    DXGI_MODE_SCANLINE_ORDER_UPPER_FIELD_FIRST = 2,
    DXGI_MODE_SCANLINE_ORDER_LOWER_FIELD_FIRST = 3,
} DXGI_MODE_SCANLINE_ORDER;

typedef enum DXGI_MODE_SCALING {
    DXGI_MODE_SCALING_UNSPECIFIED = 0,
    DXGI_MODE_SCALING_CENTERED = 1,
    DXGI_MODE_SCALING_STRETCHED = 2,
} DXGI_MODE_SCALING;

struct DXGI_MODE_DESC {
    UINT Width;
    UINT Height;
    DXGI_RATIONAL RefreshRate;
    DXGI_FORMAT Format;
    DXGI_MODE_SCANLINE_ORDER ScanlineOrdering;
    DXGI_MODE_SCALING Scaling;
};

struct DXGI_SWAP_CHAIN_DESC {
    DXGI_MODE_DESC BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    DXGI_USAGE BufferUsage;
    UINT BufferCount;
    HWND OutputWindow;
    BOOL Windowed;
    DXGI_SWAP_EFFECT SwapEffect;
    UINT Flags;
};

struct DXGI_SWAP_CHAIN_FULLSCREEN_DESC {
    DXGI_RATIONAL RefreshRate;
    DXGI_MODE_SCANLINE_ORDER ScanlineOrdering;
    DXGI_MODE_SCALING Scaling;
    BOOL Windowed;
};

struct DXGI_PRESENT_PARAMETERS {
    UINT DirtyRectsCount;
    RECT* pDirtyRects;
    RECT* pScrollRect;
    void* pScrollOffset;  // POINT*
};

struct DXGI_MATRIX_3X2_F {
    FLOAT _11, _12;
    FLOAT _21, _22;
    FLOAT _31, _32;
};

struct _D3DCOLORVALUE {
    float r, g, b, a;
};

struct DXGI_FRAME_STATISTICS {
    UINT PresentCount;
    UINT PresentRefreshCount;
    UINT SyncRefreshCount;
    LARGE_INTEGER SyncQPCTime;
    LARGE_INTEGER SyncGPUTime;
};

#ifndef DXGI_USAGE_SHADER_INPUT
#define DXGI_USAGE_SHADER_INPUT 0x00000010u
#endif
#ifndef DXGI_USAGE_RENDER_TARGET_OUTPUT
#define DXGI_USAGE_RENDER_TARGET_OUTPUT 0x00000020u
#endif
#ifndef DXGI_USAGE_BACK_BUFFER
#define DXGI_USAGE_BACK_BUFFER 0x00000040u
#endif
#ifndef DXGI_USAGE_UNORDERED_ACCESS
#define DXGI_USAGE_UNORDERED_ACCESS 0x00000400u
#endif
#ifndef DXGI_PRESENT_TEST
#define DXGI_PRESENT_TEST 0x00000001u
#endif
#ifndef DXGI_PRESENT_DO_NOT_SEQUENCE
#define DXGI_PRESENT_DO_NOT_SEQUENCE 0x00000002u
#endif
#ifndef DXGI_PRESENT_DO_NOT_WAIT
#define DXGI_PRESENT_DO_NOT_WAIT 0x00000008u
#endif
#ifndef DXGI_PRESENT_ALLOW_TEARING
#define DXGI_PRESENT_ALLOW_TEARING 0x00000200u
#endif
#ifndef DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
#define DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING 2048u
#endif
#ifndef DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT
#define DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT 0x1u
#endif
#ifndef DXGI_ERROR_INVALID_CALL
#define DXGI_ERROR_INVALID_CALL ((HRESULT)0x887a0001)
#endif
#ifndef DXGI_ERROR_DEVICE_REMOVED
#define DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887a0005)
#endif
#ifndef DXGI_ERROR_DEVICE_HUNG
#define DXGI_ERROR_DEVICE_HUNG ((HRESULT)0x887a0006)
#endif
#ifndef DXGI_ERROR_DEVICE_RESET
#define DXGI_ERROR_DEVICE_RESET ((HRESULT)0x887a0007)
#endif
#ifndef DXGI_ERROR_WAS_STILL_DRAWING
#define DXGI_ERROR_WAS_STILL_DRAWING ((HRESULT)0x887a000a)
#endif
#ifndef DXGI_ERROR_FRAME_STATISTICS_DISJOINT
#define DXGI_ERROR_FRAME_STATISTICS_DISJOINT ((HRESULT)0x887a000b)
#endif
