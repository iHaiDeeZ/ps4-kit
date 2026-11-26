// ps4-kit: <initguid.h> for D3D12 ports: on purpose, nothing. On Windows it makes DEFINE_GUID define the
// interface IDs in the including file; here they are defined once already, the D3D12 ones and IUnknown's in
// libvkd3d (its blob.c), the DXGI ones in gpu/ps4_d3d12.c, and a second definition would clash at link time.
#pragma once
