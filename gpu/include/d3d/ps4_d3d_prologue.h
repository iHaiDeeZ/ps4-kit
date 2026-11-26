// ps4-kit: what every D3D header of the kit's include/d3d folder includes first. vkd3d's generated headers
// include <windows.h> and <ole2.h> unless COM_NO_WINDOWS_H is set (there are none on the PS4); its own
// vkd3d_windows.h gives the Windows types and the calling conventions instead (WINAPI, STDMETHODCALLTYPE:
// ms_abi on x86-64, as vkd3d's libraries are built). gpu/ps4_d3d12.h.
#pragma once
#ifndef COM_NO_WINDOWS_H
#define COM_NO_WINDOWS_H
#endif
// vkd3d's LONG64 is int64_t (long); a Win32 layer of the app's often has long long, as Windows does: two
// typedefs that clash. No D3D or DXGI declaration uses LONG64, so vkd3d's goes by another name here.
#define LONG64 ps4kit_vkd3d_LONG64
#include <vkd3d_windows.h>
#undef LONG64
#ifndef IsEqualIID
#define IsEqualIID(a, b) IsEqualGUID(a, b)
#endif
