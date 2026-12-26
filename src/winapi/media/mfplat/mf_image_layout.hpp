// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_image_layout.hpp
/// @brief Pure layout rules of uncompressed video in Media Foundation:
/// MFCreate2DMediaBuffer's surface (pitch, contiguous length, maximum
/// length, scanline 0, plane order), MFCalculateImageSize, MFGetPlaneSize,
/// MFGetStrideForBitmapInfoHeader and MFCopyImage's row copy.
///
/// Contract sources: Learn "Image Stride", "Uncompressed Video Buffers",
/// "Recommended 8-Bit YUV Formats for Video Rendering" (plane order of NV12,
/// YV12, IYUV/I420, P010), MFCreate2DMediaBuffer, MFCalculateImageSize,
/// MFGetPlaneSize, MFGetStrideForBitmapInfoHeader, MFCopyImage; subtype
/// FourCC / D3DFMT values from SDK mfapi.h; and the numbers Learn leaves
/// open (pitch alignment, contiguous row padding, which formats refuse
/// bottom-up, stride signs) from every row of the winoracle recording
/// mf_core_probe{64,32}.expected sections "IMF2DBuffer strides" and
/// "Image size helpers" (1821 + 1820 rows, all reproduced by these rules).

#pragma once

#include <vitreo/common.hpp>

#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfplat {

/// Subtype FourCC / D3DFMT values (SDK mfapi.h DEFINE_MEDIATYPE_GUID).
inline constexpr u32 kFourccNV12 = 0x3231564Eu;  // FCC('NV12')
inline constexpr u32 kFourccYV12 = 0x32315659u;  // FCC('YV12')
inline constexpr u32 kFourccIYUV = 0x56555949u;  // FCC('IYUV')
inline constexpr u32 kFourccI420 = 0x30323449u;  // FCC('I420')
inline constexpr u32 kFourccYUY2 = 0x32595559u;  // FCC('YUY2')
inline constexpr u32 kFourccUYVY = 0x59565955u;  // FCC('UYVY')
inline constexpr u32 kFourccP010 = 0x30313050u;  // FCC('P010')
inline constexpr u32 kD3dfmtR8G8B8 = 20;         // MFVideoFormat_RGB24
inline constexpr u32 kD3dfmtA8R8G8B8 = 21;       // MFVideoFormat_ARGB32
inline constexpr u32 kD3dfmtX8R8G8B8 = 22;       // MFVideoFormat_RGB32
inline constexpr u32 kD3dfmtR5G6B5 = 23;         // MFVideoFormat_RGB565
inline constexpr u32 kD3dfmtX1R5G5B5 = 24;       // MFVideoFormat_RGB555
inline constexpr u32 kD3dfmtL8 = 50;             // MFVideoFormat_L8
inline constexpr u32 kD3dfmtD16 = 80;            // MFVideoFormat_D16
inline constexpr u32 kFourccAYUV = 0x56555941u;  // FCC('AYUV')
inline constexpr u32 kFourccY210 = 0x30313259u;  // FCC('Y210')
inline constexpr u32 kD3dfmtA2B10G10R10 = 31;    // MFVideoFormat_A2R10G10B10
inline constexpr u32 kD3dfmtP8 = 41;             // MFVideoFormat_RGB8
inline constexpr u32 kFourccNV11 = 0x3131564Eu;  // FCC('NV11')

/// Layout class of a subtype.
struct MfFormatLayout {
    /// SemiPlanar411: NV11, a Y plane then one interleaved UV plane of
    /// quarter-width chroma at full height (Learn "4:1:1 formats").
    enum class Kind { Packed, SemiPlanar420, Planar420, SemiPlanar411 };
    Kind kind{Kind::Packed};
    u32 bytes_per_sample{1};       ///< luma sample (packed: pixel) bytes
    bool image_rows_dword{true};   ///< MFCalculateImageSize pads rows to 4 bytes
    bool stride_negative{false};   ///< MFGetStrideForBitmapInfoHeader sign (bottom-up DIB)
    /// MFCalculateImageSize rounds the width up to this many pixels first
    /// (recorded: 4:2:0 and Y210 to even, NV11 to 4).
    u32 image_width_align{1};
};

[[nodiscard]] std::optional<MfFormatLayout> mf_layout_for_fourcc(u32 fourcc_or_d3dfmt);

/// One plane of a 2D buffer in memory order.
struct MfPlane {
    u32 offset{0};     ///< from the buffer base
    u32 pitch{0};      ///< bytes between rows in memory
    u32 row_bytes{0};  ///< bytes of a row in the contiguous form
    u32 rows{0};
};

/// MFCreate2DMediaBuffer surface.
struct Mf2DGeometry {
    i32 pitch{0};              ///< Lock2D pitch (negative bottom-up)
    u32 abs_pitch{0};
    u32 contiguous_length{0};
    u32 max_length{0};
    u32 scan0_offset{0};       ///< scanline 0 from the base
    std::vector<MfPlane> planes;
    /// The true contiguous length does not fit 32 bits: the DWORD lengths
    /// above are wrapped (recorded "huge RGB32 65536x65536 ... max=0
    /// contig=0") and Lock() fails with the arithmetic overflow.
    bool contiguous_overflow{false};
};

/// HRESULT-or-geometry of MFCreate2DMediaBuffer: MF_E_INVALIDMEDIATYPE for
/// an unknown FourCC or a planar format asked bottom-up (recorded). A
/// surface larger than 32 bits is created with wrapped DWORD lengths, as
/// Windows does (mf_m1_addenda_probe "huge ..."); only a pitch that does not
/// fit a LONG is refused (the arithmetic overflow).
struct Mf2DResult {
    u32 hr{0};
    Mf2DGeometry geometry;
};
[[nodiscard]] Mf2DResult mf_2d_geometry(u32 fourcc, u32 width, u32 height, bool bottom_up);

/// MFCalculateImageSize for a video subtype FourCC (0 + HRESULT).
[[nodiscard]] u32 mf_calculate_image_size(bool video_base_guid, u32 fourcc, u32 w, u32 h, u32* out);
/// MFCalculateBitmapImageSize on a BITMAPINFOHEADER's fields (recorded,
/// mf_m1_addenda_probe "MFCalculateBitmapImageSize"): BI_RGB at 1/4/8/16/24/32
/// bits is DWORD rows times |height|; a FourCC MFCalculateImageSize knows is
/// that size; any other FourCC is biSizeImage with *pbKnown FALSE;
/// BI_BITFIELDS and other bit counts are E_INVALIDARG.
[[nodiscard]] u32 mf_calculate_bitmap_image_size(i32 width, i32 height, u16 bit_count, u32 compression,
                                                 u32 size_image, u32* out, bool* known);
/// MFGetPlaneSize.
[[nodiscard]] u32 mf_get_plane_size(u32 fourcc, u32 w, u32 h, u32* out);
/// MFGetStrideForBitmapInfoHeader.
[[nodiscard]] u32 mf_get_stride_for_bitmap_info_header(u32 fourcc, u32 w, i32* out);

} // namespace vitreo::winapi::mfplat
