#pragma once
#include <array>
#include <vitreo/common.hpp>
// Windows SDK d2d1.h and d2derr.h: compatible render targets.
namespace vitreo::winapi::d2d1_contract {
// {2cd90695-12e2-11dc-9fed-001143a055f9}
inline constexpr std::array<u8, 16> iid_ID2D1BitmapRenderTarget = {
    0x95, 0x06, 0xd9, 0x2c, 0xe2, 0x12, 0xdc, 0x11,
    0x9f, 0xed, 0x00, 0x11, 0x43, 0xa0, 0x55, 0xf9};
// {e0db51c3-6f77-4bae-b3d5-e47509b35838}
inline constexpr std::array<u8, 16> iid_ID2D1GdiInteropRenderTarget = {
    0xc3, 0x51, 0xdb, 0xe0, 0x77, 0x6f, 0xae, 0x4b,
    0xb3, 0xd5, 0xe4, 0x75, 0x09, 0xb3, 0x58, 0x38};
inline constexpr u32 D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_GDI_COMPATIBLE = 1;
inline constexpr u32 DXGI_FORMAT_R16G16B16A16_FLOAT = 10;
inline constexpr u32 DXGI_FORMAT_A8_UNORM = 65;
inline constexpr u32 D2DERR_RENDER_TARGET_HAS_LAYER_OR_CLIPRECT = 0x88990017u;
inline constexpr u32 D2DERR_EXCEEDS_MAX_BITMAP_SIZE = 0x8899001Du;
// ID2D1BitmapRenderTarget::GetBitmap takes the slot BindDC has in
// ID2D1DCRenderTarget: the first one after ID2D1RenderTarget's.
inline constexpr u16 get_bitmap_bytes = 8;
// GetMaximumBitmapSize of a software target (d2d1_compatible_target_probe).
inline constexpr u32 maximum_software_size = 8388608;
} // namespace vitreo::winapi::d2d1_contract
