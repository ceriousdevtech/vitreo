#pragma once
/// @file dxgi_format_traits.hpp
/// @brief Per-DXGI_FORMAT facts shared by the D3D11 and D3D12 frontends.
///
/// Plane count and depth-stencil capability are the Windows measurements in
/// dxgi_format_traits.inc (FORMAT_INFO PlaneCount, FORMAT_SUPPORT1_DEPTH_STENCIL),
/// generated and audited by tests/winapi/graphics/oracle/gen_dxgi_format_traits.py.

#include <vitreo/common.hpp>

#include <array>
#include <iterator>

namespace vitreo::winapi::inline graphics {

struct DxgiFormatTraits {
    u8 planes;
    bool dsv;
};

#include "winapi/graphics/common/dxgi_format_traits.inc"

/// D3D12_FEATURE_DATA_FORMAT_INFO.PlaneCount; 0 for a format Windows does not
/// report.
[[nodiscard]] inline constexpr u32 dxgi_plane_count(u32 format) noexcept {
    return format < std::size(kDxgiFormatTraits) ? kDxgiFormatTraits[format].planes : 0u;
}

/// Whether a depth-stencil view can be made with @p format
/// (D3D11_FORMAT_SUPPORT_DEPTH_STENCIL / D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL).
[[nodiscard]] inline constexpr bool dxgi_dsv_capable(u32 format) noexcept {
    return format < std::size(kDxgiFormatTraits) && kDxgiFormatTraits[format].dsv;
}

/// BC1-BC5 (70-84) and BC6H-BC7 (94-99): the 4x4 block-compressed formats.
[[nodiscard]] inline constexpr bool dxgi_block_compressed(u32 format) noexcept {
    return (format >= 70 && format <= 84) || (format >= 94 && format <= 99);
}

struct DxgiTypelessFamily {
    u32 typeless;
    std::array<u32, 6> typed;
    u8 typed_count;
};

inline constexpr DxgiTypelessFamily DXGI_TYPELESS_FAMILIES[] = {
    {1, {{2, 3, 4, 0, 0, 0}}, 3},
    {5, {{6, 7, 8, 0, 0, 0}}, 3},
    {9, {{10, 11, 12, 13, 14, 0}}, 5},
    {15, {{16, 17, 18, 0, 0, 0}}, 3},
    {19, {{20, 21, 22, 0, 0, 0}}, 3},
    {23, {{24, 25, 0, 0, 0, 0}}, 2},
    {27, {{28, 29, 30, 31, 32, 0}}, 5},
    {33, {{34, 35, 36, 37, 38, 0}}, 5},
    {39, {{40, 41, 42, 43, 0, 0}}, 4},
    {44, {{45, 46, 47, 0, 0, 0}}, 3},
    {48, {{49, 50, 51, 52, 0, 0}}, 4},
    {53, {{54, 55, 56, 57, 58, 59}}, 6},
    {60, {{61, 62, 63, 64, 65, 0}}, 5},
    {70, {{71, 72, 0, 0, 0, 0}}, 2},
    {73, {{74, 75, 0, 0, 0, 0}}, 2},
    {76, {{77, 78, 0, 0, 0, 0}}, 2},
    {79, {{80, 81, 0, 0, 0, 0}}, 2},
    {82, {{83, 84, 0, 0, 0, 0}}, 2},
    {90, {{87, 91, 0, 0, 0, 0}}, 2},
    {92, {{88, 93, 0, 0, 0, 0}}, 2},
    {94, {{95, 96, 0, 0, 0, 0}}, 2},
    {97, {{98, 99, 0, 0, 0, 0}}, 2},
};

[[nodiscard]] inline constexpr const DxgiTypelessFamily* dxgi_typeless_family(
    u32 format) noexcept {
    for (const auto& family : DXGI_TYPELESS_FAMILIES) {
        if (format == family.typeless) return &family;
        for (u8 i = 0; i < family.typed_count; ++i) {
            if (format == family.typed[i]) return &family;
        }
    }
    return nullptr;
}

[[nodiscard]] inline constexpr bool dxgi_format_is_typeless(
    u32 format) noexcept {
    const auto* family = dxgi_typeless_family(format);
    return family != nullptr && family->typeless == format;
}

/// Whether the members of typeless @p format are one UNORM format and its
/// sRGB twin, uncompressed: B8G8R8A8 and B8G8R8X8. Metal views a texture
/// stored in the UNORM member as either without PixelFormatView, for which it
/// would keep the texture uncompressed. Only a UAV may name another format,
/// R32_UINT (Learn, "Unpacking and Packing DXGI_FORMAT for In-Place Image
/// Editing").
[[nodiscard]] inline constexpr bool dxgi_typeless_unorm_srgb(u32 format) noexcept {
    return format == 90u || format == 92u;
}

/// A two-plane format of a depth-stencil cast family: depth in plane 0,
/// stencil in plane 1 (R32G8X24 19-22, R24G8 44-47). The two-plane video
/// formats (NV12, P010, P016, NV11) have no cast family and are excluded.
[[nodiscard]] inline constexpr bool dxgi_packed_depth_stencil(u32 format) noexcept {
    if (dxgi_plane_count(format) != 2) return false;
    const auto* family = dxgi_typeless_family(format);
    if (family == nullptr) return false;
    for (u8 i = 0; i < family->typed_count; ++i) {
        if (dxgi_dsv_capable(family->typed[i])) return true;
    }
    return false;
}

/// Whether an SRV format reads only the stencil plane of packed depth/stencil.
[[nodiscard]] inline constexpr bool dxgi_stencil_only_view(u32 format) noexcept {
    return format == 22u || format == 47u;
}

/// The R24G8 cast family, which stores UNORM24 in the packed depth plane.
[[nodiscard]] inline constexpr bool dxgi_d24_family(u32 format) noexcept {
    return format >= 44u && format <= 47u;
}

struct DxgiUintColorLayout {
    u8 channels;
    u8 component_bytes;  ///< Zero for packed components.
};

/// Layout of UINT-encoded color components (dxgiformat.h). Mixed
/// depth/stencil and video formats have their own component encodings.
[[nodiscard]] inline constexpr DxgiUintColorLayout dxgi_uint_color_layout(
    u32 format) noexcept {
    switch (format) {
    case 3: return {4, 4};  // R32G32B32A32_UINT
    case 7: return {3, 4};  // R32G32B32_UINT
    case 12: return {4, 2};  // R16G16B16A16_UINT
    case 17: return {2, 4};  // R32G32_UINT
    case 25: return {4, 0};  // R10G10B10A2_UINT
    case 30: return {4, 1};  // R8G8B8A8_UINT
    case 36: return {2, 2};  // R16G16_UINT
    case 42: return {1, 4};  // R32_UINT
    case 50: return {2, 1};  // R8G8_UINT
    case 57: return {1, 2};  // R16_UINT
    case 62: return {1, 1};  // R8_UINT
    default: return {};
    }
}

/// A typeless format whose cast family has a depth-stencil-capable member
/// (R32G8X24, R32, R24G8 and R16 typeless): a resource format a depth-stencil
/// view can be made on besides the typed depth formats.
[[nodiscard]] inline constexpr bool dxgi_depth_typeless(u32 format) noexcept {
    const auto* family = dxgi_typeless_family(format);
    if (family == nullptr || family->typeless != format) return false;
    for (u8 i = 0; i < family->typed_count; ++i) {
        if (dxgi_dsv_capable(family->typed[i])) return true;
    }
    return false;
}

static_assert(dxgi_plane_count(20) == 2 && dxgi_plane_count(103) == 2 &&
              dxgi_plane_count(40) == 1);
static_assert(dxgi_dsv_capable(20) && dxgi_dsv_capable(40) && dxgi_dsv_capable(45) &&
              dxgi_dsv_capable(55) && !dxgi_dsv_capable(19) && !dxgi_dsv_capable(41));
static_assert(dxgi_packed_depth_stencil(19) && dxgi_packed_depth_stencil(22) &&
              dxgi_packed_depth_stencil(44) && dxgi_packed_depth_stencil(47) &&
              !dxgi_packed_depth_stencil(40) && !dxgi_packed_depth_stencil(103) &&
              !dxgi_packed_depth_stencil(104) && !dxgi_packed_depth_stencil(110));

}  // namespace vitreo::winapi::graphics
