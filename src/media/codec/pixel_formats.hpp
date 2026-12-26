// SPDX-License-Identifier: LGPL-2.1-only

/// @file pixel_formats.hpp
/// @brief The uncompressed video formats the converter MFTs accept (the
/// three catalogue rows and the formats
/// mf_m5_converter_probe records as accepted), described from their
/// definitions, with the plane geometry a buffer of each has.
///
/// Sources: Learn "Video Subtype GUIDs", "Recommended 8-Bit YUV Formats for
/// Video Rendering" (NV12, YV12, IYUV/I420, YUY2, UYVY, YVYU, AYUV, NV11,
/// Y41P, Y41T, Y42T, YVU9), "10-bit and 16-bit YUV Video Formats" (P010,
/// P016, Y210, Y216, Y410, Y416), "Uncompressed RGB Video Subtypes" and the
/// D3DFMT values mfapi.h maps them to (RGB32 = D3DFMT_X8R8G8B8, ARGB32 =
/// A8R8G8B8, RGB24 = R8G8B8, RGB555 = X1R5G5B5, RGB565 = R5G6B5, RGB8 = P8,
/// A2R10G10B10 = D3DFMT_A2B10G10R10 (R in bits 0-9), A16B16G16R16F, L8,
/// L16, D16; the base GUID with Data1 32 is D3DFMT_A8B8G8R8). The QuickTime
/// formats v216 (4:2:2, 16-bit Cb Y0 Cr Y1) and v410 (4:4:4, one 32-bit word:
/// Cb bits 2-11, Y 12-21, Cr 22-31) follow Apple TN2162; wmcodecdsp.h's
/// MEDIASUBTYPE_V216 / V410 (upper case FourCC) use the same layouts.
/// 420O is not here: mf_m5_converter_probe "VP same 420O-> in=c00d36b4"
/// (the video processor refuses it) and the colour converter does not list it.

#pragma once

#include <vitreo/common.hpp>

#include <array>

namespace vitreo::media {

enum class PixelFormat : u8 {
    // 4:2:0 / 4:2:2 / 4:1:1 semi-planar: Y plane, then interleaved chroma.
    NV12, NV21, NV11, P208, P010, P016,
    // Planar: Y plane, then two chroma planes.
    YV12, I420, IYUV, I422, I444, YVU9,
    // Packed 4:2:2 / 4:1:1.
    YUY2, UYVY, YVYU, Y210, Y216, V216, Y41P, Y41T, Y42T,
    // Packed 4:4:4.
    AYUV, Y410, Y416, V410,
    // RGB and single-channel.
    RGB32, ARGB32, ABGR32, RGB24, RGB555, RGB565, RGB8, A2R10G10B10, A16B16G16R16F, L8, L16, D16,
    Count
};

struct PixelFormatInfo {
    const char* name;
    u8 planes;          ///< memory planes (1..3)
    u8 chroma_div_x;    ///< luma samples per chroma sample horizontally (1, 2 or 4)
    u8 chroma_div_y;    ///< and vertically
    u8 bits;            ///< code bits of a colour component
    bool yuv;           ///< Y'CbCr samples (L8/L16/D16 are luma only and count as YUV)
    bool alpha;         ///< carries alpha (Y41T/Y42T: the luma LSB transparency bit)
    bool palette;       ///< RGB8
};

[[nodiscard]] const PixelFormatInfo& pixel_format_info(PixelFormat f);

/// Rectangle in pixels, right / bottom exclusive.
struct PixelRect {
    i32 left = 0, top = 0, right = 0, bottom = 0;
    [[nodiscard]] i32 width() const { return right - left; }
    [[nodiscard]] i32 height() const { return bottom - top; }
    bool operator==(const PixelRect&) const = default;
};

/// A picture in memory. plane[i] is scanline 0 of plane i in memory order
/// (YV12 / YVU9: Y, V, U; I420 / IYUV / I422 / I444: Y, U, V); pitch[i] is
/// the byte distance from one row to the next (negative for a bottom-up
/// RGB picture, where plane[0] points at the top scanline's bytes).
struct PixelImage {
    PixelFormat format = PixelFormat::Count;
    u32 width = 0, height = 0;
    std::array<u8*, 3> plane{};
    std::array<i64, 3> pitch{};
};

/// Bytes of one row of plane 0 of a w-pixel picture without padding.
[[nodiscard]] u64 pixel_min_pitch(PixelFormat f, u32 w);

/// Rows of plane i of an h-row picture.
[[nodiscard]] u32 pixel_plane_rows(PixelFormat f, u32 plane, u32 h);

/// Lays out a contiguous picture whose plane 0 has |pitch0| bytes a row
/// (pitch0 < 0: bottom-up, single-plane formats only) at base: chroma planes
/// follow plane 0 with the pitch Learn gives each layout (semi-planar: the
/// luma pitch, NV11 half of it as recorded by mf_m1 "NV11 grid", planar
/// 4:2:0 / 4:2:2: half, I444: the same, YVU9: a quarter). Returns false for
/// a 0 size or a pitch below pixel_min_pitch. total_bytes receives the
/// picture's size.
[[nodiscard]] bool pixel_layout(PixelFormat f, u32 w, u32 h, i64 pitch0, u8* base, PixelImage& out,
                                u64* total_bytes);

}  // namespace vitreo::media
