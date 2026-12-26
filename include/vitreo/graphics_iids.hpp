#pragma once

/// @file graphics_iids.hpp
/// @brief Direct3D 9 and DXGI interface IDs shared by the graphics and media
/// DLLs.

#include "vitreo/guid.hpp"

namespace vitreo {

/// IID_IDirect3DDevice9 {D0223B96-BF7A-43FD-92BD-A43B0D82B9EB} (d3d9.h).
inline constexpr Guid kIID_IDirect3DDevice9{0xD0223B96, 0xBF7A, 0x43FD, {0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB}};

/// IID_IDirect3DSurface9 {0CFBAF3A-9FF6-429A-99B3-A2796AF8B89B} (d3d9.h).
inline constexpr Guid kIID_IDirect3DSurface9{0x0CFBAF3A, 0x9FF6, 0x429A, {0x99, 0xB3, 0xA2, 0x79, 0x6A, 0xF8, 0xB8, 0x9B}};

/// IID_IDXGIDevice {54EC77FA-1377-44E6-8C32-88FD5F44C84C} (dxgi.h).
inline constexpr Guid kIID_IDXGIDevice{0x54EC77FA, 0x1377, 0x44E6, {0x8C, 0x32, 0x88, 0xFD, 0x5F, 0x44, 0xC8, 0x4C}};

/// IID_IDXGISurface {CAFCB56C-6AC3-4889-BF47-9E23BBD260EC} (dxgi.h).
inline constexpr Guid kIID_IDXGISurface{0xCAFCB56C, 0x6AC3, 0x4889, {0xBF, 0x47, 0x9E, 0x23, 0xBB, 0xD2, 0x60, 0xEC}};

} // namespace vitreo
